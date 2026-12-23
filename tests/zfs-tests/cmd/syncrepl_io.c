// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
 */

/*
 * Write to a volume, and keep a ledger of what an fsync() has promised.
 * Later check that a volume, normally the replica of one that is gone, has it.
 *
 *	syncrepl_io write [-n] [-T seconds] [-p pause_ms] device ledger
 *	syncrepl_io verify device ledger
 *
 * Each thread has its own blocks, and one page in the ledger.  A page says
 * for each block which version was written last ("issued", updated before the
 * write), and which one the last fsync() covered ("floor", updated after it).
 * So a block is right if floor <= version <= issued.  Some of the writes are
 * discards, unless -n is given: a volume with larger blocks ignores those that
 * cover only a part of a block.  The ledger must outlive the host that is made
 * to crash: use a disk of its own, or another host.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <linux/fs.h>
#else
#include <sys/disk.h>
#endif

#define	BLOCK		4096
#define	THREADS		8
#define	BLOCKS		128	/* per thread */
#define	LEDGER_MAGIC	0x6c6564676572ULL
#define	BLOCK_MAGIC	0x626c6f636bULL

typedef struct entry {
	uint64_t	e_issued;
	uint64_t	e_floor;
	uint64_t	e_trim;		/* last version that was a discard */
} entry_t;

typedef struct page {
	uint64_t	p_magic;
	uint64_t	p_thread;
	uint64_t	p_fsyncs;
	uint64_t	p_pad;
	entry_t		p_entry[BLOCKS];
	uint8_t		p_fill[BLOCK - 32 - BLOCKS * sizeof (entry_t)];
} page_t;

typedef struct block {
	uint64_t	b_magic;
	uint64_t	b_number;
	uint64_t	b_version;
	uint64_t	b_fill[BLOCK / 8 - 3];
} block_t;

typedef struct worker {
	uint64_t	w_id;
	uint64_t	w_max_ns;
	uint64_t	w_total_ns;
	page_t		*w_page;
	int		w_failed;
} worker_t;

static int dev_fd, ledger_fd;
static int pause_ms = 40;
static int discards = 1;
static volatile sig_atomic_t stop;

static void
on_signal(int sig)
{
	(void) sig;
	stop = 1;
}

static void
fail(const char *what)
{
	perror(what);
	exit(2);
}

static void *
alloc_block(void)
{
	void *p;

	if (posix_memalign(&p, BLOCK, BLOCK) != 0)
		fail("posix_memalign");
	memset(p, 0, BLOCK);
	return (p);
}

static uint64_t
now_ns(void)
{
	struct timespec ts;

	(void) clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec * 1000000000ULL + ts.tv_nsec);
}

/*
 * The threads' blocks are interleaved, so that they share indirect blocks.
 */
static off_t
block_number(uint64_t thread, uint64_t i)
{
	return (i * THREADS + thread);
}

static uint64_t
fill_word(uint64_t number, uint64_t version, int i)
{
	return ((number << 40 ^ version << 12 ^ i) * 0x9e3779b97f4a7c15ULL);
}

static void
make_block(block_t *b, uint64_t number, uint64_t version)
{
	b->b_magic = BLOCK_MAGIC;
	b->b_number = number;
	b->b_version = version;
	for (int i = 0; i < BLOCK / 8 - 3; i++)
		b->b_fill[i] = fill_word(number, version, i);
}

static int
block_intact(const block_t *b, uint64_t number)
{
	if (b->b_magic != BLOCK_MAGIC || b->b_number != number)
		return (0);
	for (int i = 0; i < BLOCK / 8 - 3; i++) {
		if (b->b_fill[i] != fill_word(number, b->b_version, i))
			return (0);
	}
	return (1);
}

static int
discard(off_t offset)
{
#ifdef __linux__
	uint64_t range[2] = { offset, BLOCK };

	return (ioctl(dev_fd, BLKDISCARD, range));
#else
	off_t range[2] = { offset, BLOCK };

	return (ioctl(dev_fd, DIOCGDELETE, range));
#endif
}

/*
 * On FreeBSD an fsync() of a disk device does nothing.
 */
static int
flush(void)
{
#ifdef __linux__
	return (fsync(dev_fd));
#else
	return (ioctl(dev_fd, DIOCGFLUSH));
#endif
}

static void
put_page(const page_t *page)
{
	if (pwrite(ledger_fd, page, BLOCK, page->p_thread * BLOCK) != BLOCK)
		fail("ledger");
}

static void *
worker(void *arg)
{
	worker_t *w = arg;
	page_t *page = w->w_page;
	block_t *b = alloc_block();
	unsigned int seed = now_ns() ^ w->w_id << 20;

	while (!stop) {
		int n = 1 + rand_r(&seed) % 16, which[16], trim[16];

		for (int i = 0; i < n; i++) {
			entry_t *e;

			which[i] = rand_r(&seed) % BLOCKS;
			trim[i] = discards && rand_r(&seed) % 16 == 0;
			e = &page->p_entry[which[i]];
			e->e_issued++;
			if (trim[i])
				e->e_trim = e->e_issued;
		}
		put_page(page);

		/* A block that was picked twice gets its last version twice. */
		for (int i = 0; i < n; i++) {
			uint64_t number = block_number(w->w_id, which[i]);
			entry_t *e = &page->p_entry[which[i]];

			if (e->e_trim == e->e_issued) {
				if (discard(number * BLOCK) != 0)
					goto failed;
				continue;
			}
			make_block(b, number, e->e_issued);
			if (pwrite(dev_fd, b, BLOCK, number * BLOCK) != BLOCK)
				goto failed;
		}

		/* Every now and then have a txg sync before the fsync. */
		if (pause_ms > 0 && rand_r(&seed) % 2 == 0)
			(void) usleep(rand_r(&seed) % (pause_ms * 1000));

		uint64_t start = now_ns();
		if (flush() != 0)
			goto failed;
		uint64_t took = now_ns() - start;
		w->w_total_ns += took;
		if (took > w->w_max_ns)
			w->w_max_ns = took;

		page->p_fsyncs++;
		for (int i = 0; i < n; i++) {
			page->p_entry[which[i]].e_floor =
			    page->p_entry[which[i]].e_issued;
		}
		put_page(page);
	}
	free(b);
	return (NULL);
failed:
	w->w_failed = errno != 0 ? errno : EIO;
	stop = 1;
	free(b);
	return (NULL);
}

static page_t *
get_page(uint64_t thread)
{
	page_t *page = alloc_block();

	if (pread(ledger_fd, page, BLOCK, thread * BLOCK) < 0)
		fail("ledger");
	if (page->p_magic == LEDGER_MAGIC && page->p_thread == thread)
		return (page);
	memset(page, 0, BLOCK);
	page->p_magic = LEDGER_MAGIC;
	page->p_thread = thread;
	return (page);
}

static int
do_write(int seconds)
{
	pthread_t tid[THREADS];
	worker_t w[THREADS];
	uint64_t fsyncs = 0, total = 0, max = 0;
	int failed = 0;

	for (int i = 0; i < THREADS; i++) {
		memset(&w[i], 0, sizeof (w[i]));
		w[i].w_id = i;
		w[i].w_page = get_page(i);
		fsyncs -= w[i].w_page->p_fsyncs;
		if (pthread_create(&tid[i], NULL, worker, &w[i]) != 0)
			fail("pthread_create");
	}
	uint64_t end = now_ns() + seconds * 1000000000ULL;
	while (!stop && (seconds == 0 || now_ns() < end))
		(void) usleep(10000);
	stop = 1;
	for (int i = 0; i < THREADS; i++) {
		(void) pthread_join(tid[i], NULL);
		fsyncs += w[i].w_page->p_fsyncs;
		total += w[i].w_total_ns;
		if (w[i].w_max_ns > max)
			max = w[i].w_max_ns;
		if (w[i].w_failed != 0)
			failed = w[i].w_failed;
	}
	(void) printf("fsyncs %llu avg_us %llu max_us %llu%s%s\n",
	    (unsigned long long)fsyncs,
	    (unsigned long long)(fsyncs ? total / fsyncs / 1000 : 0),
	    (unsigned long long)max / 1000,
	    failed ? " error " : "", failed ? strerror(failed) : "");
	return (failed != 0);
}

static int
is_zero(const block_t *b)
{
	const uint64_t *p = (const uint64_t *)b;

	for (int i = 0; i < BLOCK / 8; i++) {
		if (p[i] != 0)
			return (0);
	}
	return (1);
}

static int
do_verify(void)
{
	uint64_t promised = 0, missing = 0, bad = 0, fsyncs = 0;
	block_t *b = alloc_block();

	for (int t = 0; t < THREADS; t++) {
		page_t *page = get_page(t);

		fsyncs += page->p_fsyncs;
		for (int i = 0; i < BLOCKS; i++) {
			entry_t *e = &page->p_entry[i];
			uint64_t number = block_number(t, i);

			if (pread(dev_fd, b, BLOCK, number * BLOCK) != BLOCK)
				fail("read");
			promised += e->e_floor != 0;
			if (is_zero(b)) {
				if (e->e_floor == 0 ||
				    e->e_trim >= e->e_floor)
					continue;
				(void) printf("block %llu: zero, promised "
				    "%llu\n", (unsigned long long)number,
				    (unsigned long long)e->e_floor);
				missing++;
			} else if (!block_intact(b, number) ||
			    b->b_version > e->e_issued) {
				(void) printf("block %llu: damaged\n",
				    (unsigned long long)number);
				bad++;
			} else if (b->b_version < e->e_floor) {
				(void) printf("block %llu: version %llu, "
				    "promised %llu\n",
				    (unsigned long long)number,
				    (unsigned long long)b->b_version,
				    (unsigned long long)e->e_floor);
				missing++;
			}
		}
		free(page);
	}
	(void) printf("fsyncs %llu promised %llu missing %llu damaged %llu\n",
	    (unsigned long long)fsyncs, (unsigned long long)promised,
	    (unsigned long long)missing, (unsigned long long)bad);
	free(b);
	return (missing != 0 || bad != 0);
}

int
main(int argc, char **argv)
{
	int c, seconds = 0, write;

	if (argc < 2)
		goto usage;
	write = strcmp(argv[1], "write") == 0;
	if (!write && strcmp(argv[1], "verify") != 0)
		goto usage;
	argc--;
	argv++;
	while ((c = getopt(argc, argv, "nT:p:")) != -1) {
		if (c == 'n')
			discards = 0;
		else if (c == 'T')
			seconds = atoi(optarg);
		else if (c == 'p')
			pause_ms = atoi(optarg);
		else
			goto usage;
	}
	if (argc - optind != 2)
		goto usage;

	dev_fd = open(argv[optind], (write ? O_RDWR : O_RDONLY) | O_DIRECT);
	if (dev_fd < 0)
		fail(argv[optind]);
	ledger_fd = open(argv[optind + 1], (write ? O_RDWR | O_CREAT :
	    O_RDONLY) | O_DIRECT, 0600);
	if (ledger_fd < 0)
		fail(argv[optind + 1]);
	(void) signal(SIGTERM, on_signal);
	(void) signal(SIGINT, on_signal);
	return (write ? do_write(seconds) : do_verify());
usage:
	(void) fprintf(stderr, "usage: syncrepl_io write [-n] [-T seconds] "
	    "[-p pause_ms] device ledger\n"
	    "       syncrepl_io verify device ledger\n");
	return (2);
}
