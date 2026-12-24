/*
 * The origin side of a cache.
 *
 * A cache holds a session, which it renews, and grants on files and
 * directories.  While a session is valid and a grant is not withdrawn, the
 * cache may answer from what it has without asking.  Here each grant is a
 * delegation (F_SETDELEG, Linux 6.19) on an open descriptor.  The kernel
 * tells us before it lets anybody, over NFS or locally, change the file, and
 * holds the change until we give the delegation back.  We do that when every
 * cache that holds the grant has acknowledged, or its session has run out.
 *
 * Without F_SETDELEG there are no grants, and a cache asks each time.
 */
#include <sys/queue.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "zsod.h"

#ifndef F_LINUX_SPECIFIC_BASE
#define	F_LINUX_SPECIFIC_BASE	1024
#endif
#ifndef F_SETDELEG
#define	F_GETDELEG		(F_LINUX_SPECIFIC_BASE + 15)
#define	F_SETDELEG		(F_LINUX_SPECIFIC_BASE + 16)
struct delegation {
	uint32_t	d_flags;
	uint16_t	d_type;
	uint16_t	__pad;
};
#endif

#define	NBUCKET		65536
#define	ACK_MS		5000	/* how long a cache may take to acknowledge */
#define	QUIET_MS	1000	/* no new grant so soon after a break */
#define	INVAL_BATCH	1000
#define	LIST_BYTES	(200 * 1024)

struct holder {
	struct session		*s;
	bool			owes;	/* told, not acknowledged */
	SLIST_ENTRY(holder)	link;
};

struct grant {
	uint64_t		id;
	uint64_t		object;
	uint64_t		gen;
	int			fd;
	int			refs;	/* threads that use fd */
	int			owed;	/* acknowledgements missing */
	bool			ready;
	bool			broken;
	SLIST_HEAD(, holder)	holders;
	TAILQ_ENTRY(grant)	all;	/* oldest first */
	LIST_ENTRY(grant)	hash;	/* only while not broken */
};

struct notice {
	struct grant		*g;
	STAILQ_ENTRY(notice)	link;
};

struct session {
	char			id[ZSO_IDHEX];
	int64_t			expiry;
	bool			doomed;	/* can not be renewed any more */
	bool			events;	/* has its event connection */
	int			refs;
	pthread_cond_t		cv;
	STAILQ_HEAD(, notice)	notices;
	LIST_ENTRY(session)	link;
};

/* One lock for everything below. */
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static TAILQ_HEAD(, grant) grants = TAILQ_HEAD_INITIALIZER(grants);
static LIST_HEAD(, grant) byobject[NBUCKET];
static LIST_HEAD(, session) sessions = LIST_HEAD_INITIALIZER(sessions);
static int64_t quiet[NBUCKET];
static uint64_t next_grant = 1;
static struct grant **byfd;		/* max_fd of them */
static int max_fd;
static int ngrants;
static bool have_deleg = true;
static int sig_break;

static unsigned int
bucket(uint64_t object)
{

	return (unsigned int)(object * 0x9e3779b97f4a7c15ULL >> 48) % NBUCKET;
}

static int
set_deleg(int fd, int type)
{
	struct delegation d = { .d_type = (uint16_t)type };

#ifdef ZSO_TEST_HOOKS
	/* Claim to have delegations, and never hear of a change. */
	const char *hook = getenv("ZSO_BREAK");

	if (hook != NULL && strcmp(hook, "noinval") == 0)
		return 0;
	/* Linux before 6.19. */
	if (hook != NULL && strcmp(hook, "nodeleg") == 0)
		return EINVAL;
#endif
	return fcntl(fd, F_SETDELEG, &d) == 0 ? 0 : errno;
}

static void
grant_free(struct grant *g)
{
	struct holder *h;

	if (!g->broken || g->owed != 0 || g->refs != 0)
		return;
	TAILQ_REMOVE(&grants, g, all);
	ngrants--;
	while ((h = SLIST_FIRST(&g->holders)) != NULL) {
		SLIST_REMOVE_HEAD(&g->holders, link);
		free(h);
	}
	byfd[g->fd] = NULL;
	/* This lets the writer go on. */
	(void)set_deleg(g->fd, F_UNLCK);
	(void)close(g->fd);
	free(g);
}

static void
grant_break(struct grant *g)
{
	struct holder *h;
	struct notice *n;

	if (g->broken)
		return;
	g->broken = true;
	LIST_REMOVE(g, hash);
	quiet[bucket(g->object)] = now_ms() + QUIET_MS;
	SLIST_FOREACH(h, &g->holders, link) {
		h->owes = true;
		g->owed++;
		n = xcalloc(1, sizeof(*n));
		n->g = g;
		STAILQ_INSERT_TAIL(&h->s->notices, n, link);
		(void)pthread_cond_signal(&h->s->cv);
	}
	grant_free(g);
}

static struct grant *
grant_find(uint64_t object, uint64_t gen)
{
	struct grant *g;

	LIST_FOREACH(g, &byobject[bucket(object)], hash)
		if (g->object == object && g->gen == gen && g->ready)
			return g;
	return NULL;
}

static struct holder *
holder_find(const struct grant *g, const struct session *s)
{
	struct holder *h;

	SLIST_FOREACH(h, &g->holders, link)
		if (h->s == s)
			return h;
	return NULL;
}

static void
grant_ack(struct grant *g, const struct session *s)
{
	struct holder *h = holder_find(g, s);

	if (h == NULL || !h->owes)
		return;
	h->owes = false;
	g->owed--;
	grant_free(g);
}

/*
 * Take a delegation on fd.  Called with the lock held and returns with it;
 * the lock is released while the version is read.  This also takes over the
 * descriptor, and closes it if there is no grant.
 */
static struct grant *
grant_new(int fd, const struct zso_ver *v)
{
	struct grant *g;
	struct zso_ver now;
	bool ok;

	if (!have_deleg || fd >= max_fd ||
	    quiet[bucket(v->object)] > now_ms()) {
		(void)close(fd);
		return NULL;
	}
	if (ngrants >= max_grants) {
		if ((g = TAILQ_FIRST(&grants)) != NULL)
			grant_break(g);
		(void)close(fd);
		return NULL;
	}
	g = xcalloc(1, sizeof(*g));
	g->fd = fd;
	g->id = next_grant++;
	g->object = v->object;
	g->gen = v->gen;
	g->refs = 1;
	SLIST_INIT(&g->holders);
	if (fcntl(fd, F_SETSIG, sig_break) != 0 ||
	    set_deleg(fd, F_RDLCK) != 0) {
		(void)close(fd);
		free(g);
		return NULL;
	}
	byfd[fd] = g;
	TAILQ_INSERT_TAIL(&grants, g, all);
	LIST_INSERT_HEAD(&byobject[bucket(g->object)], g, hash);
	ngrants++;

	(void)pthread_mutex_unlock(&mtx);
	/* A rollback that began before the delegation is in the flags. */
	ok = ioctl(fd, ZSO_IOC_GETCHANGE, &now) == 0 &&
	    (now.flags & ZSO_VER_FROZEN) == 0;
	(void)pthread_mutex_lock(&mtx);
	g->refs--;
	if (ok && !g->broken) {
		g->ready = true;
		return g;
	}
	if (g->broken)
		grant_free(g);
	else
		grant_break(g);
	return NULL;
}

static void
grant_hold(struct grant *g, struct session *s)
{
	struct holder *h;

	if (holder_find(g, s) != NULL)
		return;
	h = xcalloc(1, sizeof(*h));
	h->s = s;
	SLIST_INSERT_HEAD(&g->holders, h, link);
}

/*
 * The grant this session holds on the object, or 0.  If it is the same
 * before and after some reads, nothing changed between them.
 */
static uint64_t
covered(const struct session *s, uint64_t object, uint64_t gen)
{
	struct grant *g;
	uint64_t id = 0;

	(void)pthread_mutex_lock(&mtx);
	if ((g = grant_find(object, gen)) != NULL &&
	    holder_find(g, s) != NULL)
		id = g->id;
	(void)pthread_mutex_unlock(&mtx);
	return id;
}

/*
 * Sessions.
 */
static void
session_rele(struct session *s)
{

	if (--s->refs != 0)
		return;
	(void)pthread_cond_destroy(&s->cv);
	free(s);
}

static struct session *
session_find(const char *id)
{
	struct session *s;

	LIST_FOREACH(s, &sessions, link)
		if (strcmp(s->id, id) == 0)
			return s;
	return NULL;
}

/* The cache can not use its grants any more, so it need not be asked. */
static void
session_kill(struct session *s)
{
	struct grant *g, *next;
	struct holder *h;
	struct notice *n;

	LIST_REMOVE(s, link);
	s->doomed = true;
	s->expiry = 0;
	while ((n = STAILQ_FIRST(&s->notices)) != NULL) {
		STAILQ_REMOVE_HEAD(&s->notices, link);
		free(n);
	}
	for (g = TAILQ_FIRST(&grants); g != NULL; g = next) {
		next = TAILQ_NEXT(g, all);
		if ((h = holder_find(g, s)) == NULL)
			continue;
		if (h->owes)
			g->owed--;
		SLIST_REMOVE(&g->holders, h, holder, link);
		free(h);
		grant_free(g);
	}
	(void)pthread_cond_broadcast(&s->cv);
	session_rele(s);
}

static void *
expire_main(void *arg)
{
	struct session *s, *next;
	int64_t now;

	(void)arg;
	for (;;) {
		(void)usleep(100000);
		(void)pthread_mutex_lock(&mtx);
		now = now_ms();
		for (s = LIST_FIRST(&sessions); s != NULL; s = next) {
			next = LIST_NEXT(s, link);
			if (s->expiry < now)
				session_kill(s);
		}
		(void)pthread_mutex_unlock(&mtx);
	}
	return NULL;
}

/* The queue of signals was full, so look at all grants. */
static void
break_scan(void)
{
	struct grant *g, *next;
	struct delegation d;

	for (g = TAILQ_FIRST(&grants); g != NULL; g = next) {
		next = TAILQ_NEXT(g, all);
		memset(&d, 0, sizeof(d));
		if (fcntl(g->fd, F_GETDELEG, &d) != 0 || d.d_type != F_RDLCK)
			grant_break(g);
	}
}

static void
start_thread(void *(*func)(void *))
{
	pthread_t t;

	if (pthread_create(&t, NULL, func, NULL) != 0)
		errx(1, "pthread_create");
	(void)pthread_detach(t);
}

/* Stop in order: take all grants back, and leave when they are. */
static void *
stop_main(void *arg)
{
	struct grant *g, *next;
	bool empty = false;

	(void)arg;
	(void)pthread_mutex_lock(&mtx);
	have_deleg = false;
	for (g = TAILQ_FIRST(&grants); g != NULL; g = next) {
		next = TAILQ_NEXT(g, all);
		grant_break(g);
	}
	(void)pthread_mutex_unlock(&mtx);
	/* expire_main() sees to the caches that do not answer. */
	while (!empty) {
		(void)usleep(20000);
		(void)pthread_mutex_lock(&mtx);
		empty = TAILQ_EMPTY(&grants);
		(void)pthread_mutex_unlock(&mtx);
	}
	guard_end();
	_exit(0);
}

/* The kernel wants a delegation back, and tells us which descriptor. */
static void *
break_main(void *arg)
{
	struct grant *g;
	siginfo_t si;
	sigset_t set;
	int sig;

	(void)arg;
	(void)sigemptyset(&set);
	(void)sigaddset(&set, sig_break);
	(void)sigaddset(&set, SIGIO);
	(void)sigaddset(&set, SIGTERM);
	(void)sigaddset(&set, SIGINT);
	for (;;) {
		if ((sig = sigwaitinfo(&set, &si)) == -1)
			continue;
		if (sig == SIGTERM || sig == SIGINT) {
			start_thread(stop_main);
			continue;
		}
		(void)pthread_mutex_lock(&mtx);
		if (sig == SIGIO)
			break_scan();
		else if (si.si_fd >= 0 && si.si_fd < max_fd &&
		    (g = byfd[si.si_fd]) != NULL)
			grant_break(g);
		(void)pthread_mutex_unlock(&mtx);
	}
	return NULL;
}

static void
check_break_time(void)
{
	long long sec = 0;
	FILE *fp;

	if ((fp = fopen("/proc/sys/fs/lease-break-time", "r")) == NULL ||
	    fscanf(fp, "%lld", &sec) != 1)
		err(1, "lease-break-time");
	(void)fclose(fp);
	/* 0 means that the kernel waits for ever. */
	if (sec != 0 && sec * 1000 < lease_ms + ZSO_MARGIN_MS + ACK_MS + 1000)
		errx(1, "fs.lease-break-time is %lld s, too short for a lease "
		    "of %lld s: the kernel would let a writer go on while a "
		    "cache still answers", sec, (long long)lease_ms / 1000);
}

void
origin_init(void)
{
	struct delegation d = { .d_type = 0 };
	struct zso_ver v;
	sigset_t set;
	int i;

	for (i = 0; i < NBUCKET; i++)
		LIST_INIT(&byobject[i]);
	max_fd = (int)sysconf(_SC_OPEN_MAX);
	if (max_fd < 0 || max_fd > 1 << 21)
		max_fd = 1 << 21;
	byfd = xcalloc((size_t)max_fd, sizeof(*byfd));
	if (ioctl(rootfd, ZSO_IOC_ENABLECHANGE) != 0)
		err(1, "this needs a ZFS with ZFS_IOC_ENABLECHANGE");
	if (ioctl(rootfd, ZSO_IOC_GETCHANGE, &v) != 0)
		err(1, "ZFS_IOC_GETCHANGE");
	check_break_time();
	guard_start();
	if (max_grants == 0 || (fcntl(rootfd, F_GETDELEG, &d) != 0)) {
		have_deleg = false;
		(void)printf("zsod: no delegations, caches will ask for "
		    "each operation\n");
	}
	sig_break = SIGRTMIN + 1;
	(void)sigemptyset(&set);
	(void)sigaddset(&set, sig_break);
	(void)sigaddset(&set, SIGIO);
	(void)sigaddset(&set, SIGTERM);
	(void)sigaddset(&set, SIGINT);
	/* Inherited by all threads; only break_main() takes them. */
	(void)pthread_sigmask(SIG_BLOCK, &set, NULL);
	start_thread(break_main);
	start_thread(expire_main);
}

/*
 * Operations.
 */
static int
op_session(struct client *cl, struct buf *in, struct buf *out)
{
	struct session *s;
	struct stat st;
	struct fh fh;
	pthread_condattr_t attr;
	int error;

	if (get_u32(in) != ZSO_PROTO || !get_done(in))
		return EPROTO;
	if (cl->session != NULL)
		return EINVAL;
	if ((error = fh_get(rootfd, &fh)) != 0)
		return error;
	if (fstat(rootfd, &st) != 0)
		return errno;
	s = xcalloc(1, sizeof(*s));
	id_new(s->id);
	(void)pthread_condattr_init(&attr);
	(void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	(void)pthread_cond_init(&s->cv, &attr);
	STAILQ_INIT(&s->notices);
	s->refs = 2;	/* the list and this connection */
	(void)pthread_mutex_lock(&mtx);
	s->expiry = now_ms() + lease_ms + ZSO_MARGIN_MS;
	LIST_INSERT_HEAD(&sessions, s, link);
	(void)pthread_mutex_unlock(&mtx);
	cl->session = s;
	put_str(out, s->id);
	put_u64(out, (uint64_t)lease_ms);
	put_fh(out, &fh);
	return 0;
}

static int
op_join(struct client *cl, struct buf *in)
{
	struct session *s;
	char id[ZSO_IDHEX];

	if (!get_str(in, id, sizeof(id)) || !get_done(in))
		return EPROTO;
	if (cl->session != NULL)
		return EINVAL;
	(void)pthread_mutex_lock(&mtx);
	if ((s = session_find(id)) != NULL) {
		s->refs++;
		cl->session = s;
	}
	(void)pthread_mutex_unlock(&mtx);
	return s != NULL ? 0 : ESTALE;
}

static int
op_renew(struct client *cl)
{
	struct session *s = cl->session;
	int error = 0;

	(void)pthread_mutex_lock(&mtx);
	if (s->doomed || s->expiry < now_ms())
		error = ESTALE;
	else
		s->expiry = now_ms() + lease_ms + ZSO_MARGIN_MS;
	(void)pthread_mutex_unlock(&mtx);
	return error;
}

/* Called with the lock.  Moves notices to an array and to a message. */
static int
take_notices(struct session *s, struct grant **told, struct buf *msg)
{
	struct notice *n;
	int count = 0;

	buf_reset(msg);
	while (count < INVAL_BATCH &&
	    (n = STAILQ_FIRST(&s->notices)) != NULL) {
		STAILQ_REMOVE_HEAD(&s->notices, link);
		put_u64(msg, n->g->id);
		put_u64(msg, n->g->object);
		put_u64(msg, n->g->gen);
		told[count++] = n->g;
		free(n);
	}
	return count;
}

/*
 * The event connection: we send, the cache answers.  If it does not, the
 * session is not renewed any more, and expire_main() ends it.
 */
static int
op_events(struct client *cl)
{
	struct session *s = cl->session;
	struct grant *told[INVAL_BATCH];
	struct buf msg, ack;
	struct timespec ts;
	uint32_t word;
	int i, n;

	buf_init(&msg);
	buf_init(&ack);
	conn_timeout(cl->conn, ACK_MS);
	if (conn_send(cl->conn, 0, &msg) != 0)
		goto out;
	(void)pthread_mutex_lock(&mtx);
	s->events = true;
	while (!s->doomed) {
		if (STAILQ_EMPTY(&s->notices)) {
			(void)clock_gettime(CLOCK_MONOTONIC, &ts);
			ts.tv_sec += lease_ms / 3000 + 1;
			(void)pthread_cond_timedwait(&s->cv, &mtx, &ts);
			if (s->doomed)
				break;
		}
		/* An empty one tells both sides that the way is open. */
		n = take_notices(s, told, &msg);
		(void)pthread_mutex_unlock(&mtx);
		if (conn_send(cl->conn, OP_INVAL, &msg) != 0 ||
		    conn_recv(cl->conn, &word, &ack) != 0 ||
		    word != OP_INVAL) {
			(void)pthread_mutex_lock(&mtx);
			s->doomed = true;
			break;
		}
		(void)pthread_mutex_lock(&mtx);
		/*
		 * A grant stays as long as it waits for us, unless the
		 * session was killed.
		 */
		for (i = 0; s->expiry != 0 && i < n; i++)
			grant_ack(told[i], s);
	}
	s->events = false;
	(void)pthread_mutex_unlock(&mtx);
out:
	buf_free(&msg);
	buf_free(&ack);
	return -1;
}

static bool
has_acl(int fd)
{

	return fgetxattr(fd, "system.posix_acl_access", NULL, 0) > 0 ||
	    fgetxattr(fd, "system.nfs4_acl", NULL, 0) > 0;
}

/* Give the session a grant, if possible, and return its id or 0. */
static uint64_t
grant_get(struct session *s, int pfd, const struct zso_ver *v)
{
	struct grant *g;
	uint64_t id = 0;
	int fd;

	(void)pthread_mutex_lock(&mtx);
	/* Without the event connection we could not take it back. */
	if (s->doomed || !s->events)
		goto out;
	if ((g = grant_find(v->object, v->gen)) == NULL) {
		fd = fd_reopen(pfd, O_RDONLY | O_NOATIME | O_NONBLOCK);
		if (fd != -1)
			g = grant_new(fd, v);
	}
	/* The session may have ended while grant_new() let the lock go. */
	if (g != NULL && !s->doomed) {
		grant_hold(g, s);
		id = g->id;
	}
out:
	(void)pthread_mutex_unlock(&mtx);
	return id;
}

/*
 * Describe an object: attributes, version and grant.  The cache checks
 * permissions with the mode, so where an ACL decides, only the owner's part
 * of the mode is given.
 */
static int
describe(struct session *s, int pfd, struct stat *st, struct buf *out)
{
	struct zso_ver v;
	uint64_t id = 0;
	int fd = -1, error = 0;

	memset(&v, 0, sizeof(v));
	if (S_ISREG(st->st_mode) || S_ISDIR(st->st_mode)) {
		fd = fd_reopen(pfd, O_RDONLY | O_NOATIME | O_NONBLOCK);
		if (fd == -1)
			return errno == EWOULDBLOCK ? EBUSY : errno;
		if (ioctl(fd, ZSO_IOC_GETCHANGE, &v) != 0) {
			error = errno;
			goto out;
		}
		id = grant_get(s, pfd, &v);
		/*
		 * From here on nothing changes unless the grant is broken,
		 * and then the cache is told to forget what we say now.
		 */
		if (fstat(fd, st) != 0 ||
		    ioctl(fd, ZSO_IOC_GETCHANGE, &v) != 0) {
			error = errno;
			goto out;
		}
		if (has_acl(fd))
			st->st_mode &= ~(mode_t)077;
	}
	put_attr(out, st);
	put_ver(out, &v);
	put_u64(out, id);
out:
	if (fd != -1)
		(void)close(fd);
	return error;
}

static int
op_getattr(struct client *cl, struct buf *in, struct buf *out)
{
	struct stat st;
	struct fh fh;
	int fd, error;

	if (!get_fh(in, &fh) || !get_done(in))
		return EPROTO;
	if ((error = fh_open(&fh, &st, &fd)) != 0)
		return error;
	error = describe(cl->session, fd, &st, out);
	(void)close(fd);
	return error;
}

static int
object_of(int fd, struct zso_ver *v)
{
	int nfd, error = 0;

	nfd = fd_reopen(fd, O_RDONLY | O_NOATIME | O_DIRECTORY);
	if (nfd == -1)
		return errno;
	if (ioctl(nfd, ZSO_IOC_GETCHANGE, v) != 0)
		error = errno;
	(void)close(nfd);
	return error;
}

static int
describe_child(struct client *cl, int dfd, const char *name, struct buf *out)
{
	char target[PATH_MAX];
	struct stat st, dst;
	struct fh fh;
	ssize_t n = 0;
	int fd, error;

	target[0] = '\0';
	fd = openat(dfd, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
	if (fd == -1) {
		if (errno != ENOENT)
			return errno;
		put_u8(out, 0);
		return 0;
	}
	error = fstat(fd, &st) != 0 || fstat(dfd, &dst) != 0 ? errno :
	    st.st_dev != dst.st_dev ? EREMOTE : fh_get(fd, &fh);
	if (error == 0 && S_ISLNK(st.st_mode) &&
	    (n = readlinkat(fd, "", target, sizeof(target))) == -1)
		error = errno;
	if (error == 0) {
		put_u8(out, 1);
		put_fh(out, &fh);
		put_data(out, target, (size_t)n);
		error = describe(cl->session, fd, &st, out);
	}
	(void)close(fd);
	return error;
}

static int
op_lookup(struct client *cl, struct buf *in, struct buf *out)
{
	char name[ZSO_NAMEMAX + 1];
	struct zso_ver v;
	struct stat st;
	struct fh fh;
	uint64_t id;
	int fd, error;

	if (!get_fh(in, &fh) || !get_str(in, name, sizeof(name)) ||
	    !get_done(in))
		return EPROTO;
	if (!name_ok(name))
		return EINVAL;
	if ((error = fh_open(&fh, &st, &fd)) != 0)
		return error;
	if (!S_ISDIR(st.st_mode))
		error = ENOTDIR;
	else if ((error = object_of(fd, &v)) == 0) {
		id = covered(cl->session, v.object, v.gen);
		if (strcmp(name, ".zfs") == 0)
			put_u8(out, 0);
		else
			error = describe_child(cl, fd, name, out);
		if (error == 0)
			put_u64(out, id == covered(cl->session, v.object,
			    v.gen) ? id : 0);
	}
	(void)close(fd);
	return error;
}

struct linux_dirent64 {
	uint64_t	d_ino;
	int64_t		d_off;
	unsigned short	d_reclen;
	unsigned char	d_type;
	char		d_name[];
};

/* One part of a directory, from the position that the last part ended at. */
static int
op_list(struct client *cl, struct buf *in, struct buf *out)
{
	_Alignas(struct linux_dirent64) char ents[32768];
	const struct linux_dirent64 *d;
	struct zso_ver v;
	struct stat st;
	struct fh fh;
	uint64_t pos, id;
	long n = 1, off;
	int fd, dfd, error;

	if (!get_fh(in, &fh))
		return EPROTO;
	pos = get_u64(in);
	if (!get_done(in))
		return EPROTO;
	if ((error = fh_open(&fh, &st, &fd)) != 0)
		return error;
	dfd = fd_reopen(fd, O_RDONLY | O_NOATIME | O_DIRECTORY);
	error = dfd == -1 ? errno : 0;
	(void)close(fd);
	if (error != 0)
		return error;
	if (ioctl(dfd, ZSO_IOC_GETCHANGE, &v) != 0 ||
	    lseek(dfd, (off_t)pos, SEEK_SET) == -1) {
		error = errno;
		(void)close(dfd);
		return error;
	}
	id = covered(cl->session, v.object, v.gen);
	while (out->len < LIST_BYTES &&
	    (n = syscall(SYS_getdents64, dfd, ents, sizeof(ents))) > 0) {
		for (off = 0; off < n; off += d->d_reclen) {
			d = (const void *)(ents + off);
			pos = (uint64_t)d->d_off;
			if (!name_ok(d->d_name) ||
			    strcmp(d->d_name, ".zfs") == 0)
				continue;
			put_u8(out, 1);
			put_str(out, d->d_name);
			put_u64(out, d->d_ino);
			put_u8(out, d->d_type);
		}
	}
	error = n == -1 ? errno : 0;
	put_u8(out, 0);
	put_u8(out, n == 0);
	put_u64(out, pos);
	put_u64(out, id == covered(cl->session, v.object, v.gen) ? id : 0);
	(void)close(dfd);
	return error;
}

static bool
ver_equal_now(const struct zso_ver *a, const struct zso_ver *b)
{

	return a->ds_epoch == b->ds_epoch && a->seq == b->seq &&
	    a->gen == b->gen &&
	    ((a->flags | b->flags) & ZSO_VER_FROZEN) == 0;
}

/*
 * Read, and tell the version that the data belongs to.  If the file keeps
 * changing, the data is still what a read() returns, but it has no version.
 */
static int
read_versioned(int fd, off_t off, size_t len, struct zso_ver *v,
    struct buf *out)
{
	struct zso_ver after;
	struct stat st;
	uint8_t *data = xmalloc(len);
	ssize_t n = 0;
	int try, error = 0;

	for (try = 0; try < 3; try++) {
		if ((n = pread(fd, data, len, off)) == -1 ||
		    fstat(fd, &st) != 0 ||
		    ioctl(fd, ZSO_IOC_GETCHANGE, &after) != 0) {
			error = errno;
			break;
		}
		if (ver_equal_now(v, &after))
			break;
		*v = after;
	}
	if (error == 0) {
		put_u8(out, try == 3 ? 2 : 1);
		put_ver(out, v);
		put_u64(out, (uint64_t)st.st_size);
		put_data(out, data, (size_t)n);
	}
	free(data);
	return error;
}

static int
op_readver(struct buf *in, struct buf *out)
{
	struct zso_ver have, v;
	struct stat st;
	struct fh fh;
	uint64_t off;
	uint32_t len;
	bool has;
	int fd, pfd, error;

	if (!get_fh(in, &fh))
		return EPROTO;
	off = get_u64(in);
	len = get_u32(in);
	has = get_u8(in) != 0;
	get_ver(in, &have);
	if (!get_done(in) || len > ZSO_CHUNK || off > (uint64_t)INT64_MAX - len)
		return EPROTO;
	if ((error = fh_open(&fh, &st, &pfd)) != 0)
		return error;
	if (!S_ISREG(st.st_mode)) {
		(void)close(pfd);
		return S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
	}
	fd = fd_reopen(pfd, O_RDONLY | O_NOATIME);
	error = fd == -1 ? errno : 0;
	(void)close(pfd);
	if (error != 0)
		return error;
	if (ioctl(fd, ZSO_IOC_GETCHANGE, &v) != 0)
		error = errno;
	else if (has && ver_same(&have, &v) && fstat(fd, &st) == 0) {
		put_u8(out, 0);
		put_ver(out, &v);
		put_u64(out, (uint64_t)st.st_size);
	} else
		error = read_versioned(fd, (off_t)off, len, &v, out);
	(void)close(fd);
	return error;
}

static int
op_statfs(struct buf *out)
{
	struct statvfs sv;

	if (fstatvfs(rootfd, &sv) != 0)
		return errno;
	put_u64(out, sv.f_frsize);
	put_u64(out, sv.f_blocks);
	put_u64(out, sv.f_bfree);
	put_u64(out, sv.f_bavail);
	put_u64(out, sv.f_files);
	put_u64(out, sv.f_ffree);
	return 0;
}

int
origin_op(struct client *cl, uint32_t op, struct buf *in, struct buf *out)
{

	if (op == OP_SESSION)
		return op_session(cl, in, out);
	if (op == OP_HELLO)
		return op_join(cl, in);
	if (cl->session == NULL)
		return EPROTO;
	switch (op) {
	case OP_RENEW:
		return op_renew(cl);
	case OP_EVENTS:
		return op_events(cl);
	case OP_LOOKUP:
		return op_lookup(cl, in, out);
	case OP_GETATTR:
		return op_getattr(cl, in, out);
	case OP_LIST:
		return op_list(cl, in, out);
	case OP_READVER:
		return op_readver(in, out);
	case OP_STATFS:
		return op_statfs(out);
	default:
		return EOPNOTSUPP;
	}
}

void
origin_close(struct client *cl)
{

	if (cl->session == NULL)
		return;
	(void)pthread_mutex_lock(&mtx);
	session_rele(cl->session);
	(void)pthread_mutex_unlock(&mtx);
}
