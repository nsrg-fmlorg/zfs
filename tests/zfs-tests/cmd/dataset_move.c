// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://www.illumos.org/license/CDDL.
 */

/*
 * Copyright (c) 2026, Showta Ishizaki
 */

/*
 * What it takes to test moving a dataset that is in use.
 *
 * "hold" and "switch" are lzc_hold_writes() and lzc_switch().  "write" keeps
 * writing to a file or volume until it gets a SIGTERM, and notes in a ledger
 * what it was told is stable.  It fails if any I/O does.  "verify" compares
 * the two, also after a crash.
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <libzfs_core.h>
#include <sys/nvpair.h>

#define	BLOCK		4096
#define	THREADS		4
#define	SLOTS		1024		/* for each thread */
#define	WORDS		(BLOCK / sizeof (uint64_t))

/* Page-aligned halves, as a page of the ledger is what a crash may tear. */
typedef struct ledger {
	volatile uint64_t l_started[THREADS * SLOTS];
	volatile uint64_t l_stable[THREADS * SLOTS];
} ledger_t;

static volatile sig_atomic_t stop;
static const char *path;
static ledger_t *ledger;
static boolean_t direct;

typedef struct writer {
	pthread_t w_thread;
	int w_index;
	uint64_t w_count;
	uint64_t w_longest;		/* ms */
} writer_t;

static __attribute__((noreturn)) void
fail(const char *what, int error)
{
	(void) fprintf(stderr, "dataset_move: %s: %s\n", what,
	    strerror(error));
	exit(1);
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	(void) clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void
on_signal(int sig)
{
	(void) sig;
	stop = 1;
}

static void
fill(uint64_t *block, uint64_t slot, uint64_t seq)
{
	for (int i = 0; i < WORDS; i++)
		block[i] = (slot << 48) ^ (seq << 12) ^ i;
}

static boolean_t
is_filled(const uint64_t *block, uint64_t slot, uint64_t seq)
{
	uint64_t want[WORDS];

	if (seq == 0)
		(void) memset(want, 0, sizeof (want));
	else
		fill(want, slot, seq);
	return (memcmp(block, want, BLOCK) == 0);
}

static int
open_target(int flags)
{
	int fd = open(path, flags | (direct ? O_DIRECT : 0), 0644);

	if (fd == -1)
		fail(path, errno);
	return (fd);
}

static void
map_ledger(const char *name, boolean_t create)
{
	int fd = open(name, O_RDWR | (create ? O_CREAT : 0), 0644);
	struct stat st;

	if (fd == -1 || fstat(fd, &st) == -1 || (S_ISREG(st.st_mode) &&
	    ftruncate(fd, sizeof (ledger_t)) == -1))
		fail(name, errno);
	ledger = mmap(NULL, sizeof (ledger_t), PROT_READ | PROT_WRITE,
	    MAP_SHARED, fd, 0);
	if (ledger == MAP_FAILED)
		fail(name, errno);
	(void) close(fd);
}

static void
sync_ledger(volatile uint64_t *entry)
{
	uintptr_t page = (uintptr_t)entry & ~((uintptr_t)4095);

	if (msync((void *)page, 4096, MS_SYNC) == -1)
		fail("ledger", errno);
}

static void *
write_thread(void *arg)
{
	writer_t *w = arg;
	unsigned int seed = time(NULL) + w->w_index;
	int fd = open_target(O_RDWR | O_DSYNC);
	uint64_t *block;

	if (posix_memalign((void **)&block, BLOCK, BLOCK) != 0)
		fail("memory", ENOMEM);

	/* What was being written when a writer before us was stopped? */
	for (uint64_t i = 0; i < SLOTS; i++) {
		uint64_t slot = w->w_index * SLOTS + i;
		uint64_t seq = ledger->l_started[slot];

		if (seq == ledger->l_stable[slot])
			continue;
		if (pread(fd, block, BLOCK, slot * BLOCK) != BLOCK)
			fail("read", errno);
		if (!is_filled(block, slot, seq))
			seq = ledger->l_stable[slot];
		if (!is_filled(block, slot, seq))
			fail("read something else", EILSEQ);
		ledger->l_started[slot] = ledger->l_stable[slot] = seq;
	}

	while (!stop) {
		uint64_t slot = w->w_index * SLOTS + rand_r(&seed) % SLOTS;
		uint64_t seq = ledger->l_started[slot] + 1;
		uint64_t start, took;

		if (rand_r(&seed) % 4 == 0) {
			if (pread(fd, block, BLOCK, slot * BLOCK) != BLOCK)
				fail("read", errno);
			if (!is_filled(block, slot, ledger->l_stable[slot]) &&
			    !is_filled(block, slot, ledger->l_started[slot]))
				fail("read something else", EILSEQ);
		}

		fill(block, slot, seq);
		ledger->l_started[slot] = seq;
		sync_ledger(&ledger->l_started[slot]);
		start = now_ms();
		if (pwrite(fd, block, BLOCK, slot * BLOCK) != BLOCK)
			fail("write", errno);
		took = now_ms() - start;
		ledger->l_stable[slot] = seq;
		sync_ledger(&ledger->l_stable[slot]);
		if (took > w->w_longest)
			w->w_longest = took;
		w->w_count++;
	}
	if (close(fd) == -1)
		fail("close", errno);
	free(block);
	return (NULL);
}

static int
do_write(void)
{
	struct sigaction sa = { .sa_handler = on_signal };
	struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	writer_t writers[THREADS];
	uint64_t count = 0, longest = 0;
	int fd;

	(void) sigaction(SIGTERM, &sa, NULL);
	fd = open_target(O_RDWR);
	/* An NFS server that lost it makes I/O fail. */
	if (!direct && fcntl(fd, F_SETLK, &lock) == -1)
		fail("lock", errno);

	for (int i = 0; i < THREADS; i++) {
		(void) memset(&writers[i], 0, sizeof (writer_t));
		writers[i].w_index = i;
		if (pthread_create(&writers[i].w_thread, NULL, write_thread,
		    &writers[i]) != 0)
			fail("thread", errno);
	}
	for (int i = 0; i < THREADS; i++) {
		(void) pthread_join(writers[i].w_thread, NULL);
		count += writers[i].w_count;
		if (writers[i].w_longest > longest)
			longest = writers[i].w_longest;
	}
	(void) printf("%" PRIu64 " writes, the longest took %" PRIu64 " ms\n",
	    count, longest);
	return (0);
}

static int
do_verify(void)
{
	int fd = open_target(O_RDONLY);
	uint64_t *block;
	uint64_t written = 0, lost = 0;

	if (posix_memalign((void **)&block, BLOCK, BLOCK) != 0)
		fail("memory", ENOMEM);
	for (uint64_t slot = 0; slot < THREADS * SLOTS; slot++) {
		uint64_t seq = ledger->l_stable[slot];

		if (ledger->l_started[slot] == 0)
			continue;
		(void) memset(block, 0, BLOCK);
		if (pread(fd, block, BLOCK, slot * BLOCK) == -1)
			fail("read", errno);
		written++;
		/* One that nobody was told of may be there or not. */
		if (is_filled(block, slot, seq) ||
		    is_filled(block, slot, ledger->l_started[slot]))
			continue;
		if (lost++ < 10) {
			(void) fprintf(stderr, "slot %" PRIu64 " is not at %"
			    PRIu64 "\n", slot, seq);
		}
	}
	(void) close(fd);
	free(block);
	(void) printf("%" PRIu64 " blocks, %" PRIu64 " lost\n", written, lost);
	return (written == 0 || lost != 0);
}

static int
do_hold(const char *dataset)
{
	int fd = open("/dev/zfs", O_RDWR);
	int error;

	if (fd == -1)
		fail("/dev/zfs", errno);
	error = lzc_hold_writes(dataset, fd);
	if (error != 0)
		fail("hold", error);
	(void) printf("held\n");
	(void) fflush(stdout);
	for (;;)
		(void) pause();
}

/* Numbers for the properties of ZFS, strings for those of users. */
static int
do_switch(int argc, char **argv)
{
	nvlist_t *props = fnvlist_alloc();
	int error;

	for (int i = 2; i < argc; i++) {
		char *value = strchr(argv[i], '=');

		if (value == NULL)
			fail(argv[i], EINVAL);
		*value++ = '\0';
		if (strchr(argv[i], ':') != NULL)
			fnvlist_add_string(props, argv[i], value);
		else
			fnvlist_add_uint64(props, argv[i],
			    strtoull(value, NULL, 0));
	}
	error = lzc_switch(argv[0], argv[1], props);
	fnvlist_free(props);
	if (error != 0)
		fail("switch", error);
	return (0);
}

int
main(int argc, char **argv)
{
	struct stat st;
	int error;

	if (argc == 4 && (strcmp(argv[1], "write") == 0 ||
	    strcmp(argv[1], "verify") == 0)) {
		boolean_t writing = (argv[1][0] == 'w');

		path = argv[2];
		if (writing)
			(void) close(open_target(O_RDWR | O_CREAT));
		if (stat(path, &st) == -1)
			fail(path, errno);
		direct = !S_ISREG(st.st_mode);
		if (writing && !direct &&
		    truncate(path, THREADS * SLOTS * BLOCK) == -1)
			fail(path, errno);
		map_ledger(argv[3], writing);
		return (writing ? do_write() : do_verify());
	}

	if ((error = libzfs_core_init()) != 0)
		fail("libzfs_core_init", error);
	if (argc == 3 && strcmp(argv[1], "hold") == 0)
		return (do_hold(argv[2]));
	if (argc >= 4 && strcmp(argv[1], "switch") == 0)
		return (do_switch(argc - 2, argv + 2));

	(void) fprintf(stderr, "usage: dataset_move hold dataset\n"
	    "       dataset_move switch from to [property=value]...\n"
	    "       dataset_move write|verify path ledger\n");
	return (2);
}
