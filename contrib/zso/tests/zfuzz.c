/*
 * zfuzz - send garbage, as a client that has the key or as a server.
 *
 *	zfuzz client keyfile host:port seed count origin|cluster-id
 *	zfuzz server keyfile port seed
 *
 * The bodies are partly well-formed, so that they get past the first check.
 */
#include <sys/socket.h>

#include <netinet/in.h>

#include <arpa/inet.h>
#include <err.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "zso.h"

static SSL_CTX *ctx;

static uint64_t
odd_number(unsigned int *seed)
{
	static const uint64_t n[] = { 0, 1, 2, 127, 128, 129, 4095, 4096,
	    1 << 20, (1 << 20) + 1, INT32_MAX, UINT32_MAX, INT64_MAX,
	    1ULL << 63, UINT64_MAX, UINT64_MAX - 4096 };

	return n[(size_t)rand_r(seed) % (sizeof(n) / sizeof(n[0]))];
}

static void
odd_string(struct buf *b, unsigned int *seed)
{
	static const char *const s[] = { "", ".", "..", "a", "a/b",
	    "../../etc/passwd", ".zfs", "00000000000000000000000000000000",
	    "0123456789abcdef0123456789abcdef",
	    "0123456789abcdef0123456789abcdeg", "%s%n", "\xff\xfe" };
	char longer[2000];

	if (rand_r(seed) % 8 == 0) {
		memset(longer, 'x', sizeof(longer));
		put_data(b, longer, (size_t)rand_r(seed) % sizeof(longer));
	} else
		put_str(b, s[(size_t)rand_r(seed) %
		    (sizeof(s) / sizeof(s[0]))]);
}

static void
garbage(struct buf *b, unsigned int *seed)
{
	int i, n = rand_r(seed) % 12;

	buf_reset(b);
	for (i = 0; i < n; i++) {
		switch (rand_r(seed) % 5) {
		case 0:
			put_u8(b, (uint8_t)rand_r(seed) % 4);
			break;
		case 1:
			put_u32(b, (uint32_t)odd_number(seed));
			break;
		case 2:
			put_u64(b, odd_number(seed));
			break;
		default:
			odd_string(b, seed);
		}
	}
	if (b->len != 0 && rand_r(seed) % 4 == 0)
		b->len = (size_t)rand_r(seed) % b->len;
}

/*
 * What the peer has told us, to be used again, so that the messages are
 * about things that exist.
 */
#define	NSEEN	16

struct seen {
	char		id[NSEEN][ZSO_IDHEX];
	uint8_t		fh[NSEEN][ZSO_HANDLEMAX];
	uint32_t	type[NSEEN];
	size_t		len[NSEEN];
};

static void
see_id(struct seen *k, const char *id, unsigned int *seed)
{

	if (id_ok(id))
		(void)strcpy(k->id[(size_t)rand_r(seed) % NSEEN], id);
}

static bool
see_handle(struct seen *k, struct buf *b, unsigned int *seed)
{
	size_t n, i = (size_t)rand_r(seed) % NSEEN;
	uint32_t type = get_u32(b);
	const void *p = get_data(b, &n, ZSO_HANDLEMAX);

	if (p == NULL)
		return false;
	k->type[i] = type;
	k->len[i] = n;
	memcpy(k->fh[i], p, n);
	return true;
}

/* An entry of a member: kind, attributes, handle, id or something else. */
static void
see_entry(struct seen *k, struct buf *b, unsigned int *seed)
{
	char id[ZSO_IDHEX];
	struct stat st;
	uint8_t kind = get_u8(b);

	get_attr(b, &st);
	if (see_handle(k, b, seed) && kind == 2 &&
	    get_str(b, id, sizeof(id)))
		see_id(k, id, seed);
}

static void
see(struct seen *k, enum zso_op op, struct buf *b, unsigned int *seed)
{
	char id[ZSO_IDHEX];

	switch (op) {
	case OP_LOOKUP:
		if (get_u8(b) != 0)
			(void)see_handle(k, b, seed);
		break;
	case OP_MCREATEOBJ:
		if (get_str(b, id, sizeof(id)))
			see_id(k, id, seed);
		/* FALLTHROUGH */
	case OP_MENTRY: case OP_MOBJ: case OP_MCREATE: case OP_MMKDIR:
	case OP_MSYMLINK: case OP_MEXPORT:
		see_entry(k, b, seed);
		break;
	default:
		break;
	}
}

static void
put_id(struct buf *b, struct seen *k, unsigned int *seed)
{
	char id[ZSO_IDHEX];

	switch (rand_r(seed) % 12) {
	case 0:
		odd_string(b, seed);
		break;
	case 1: case 2:
		id_new(id);
		put_str(b, id);
		see_id(k, id, seed);
		break;
	default:
		put_str(b, k->id[(size_t)rand_r(seed) % NSEEN]);
	}
}

static void
put_handle(struct buf *b, const struct seen *k, unsigned int *seed)
{
	uint8_t copy[ZSO_HANDLEMAX];
	size_t i = (size_t)rand_r(seed) % NSEEN, n = k->len[i];

	memcpy(copy, k->fh[i], n);
	if (n != 0 && rand_r(seed) % 8 == 0)
		copy[(size_t)rand_r(seed) % n] ^= 1 << rand_r(seed) % 8;
	put_u32(b, rand_r(seed) % 20 == 0 ? (uint32_t)odd_number(seed) :
	    k->type[i]);
	put_data(b, copy, rand_r(seed) % 20 == 0 ? n / 2 : n);
}

static void
put_some_attr(struct buf *b, unsigned int *seed)
{
	static const mode_t type[] = { S_IFDIR, S_IFDIR, S_IFREG, S_IFLNK };
	struct stat st;

	memset(&st, 0, sizeof(st));
	st.st_ino = (ino_t)rand_r(seed);
	st.st_mode = type[rand_r(seed) % 4] | 0755;
	st.st_nlink = 1;
	st.st_size = (off_t)odd_number(seed);
	st.st_blocks = 1;
	st.st_mtim.tv_nsec = rand_r(seed) % 4 == 0 ? 2000000000 : 5;
	put_attr(b, &st);
}

/*
 * Fill a message.  d id, n name, 1 4 8 numbers, h handle, s string, v
 * version, D data, F id or nothing, a attributes, c this cluster.
 */
static void
fill(struct buf *b, const char *fmt, struct seen *k, const char *cluster,
    unsigned int *seed)
{
	static const char *const name[] = { "a", "b", "c", "d", "e", "f" };
	char data[4096];
	int i;

	for (; *fmt != '\0'; fmt++) {
		switch (*fmt) {
		case 'd':
			put_id(b, k, seed);
			break;
		case 'n':
			if (rand_r(seed) % 12 == 0)
				odd_string(b, seed);
			else
				put_str(b, name[rand_r(seed) % 6]);
			break;
		case '1':
			put_u8(b, (uint8_t)(rand_r(seed) % 2));
			break;
		case '4':
			put_u32(b, rand_r(seed) % 6 == 0 ?
			    (uint32_t)odd_number(seed) :
			    (uint32_t)(rand_r(seed) % 4));
			break;
		case '8':
			put_u64(b, rand_r(seed) % 6 == 0 ? odd_number(seed) :
			    (uint64_t)(rand_r(seed) % 5000));
			break;
		case 'h':
			put_handle(b, k, seed);
			break;
		case 's':
			odd_string(b, seed);
			break;
		case 'v':
			for (i = 0; i < 8; i++)
				put_u64(b, (uint64_t)(rand_r(seed) % 4));
			break;
		case 'D':
			memset(data, rand_r(seed), sizeof(data));
			put_data(b, data, (size_t)rand_r(seed) %
			    sizeof(data));
			break;
		case 'F':
			if (rand_r(seed) % 2 == 0)
				put_str(b, "");
			else
				put_id(b, k, seed);
			break;
		case 'a':
			put_some_attr(b, seed);
			break;
		case 'c':
			put_str(b, cluster);
			break;
		default:
			errx(1, "%c?", *fmt);
		}
	}
	if (rand_r(seed) % 12 == 0)
		put_u8(b, 1);
	if (b->len != 0 && rand_r(seed) % 12 == 0)
		b->len = (size_t)rand_r(seed) % b->len;
}

/* Requests. */
static const char *const asks[OP_MAX] = {
	[OP_LOOKUP] = "hn", [OP_GETATTR] = "h", [OP_LIST] = "h8",
	[OP_READVER] = "h841v", [OP_STATFS] = "", [OP_RENEW] = "",
	[OP_MINFO] = "", [OP_MENTRY] = "dn", [OP_MOBJ] = "d",
	[OP_MCREATE] = "dn444", [OP_MCREATEOBJ] = "444",
	[OP_MMKDIR] = "dnd44411F", [OP_MSYMLINK] = "dns444",
	[OP_MPUTPTR] = "dn4d1", [OP_MRENAME] = "dndn1F",
	[OP_MEXPORT] = "dn", [OP_MUNLINK] = "dn11h", [OP_MUNLINKOBJ] = "d",
	[OP_MFREEZE] = "d", [OP_MUNFREEZE] = "d", [OP_MLISTDIR] = "d81",
	[OP_MLISTRAW] = "48", [OP_MDIRTIME] = "d",
	[OP_MSETATTR] = "h444484848", [OP_MREAD] = "h84",
	[OP_MWRITE] = "h811D", [OP_MFSYNC] = "1h"
};

static struct conn *
greet(const char *addr, const char *who, struct seen *k, unsigned int *seed)
{
	struct buf in, out;
	struct conn *c;
	char id[ZSO_IDHEX];

	if ((c = conn_dial(ctx, addr, 5000)) == NULL)
		return NULL;
	buf_init(&in);
	buf_init(&out);
	put_u32(&in, ZSO_PROTO);
	if (strcmp(who, "origin") == 0) {
		if (conn_call(c, OP_SESSION, &in, &out) != 0)
			errx(1, "session");
		(void)get_str(&out, id, sizeof(id));
		(void)get_u64(&out);
		(void)see_handle(k, &out, seed);
	} else {
		put_str(&in, who);
		id_new(id);
		put_str(&in, id);
		put_u64(&in, 1);
		if (conn_call(c, OP_HELLO, &in, &out) != 0)
			errx(1, "hello");
	}
	buf_free(&in);
	buf_free(&out);
	return c;
}

static int
client(const char *addr, unsigned int seed, int count, const char *who)
{
	static struct seen k;
	struct buf msg, out;
	struct conn *c = NULL;
	int i, op, error, answers = 0, dials = 0, kinds = 0;
	int good[OP_MAX] = { 0 };

	for (i = 0; i < NSEEN; i++)
		memset(k.id[i], '0', ZSO_IDHEX - 1);
	buf_init(&msg);
	buf_init(&out);
	for (i = 0; i < count; i++) {
		if (c == NULL) {
			if ((c = greet(addr, who, &k, &seed)) == NULL)
				errx(1, "the server is gone after %d", i);
			dials++;
		}
		op = rand_r(&seed) % OP_MAX;
		/* These wait on purpose. */
		if (op == OP_EVENTS || op == OP_MLOCK)
			continue;
		buf_reset(&msg);
		if (asks[op] == NULL || rand_r(&seed) % 10 == 0)
			garbage(&msg, &seed);
		else
			fill(&msg, asks[op], &k, who, &seed);
		error = conn_call(c, (enum zso_op)op, &msg, &out);
		if (error == -1) {
			conn_free(c);
			c = NULL;
			continue;
		}
		answers++;
		if (error == 0) {
			good[op]++;
			see(&k, (enum zso_op)op, &out, &seed);
		}
	}
	conn_free(c);
	/* A length that is not true, and then nothing. */
	if ((c = conn_dial(ctx, addr, 5000)) == NULL)
		errx(1, "the server is gone at the end");
	uint32_t head[2] = { htonl(UINT32_MAX), htonl(OP_HELLO) };
	size_t done;
	(void)SSL_write_ex(c->ssl, head, sizeof(head), &done);
	conn_free(c);
	(void)printf("%d messages, %d answers, %d connections; done:", count,
	    answers, dials);
	for (op = 0; op < OP_MAX; op++)
		if (good[op] != 0) {
			(void)printf(" %d:%d", op, good[op]);
			kinds++;
		}
	(void)printf("\n");
	/* All kinds of requests that this server knows were also done. */
	return kinds >= (strcmp(who, "origin") == 0 ? 6 : 20) ? 0 : 1;
}

struct peer {
	int		fd;
	unsigned int	seed;
};

/* Answers.  A list is made in reply(). */
static const char *const replies[OP_MAX] = {
	[OP_LOOKUP] = "1hsav88", [OP_GETATTR] = "av8",
	[OP_READVER] = "1v8D", [OP_STATFS] = "888888", [OP_RENEW] = "",
	[OP_EVENTS] = "", [OP_MENTRY] = "", [OP_MOBJ] = "",
	[OP_MCREATE] = "", [OP_MCREATEOBJ] = "d", [OP_MMKDIR] = "",
	[OP_MSYMLINK] = "", [OP_MPUTPTR] = "", [OP_MRENAME] = "1",
	[OP_MEXPORT] = "", [OP_MUNLINK] = "1", [OP_MUNLINKOBJ] = "",
	[OP_MFREEZE] = "", [OP_MUNFREEZE] = "", [OP_MDIRTIME] = "ah",
	[OP_MSETATTR] = "a", [OP_MREAD] = "D", [OP_MWRITE] = "88",
	[OP_MFSYNC] = "8"
};

static void
put_entry(struct buf *b, struct seen *k, const char *cluster,
    unsigned int *seed)
{
	static const char *const rest[] = { "ahs", "ahd", "ah4d", "" };
	int kind = rand_r(seed) % 5;

	put_u8(b, (uint8_t)kind);
	if (kind >= 1 && kind <= 4)
		fill(b, rest[kind - 1], k, cluster, seed);
}

static void
put_list(struct buf *b, uint32_t op, struct seen *k, const char *cluster,
    unsigned int *seed)
{
	int i, n = rand_r(seed) % 5;
	char name[16];

	for (i = 0; i < n; i++) {
		put_u8(b, 1);
		(void)snprintf(name, sizeof(name), "%c", 'a' + i);
		put_str(b, name);
		if (op == OP_LIST)
			put_u64(b, 5);
		put_u8(b, (uint8_t)(rand_r(seed) % 14));
		if (op == OP_MLISTDIR && rand_r(seed) % 4 != 0)
			put_entry(b, k, cluster, seed);
	}
	put_u8(b, 0);
	put_u8(b, rand_r(seed) % 8 != 0);
	put_u64(b, (uint64_t)rand_r(seed));
	if (op == OP_LIST)
		put_u64(b, 0);
}

static void
reply(struct buf *b, uint32_t op, struct seen *k, const char *cluster,
    unsigned int *seed)
{

	buf_reset(b);
	if (op == OP_SESSION) {
		put_str(b, "0123456789abcdef0123456789abcdef");
		put_u64(b, 3000);
		put_u32(b, 1);
		put_data(b, "handle", 6);
	} else if (op == OP_MINFO) {
		put_str(b, cluster);
		put_u32(b, 0);
		put_u32(b, 1);
		for (int i = 0; i < 6; i++)
			put_u64(b, 4096);
	} else if (op == OP_HELLO || op == OP_EVENTS || op == OP_RENEW)
		;
	else if (op >= OP_MAX || rand_r(seed) % 10 == 0)
		garbage(b, seed);
	else if (op == OP_LIST || op == OP_MLISTDIR || op == OP_MLISTRAW)
		put_list(b, op, k, cluster, seed);
	else {
		if (replies[op] != NULL)
			fill(b, replies[op], k, cluster, seed);
		if (op == OP_MENTRY || op == OP_MOBJ || op == OP_MCREATE ||
		    op == OP_MCREATEOBJ || op == OP_MMKDIR ||
		    op == OP_MSYMLINK || op == OP_MEXPORT)
			put_entry(b, k, cluster, seed);
		if (op == OP_MEXPORT)
			fill(b, "4d", k, cluster, seed);
	}
}

static void *
answer(void *arg)
{
	static const char cluster[] = "0123456789abcdef0123456789abcdef";
	struct peer *p = arg;
	struct seen *k = xcalloc(1, sizeof(*k));
	struct buf in, out;
	struct conn *c;
	uint32_t op, error;

	for (int i = 0; i < NSEEN; i++) {
		id_new(k->id[i]);
		k->len[i] = 10;
	}
	buf_init(&in);
	buf_init(&out);
	if ((c = conn_accept(ctx, p->fd, 5000)) != NULL) {
		while (conn_recv(c, &op, &in) == 0) {
			error = 0;
			if (rand_r(&p->seed) % 12 == 0 && op != OP_SESSION &&
			    op != OP_HELLO && op != OP_MINFO)
				error = (uint32_t)odd_number(&p->seed);
			reply(&out, op, k, cluster, &p->seed);
			if (conn_send(c, error, &out) != 0)
				break;
		}
		conn_free(c);
	}
	buf_free(&in);
	buf_free(&out);
	free(k);
	free(p);
	return NULL;
}

static int
server(int port, unsigned int seed)
{
	struct sockaddr_in sin = {
		.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK)
	};
	struct peer *p;
	pthread_t t;
	int lfd, fd, one = 1;

	lfd = socket(AF_INET, SOCK_STREAM, 0);
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(lfd, (const void *)&sin, sizeof(sin)) != 0 ||
	    listen(lfd, 64) != 0)
		err(1, "listen");
	(void)printf("ready\n");
	(void)fflush(stdout);
	while ((fd = accept(lfd, NULL, NULL)) != -1) {
		p = xcalloc(1, sizeof(*p));
		p->fd = fd;
		p->seed = seed++;
		if (pthread_create(&t, NULL, answer, p) != 0)
			errx(1, "pthread_create");
		(void)pthread_detach(t);
	}
	return 0;
}

int
main(int argc, char **argv)
{

	(void)signal(SIGPIPE, SIG_IGN);
	if (argc == 7 && strcmp(argv[1], "client") == 0) {
		ctx = tls_init(argv[2], false);
		return client(argv[3], (unsigned int)atoi(argv[4]),
		    atoi(argv[5]), argv[6]);
	}
	if (argc == 5 && strcmp(argv[1], "server") == 0) {
		ctx = tls_init(argv[2], true);
		return server(atoi(argv[3]), (unsigned int)atoi(argv[4]));
	}
	(void)fprintf(stderr, "usage: see the source\n");
	return 2;
}
