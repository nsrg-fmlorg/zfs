// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Copyright (c) 2026, Showta Ishizaki
 */

/*
 * A block device whose contents live in an object store.
 *
 * The device is divided into chunks of 4 MiB.  The live sectors of a chunk,
 * packed together behind a header, are one object.  Objects are never
 * modified: to change a chunk is to upload a new object under a new key,
 * record that, and delete the old one.
 *
 * The state directory has two files.  "stage" is a sparse image of the device
 * and holds the sectors that are not in the store yet.  "map" has a record for
 * every chunk: which object belongs to it, which sectors the object has, which
 * sectors are in the stage, and which are in use at all.  The map decides; what
 * it doesn't mention is garbage.
 *
 * A write goes to the stage, and a flush makes the stage and then the map
 * durable.  So a write is safe on return from the flush whether or not the
 * store can be reached, provided the state directory survives.
 *
 * The chunks at either end hold the labels of the vdev, and the partition table
 * around it if there is one.  They are pinned: uploaded like the others, but
 * always kept in the stage, so that the vdev can be opened while the store is
 * away.
 *
 * Locking: st_lock covers all that is in memory.  st_maplock serializes the
 * writers of the map file and is taken before st_lock.  I/O happens without
 * st_lock.  Instead c_busy keeps the sources of a chunk in place, and c_drain
 * holds newcomers back while an uploader waits to swap them.
 */

#include <sys/file.h>
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/vfs.h>
#else
#include <sys/mount.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "store.h"

#define	BMAP_SIZE	(CHUNK_SECTS / 8)
#define	VOLID_SIZE	16

#define	MAP_MAGIC	0x7a636f6c646d6170ULL	/* "zcoldmap" */
#define	REC_MAGIC	0x7a636f6c64726563ULL	/* "zcoldrec" */
#define	OBJ_MAGIC	0x7a636f6c646f626aULL	/* "zcoldobj" */
#define	VOL_MAGIC	0x7a636f6c64766f6cULL	/* "zcoldvol" */
#define	STORE_VERSION	1

#define	MAP_HDR_SIZE	4096
#define	MAP_REC_SIZE	512
#define	OBJ_HDR_SIZE	4096
#define	VOL_KEY		"volume"
#define	KEY_MAX		640

#define	PROBE_SECS	5	/* between probes of a store that is away */
#define	RELIST_SECS	60	/* at least, between searches for orphans */
#define	WRITE_WAIT_SECS	5	/* for room in the stage */
#define	PIN_DELAY_SECS	60	/* pinned chunks are rewritten often */
#define	PINNED_FIRST	1	/* chunks */
#define	PINNED_LAST	3	/* zpool leaves 8 MiB behind its partition */
#define	ORPHANS_MAX	4096	/* to delete in one go */

typedef uint64_t bmap_t[BMAP_SIZE / 8];

/*
 * The files are read only by the machine that wrote them; a change of byte
 * order shows as a wrong magic number.  What is in the store is big endian.
 */
typedef struct map_hdr {
	uint64_t	mh_magic;
	uint32_t	mh_version;
	uint32_t	mh_chunk_shift;
	uint64_t	mh_size;
	uint8_t		mh_volid[VOLID_SIZE];
	uint32_t	mh_pad;
	uint32_t	mh_crc;		/* of all before */
} map_hdr_t;

/*
 * All zeroes is a chunk that was never used.
 */
typedef struct map_rec {
	uint64_t	mr_magic;
	uint64_t	mr_index;
	uint64_t	mr_gen;		/* of the object */
	uint64_t	mr_nonce;	/* 0: there is no object */
	bmap_t		mr_layout;	/* sectors in the object */
	bmap_t		mr_dirty;	/* sectors in the stage */
	bmap_t		mr_live;	/* sectors in use */
	uint8_t		mr_pad[MAP_REC_SIZE - 4 * 8 - 3 * BMAP_SIZE - 4];
	uint32_t	mr_crc;		/* of all before */
} map_rec_t;

_Static_assert(sizeof (map_rec_t) == MAP_REC_SIZE, "size of map_rec_t");

typedef struct chunk {
	map_rec_t	c_rec;
	bmap_t		c_redirty;	/* written while uploading */
	uint64_t	c_trygen;	/* highest generation ever tried */
	time_t		c_due;
	uint32_t	c_busy;		/* I/O that relies on c_rec */
	uint8_t		c_drain;
	uint8_t		c_uploading;
	uint8_t		c_queued;
	uint8_t		c_mapdirty;	/* c_rec differs from the file */
	uint8_t		c_pinned;
	uint8_t		c_lost;		/* record unreadable, not found yet */
	TAILQ_ENTRY(chunk) c_link;	/* st_queue */
	TAILQ_ENTRY(chunk) c_maplink;	/* st_mapqueue */
} chunk_t;

TAILQ_HEAD(chunk_list, chunk);

static struct store {
	store_conf_t	st_conf;
	uint64_t	st_size;
	uint64_t	st_nchunks;
	uint8_t		st_volid[VOLID_SIZE];
	int		st_mapfd;
	int		st_stagefd;
	pthread_mutex_t	st_maplock;
	uint64_t	st_flushasked;	/* flushes asked for, st_lock */
	uint64_t	st_flushdone;	/* those covered, st_maplock */
	pthread_mutex_t	st_lock;
	pthread_cond_t	st_cv;
	chunk_t		*st_chunks;
	struct chunk_list st_queue;	/* chunks with work for an uploader */
	struct chunk_list st_mapqueue;
	uint64_t	st_staged;	/* sectors, without the pinned */
	uint64_t	st_reserved;	/* sectors about to be staged */
	uint64_t	st_limit;	/* sectors */
	uint64_t	st_puts, st_gets, st_deletes, st_lostreads;
	int		st_down;
	int		st_failed;	/* state directory unreliable */
	int		st_relist;	/* there may be orphans */
	int		st_hurry;	/* upload everything now */
	int		st_stop;
	pthread_t	*st_threads;
	unsigned	st_nthreads;
} st = {
	.st_mapfd = -1,
	.st_stagefd = -1,
	.st_maplock = PTHREAD_MUTEX_INITIALIZER,
	.st_lock = PTHREAD_MUTEX_INITIALIZER,
	.st_cv = PTHREAD_COND_INITIALIZER,
};

void
warnlog(const char *fmt, ...)
{
	char msg[2048];
	va_list ap;

	va_start(ap, fmt);
	(void) vsnprintf(msg, sizeof (msg), fmt, ap);
	va_end(ap);
	(void) fprintf(stderr, "zcoldd: %s\n", msg);
}

static time_t
now(void)
{
	struct timespec ts;

	(void) clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec);
}

/* Wait for a change, with st_lock held, but no longer than that. */
static void
st_wait(unsigned secs)
{
	struct timespec ts;

	(void) clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += secs;
	(void) pthread_cond_timedwait(&st.st_cv, &st.st_lock, &ts);
}

static int
random_bytes(void *buf, size_t len)
{
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return (-1);
	n = read(fd, buf, len);
	(void) close(fd);
	return (n == (ssize_t)len ? 0 : -1);
}

/*
 * ---- bitmaps ----
 */

static int
bit_get(const bmap_t b, unsigned i)
{
	return ((b[i / 64] >> (i % 64)) & 1);
}

static void
bit_set(bmap_t b, unsigned i)
{
	b[i / 64] |= 1ULL << (i % 64);
}

static void
bit_clear(bmap_t b, unsigned i)
{
	b[i / 64] &= ~(1ULL << (i % 64));
}

/* The number of bits set among the first n. */
static unsigned
bit_rank(const bmap_t b, unsigned n)
{
	unsigned i, c = 0;

	for (i = 0; i < n / 64; i++)
		c += __builtin_popcountll(b[i]);
	if (n % 64 != 0)
		c += __builtin_popcountll(b[i] & ((1ULL << (n % 64)) - 1));
	return (c);
}

static unsigned
bit_count(const bmap_t b)
{
	return (bit_rank(b, CHUNK_SECTS));
}

/*
 * ---- encoding of what goes to the store ----
 */

static void
put64(uint8_t **pp, uint64_t v)
{
	for (int i = 7; i >= 0; i--)
		*(*pp)++ = (uint8_t)(v >> (i * 8));
}

static uint64_t
get64(const uint8_t **pp)
{
	uint64_t v = 0;

	for (int i = 0; i < 8; i++)
		v = v << 8 | *(*pp)++;
	return (v);
}

/* The checksum follows the bytes it covers. */
static void
put_crc(uint8_t *start, uint8_t *end)
{
	put64(&end, crc32(0, start, end - start));
}

static int
crc_ok(const uint8_t *start, const uint8_t *end)
{
	uLong crc = crc32(0, start, end - start);

	return (get64(&end) == crc);
}

static void
obj_encode(uint8_t *buf, const map_rec_t *mr)
{
	uint8_t *p = buf;

	memset(buf, 0, OBJ_HDR_SIZE);
	put64(&p, OBJ_MAGIC);
	put64(&p, STORE_VERSION);
	put64(&p, CHUNK_SHIFT);
	memcpy(p, st.st_volid, VOLID_SIZE);
	p += VOLID_SIZE;
	put64(&p, mr->mr_index);
	put64(&p, mr->mr_gen);
	put64(&p, mr->mr_nonce);
	for (int i = 0; i < BMAP_SIZE / 8; i++)
		put64(&p, mr->mr_layout[i]);
	put_crc(buf, p);
}

/*
 * Check an object's header against what the key says, and take the layout.
 */
static int
obj_decode(const uint8_t *buf, map_rec_t *mr)
{
	const uint8_t *p = buf;
	bmap_t layout;

	if (get64(&p) != OBJ_MAGIC || get64(&p) != STORE_VERSION ||
	    get64(&p) != CHUNK_SHIFT ||
	    memcmp(p, st.st_volid, VOLID_SIZE) != 0)
		return (-1);
	p += VOLID_SIZE;
	if (get64(&p) != mr->mr_index || get64(&p) != mr->mr_gen ||
	    get64(&p) != mr->mr_nonce)
		return (-1);
	for (int i = 0; i < BMAP_SIZE / 8; i++)
		layout[i] = get64(&p);
	if (!crc_ok(buf, p) || bit_count(layout) == 0)
		return (-1);
	memcpy(mr->mr_layout, layout, BMAP_SIZE);
	return (0);
}

#define	VOL_OBJ_SIZE	(4 * 8 + VOLID_SIZE + 8)

static void
vol_encode(uint8_t *buf)
{
	uint8_t *p = buf;

	put64(&p, VOL_MAGIC);
	put64(&p, STORE_VERSION);
	put64(&p, CHUNK_SHIFT);
	put64(&p, st.st_size);
	memcpy(p, st.st_volid, VOLID_SIZE);
	p += VOLID_SIZE;
	put_crc(buf, p);
}

static int
size_ok(uint64_t size)
{
	return (size >= STORE_MIN_SIZE && size <= STORE_MAX_SIZE &&
	    size % CHUNK_SIZE == 0);
}

static int
vol_decode(const uint8_t *buf)
{
	const uint8_t *p = buf;
	uint64_t size;

	if (get64(&p) != VOL_MAGIC || get64(&p) != STORE_VERSION ||
	    get64(&p) != CHUNK_SHIFT || !size_ok(size = get64(&p)) ||
	    !crc_ok(buf, p + VOLID_SIZE))
		return (-1);
	st.st_size = size;
	memcpy(st.st_volid, p, VOLID_SIZE);
	return (0);
}

static void
obj_key(char *key, const map_rec_t *mr)
{
	(void) snprintf(key, KEY_MAX, "%s%012llx.%016llx.%016llx",
	    st.st_conf.stc_prefix, (unsigned long long)mr->mr_index,
	    (unsigned long long)mr->mr_gen, (unsigned long long)mr->mr_nonce);
}

/*
 * The reverse of obj_key().  Anything else under the prefix isn't ours.
 */
static int
obj_key_parse(const char *key, map_rec_t *mr)
{
	unsigned long long idx, gen, nonce;
	size_t plen = strlen(st.st_conf.stc_prefix);
	char again[KEY_MAX];

	if (strncmp(key, st.st_conf.stc_prefix, plen) != 0 ||
	    sscanf(key + plen, "%12llx.%16llx.%16llx", &idx, &gen,
	    &nonce) != 3 || idx >= st.st_nchunks || gen == 0 || nonce == 0)
		return (-1);
	memset(mr, 0, sizeof (*mr));
	mr->mr_index = idx;
	mr->mr_gen = gen;
	mr->mr_nonce = nonce;
	obj_key(again, mr);
	return (strcmp(key, again) == 0 ? 0 : -1);
}

/*
 * ---- requests to the store ----
 */

static void
store_set_down(const char *why)
{
	(void) pthread_mutex_lock(&st.st_lock);
	if (!st.st_down)
		warnlog("the object store does not answer: %s", why);
	st.st_down = 1;
	(void) pthread_cond_broadcast(&st.st_cv);
	(void) pthread_mutex_unlock(&st.st_lock);
}

/* There may be objects that nothing refers to. */
static void
store_set_relist(void)
{
	(void) pthread_mutex_lock(&st.st_lock);
	st.st_relist = 1;
	(void) pthread_mutex_unlock(&st.st_lock);
}

typedef enum { REQ_GET, REQ_PUT, REQ_DELETE } req_t;

/*
 * Do a request, with retries.  Once the store is known to be away, fail at
 * once until the housekeeper finds it again.
 */
static int
store_request(s3_t *s3, req_t req, const char *key, uint64_t off, void *buf,
    size_t len)
{
	time_t deadline = now() + st.st_conf.stc_timeout;
	int err, quit;

	for (;;) {
		(void) pthread_mutex_lock(&st.st_lock);
		quit = st.st_down || st.st_stop;
		(void) pthread_mutex_unlock(&st.st_lock);
		if (quit)
			return (S3_EFAIL);

		switch (req) {
		case REQ_GET:
			err = s3_get(s3, key, off, buf, len);
			break;
		case REQ_PUT:
			err = s3_put(s3, key, buf, len);
			break;
		default:
			err = s3_delete(s3, key);
			break;
		}
		if (err != S3_EFAIL)
			break;
		if (now() >= deadline) {
			store_set_down(s3_error(s3));
			break;
		}
		(void) sleep(1);
	}

	(void) pthread_mutex_lock(&st.st_lock);
	if (err == 0 && req == REQ_GET)
		st.st_gets++;
	else if (err == 0 && req == REQ_PUT)
		st.st_puts++;
	else if (err == 0)
		st.st_deletes++;
	(void) pthread_mutex_unlock(&st.st_lock);
	return (err);
}

/*
 * ---- files ----
 */

static int
pread_full(int fd, void *buf, size_t len, off_t off)
{
	char *p = buf;

	while (len > 0) {
		ssize_t n = pread(fd, p, len, off);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return (errno);
		if (n == 0)
			return (EIO);
		p += n;
		off += n;
		len -= n;
	}
	return (0);
}

static int
pwrite_full(int fd, const void *buf, size_t len, off_t off)
{
	const char *p = buf;

	while (len > 0) {
		ssize_t n = pwrite(fd, p, len, off);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return (errno);
		p += n;
		off += n;
		len -= n;
	}
	return (0);
}

/* Give the space back.  Where that can't be done, nothing is wrong. */
static void
punch(uint64_t off, uint64_t len)
{
#if defined(FALLOC_FL_PUNCH_HOLE)
	(void) fallocate(st.st_stagefd,
	    FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len);
#elif defined(SPACECTL_DEALLOC)
	struct spacectl_range r = { .r_offset = off, .r_len = len };

	(void) fspacectl(st.st_stagefd, SPACECTL_DEALLOC, &r, 0, NULL);
#else
	(void) off;
	(void) len;
#endif
}

static uint64_t
chunk_offset(const chunk_t *c)
{
	return ((uint64_t)(c - st.st_chunks) << CHUNK_SHIFT);
}

/* Punch the sectors of the chunk that are set in the bitmap. */
static void
punch_sectors(const chunk_t *c, const bmap_t b)
{
	unsigned s, e;

	for (s = 0; s < CHUNK_SECTS; s = e + 1) {
		for (e = s; e < CHUNK_SECTS && bit_get(b, e); e++)
			;
		if (e > s)
			punch(chunk_offset(c) + ((uint64_t)s << SECT_SHIFT),
			    (uint64_t)(e - s) << SECT_SHIFT);
	}
}

/*
 * The state directory failed.  Go on serving what can be read, but promise
 * nothing any more: after a failed sync nobody knows what is on the disk.
 */
static int
store_fail(const char *what, int err)
{
	(void) pthread_mutex_lock(&st.st_lock);
	if (!st.st_failed)
		warnlog("%s: %s; refusing writes from now on", what,
		    strerror(err));
	st.st_failed = 1;
	(void) pthread_cond_broadcast(&st.st_cv);
	(void) pthread_mutex_unlock(&st.st_lock);
	return (EIO);
}

static int
rec_write(uint64_t idx, map_rec_t *mr)
{
	mr->mr_magic = REC_MAGIC;
	mr->mr_index = idx;
	mr->mr_crc = crc32(0, (const Bytef *)mr, offsetof(map_rec_t, mr_crc));
	return (pwrite_full(st.st_mapfd, mr, sizeof (*mr),
	    MAP_HDR_SIZE + idx * MAP_REC_SIZE));
}

/*
 * The one place where a record from the disk is judged.
 */
static int
rec_ok(uint64_t idx, const map_rec_t *mr)
{
	if (mr->mr_magic != REC_MAGIC || mr->mr_index != idx ||
	    mr->mr_crc != crc32(0, (const Bytef *)mr,
	    offsetof(map_rec_t, mr_crc)))
		return (0);
	if (mr->mr_nonce == 0 && bit_count(mr->mr_layout) != 0)
		return (0);
	if (mr->mr_nonce != 0 && mr->mr_gen == 0)
		return (0);
	for (int i = 0; i < BMAP_SIZE / 8; i++)
		if ((mr->mr_dirty[i] & ~mr->mr_live[i]) != 0)
			return (0);
	return (1);
}

/*
 * ---- state of a chunk; st_lock held ----
 */

static void
chunk_mapdirty(chunk_t *c)
{
	if (!c->c_mapdirty) {
		c->c_mapdirty = 1;
		TAILQ_INSERT_TAIL(&st.st_mapqueue, c, c_maplink);
	}
}

static void
chunk_enqueue(chunk_t *c, time_t due)
{
	if (c->c_uploading)
		return;		/* looked at again when that is done */
	if (c->c_queued) {
		if (c->c_pinned && due > c->c_due)
			return;
		TAILQ_REMOVE(&st.st_queue, c, c_link);
	}
	c->c_due = due;
	c->c_queued = 1;
	if (due <= now())
		TAILQ_INSERT_HEAD(&st.st_queue, c, c_link);
	else
		TAILQ_INSERT_TAIL(&st.st_queue, c, c_link);
	(void) pthread_cond_broadcast(&st.st_cv);
}

/*
 * Decide whether, and how soon, the chunk needs a new object.
 */
static void
chunk_consider(chunk_t *c, int written)
{
	const map_rec_t *mr = &c->c_rec;
	unsigned delay = c->c_pinned ? PIN_DELAY_SECS : st.st_conf.stc_delay;
	unsigned kept = 0, live = bit_count(mr->mr_live);

	if (c->c_lost)
		return;
	if (live == 0) {
		if (mr->mr_nonce != 0)
			chunk_enqueue(c, now());
		return;
	}
	if (written || (!c->c_pinned && bit_count(mr->mr_dirty) != 0)) {
		int full = bit_count(mr->mr_dirty) == CHUNK_SECTS;

		chunk_enqueue(c, now() + (full && !c->c_pinned ? 0 : delay));
		return;
	}
	/* Nothing to upload, but the object may be mostly dead sectors. */
	for (int i = 0; i < BMAP_SIZE / 8; i++)
		kept += __builtin_popcountll(mr->mr_layout[i] & mr->mr_live[i]);
	if (kept < bit_count(mr->mr_layout) / 2)
		chunk_enqueue(c, now() + delay);
}

/* Start I/O that relies on the record of the chunk. */
static void
chunk_enter(chunk_t *c)
{
	while (c->c_drain)
		(void) pthread_cond_wait(&st.st_cv, &st.st_lock);
	c->c_busy++;
}

static void
chunk_exit(chunk_t *c)
{
	if (--c->c_busy == 0 && c->c_drain)
		(void) pthread_cond_broadcast(&st.st_cv);
}

/*
 * ---- the block device ----
 */

uint64_t
store_size(void)
{
	return (st.st_size);
}

/*
 * What to hand out for a sector that should be in the store and isn't.  An
 * error would look like an outage, which passes.  This is for good, and must
 * fail the checksum of the block it belongs to.
 */
static void
fill_lost(void *buf, size_t len)
{
	uint32_t *p = buf;

	for (size_t i = 0; i < len / sizeof (*p); i++)
		p[i] = 0x1057da7a;
	(void) pthread_mutex_lock(&st.st_lock);
	st.st_lostreads++;
	(void) pthread_mutex_unlock(&st.st_lock);
}

typedef enum { SRC_ZERO, SRC_STAGE, SRC_OBJECT, SRC_LOST } src_t;

static src_t
rec_source(const map_rec_t *mr, unsigned s)
{
	if (!bit_get(mr->mr_live, s))
		return (SRC_ZERO);
	if (bit_get(mr->mr_dirty, s))
		return (SRC_STAGE);
	if (bit_get(mr->mr_layout, s))
		return (SRC_OBJECT);
	return (SRC_LOST);
}

/* Read sectors s to e, which have the same source. */
static int
read_run(s3_t *s3, const chunk_t *c, const map_rec_t *mr, src_t src,
    unsigned s, unsigned e, char *buf)
{
	size_t len = (size_t)(e - s) << SECT_SHIFT;
	char key[KEY_MAX];
	int err;

	switch (src) {
	case SRC_ZERO:
		memset(buf, 0, len);
		return (0);
	case SRC_STAGE:
		return (pread_full(st.st_stagefd, buf, len,
		    chunk_offset(c) + ((uint64_t)s << SECT_SHIFT)));
	case SRC_OBJECT:
		obj_key(key, mr);
		err = store_request(s3, REQ_GET, key, OBJ_HDR_SIZE +
		    ((uint64_t)bit_rank(mr->mr_layout, s) << SECT_SHIFT),
		    buf, len);
		if (err == S3_EFAIL)
			return (EIO);
		if (err == S3_ENOENT) {
			warnlog("object %s is gone", key);
			fill_lost(buf, len);
		}
		return (0);
	default:
		fill_lost(buf, len);
		return (0);
	}
}

static int
chunk_read(s3_t *s3, chunk_t *c, unsigned s, unsigned end, char *buf)
{
	map_rec_t mr;
	unsigned e;
	int err = 0;

	(void) pthread_mutex_lock(&st.st_lock);
	if (c->c_lost) {
		(void) pthread_mutex_unlock(&st.st_lock);
		return (EIO);
	}
	chunk_enter(c);
	mr = c->c_rec;
	(void) pthread_mutex_unlock(&st.st_lock);
	mr.mr_index = c - st.st_chunks;

	for (; s < end && err == 0; s = e) {
		src_t src = rec_source(&mr, s);

		for (e = s + 1; e < end && rec_source(&mr, e) == src; e++)
			;
		err = read_run(s3, c, &mr, src, s, e, buf);
		buf += (size_t)(e - s) << SECT_SHIFT;
	}

	(void) pthread_mutex_lock(&st.st_lock);
	chunk_exit(c);
	(void) pthread_mutex_unlock(&st.st_lock);
	return (err);
}

/*
 * Set aside room for new sectors in the stage.  Wait a little if it is full
 * and the uploads are getting somewhere, but not for long: the caller has a
 * place to put the data instead, and other writers wait for it.
 */
static int
stage_reserve(const chunk_t *c, unsigned n)
{
	time_t deadline = now() + WRITE_WAIT_SECS;

	if (c->c_pinned)
		return (0);
	while (st.st_staged + st.st_reserved + n > st.st_limit) {
		if (st.st_down || st.st_failed || st.st_stop ||
		    now() >= deadline)
			return (ENOSPC);
		st_wait(1);
	}
	st.st_reserved += n;
	return (0);
}

static int
chunk_write(chunk_t *c, unsigned s, unsigned end, const char *buf)
{
	unsigned i;
	int err;

	(void) pthread_mutex_lock(&st.st_lock);
	if (st.st_failed || c->c_lost)
		err = EIO;
	else
		err = stage_reserve(c, end - s);
	if (err != 0) {
		(void) pthread_mutex_unlock(&st.st_lock);
		return (err);
	}
	chunk_enter(c);
	(void) pthread_mutex_unlock(&st.st_lock);

	err = pwrite_full(st.st_stagefd, buf, (size_t)(end - s) << SECT_SHIFT,
	    chunk_offset(c) + ((uint64_t)s << SECT_SHIFT));

	(void) pthread_mutex_lock(&st.st_lock);
	if (!c->c_pinned)
		st.st_reserved -= end - s;
	for (i = s; i < end && err == 0; i++) {
		if (!c->c_pinned && !bit_get(c->c_rec.mr_dirty, i))
			st.st_staged++;
		bit_set(c->c_rec.mr_dirty, i);
		bit_set(c->c_rec.mr_live, i);
		if (c->c_uploading)
			bit_set(c->c_redirty, i);
	}
	if (err == 0) {
		chunk_mapdirty(c);
		chunk_consider(c, 1);
	}
	chunk_exit(c);
	(void) pthread_mutex_unlock(&st.st_lock);
	return (err);
}

static void
chunk_trim(chunk_t *c, unsigned s, unsigned end)
{
	bmap_t staged = { 0 };
	int changed = 0;

	(void) pthread_mutex_lock(&st.st_lock);
	if (c->c_lost) {
		(void) pthread_mutex_unlock(&st.st_lock);
		return;
	}
	chunk_enter(c);
	for (unsigned i = s; i < end; i++) {
		if (!bit_get(c->c_rec.mr_live, i))
			continue;
		changed = 1;
		bit_clear(c->c_rec.mr_live, i);
		if (bit_get(c->c_rec.mr_dirty, i)) {
			bit_clear(c->c_rec.mr_dirty, i);
			bit_set(staged, i);
			if (!c->c_pinned)
				st.st_staged--;
		}
	}
	if (changed) {
		chunk_mapdirty(c);
		chunk_consider(c, 0);
	}
	(void) pthread_mutex_unlock(&st.st_lock);

	punch_sectors(c, staged);

	(void) pthread_mutex_lock(&st.st_lock);
	chunk_exit(c);
	(void) pthread_mutex_unlock(&st.st_lock);
}

/* The part of a request that falls into one chunk. */
static chunk_t *
request_part(uint64_t off, uint64_t len, unsigned *sp, unsigned *ep)
{
	uint64_t in = off % CHUNK_SIZE;

	*sp = in >> SECT_SHIFT;
	*ep = MIN(in + len, CHUNK_SIZE) >> SECT_SHIFT;
	return (&st.st_chunks[off >> CHUNK_SHIFT]);
}

int
store_read(s3_t *s3, void *buf, uint64_t off, size_t len)
{
	char *p = buf;
	unsigned s, e;
	int err = 0;

	while (len > 0 && err == 0) {
		chunk_t *c = request_part(off, len, &s, &e);
		size_t n = (size_t)(e - s) << SECT_SHIFT;

		err = chunk_read(s3, c, s, e, p);
		p += n;
		off += n;
		len -= n;
	}
	return (err);
}

int
store_write(const void *buf, uint64_t off, size_t len)
{
	const char *p = buf;
	unsigned s, e;
	int err = 0;

	while (len > 0 && err == 0) {
		chunk_t *c = request_part(off, len, &s, &e);
		size_t n = (size_t)(e - s) << SECT_SHIFT;

		err = chunk_write(c, s, e, p);
		p += n;
		off += n;
		len -= n;
	}
	return (err);
}

/*
 * Trimmed sectors read as zeroes, so this serves to write zeroes, too.
 */
int
store_trim(uint64_t off, uint64_t len)
{
	unsigned s, e;

	while (len > 0) {
		chunk_t *c = request_part(off, len, &s, &e);
		uint64_t n = (uint64_t)(e - s) << SECT_SHIFT;

		chunk_trim(c, s, e);
		off += n;
		len -= n;
	}
	return (0);
}

typedef struct mapwrite {
	chunk_t		*mw_chunk;
	map_rec_t	mw_rec;
} mapwrite_t;

/*
 * Copy the records before the stage is synced: a sector that is dirty in the
 * copy has been written by then, so that the sync covers it.
 */
static int
store_flush_locked(void)
{
	mapwrite_t *mw = NULL;
	size_t n = 0, i;
	chunk_t *c;
	int err;

	(void) pthread_mutex_lock(&st.st_lock);
	if (st.st_failed) {
		(void) pthread_mutex_unlock(&st.st_lock);
		return (EIO);
	}
	TAILQ_FOREACH(c, &st.st_mapqueue, c_maplink)
		n++;
	if (n != 0 && (mw = malloc(n * sizeof (*mw))) == NULL) {
		(void) pthread_mutex_unlock(&st.st_lock);
		return (ENOMEM);
	}
	for (i = 0; i < n; i++) {
		c = TAILQ_FIRST(&st.st_mapqueue);
		TAILQ_REMOVE(&st.st_mapqueue, c, c_maplink);
		c->c_mapdirty = 0;
		mw[i].mw_chunk = c;
		mw[i].mw_rec = c->c_rec;
	}
	(void) pthread_mutex_unlock(&st.st_lock);

	if (fdatasync(st.st_stagefd) != 0) {
		err = store_fail("stage", errno);
		goto out;
	}
	for (i = 0, err = 0; i < n && err == 0; i++)
		err = rec_write(mw[i].mw_chunk - st.st_chunks, &mw[i].mw_rec);
	if (err == 0 && n != 0 && fdatasync(st.st_mapfd) != 0)
		err = errno;
	if (err != 0)
		err = store_fail("map", err);
out:
	free(mw);
	return (err);
}

/*
 * Whoever gets the lock flushes for all who asked until then: what they want
 * to be durable was written before they asked.
 */
int
store_flush(void)
{
	uint64_t mine, asked;
	int err = 0;

	(void) pthread_mutex_lock(&st.st_lock);
	mine = ++st.st_flushasked;
	(void) pthread_mutex_unlock(&st.st_lock);

	(void) pthread_mutex_lock(&st.st_maplock);
	if (st.st_flushdone < mine) {
		(void) pthread_mutex_lock(&st.st_lock);
		asked = st.st_flushasked;
		(void) pthread_mutex_unlock(&st.st_lock);
		if ((err = store_flush_locked()) == 0)
			st.st_flushdone = asked;
	}
	(void) pthread_mutex_unlock(&st.st_maplock);
	return (err);
}

/*
 * ---- uploads ----
 */

typedef struct uploader {
	s3_t	*u_s3;
	char	*u_new;		/* the object being built */
	char	*u_old;		/* sectors of the old one, or of the stage */
} uploader_t;

#define	OBJ_MAX_SIZE	(OBJ_HDR_SIZE + CHUNK_SIZE)

/*
 * Copy the sectors from a buffer to their places in the new object.  The
 * buffer is the image of the chunk if it has no layout, else an object's body.
 */
static void
pack(char *new, const map_rec_t *mr, const bmap_t want, const char *from,
    const uint64_t *layout)
{
	char *to = new + OBJ_HDR_SIZE;

	for (unsigned s = 0; s < CHUNK_SECTS; s++) {
		if (bit_get(want, s))
			memcpy(to, from, SECT_SIZE);
		if (bit_get(mr->mr_layout, s))
			to += SECT_SIZE;
		if (layout == NULL || bit_get(layout, s))
			from += SECT_SIZE;
	}
}

/*
 * Build the object that replaces the one of old, and fill in the layout of
 * new.  Sectors that turn out to be lost are left out of it, by which reads
 * will know.
 */
static int
upload_build(uploader_t *u, const map_rec_t *old, map_rec_t *new)
{
	bmap_t keep;
	uint64_t anykeep = 0, anydirty = 0;
	char key[KEY_MAX];
	int err;

	for (int i = 0; i < BMAP_SIZE / 8; i++) {
		keep[i] = old->mr_live[i] & old->mr_layout[i] &
		    ~old->mr_dirty[i];
		anykeep |= keep[i];
		anydirty |= old->mr_dirty[i];
	}

	if (anykeep != 0) {
		obj_key(key, old);
		err = store_request(u->u_s3, REQ_GET, key, OBJ_HDR_SIZE,
		    u->u_old, (size_t)bit_count(old->mr_layout) << SECT_SHIFT);
		if (err == S3_EFAIL)
			return (EIO);
		if (err == S3_ENOENT) {
			warnlog("object %s is gone", key);
			memset(keep, 0, sizeof (keep));
			anykeep = 0;
		}
	}
	for (int i = 0; i < BMAP_SIZE / 8; i++)
		new->mr_layout[i] = old->mr_dirty[i] | keep[i];
	if (anykeep != 0)
		pack(u->u_new, new, keep, u->u_old, old->mr_layout);

	if (anydirty != 0) {
		err = pread_full(st.st_stagefd, u->u_old, CHUNK_SIZE,
		    new->mr_index << CHUNK_SHIFT);
		if (err != 0)
			return (err);
		pack(u->u_new, new, old->mr_dirty, u->u_old, NULL);
	}
	obj_encode((uint8_t *)u->u_new, new);
	return (0);
}

/*
 * The new object is in the store.  Make the chunk refer to it, and drop what
 * that makes superfluous.
 */
static void
upload_commit(uploader_t *u, chunk_t *c, const map_rec_t *old,
    const map_rec_t *new)
{
	map_rec_t copy;
	bmap_t done;
	char key[KEY_MAX];
	int err = 0;

	(void) pthread_mutex_lock(&st.st_lock);
	c->c_drain = 1;
	while (c->c_busy != 0)
		(void) pthread_cond_wait(&st.st_cv, &st.st_lock);
	(void) pthread_mutex_unlock(&st.st_lock);

	(void) pthread_mutex_lock(&st.st_maplock);
	if (fdatasync(st.st_stagefd) != 0)
		err = store_fail("stage", errno);

	(void) pthread_mutex_lock(&st.st_lock);
	c->c_rec.mr_gen = new->mr_gen;
	c->c_rec.mr_nonce = new->mr_nonce;
	memcpy(c->c_rec.mr_layout, new->mr_layout, sizeof (bmap_t));
	for (int i = 0; i < BMAP_SIZE / 8; i++) {
		done[i] = c->c_pinned ? 0 : old->mr_dirty[i] &
		    ~c->c_redirty[i] & c->c_rec.mr_dirty[i];
		c->c_rec.mr_dirty[i] &= ~done[i];
	}
	st.st_staged -= bit_count(done);
	copy = c->c_rec;
	(void) pthread_mutex_unlock(&st.st_lock);

	if (err == 0) {
		err = rec_write(new->mr_index, &copy);
		if (err == 0 && fdatasync(st.st_mapfd) != 0)
			err = errno;
		if (err != 0)
			(void) store_fail("map", err);
	}
	(void) pthread_mutex_unlock(&st.st_maplock);

	/* Without a record of the new object, the old state must survive. */
	if (err == 0)
		punch_sectors(c, done);

	(void) pthread_mutex_lock(&st.st_lock);
	c->c_drain = 0;
	(void) pthread_cond_broadcast(&st.st_cv);
	(void) pthread_mutex_unlock(&st.st_lock);

	if (err == 0 && old->mr_nonce != 0) {
		obj_key(key, old);
		if (store_request(u->u_s3, REQ_DELETE, key, 0, NULL, 0) != 0)
			store_set_relist();
	}
}

/*
 * Give the chunk an object with just its live sectors, or none if it has no
 * live sectors.  Called with st_lock held, which is dropped meanwhile.
 */
static void
chunk_upload(uploader_t *u, chunk_t *c)
{
	map_rec_t old = c->c_rec, new = { 0 };
	char key[KEY_MAX];
	int err = 0;

	old.mr_index = new.mr_index = c - st.st_chunks;
	new.mr_gen = ++c->c_trygen;
	c->c_uploading = 1;
	memset(c->c_redirty, 0, sizeof (c->c_redirty));
	(void) pthread_mutex_unlock(&st.st_lock);

	if (bit_count(old.mr_live) != 0) {
		if (random_bytes(&new.mr_nonce, sizeof (new.mr_nonce)) != 0 ||
		    new.mr_nonce == 0)
			err = EIO;
		else
			err = upload_build(u, &old, &new);
		if (err == 0 && bit_count(new.mr_layout) == 0)
			new.mr_nonce = 0;
		if (err == 0 && new.mr_nonce != 0) {
			obj_key(key, &new);
			err = store_request(u->u_s3, REQ_PUT, key, 0, u->u_new,
			    OBJ_HDR_SIZE + ((size_t)bit_count(new.mr_layout) <<
			    SECT_SHIFT));
			if (err != 0)
				store_set_relist();	/* may be there */
		}
	}
	if (err == 0)
		upload_commit(u, c, &old, &new);

	(void) pthread_mutex_lock(&st.st_lock);
	c->c_uploading = 0;
	if (err != 0)
		chunk_enqueue(c, now() + 1);
	else
		chunk_consider(c, bit_count(c->c_redirty) != 0);
	(void) pthread_cond_broadcast(&st.st_cv);
}

/*
 * The next chunk to upload.  The queue is in order of time but for the pinned
 * chunks, of which there are few.
 */
static chunk_t *
queue_next(void)
{
	int hurry = st.st_hurry ||
	    st.st_staged + st.st_reserved > st.st_limit / 2;
	time_t t = now();
	chunk_t *c;

	if (st.st_down || st.st_failed)
		return (NULL);
	TAILQ_FOREACH(c, &st.st_queue, c_link) {
		if (c->c_due <= t || (hurry && !c->c_pinned) || st.st_hurry)
			return (c);
		if (!c->c_pinned)
			break;
	}
	return (NULL);
}

static void *
upload_thread(void *arg)
{
	uploader_t *u = arg;
	chunk_t *c;

	(void) pthread_mutex_lock(&st.st_lock);
	while (!st.st_stop) {
		if ((c = queue_next()) == NULL) {
			if (TAILQ_EMPTY(&st.st_queue))
				st.st_hurry = 0;
			st_wait(1);
			continue;
		}
		TAILQ_REMOVE(&st.st_queue, c, c_link);
		c->c_queued = 0;
		chunk_upload(u, c);
	}
	(void) pthread_mutex_unlock(&st.st_lock);
	s3_close(u->u_s3);
	free(u->u_new);
	free(u->u_old);
	free(u);
	return (NULL);
}

void
store_upload_all(void)
{
	(void) pthread_mutex_lock(&st.st_lock);
	st.st_hurry = 1;
	(void) pthread_cond_broadcast(&st.st_cv);
	(void) pthread_mutex_unlock(&st.st_lock);
}

/*
 * ---- what is in the store ----
 */

typedef struct listing {
	map_rec_t	*l_orphans;	/* only the fields of the key */
	size_t		l_norphans;
} listing_t;

/*
 * Compare a key in the store with the map.  An object older than the one in
 * the map is what a failed delete or upload left behind.  One that is newer
 * isn't touched: it becomes older with the next upload.
 */
static int
list_orphans_cb(void *arg, const char *key)
{
	listing_t *l = arg;
	map_rec_t mr;
	chunk_t *c;

	if (obj_key_parse(key, &mr) != 0)
		return (0);
	c = &st.st_chunks[mr.mr_index];
	(void) pthread_mutex_lock(&st.st_lock);
	if (c->c_trygen < mr.mr_gen)
		c->c_trygen = mr.mr_gen;
	if (c->c_lost) {
		if (mr.mr_gen > c->c_rec.mr_gen) {
			c->c_rec.mr_gen = mr.mr_gen;
			c->c_rec.mr_nonce = mr.mr_nonce;
		}
	} else if ((mr.mr_gen < c->c_rec.mr_gen ||
	    (mr.mr_gen == c->c_rec.mr_gen &&
	    mr.mr_nonce != c->c_rec.mr_nonce)) &&
	    l->l_norphans < ORPHANS_MAX) {
		l->l_orphans[l->l_norphans++] = mr;
	}
	(void) pthread_mutex_unlock(&st.st_lock);
	return (0);
}

/*
 * Read the header of the object that the listing found for a chunk without a
 * record, and make a record from it.
 */
static int
chunk_recover(s3_t *s3, chunk_t *c)
{
	uint8_t hdr[OBJ_HDR_SIZE];
	map_rec_t mr = { 0 };
	char key[KEY_MAX];
	int err;

	mr.mr_index = c - st.st_chunks;
	mr.mr_gen = c->c_rec.mr_gen;
	mr.mr_nonce = c->c_rec.mr_nonce;
	if (mr.mr_nonce != 0) {
		obj_key(key, &mr);
		err = store_request(s3, REQ_GET, key, 0, hdr, sizeof (hdr));
		if (err == S3_EFAIL)
			return (-1);
		if (err != 0 || obj_decode(hdr, &mr) != 0) {
			warnlog("object %s is not usable", key);
			mr.mr_nonce = 0;
			mr.mr_gen = 0;
		}
	}
	memcpy(mr.mr_live, mr.mr_layout, sizeof (bmap_t));

	(void) pthread_mutex_lock(&st.st_lock);
	c->c_rec = mr;
	c->c_lost = 0;
	chunk_mapdirty(c);
	(void) pthread_mutex_unlock(&st.st_lock);
	return (0);
}

/*
 * Go through the keys in the store: find objects for the chunks whose record
 * was unreadable, and delete objects that nothing refers to.
 */
static int
store_relist(s3_t *s3)
{
	listing_t l = { 0 };
	char key[KEY_MAX];
	int err;

	l.l_orphans = malloc(ORPHANS_MAX * sizeof (map_rec_t));
	if (l.l_orphans == NULL)
		return (-1);
	(void) pthread_mutex_lock(&st.st_lock);
	st.st_relist = 0;
	(void) pthread_mutex_unlock(&st.st_lock);
	err = s3_list(s3, st.st_conf.stc_prefix, list_orphans_cb, &l);
	if (err != 0)
		store_set_down(s3_error(s3));

	for (size_t i = 0; i < l.l_norphans && err == 0; i++) {
		obj_key(key, &l.l_orphans[i]);
		err = store_request(s3, REQ_DELETE, key, 0, NULL, 0);
	}
	for (uint64_t i = 0; i < st.st_nchunks && err == 0; i++)
		if (st.st_chunks[i].c_lost)
			err = chunk_recover(s3, &st.st_chunks[i]);
	if (err != 0 || l.l_norphans == ORPHANS_MAX)
		store_set_relist();
	free(l.l_orphans);
	return (err);
}

/*
 * ---- housekeeping ----
 */

static void
store_status(void)
{
	char tmp[MAXPATHLEN], path[MAXPATHLEN];
	FILE *fp;

	(void) snprintf(path, sizeof (path), "%s/status", st.st_conf.stc_dir);
	(void) snprintf(tmp, sizeof (tmp), "%s/status.new", st.st_conf.stc_dir);
	if ((fp = fopen(tmp, "we")) == NULL)
		return;
	(void) pthread_mutex_lock(&st.st_lock);
	(void) fprintf(fp, "{ \"size\": %llu, \"store\": \"%s\", "
	    "\"state\": \"%s\", \"staged\": %llu, \"stage_limit\": %llu, "
	    "\"puts\": %llu, \"gets\": %llu, \"deletes\": %llu, "
	    "\"lost_reads\": %llu }\n",
	    (unsigned long long)st.st_size, st.st_down ? "down" : "up",
	    st.st_failed ? "failed" : "ok",
	    (unsigned long long)st.st_staged << SECT_SHIFT,
	    (unsigned long long)st.st_limit << SECT_SHIFT,
	    (unsigned long long)st.st_puts, (unsigned long long)st.st_gets,
	    (unsigned long long)st.st_deletes,
	    (unsigned long long)st.st_lostreads);
	(void) pthread_mutex_unlock(&st.st_lock);
	if (fclose(fp) == 0)
		(void) rename(tmp, path);
}

static int
probe_cb(void *arg, const char *key)
{
	(void) arg;
	(void) key;
	return (0);
}

static void *
housekeeper(void *arg)
{
	s3_t *s3 = arg;
	time_t next_list = now();
	char probe[KEY_MAX];

	(void) snprintf(probe, sizeof (probe), "%s%s", st.st_conf.stc_prefix,
	    VOL_KEY);
	(void) pthread_mutex_lock(&st.st_lock);
	while (!st.st_stop) {
		int down = st.st_down, relist = st.st_relist;

		(void) pthread_mutex_unlock(&st.st_lock);
		if (down && s3_list(s3, probe, probe_cb, NULL) == 0) {
			warnlog("the object store answers again");
			(void) pthread_mutex_lock(&st.st_lock);
			st.st_down = down = 0;
			(void) pthread_cond_broadcast(&st.st_cv);
			(void) pthread_mutex_unlock(&st.st_lock);
		}
		if (!down && relist && now() >= next_list) {
			(void) store_relist(s3);
			next_list = now() + RELIST_SECS;
		}
		store_status();
		(void) pthread_mutex_lock(&st.st_lock);

		time_t until = now() + (st.st_down ? PROBE_SECS : 2);
		while (!st.st_stop && now() < until)
			st_wait(1);
	}
	(void) pthread_mutex_unlock(&st.st_lock);
	s3_close(s3);
	return (NULL);
}

/*
 * ---- opening ----
 */

static int
state_open(store_mode_t mode)
{
	char path[MAXPATHLEN];
	int flags = O_RDWR | O_CLOEXEC;
	struct statfs sfs;

	if (statfs(st.st_conf.stc_dir, &sfs) != 0) {
		warnlog("%s: %s", st.st_conf.stc_dir, strerror(errno));
		return (-1);
	}
#ifdef __linux__
	int zfs = (uint32_t)sfs.f_type == 0x2fc12fc1;
#else
	int zfs = strcmp(sfs.f_fstypename, "zfs") == 0;
#endif
	if (zfs && !st.st_conf.stc_force) {
		warnlog("%s is on ZFS; a pool must not wait for itself",
		    st.st_conf.stc_dir);
		return (-1);
	}

	if (mode != STORE_OPEN)
		flags |= O_CREAT | O_EXCL;
	(void) snprintf(path, sizeof (path), "%s/map", st.st_conf.stc_dir);
	if ((st.st_mapfd = open(path, flags, 0600)) < 0) {
		warnlog("%s: %s", path, strerror(errno));
		return (-1);
	}
	if (flock(st.st_mapfd, LOCK_EX | LOCK_NB) != 0) {
		warnlog("%s is in use", path);
		return (-1);
	}
	(void) snprintf(path, sizeof (path), "%s/stage", st.st_conf.stc_dir);
	if ((st.st_stagefd = open(path, flags & ~O_EXCL, 0600)) < 0) {
		warnlog("%s: %s", path, strerror(errno));
		return (-1);
	}
	return (0);
}

/* Remove the files of a device that did not come to be. */
static void
state_undo(void)
{
	char path[MAXPATHLEN];

	if (st.st_mapfd < 0)
		return;
	(void) snprintf(path, sizeof (path), "%s/map", st.st_conf.stc_dir);
	(void) unlink(path);
	(void) snprintf(path, sizeof (path), "%s/stage", st.st_conf.stc_dir);
	(void) unlink(path);
}

static int
state_init(void)
{
	map_hdr_t mh;
	int dirfd, err;

	memset(&mh, 0, sizeof (mh));
	mh.mh_magic = MAP_MAGIC;
	mh.mh_version = STORE_VERSION;
	mh.mh_chunk_shift = CHUNK_SHIFT;
	mh.mh_size = st.st_size;
	memcpy(mh.mh_volid, st.st_volid, VOLID_SIZE);
	mh.mh_crc = crc32(0, (const Bytef *)&mh, offsetof(map_hdr_t, mh_crc));
	if (ftruncate(st.st_stagefd, 0) != 0 ||
	    ftruncate(st.st_stagefd, st.st_size) != 0 ||
	    ftruncate(st.st_mapfd, MAP_HDR_SIZE +
	    st.st_nchunks * MAP_REC_SIZE) != 0 ||
	    (errno = pwrite_full(st.st_mapfd, &mh, sizeof (mh), 0)) != 0 ||
	    fsync(st.st_stagefd) != 0 || fsync(st.st_mapfd) != 0)
		goto fail;
	if ((dirfd = open(st.st_conf.stc_dir, O_RDONLY | O_CLOEXEC)) < 0)
		goto fail;
	err = fsync(dirfd);
	(void) close(dirfd);
	if (err == 0)
		return (0);
fail:
	warnlog("%s: %s", st.st_conf.stc_dir, strerror(errno));
	return (-1);
}

static int
state_load_hdr(void)
{
	map_hdr_t mh;
	struct stat sb, ss;

	if (fstat(st.st_mapfd, &sb) != 0 || fstat(st.st_stagefd, &ss) != 0 ||
	    pread_full(st.st_mapfd, &mh, sizeof (mh), 0) != 0 ||
	    mh.mh_magic != MAP_MAGIC || mh.mh_crc != crc32(0,
	    (const Bytef *)&mh, offsetof(map_hdr_t, mh_crc)) ||
	    mh.mh_version != STORE_VERSION ||
	    mh.mh_chunk_shift != CHUNK_SHIFT || !size_ok(mh.mh_size) ||
	    (uint64_t)ss.st_size != mh.mh_size ||
	    (uint64_t)sb.st_size != MAP_HDR_SIZE +
	    (mh.mh_size >> CHUNK_SHIFT) * MAP_REC_SIZE) {
		warnlog("%s: the map is damaged", st.st_conf.stc_dir);
		return (-1);
	}
	st.st_size = mh.mh_size;
	memcpy(st.st_volid, mh.mh_volid, VOLID_SIZE);
	return (0);
}

/* What a crash left in the stage without being in the map. */
static void
stage_sweep(void)
{
#ifdef SEEK_DATA
	off_t data = 0, hole;

	while ((data = lseek(st.st_stagefd, data, SEEK_DATA)) >= 0 &&
	    (hole = lseek(st.st_stagefd, data, SEEK_HOLE)) > data) {
		uint64_t i = data >> CHUNK_SHIFT;

		for (; i < st.st_nchunks &&
		    (off_t)(i << CHUNK_SHIFT) < hole; i++) {
			chunk_t *c = &st.st_chunks[i];
			bmap_t b;

			for (int j = 0; j < BMAP_SIZE / 8; j++)
				b[j] = ~c->c_rec.mr_dirty[j];
			if (!c->c_lost)
				punch_sectors(c, b);
		}
		data = hole;
	}
#endif
}

static void
chunk_init(chunk_t *c)
{
	uint64_t idx = c - st.st_chunks;

	c->c_pinned = idx < PINNED_FIRST ||
	    idx >= st.st_nchunks - PINNED_LAST;
	if (c->c_trygen < c->c_rec.mr_gen)
		c->c_trygen = c->c_rec.mr_gen;
	if (!c->c_pinned)
		st.st_staged += bit_count(c->c_rec.mr_dirty);
}

static int
state_load_map(void)
{
	static const map_rec_t zero;
	char buf[64 * MAP_REC_SIZE];
	uint64_t i, n;
	int err;

	for (i = 0; i < st.st_nchunks; i += n) {
		n = MIN(st.st_nchunks - i, 64);
		err = pread_full(st.st_mapfd, buf, n * MAP_REC_SIZE,
		    MAP_HDR_SIZE + i * MAP_REC_SIZE);
		if (err != 0) {
			warnlog("map: %s", strerror(err));
			return (-1);
		}
		for (uint64_t j = 0; j < n; j++) {
			chunk_t *c = &st.st_chunks[i + j];
			map_rec_t mr;

			memcpy(&mr, buf + j * MAP_REC_SIZE, sizeof (mr));
			if (rec_ok(i + j, &mr)) {
				c->c_rec = mr;
			} else if (memcmp(&mr, &zero, sizeof (mr)) != 0) {
				warnlog("the map record of chunk %llu is "
				    "damaged", (unsigned long long)(i + j));
				c->c_lost = 1;
				st.st_relist = 1;
			}
			chunk_init(c);
			if (!c->c_lost)
				chunk_consider(c, c->c_pinned);
		}
	}
	stage_sweep();
	return (0);
}

/* The labels must be at hand when the store isn't. */
static int
pinned_fetch(s3_t *s3, chunk_t *c)
{
	char *buf = malloc(CHUNK_SIZE);
	int err;

	if (buf == NULL)
		return (-1);
	err = chunk_read(s3, c, 0, CHUNK_SECTS, buf);
	if (err == 0)
		err = pwrite_full(st.st_stagefd, buf, CHUNK_SIZE,
		    chunk_offset(c));
	if (err == 0)
		memcpy(c->c_rec.mr_dirty, c->c_rec.mr_live, sizeof (bmap_t));
	free(buf);
	return (err);
}

static int
any_cb(void *arg, const char *key)
{
	(void) key;
	*(int *)arg = 1;
	return (0);
}

static int
volume_create(s3_t *s3, const char *key)
{
	uint8_t vol[VOL_OBJ_SIZE];
	int any = 0;

	if (random_bytes(st.st_volid, VOLID_SIZE) != 0)
		return (-1);
	if (s3_list(s3, st.st_conf.stc_prefix, any_cb, &any) != 0) {
		warnlog("can't list the bucket: %s", s3_error(s3));
		return (-1);
	}
	if (any) {
		warnlog("there are objects under the prefix '%s' already",
		    st.st_conf.stc_prefix);
		return (-1);
	}
	vol_encode(vol);
	if (s3_put(s3, key, vol, sizeof (vol)) != 0) {
		warnlog("can't write to the bucket: %s", s3_error(s3));
		return (-1);
	}
	return (0);
}

static int
volume_load(s3_t *s3, const char *key)
{
	uint8_t vol[VOL_OBJ_SIZE];

	if (s3_get(s3, key, 0, vol, sizeof (vol)) != 0) {
		warnlog("can't read %s: %s", key, s3_error(s3));
		return (-1);
	}
	if (vol_decode(vol) != 0) {
		warnlog("%s does not describe a device", key);
		return (-1);
	}
	return (0);
}

static int
state_recover(s3_t *s3)
{
	for (uint64_t i = 0; i < st.st_nchunks; i++)
		st.st_chunks[i].c_lost = 1;
	if (store_relist(s3) != 0)
		return (-1);
	for (uint64_t i = 0; i < st.st_nchunks; i++) {
		chunk_t *c = &st.st_chunks[i];

		chunk_init(c);
		if (c->c_pinned && pinned_fetch(s3, c) != 0)
			return (-1);
	}
	return (store_flush() == 0 ? 0 : -1);
}

static int
store_setup(s3_t *s3, store_mode_t mode)
{
	char key[KEY_MAX];

	(void) snprintf(key, sizeof (key), "%s%s", st.st_conf.stc_prefix,
	    VOL_KEY);
	switch (mode) {
	case STORE_CREATE:
		st.st_size = st.st_conf.stc_size;
		if (volume_create(s3, key) != 0)
			return (-1);
		break;
	case STORE_RECOVER:
		if (volume_load(s3, key) != 0)
			return (-1);
		break;
	default:
		if (state_load_hdr() != 0)
			return (-1);
		break;
	}

	st.st_nchunks = st.st_size >> CHUNK_SHIFT;
	st.st_chunks = calloc(st.st_nchunks, sizeof (chunk_t));
	if (st.st_chunks == NULL) {
		warnlog("out of memory");
		return (-1);
	}
	if (mode == STORE_OPEN)
		return (state_load_map());
	if (state_init() != 0)
		return (-1);
	if (mode == STORE_RECOVER)
		return (state_recover(s3));
	for (uint64_t i = 0; i < st.st_nchunks; i++)
		chunk_init(&st.st_chunks[i]);
	return (0);
}

static int
thread_start(void *(*func)(void *), void *arg)
{
	int err;

	err = pthread_create(&st.st_threads[st.st_nthreads], NULL, func, arg);
	if (err != 0) {
		warnlog("can't start a thread: %s", strerror(err));
		return (-1);
	}
	st.st_nthreads++;
	return (0);
}

static int
uploader_start(void)
{
	uploader_t *u = calloc(1, sizeof (*u));

	if (u == NULL || (u->u_s3 = s3_open(&st.st_conf.stc_s3)) == NULL ||
	    (u->u_new = malloc(OBJ_MAX_SIZE)) == NULL ||
	    (u->u_old = malloc(CHUNK_SIZE)) == NULL) {
		warnlog("out of memory");
		return (-1);
	}
	return (thread_start(upload_thread, u));
}

/*
 * A failure is final: the caller exits.
 */
int
store_open(const store_conf_t *conf, store_mode_t mode)
{
	s3_t *s3;

	st.st_conf = *conf;
	st.st_limit = conf->stc_limit >> SECT_SHIFT;
	TAILQ_INIT(&st.st_queue);
	TAILQ_INIT(&st.st_mapqueue);
	st.st_threads = calloc(conf->stc_uploads + 1, sizeof (pthread_t));
	if (st.st_threads == NULL || (s3 = s3_open(&conf->stc_s3)) == NULL) {
		warnlog("out of memory");
		return (-1);
	}
	if (state_open(mode) != 0) {
		s3_close(s3);
		return (-1);
	}
	if (store_setup(s3, mode) != 0) {
		if (mode != STORE_OPEN)
			state_undo();
		s3_close(s3);
		return (-1);
	}
	st.st_relist = 1;
	for (unsigned i = 0; i < conf->stc_uploads; i++)
		if (uploader_start() != 0)
			return (-1);
	return (thread_start(housekeeper, s3));
}

/*
 * What is staged stays staged, and is uploaded after the next start.
 */
void
store_close(void)
{
	(void) store_flush();
	(void) pthread_mutex_lock(&st.st_lock);
	st.st_stop = 1;
	(void) pthread_cond_broadcast(&st.st_cv);
	(void) pthread_mutex_unlock(&st.st_lock);
	for (unsigned i = 0; i < st.st_nthreads; i++)
		(void) pthread_join(st.st_threads[i], NULL);
	(void) store_flush();
	store_status();
}
