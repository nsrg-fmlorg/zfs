/*
 * Common part of the zso programs: messages, connections, versions.
 */
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>

#include <netinet/in.h>
#include <netinet/tcp.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "zso.h"

#define	PSK_IDENTITY	"zso"

static uint8_t psk[ZSO_KEYLEN];

void *
xmalloc(size_t n)
{
	void *p;

	if ((p = malloc(n != 0 ? n : 1)) == NULL)
		err(1, "malloc");
	return p;
}

void *
xcalloc(size_t n, size_t size)
{
	void *p;

	if ((p = calloc(n != 0 ? n : 1, size)) == NULL)
		err(1, "calloc");
	return p;
}

char *
xstrdup(const char *s)
{
	char *p;

	if ((p = strdup(s)) == NULL)
		err(1, "strdup");
	return p;
}

/*
 * CLOCK_BOOTTIME also counts the time the machine is suspended.  A lease
 * runs out during that time.
 */
int64_t
now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
		err(1, "clock_gettime");
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void
random_bytes(void *p, size_t n)
{

	if (RAND_bytes(p, (int)n) != 1)
		errx(1, "RAND_bytes failed");
}

/* Write a new random id, ZSO_IDHEX bytes. */
void
id_new(char *hex)
{
	uint8_t id[ZSO_IDLEN];
	size_t i;

	random_bytes(id, sizeof(id));
	for (i = 0; i < sizeof(id); i++)
		(void)snprintf(hex + i * 2, 3, "%02x", id[i]);
}

/* An id becomes a part of a path, so nothing but hex digits passes. */
bool
id_ok(const char *hex)
{

	return strlen(hex) == ZSO_IDHEX - 1 &&
	    strspn(hex, "0123456789abcdef") == ZSO_IDHEX - 1;
}

bool
name_ok(const char *name)
{

	return name[0] != '\0' && strcmp(name, ".") != 0 &&
	    strcmp(name, "..") != 0 && strchr(name, '/') == NULL;
}

/*
 * Do both versions describe the same contents?  See ZFS_IOC_GETCHANGE.  The
 * older one is the first.
 */
bool
ver_same(const struct zso_ver *a, const struct zso_ver *b)
{

#ifdef ZSO_TEST_HOOKS
	/* Break one rule at a time, to see that a test notices. */
	const char *hook = getenv("ZSO_BREAK");

	if (hook != NULL && strcmp(hook, "epoch") == 0)
		return a->object == b->object && a->gen == b->gen &&
		    a->seq == b->seq;
	if (hook != NULL && strcmp(hook, "synced") == 0)
		return a->object == b->object && a->gen == b->gen &&
		    a->seq == b->seq && a->ds_epoch == b->ds_epoch;
	if (hook != NULL && strcmp(hook, "seq") == 0)
		return a->object == b->object;
#endif
	if (a->pool_epoch == 0 || a->ds_epoch == 0)
		return false;
	if ((a->flags & b->flags & ZSO_VER_STABLE) == 0)
		return false;
	if ((a->flags & ZSO_VER_SYNCED) == 0 && a->mount_id != b->mount_id)
		return false;
	return a->pool_epoch == b->pool_epoch && a->ds_guid == b->ds_guid &&
	    a->ds_epoch == b->ds_epoch && a->object == b->object &&
	    a->gen == b->gen && a->seq == b->seq;
}

/*
 * Messages.
 */
void
buf_init(struct buf *b)
{

	memset(b, 0, sizeof(*b));
}

void
buf_free(struct buf *b)
{

	free(b->p);
	buf_init(b);
}

void
buf_reset(struct buf *b)
{

	b->len = b->pos = 0;
	b->err = false;
}

static uint8_t *
buf_grow(struct buf *b, size_t n)
{
	uint8_t *p;

	if (b->cap - b->len < n) {
		b->cap = (b->len + n) * 2;
		if ((b->p = realloc(b->p, b->cap)) == NULL)
			err(1, "realloc");
	}
	p = b->p + b->len;
	b->len += n;
	return p;
}

void
put_u8(struct buf *b, uint8_t v)
{

	*buf_grow(b, 1) = v;
}

void
put_u32(struct buf *b, uint32_t v)
{

	v = htonl(v);
	memcpy(buf_grow(b, sizeof(v)), &v, sizeof(v));
}

void
put_u64(struct buf *b, uint64_t v)
{

	put_u32(b, (uint32_t)(v >> 32));
	put_u32(b, (uint32_t)v);
}

void
put_data(struct buf *b, const void *p, size_t n)
{

	put_u32(b, (uint32_t)n);
	if (n != 0)
		memcpy(buf_grow(b, n), p, n);
}

void
put_str(struct buf *b, const char *s)
{

	put_data(b, s, strlen(s));
}

void
put_ver(struct buf *b, const struct zso_ver *v)
{

	put_u64(b, v->pool_epoch);
	put_u64(b, v->ds_guid);
	put_u64(b, v->ds_epoch);
	put_u64(b, v->mount_id);
	put_u64(b, v->object);
	put_u64(b, v->gen);
	put_u64(b, v->seq);
	put_u64(b, v->flags);
}

void
put_attr(struct buf *b, const struct stat *st)
{

	put_u64(b, st->st_ino);
	put_u32(b, st->st_mode);
	put_u32(b, (uint32_t)st->st_nlink);
	put_u32(b, st->st_uid);
	put_u32(b, st->st_gid);
	put_u64(b, st->st_rdev);
	put_u64(b, (uint64_t)st->st_size);
	put_u64(b, (uint64_t)st->st_blocks);
	put_u64(b, (uint64_t)st->st_atim.tv_sec);
	put_u32(b, (uint32_t)st->st_atim.tv_nsec);
	put_u64(b, (uint64_t)st->st_mtim.tv_sec);
	put_u32(b, (uint32_t)st->st_mtim.tv_nsec);
	put_u64(b, (uint64_t)st->st_ctim.tv_sec);
	put_u32(b, (uint32_t)st->st_ctim.tv_nsec);
}

static const uint8_t *
buf_take(struct buf *b, size_t n)
{
	const uint8_t *p;

	if (b->err || b->len - b->pos < n) {
		b->err = true;
		return NULL;
	}
	p = b->p + b->pos;
	b->pos += n;
	return p;
}

uint8_t
get_u8(struct buf *b)
{
	const uint8_t *p = buf_take(b, 1);

	return p != NULL ? *p : 0;
}

uint32_t
get_u32(struct buf *b)
{
	const uint8_t *p = buf_take(b, sizeof(uint32_t));
	uint32_t v;

	if (p == NULL)
		return 0;
	memcpy(&v, p, sizeof(v));
	return ntohl(v);
}

uint64_t
get_u64(struct buf *b)
{
	uint64_t hi = get_u32(b);

	return hi << 32 | get_u32(b);
}

/* The result points into the message.  It is NULL only on an error. */
const void *
get_data(struct buf *b, size_t *n, size_t max)
{
	static const uint8_t empty[1];
	uint32_t len = get_u32(b);
	const void *p;

	*n = 0;
	if (len > max)
		b->err = true;
	if (b->err)
		return NULL;
	if (len == 0)
		return empty;
	if ((p = buf_take(b, len)) != NULL)
		*n = len;
	return p;
}

bool
get_str(struct buf *b, char *s, size_t size)
{
	const void *p;
	size_t n;

	s[0] = '\0';
	if ((p = get_data(b, &n, size - 1)) == NULL)
		return false;
	if (memchr(p, '\0', n) != NULL) {
		b->err = true;
		return false;
	}
	memcpy(s, p, n);
	s[n] = '\0';
	return true;
}

void
get_ver(struct buf *b, struct zso_ver *v)
{

	v->pool_epoch = get_u64(b);
	v->ds_guid = get_u64(b);
	v->ds_epoch = get_u64(b);
	v->mount_id = get_u64(b);
	v->object = get_u64(b);
	v->gen = get_u64(b);
	v->seq = get_u64(b);
	v->flags = get_u64(b);
}

static long
get_nsec(struct buf *b)
{
	uint32_t v = get_u32(b);

	if (v >= 1000000000) {
		b->err = true;
		return 0;
	}
	return (long)v;
}

void
get_attr(struct buf *b, struct stat *st)
{

	memset(st, 0, sizeof(*st));
	st->st_ino = get_u64(b);
	st->st_mode = get_u32(b);
	st->st_nlink = get_u32(b);
	st->st_uid = get_u32(b);
	st->st_gid = get_u32(b);
	st->st_rdev = get_u64(b);
	st->st_size = (off_t)get_u64(b);
	st->st_blocks = (blkcnt_t)get_u64(b);
	st->st_atim.tv_sec = (time_t)get_u64(b);
	st->st_atim.tv_nsec = get_nsec(b);
	st->st_mtim.tv_sec = (time_t)get_u64(b);
	st->st_mtim.tv_nsec = get_nsec(b);
	st->st_ctim.tv_sec = (time_t)get_u64(b);
	st->st_ctim.tv_nsec = get_nsec(b);
	st->st_blksize = ZSO_CHUNK;
	if (st->st_size < 0 || st->st_blocks < 0)
		b->err = true;
}

/* Everything was there, and nothing is left. */
bool
get_done(const struct buf *b)
{

	return !b->err && b->pos == b->len;
}

/*
 * Connections.  TLS 1.3 with a key both sides have, and no certificates.
 */
static unsigned int
psk_client(SSL *ssl, const char *hint, char *identity, unsigned int max,
    unsigned char *key, unsigned int maxkey)
{

	(void)ssl;
	(void)hint;
	if (max < sizeof(PSK_IDENTITY) || maxkey < sizeof(psk))
		return 0;
	memcpy(identity, PSK_IDENTITY, sizeof(PSK_IDENTITY));
	memcpy(key, psk, sizeof(psk));
	return sizeof(psk);
}

static unsigned int
psk_server(SSL *ssl, const char *identity, unsigned char *key,
    unsigned int maxkey)
{

	(void)ssl;
	if (identity == NULL || strcmp(identity, PSK_IDENTITY) != 0 ||
	    maxkey < sizeof(psk))
		return 0;
	memcpy(key, psk, sizeof(psk));
	return sizeof(psk);
}

static void
psk_load(const char *file)
{
	char hex[ZSO_KEYLEN * 2 + 2];
	struct stat st;
	FILE *fp;
	size_t i;
	unsigned int v;

	if ((fp = fopen(file, "r")) == NULL)
		err(1, "%s", file);
	if (fstat(fileno(fp), &st) != 0)
		err(1, "%s", file);
	if ((st.st_mode & 077) != 0)
		errx(1, "%s: others can read the key", file);
	if (fgets(hex, sizeof(hex), fp) == NULL)
		errx(1, "%s: empty", file);
	(void)fclose(fp);
	hex[strcspn(hex, "\n")] = '\0';
	if (strlen(hex) != ZSO_KEYLEN * 2)
		errx(1, "%s: need %d hex digits", file, ZSO_KEYLEN * 2);
	for (i = 0; i < sizeof(psk); i++) {
		if (!isxdigit((unsigned char)hex[i * 2]) ||
		    !isxdigit((unsigned char)hex[i * 2 + 1]) ||
		    sscanf(hex + i * 2, "%2x", &v) != 1)
			errx(1, "%s: not hex", file);
		psk[i] = (uint8_t)v;
	}
	OPENSSL_cleanse(hex, sizeof(hex));
}

SSL_CTX *
tls_init(const char *keyfile, bool server)
{
	SSL_CTX *ctx;

	psk_load(keyfile);
	ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
	if (ctx == NULL ||
	    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
	    /* A key given by a callback goes with SHA-256 (RFC 8446 4.2.11) */
	    SSL_CTX_set_ciphersuites(ctx, "TLS_AES_128_GCM_SHA256") != 1)
		errx(1, "TLS: %s", ERR_error_string(ERR_get_error(), NULL));
	/*
	 * Without a certificate, a server that does not know the key has
	 * nothing to offer and the handshake fails.
	 */
	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
	(void)SSL_CTX_set_num_tickets(ctx, 0);
	SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
	if (server) {
		SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
		SSL_CTX_set_psk_server_callback(ctx, psk_server);
	} else
		SSL_CTX_set_psk_client_callback(ctx, psk_client);
	return ctx;
}

void
conn_free(struct conn *c)
{

	if (c == NULL)
		return;
	if (c->ssl != NULL)
		SSL_free(c->ssl);
	if (c->fd != -1)
		(void)close(c->fd);
	free(c);
}

void
conn_timeout(struct conn *c, int ms)
{
	struct timeval tv = {
		.tv_sec = ms / 1000, .tv_usec = ms % 1000 * 1000
	};

	(void)setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static struct conn *
conn_new(SSL_CTX *ctx, int fd, int ms)
{
	struct conn *c = xcalloc(1, sizeof(*c));
	int one = 1;

	c->fd = fd;
	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	conn_timeout(c, ms);
	if ((c->ssl = SSL_new(ctx)) == NULL || SSL_set_fd(c->ssl, fd) != 1) {
		conn_free(c);
		return NULL;
	}
	return c;
}

static int
dial_one(const struct addrinfo *ai, int ms)
{
	struct pollfd pfd;
	socklen_t len = sizeof(int);
	int fd, error = 0;

	fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC |
	    SOCK_NONBLOCK, ai->ai_protocol);
	if (fd == -1)
		return -1;
	if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
		pfd.fd = fd;
		pfd.events = POLLOUT;
		if (errno != EINPROGRESS || poll(&pfd, 1, ms) != 1 ||
		    getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) != 0 ||
		    error != 0) {
			(void)close(fd);
			return -1;
		}
	}
	(void)fcntl(fd, F_SETFL, 0);
	return fd;
}

/* The address is host:port, or host. */
struct conn *
conn_dial(SSL_CTX *ctx, const char *addr, int ms)
{
	struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res, *ai;
	char host[256], *port;
	struct conn *c;
	int fd = -1;

	if ((size_t)snprintf(host, sizeof(host), "%s", addr) >= sizeof(host))
		return NULL;
	if ((port = strrchr(host, ':')) != NULL)
		*port++ = '\0';
	if (getaddrinfo(host, port != NULL ? port : ZSO_PORT, &hints,
	    &res) != 0)
		return NULL;
	for (ai = res; ai != NULL && fd == -1; ai = ai->ai_next)
		fd = dial_one(ai, ms);
	freeaddrinfo(res);
	if (fd == -1)
		return NULL;
	if ((c = conn_new(ctx, fd, ms)) == NULL)
		return NULL;
	if (SSL_connect(c->ssl) != 1) {
		conn_free(c);
		return NULL;
	}
	return c;
}

struct conn *
conn_accept(SSL_CTX *ctx, int fd, int ms)
{
	struct conn *c;

	if ((c = conn_new(ctx, fd, ms)) == NULL)
		return NULL;
	if (SSL_accept(c->ssl) != 1) {
		conn_free(c);
		return NULL;
	}
	return c;
}

static int
conn_write(struct conn *c, const void *p, size_t n)
{
	size_t done;

	return n == 0 || SSL_write_ex(c->ssl, p, n, &done) == 1 ? 0 : -1;
}

static int
conn_read(struct conn *c, void *p, size_t n)
{
	size_t done;

	while (n != 0) {
		if (SSL_read_ex(c->ssl, p, n, &done) != 1)
			return -1;
		p = (uint8_t *)p + done;
		n -= done;
	}
	return 0;
}

/* A message is its length, a word (operation or errno), and the body. */
int
conn_send(struct conn *c, uint32_t word, const struct buf *b)
{
	uint32_t head[2] = { htonl((uint32_t)b->len), htonl(word) };

	ERR_clear_error();
	if (b->len > ZSO_MSGMAX || conn_write(c, head, sizeof(head)) != 0)
		return -1;
	return conn_write(c, b->p, b->len);
}

int
conn_recv(struct conn *c, uint32_t *word, struct buf *b)
{
	uint32_t head[2], len;

	ERR_clear_error();
	buf_reset(b);
	if (conn_read(c, head, sizeof(head)) != 0)
		return -1;
	len = ntohl(head[0]);
	*word = ntohl(head[1]);
	if (len > ZSO_MSGMAX)
		return -1;
	return conn_read(c, buf_grow(b, len), len);
}

/*
 * Returns -1 if the connection is no longer usable, or the errno that the
 * other side answers.
 */
int
conn_call(struct conn *c, enum zso_op op, const struct buf *req,
    struct buf *rep)
{
	uint32_t error;

	if (conn_send(c, op, req) != 0 || conn_recv(c, &error, rep) != 0)
		return -1;
	return error < 4096 ? (int)error : EPROTO;
}
