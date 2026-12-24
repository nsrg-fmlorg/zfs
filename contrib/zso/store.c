/*
 * The local copy of file data, on disk, that a cache keeps.
 *
 * Each object of the origin has a data file, which is sparse, and an index:
 * the version and the size, and a SHA-256 per chunk.  A random salt that is
 * new for each new version goes into the hash of each chunk, so whatever is
 * left on disk after a crash, old data never passes for data of a new version.
 */
#include <sys/file.h>
#include <sys/queue.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "store.h"

#define	STORE_MAGIC	0x7a736f6361636831ULL	/* "zsocach1" */
#define	HASHLEN		32
#define	NBUCKET		4096
#define	NMEMO		16	/* chunks in memory */

struct head {
	uint64_t	magic;
	struct zso_ver	ver;
	uint64_t	size;
	uint64_t	salt[2];
	uint8_t		hash[HASHLEN];	/* of what is before */
};

struct store {
	uint64_t	guid;
	uint64_t	object;
	uint64_t	gen;
	int		refs;
	int		data;		/* descriptors, -1 if not open */
	int		index;
	bool		loaded;
	bool		valid;		/* head can be used */
	struct head	head;
	uint64_t	bytes;		/* on disk */
	pthread_mutex_t	mtx;
	LIST_ENTRY(store)	hash;
	TAILQ_ENTRY(store)	lru;	/* oldest first */
};

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static LIST_HEAD(, store) table[NBUCKET];
static TAILQ_HEAD(, store) lru = TAILQ_HEAD_INITIALIZER(lru);
static uint64_t total, limit;
static int dirfd_ = -1;

/*
 * The chunks that were used last, so that a program that reads in small
 * pieces does not make us check a whole chunk for each.  The salt is new for
 * each version of a file, and so tells which contents these are.
 */
static struct memo {
	uint64_t	salt[2];
	uint64_t	chunk;
	uint64_t	used;
	size_t		len;
	uint8_t		*p;
} memo[NMEMO];
static uint64_t memo_clock;
static pthread_mutex_t memo_mtx = PTHREAD_MUTEX_INITIALIZER;

static void
store_name(const struct store *s, char kind, char *name, size_t size)
{

	(void)snprintf(name, size, "%016" PRIx64 "-%" PRIx64 "-%" PRIx64 ".%c",
	    s->guid, s->object, s->gen, kind);
}

static unsigned int
bucket(uint64_t object)
{

	return (unsigned int)(object * 0x9e3779b97f4a7c15ULL >> 52) % NBUCKET;
}

static struct store *
store_new(uint64_t guid, uint64_t object, uint64_t gen)
{
	struct store *s = xcalloc(1, sizeof(*s));

	s->guid = guid;
	s->object = object;
	s->gen = gen;
	s->data = s->index = -1;
	(void)pthread_mutex_init(&s->mtx, NULL);
	LIST_INSERT_HEAD(&table[bucket(object)], s, hash);
	TAILQ_INSERT_TAIL(&lru, s, lru);
	return s;
}

static void
store_close(struct store *s)
{

	if (s->data != -1)
		(void)close(s->data);
	if (s->index != -1)
		(void)close(s->index);
	s->data = s->index = -1;
	s->loaded = s->valid = false;
}

static void
store_remove(struct store *s)
{
	char name[80];

	store_name(s, 'i', name, sizeof(name));
	(void)unlinkat(dirfd_, name, 0);
	store_name(s, 'd', name, sizeof(name));
	(void)unlinkat(dirfd_, name, 0);
	total -= s->bytes;
	LIST_REMOVE(s, hash);
	TAILQ_REMOVE(&lru, s, lru);
	store_close(s);
	(void)pthread_mutex_destroy(&s->mtx);
	free(s);
}

/* Called with the lock of the table.  What is in use stays. */
static void
store_evict_to(uint64_t want)
{
	struct store *s, *next;

	if (total <= want)
		return;
	/* Some more, so that this is not done for each chunk. */
	want -= want / 16;
	for (s = TAILQ_FIRST(&lru); s != NULL && total > want; s = next) {
		next = TAILQ_NEXT(s, lru);
		if (s->refs == 0)
			store_remove(s);
	}
}

void
store_init(const char *dir, uint64_t max)
{
	uint64_t guid, object, gen;
	const struct dirent *de;
	struct store *s;
	struct stat st;
	DIR *dp;
	int i, end;

	for (i = 0; i < NBUCKET; i++)
		LIST_INIT(&table[i]);
	limit = max;
	dirfd_ = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dirfd_ == -1 || fstat(dirfd_, &st) != 0)
		err(1, "%s", dir);
	if (st.st_uid != geteuid() || (st.st_mode & 077) != 0)
		errx(1, "%s: must be ours, and closed to others", dir);
	if (flock(dirfd_, LOCK_EX | LOCK_NB) != 0)
		err(1, "%s: in use", dir);
	if ((dp = opendir(dir)) == NULL)
		err(1, "%s", dir);
	while ((de = readdir(dp)) != NULL) {
		end = 0;
		if (sscanf(de->d_name, "%16" SCNx64 "-%" SCNx64 "-%" SCNx64
		    ".d%n", &guid, &object, &gen, &end) != 3 || end == 0 ||
		    de->d_name[end] != '\0' ||
		    fstatat(dirfd_, de->d_name, &st, 0) != 0)
			continue;
		s = store_new(guid, object, gen);
		s->bytes = (uint64_t)st.st_blocks * 512;
		total += s->bytes;
	}
	(void)closedir(dp);
	store_evict_to(limit);
}

struct store *
store_get(uint64_t guid, uint64_t object, uint64_t gen)
{
	struct store *s;

	(void)pthread_mutex_lock(&mtx);
	LIST_FOREACH(s, &table[bucket(object)], hash)
		if (s->guid == guid && s->object == object && s->gen == gen)
			break;
	if (s == NULL)
		s = store_new(guid, object, gen);
	s->refs++;
	TAILQ_REMOVE(&lru, s, lru);
	TAILQ_INSERT_TAIL(&lru, s, lru);
	(void)pthread_mutex_unlock(&mtx);
	return s;
}

void
store_rele(struct store *s)
{

	(void)pthread_mutex_lock(&mtx);
	if (--s->refs == 0) {
		store_close(s);
		store_evict_to(limit);
	}
	(void)pthread_mutex_unlock(&mtx);
}

static void
sha256(const void *a, size_t na, const void *b, size_t nb, uint8_t *out)
{
	EVP_MD_CTX *md = EVP_MD_CTX_new();
	unsigned int n;

	if (md == NULL || EVP_DigestInit_ex(md, EVP_sha256(), NULL) != 1 ||
	    EVP_DigestUpdate(md, a, na) != 1 ||
	    EVP_DigestUpdate(md, b, nb) != 1 ||
	    EVP_DigestFinal_ex(md, out, &n) != 1 || n != HASHLEN)
		errx(1, "SHA-256");
	EVP_MD_CTX_free(md);
}

static void
chunk_hash(const struct store *s, uint64_t chunk, const void *p, size_t n,
    uint8_t *out)
{
	struct {
		uint64_t	salt[2];
		uint64_t	chunk;
		uint64_t	len;
	} pre;

	memcpy(pre.salt, s->head.salt, sizeof(pre.salt));
	pre.chunk = chunk;
	pre.len = n;
	sha256(&pre, sizeof(pre), p, n, out);
}

static bool
store_open(struct store *s)
{
	char name[80];

	if (s->data != -1 && s->index != -1)
		return true;
	store_name(s, 'd', name, sizeof(name));
	s->data = openat(dirfd_, name, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	store_name(s, 'i', name, sizeof(name));
	s->index = openat(dirfd_, name, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (s->data != -1 && s->index != -1)
		return true;
	store_close(s);
	return false;
}

static void
store_load(struct store *s)
{
	uint8_t hash[HASHLEN];

	if (s->loaded || !store_open(s))
		return;
	s->loaded = true;
	s->valid = false;
	if (pread(s->index, &s->head, sizeof(s->head), 0) !=
	    (ssize_t)sizeof(s->head))
		return;
	sha256(&s->head, offsetof(struct head, hash), "", 0, hash);
	s->valid = s->head.magic == STORE_MAGIC &&
	    memcmp(hash, s->head.hash, HASHLEN) == 0 &&
	    s->head.ver.object == s->object && s->head.ver.gen == s->gen;
}

/* The functions below are called between these two. */
void
store_lock(struct store *s)
{

	(void)pthread_mutex_lock(&s->mtx);
	store_load(s);
}

void
store_unlock(struct store *s)
{

	(void)pthread_mutex_unlock(&s->mtx);
}

bool
store_version(struct store *s, struct zso_ver *v, uint64_t *size)
{

	if (!s->valid)
		return false;
	*v = s->head.ver;
	*size = s->head.size;
	return true;
}

/*
 * The object has this version now.  If that is not the one we have, the data
 * goes away.
 */
bool
store_set_version(struct store *s, const struct zso_ver *v, uint64_t size)
{
	bool same;

	if (!store_open(s))
		return false;
	same = s->valid && ver_same(&s->head.ver, v);
	if (same && s->head.ver.flags == v->flags &&
	    s->head.ver.mount_id == v->mount_id)
		return true;
	if (!same) {
		s->valid = false;
		if (ftruncate(s->index, 0) != 0 || ftruncate(s->data, 0) != 0)
			return false;
		random_bytes(s->head.salt, sizeof(s->head.salt));
		(void)pthread_mutex_lock(&mtx);
		total -= s->bytes;
		s->bytes = 0;
		(void)pthread_mutex_unlock(&mtx);
	}
	s->head.magic = STORE_MAGIC;
	s->head.ver = *v;
	s->head.size = size;
	sha256(&s->head, offsetof(struct head, hash), "", 0, s->head.hash);
	s->valid = pwrite(s->index, &s->head, sizeof(s->head), 0) ==
	    (ssize_t)sizeof(s->head);
	return s->valid;
}

static off_t
hash_off(uint64_t chunk)
{

	return (off_t)(sizeof(struct head) + chunk * HASHLEN);
}

/* Is there something for the chunk?  Only store_read() knows if it is good. */
bool
store_has(struct store *s, uint64_t chunk)
{
	static const uint8_t zero[HASHLEN];
	uint8_t hash[HASHLEN];

	return s->valid && pread(s->index, hash, HASHLEN, hash_off(chunk)) ==
	    HASHLEN && memcmp(hash, zero, HASHLEN) != 0;
}

/* Called with memo_mtx. */
static struct memo *
memo_find(const struct store *s, uint64_t chunk)
{
	int i;

	for (i = 0; i < NMEMO; i++)
		if (memo[i].p != NULL && memo[i].chunk == chunk &&
		    memcmp(memo[i].salt, s->head.salt,
		    sizeof(memo[i].salt)) == 0)
			return &memo[i];
	return NULL;
}

static void
memo_put(const struct store *s, uint64_t chunk, const void *p, size_t len)
{
	struct memo *m;
	int i;

	(void)pthread_mutex_lock(&memo_mtx);
	if ((m = memo_find(s, chunk)) == NULL) {
		m = &memo[0];
		for (i = 1; i < NMEMO; i++)
			if (memo[i].used < m->used)
				m = &memo[i];
		if (m->p == NULL)
			m->p = xmalloc(ZSO_CHUNK);
		memcpy(m->salt, s->head.salt, sizeof(m->salt));
		m->chunk = chunk;
		m->len = len;
		memcpy(m->p, p, len);
	}
	m->used = ++memo_clock;
	(void)pthread_mutex_unlock(&memo_mtx);
}

/*
 * A part of a chunk, if it is in memory.  Returns -1 if it is not, and less
 * than n only at the end of the chunk.
 */
ssize_t
store_peek(struct store *s, uint64_t chunk, size_t skip, void *p, size_t n)
{
	struct memo *m;
	ssize_t got = -1;

	if (!s->valid)
		return -1;
	(void)pthread_mutex_lock(&memo_mtx);
	if ((m = memo_find(s, chunk)) != NULL) {
		if (skip > m->len)
			skip = m->len;
		if (n > m->len - skip)
			n = m->len - skip;
		memcpy(p, m->p + skip, n);
		m->used = ++memo_clock;
		got = (ssize_t)n;
	}
	(void)pthread_mutex_unlock(&memo_mtx);
	return got;
}

/* Returns the length of the chunk, or -1 if we do not have it. */
ssize_t
store_read(struct store *s, uint64_t chunk, void *p)
{
	uint8_t want[HASHLEN], hash[HASHLEN];
	uint64_t off = chunk * ZSO_CHUNK;
	size_t len;

	if (!s->valid)
		return -1;
	if (off >= s->head.size)
		return 0;
	len = s->head.size - off < ZSO_CHUNK ? s->head.size - off : ZSO_CHUNK;
	if (!store_has(s, chunk) ||
	    pread(s->index, want, HASHLEN, hash_off(chunk)) != HASHLEN ||
	    pread(s->data, p, len, (off_t)off) != (ssize_t)len)
		return -1;
	chunk_hash(s, chunk, p, len, hash);
	if (memcmp(want, hash, HASHLEN) != 0)
		return -1;
	memo_put(s, chunk, p, len);
	return (ssize_t)len;
}

void
store_write(struct store *s, uint64_t chunk, const void *p, size_t n)
{
	uint8_t hash[HASHLEN];
	struct stat st;
	uint64_t bytes;
	bool room;

	if (!s->valid || n == 0)
		return;
	(void)pthread_mutex_lock(&mtx);
	if (total + n > limit)
		store_evict_to(limit > n ? limit - n : 0);
	room = total + n <= limit;
	(void)pthread_mutex_unlock(&mtx);
	if (!room)
		return;
	/* If the disk is full, there is just no copy. */
	if (pwrite(s->data, p, n, (off_t)(chunk * ZSO_CHUNK)) != (ssize_t)n)
		return;
	chunk_hash(s, chunk, p, n, hash);
	if (pwrite(s->index, hash, HASHLEN, hash_off(chunk)) != HASHLEN ||
	    fstat(s->data, &st) != 0)
		return;
	/* On ZFS, st_blocks follows later; count at least what we wrote. */
	bytes = (uint64_t)st.st_blocks * 512;
	(void)pthread_mutex_lock(&mtx);
	if (bytes < s->bytes + n)
		bytes = s->bytes + n;
	total += bytes - s->bytes;
	s->bytes = bytes;
	(void)pthread_mutex_unlock(&mtx);
}
