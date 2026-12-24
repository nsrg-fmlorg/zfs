/*
 * zsod - serve a directory to zcachefs (as origin) or zscalefs (as member).
 */
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>

#include <err.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "zsod.h"

#define	MAXCONN		1024
#define	HANDSHAKE_MS	10000

int rootfd = -1;
int64_t lease_ms = 30000;
int max_grants = 100000;

static bool member;
static SSL_CTX *ctx;
static dev_t rootdev;
static pthread_mutex_t conn_mtx = PTHREAD_MUTEX_INITIALIZER;
static int nconn;

/*
 * File handles.  They come back from the other side, so the size is checked
 * and the kernel checks the rest.
 */
int
fh_get(int fd, struct fh *fh)
{
	int mnt;

	fh->h.handle_bytes = ZSO_HANDLEMAX;
	return name_to_handle_at(fd, "", &fh->h, &mnt, AT_EMPTY_PATH) == 0 ?
	    0 : errno;
}

void
put_fh(struct buf *b, const struct fh *fh)
{

	put_u32(b, (uint32_t)fh->h.handle_type);
	put_data(b, fh->h.f_handle, fh->h.handle_bytes);
}

bool
get_fh(struct buf *b, struct fh *fh)
{
	const void *p;
	size_t n;

	memset(fh, 0, sizeof(*fh));
	fh->h.handle_type = (int)get_u32(b);
	if ((p = get_data(b, &n, ZSO_HANDLEMAX)) == NULL)
		return false;
	fh->h.handle_bytes = (unsigned int)n;
	memcpy(fh->h.f_handle, p, n);
	return true;
}

/* Open the file that an O_PATH descriptor stands for. */
int
fd_reopen(int fd, int flags)
{
	char path[64];

	(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	return open(path, flags | O_CLOEXEC);
}

/* The descriptor is an O_PATH one, so that no device or fifo is opened. */
int
fh_open(const struct fh *fh, struct stat *st, int *fdp)
{
	struct fh copy = *fh;
	int fd, error;

	fd = open_by_handle_at(rootfd, &copy.h, O_PATH | O_NOFOLLOW |
	    O_CLOEXEC);
	if (fd == -1)
		return errno;
	if (fstat(fd, st) != 0) {
		error = errno;
		(void)close(fd);
		return error;
	}
	if (st->st_dev != rootdev) {
		(void)close(fd);
		return ESTALE;
	}
	*fdp = fd;
	return 0;
}

static int
serve_op(struct client *cl, uint32_t op, struct buf *in, struct buf *out)
{

	return member ? member_op(cl, op, in, out) :
	    origin_op(cl, op, in, out);
}

static void
serve(struct client *cl)
{
	struct buf in, out;
	uint32_t op;
	int error;

	buf_init(&in);
	buf_init(&out);
	/* An idle connection of a pool may stay. */
	conn_timeout(cl->conn, 0);
	while (conn_recv(cl->conn, &op, &in) == 0) {
		buf_reset(&out);
		error = serve_op(cl, op, &in, &out);
		if (error == -1)
			break;
		if (error != 0)
			buf_reset(&out);
		if (conn_send(cl->conn, (uint32_t)error, &out) != 0)
			break;
	}
	buf_free(&in);
	buf_free(&out);
}

static void *
conn_main(void *arg)
{
	struct client cl = { .conn = NULL };
	int fd = (int)(intptr_t)arg;

	cl.conn = conn_accept(ctx, fd, HANDSHAKE_MS);
	if (cl.conn != NULL) {
		serve(&cl);
		if (member)
			member_close(&cl);
		else
			origin_close(&cl);
		conn_free(cl.conn);
	}
	(void)pthread_mutex_lock(&conn_mtx);
	nconn--;
	(void)pthread_mutex_unlock(&conn_mtx);
	return NULL;
}

static bool
conn_admit(void)
{
	bool ok;

	(void)pthread_mutex_lock(&conn_mtx);
	if ((ok = nconn < MAXCONN))
		nconn++;
	(void)pthread_mutex_unlock(&conn_mtx);
	return ok;
}

static int
listen_on(const char *addr)
{
	struct addrinfo hints = {
		.ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE
	}, *res;
	char host[256], *port;
	int fd, error, one = 1;

	if ((size_t)snprintf(host, sizeof(host), "%s", addr) >= sizeof(host))
		errx(1, "%s: too long", addr);
	if ((port = strrchr(host, ':')) != NULL)
		*port++ = '\0';
	error = getaddrinfo(host, port != NULL ? port : ZSO_PORT, &hints,
	    &res);
	if (error != 0)
		errx(1, "%s: %s", addr, gai_strerror(error));
	fd = socket(res->ai_family, res->ai_socktype | SOCK_CLOEXEC, 0);
	if (fd == -1)
		err(1, "socket");
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, res->ai_addr, res->ai_addrlen) != 0 ||
	    listen(fd, 128) != 0)
		err(1, "%s", addr);
	freeaddrinfo(res);
	return fd;
}

static void
accept_loop(int lfd)
{
	pthread_attr_t attr;
	pthread_t t;
	int fd;

	(void)pthread_attr_init(&attr);
	(void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	for (;;) {
		fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
		if (fd == -1) {
			if (errno != EINTR && errno != ECONNABORTED)
				(void)usleep(100000);
			continue;
		}
		if (!conn_admit()) {
			(void)close(fd);
			continue;
		}
		if (pthread_create(&t, &attr, conn_main,
		    (void *)(intptr_t)fd) != 0) {
			(void)close(fd);
			(void)pthread_mutex_lock(&conn_mtx);
			nconn--;
			(void)pthread_mutex_unlock(&conn_mtx);
		}
	}
}

/* A grant costs one descriptor. */
static void
raise_nofile(void)
{
	struct rlimit rl;

	if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
		err(1, "getrlimit");
	rl.rlim_cur = rl.rlim_max;
	(void)setrlimit(RLIMIT_NOFILE, &rl);
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 &&
	    rl.rlim_cur < (rlim_t)max_grants + 4 * MAXCONN)
		max_grants = rl.rlim_cur > 5 * MAXCONN ?
		    (int)rl.rlim_cur - 4 * MAXCONN : 0;
}

static void
open_root(const char *path, bool wait)
{
	struct stat st;
	int64_t end = now_ms() + (wait ? lease_ms + 2 * ZSO_MARGIN_MS : 0);

	if (chdir(path) != 0)
		err(1, "%s", path);
	rootfd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (rootfd == -1 || fstat(rootfd, &st) != 0)
		err(1, "%s", path);
	rootdev = st.st_dev;
	/*
	 * Two servers would not know of the grants and locks of each other.
	 * An origin that was killed is waited for; see guard.c.
	 */
	while (flock(rootfd, LOCK_EX | LOCK_NB) != 0) {
		if (errno != EWOULDBLOCK || now_ms() > end)
			err(1, "%s: another zsod?", path);
		(void)usleep(100000);
	}
}

static void
usage(void)
{

	(void)fprintf(stderr,
	    "usage: zsod -k keyfile [-l addr[:port]] [-L lease-seconds] "
	    "[-g max-grants] directory\n"
	    "       zsod -m -k keyfile [-l addr[:port]] directory\n"
	    "       zsod -F cluster-id:index:name-members directory\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	const char *key = NULL, *addr = "127.0.0.1", *format = NULL;
	int ch, lfd;

	while ((ch = getopt(argc, argv, "F:g:k:L:l:m")) != -1) {
		switch (ch) {
		case 'F':
			format = optarg;
			break;
		case 'g':
			max_grants = atoi(optarg);
			break;
		case 'k':
			key = optarg;
			break;
		case 'L':
			lease_ms = atoll(optarg) * 1000;
			break;
		case 'l':
			addr = optarg;
			break;
		case 'm':
			member = true;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 1 || (key == NULL && format == NULL) || lease_ms <= 0 ||
	    max_grants < 0)
		usage();
	(void)signal(SIGPIPE, SIG_IGN);
	(void)umask(0);
	if (format != NULL) {
		open_root(argv[0], false);
		member_format(format);
		return 0;
	}
	/* The key may be a relative path, so before the chdir. */
	ctx = tls_init(key, true);
	open_root(argv[0], !member);
	raise_nofile();
	lfd = listen_on(addr);
	if (member)
		member_init();
	else
		origin_init();
	(void)printf("zsod: ready\n");
	(void)fflush(stdout);
	accept_loop(lfd);
	return 0;
}
