/*
 * zscalefs - show the members of a cluster as one file system.
 *
 * A name belongs to one member, which is found by a hash of the directory
 * and the name (see member.c).  When a member is down, what belongs to it
 * fails with EHOSTDOWN and everything else goes on.  In particular, a file is
 * never said not to exist because its member is down, and never made again on
 * another one, so an old copy can not come back later in place of a new one.
 *
 * The kernel caches nothing, so all clients see the same.
 */
#define	FUSE_USE_VERSION	314

#include <sys/file.h>
#include <sys/queue.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cluster.h"

#ifndef RENAME_NOREPLACE
#define	RENAME_NOREPLACE	(1 << 0)
#endif

#define	INFO_MS		5000	/* how long to believe the free space */
#define	SPREAD		10	/* percent points of free space */
#define	NBUCKET		1024

/* The place of a name. */
struct loc {
	char		dirid[ZSO_IDHEX];
	char		name[ZSO_NAMEMAX + 1];
	struct stat	dir;		/* of the directory; not for the root */
	bool		in_root;
};

/*
 * Writes that no fsync covered yet, for each file that is open.  A member
 * that was restarted may have lost them, and the fsync must tell.
 */
struct unsynced {
	uint32_t		member;
	struct mfh		fh;
	int			refs;
	pthread_mutex_t		mtx;
	bool			dirty;
	bool			lost;
	uint64_t		verifier;
	LIST_ENTRY(unsynced)	link;
};

struct file {
	struct unsynced	*u;
	bool		append;
};

struct name {
	char	*name;
	uint8_t	type;
};

struct listing {
	struct name	*names;
	size_t		n, cap;
	int		error;		/* some of it is missing */
};

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static LIST_HEAD(, unsynced) unsynced[NBUCKET];
static struct minfo infos[MEMBER_MAX];
static int64_t infos_time = INT64_MIN / 2;

/*
 * Paths.
 */
struct visit {
	const char	*avoid;		/* a dirid that must not be on the way */
	bool		seen;
};

static int
resolve(const char *path, struct loc *l, struct visit *v)
{
	struct ent *e;
	const char *p = path, *end;
	size_t n;
	int error = 0;

	memset(l, 0, sizeof(*l));
	(void)strcpy(l->dirid, MEMBER_ROOTID);
	l->in_root = true;
	e = xmalloc(sizeof(*e));
	for (;;) {
		p += strspn(p, "/");
		end = p + strcspn(p, "/");
		n = (size_t)(end - p);
		if (n > ZSO_NAMEMAX) {
			error = ENAMETOOLONG;
			break;
		}
		memcpy(l->name, p, n);
		l->name[n] = '\0';
		if (*end == '\0')
			break;
		if ((error = ent_raw(l->dirid, l->name, e)) != 0)
			break;
		if (e->kind != MK_DIR) {
			error = ENOTDIR;
			break;
		}
		(void)strcpy(l->dirid, e->dirid);
		l->dir = e->st;
		l->in_root = false;
		if (v != NULL && strcmp(v->avoid, e->dirid) == 0)
			v->seen = true;
		p = end;
	}
	free(e);
	return error;
}

/* A member's part of a directory; for the root also its owner and mode. */
static int
part_attr(int i, const char *dirid, struct stat *st, struct mfh *fh)
{
	struct buf in, out;
	const void *p;
	size_t n;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, dirid);
	if ((error = mcall(i, OP_MDIRTIME, &in, &out, true)) == 0) {
		get_attr(&out, st);
		memset(fh, 0, sizeof(*fh));
		fh->type = get_u32(&out);
		if ((p = get_data(&out, &n, sizeof(fh->data))) != NULL) {
			fh->len = (uint32_t)n;
			memcpy(fh->data, p, n);
		}
		if (!get_done(&out))
			error = EPROTO;
	}
	buf_free(&in);
	buf_free(&out);
	return error;
}

static bool
later(const struct timespec *a, const struct timespec *b)
{

	return a->tv_sec > b->tv_sec ||
	    (a->tv_sec == b->tv_sec && a->tv_nsec > b->tv_nsec);
}

/*
 * The time that a directory changed is the latest of its parts.  One that is
 * down is left out: nothing changes there.
 */
static void
dir_times(const char *dirid, struct stat *st)
{
	struct stat part;
	struct mfh fh;
	int i;

	for (i = 0; i < nname; i++) {
		if (part_attr(i, dirid, &part, &fh) != 0)
			continue;
		if (later(&part.st_mtim, &st->st_mtim))
			st->st_mtim = part.st_mtim;
		if (later(&part.st_ctim, &st->st_ctim))
			st->st_ctim = part.st_ctim;
	}
}

static int
root_attr(struct stat *st)
{
	struct mfh fh;
	int i, error = EHOSTDOWN;

	/* It is the same on all of them, so any that is up will do. */
	for (i = 0; i < nname && error != 0; i++)
		error = part_attr(i, MEMBER_ROOTID, st, &fh);
	return error;
}

static uint64_t
dir_ino(const char *dirid)
{
	uint64_t h = 14695981039346656037ULL;

	for (; *dirid != '\0'; dirid++)
		h = (h ^ (uint8_t)*dirid) * 1099511628211ULL;
	return h | 1ULL << 63;
}

/* What stat() shows. */
static void
show_attr(const struct ent *e, struct stat *st)
{

	*st = e->st;
	if (e->kind == MK_DIR) {
		dir_times(e->dirid, st);
		st->st_ino = dir_ino(e->dirid);
		st->st_size = 0;
	} else
		st->st_ino = e->st.st_ino | (uint64_t)(e->member + 1) << 48;
	/* For a directory, 1 says that the number of links is not kept. */
	st->st_nlink = 1;
}

static int
fs_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
	struct loc l;
	struct ent *e;
	int error;

	(void)fi;
	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	if (l.name[0] == '\0') {
		if ((error = root_attr(st)) != 0)
			return -error;
		dir_times(MEMBER_ROOTID, st);
		st->st_ino = dir_ino(MEMBER_ROOTID);
		st->st_nlink = 1;
		return 0;
	}
	e = xmalloc(sizeof(*e));
	if ((error = ent_get(l.dirid, l.name, e)) == 0)
		show_attr(e, st);
	free(e);
	return -error;
}

static int
fs_readlink(const char *path, char *buf, size_t size)
{
	struct loc l;
	struct ent *e;
	int error;

	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	e = xmalloc(sizeof(*e));
	if ((error = ent_get(l.dirid, l.name, e)) == 0) {
		if (e->kind != MK_FILE || !S_ISLNK(e->st.st_mode))
			error = EINVAL;
		else
			(void)snprintf(buf, size, "%s", e->target);
	}
	free(e);
	return -error;
}

/*
 * Files that are open.
 */
static unsigned int
bucket(const struct mfh *fh)
{
	unsigned int v = 2166136261U;
	uint32_t i;

	for (i = 0; i < fh->len; i++)
		v = (v ^ fh->data[i]) * 16777619U;
	return v % NBUCKET;
}

static struct unsynced *
unsynced_get(uint32_t member, const struct mfh *fh)
{
	struct unsynced *u;
	unsigned int i = bucket(fh);

	(void)pthread_mutex_lock(&mtx);
	LIST_FOREACH(u, &unsynced[i], link)
		if (u->member == member && memcmp(&u->fh, fh, sizeof(*fh)) == 0)
			break;
	if (u == NULL) {
		u = xcalloc(1, sizeof(*u));
		u->member = member;
		u->fh = *fh;
		(void)pthread_mutex_init(&u->mtx, NULL);
		LIST_INSERT_HEAD(&unsynced[i], u, link);
	}
	u->refs++;
	(void)pthread_mutex_unlock(&mtx);
	return u;
}

static void
unsynced_rele(struct unsynced *u)
{

	(void)pthread_mutex_lock(&mtx);
	if (--u->refs == 0) {
		LIST_REMOVE(u, link);
		(void)pthread_mutex_destroy(&u->mtx);
		free(u);
	}
	(void)pthread_mutex_unlock(&mtx);
}

static void
unsynced_wrote(struct unsynced *u, uint64_t verifier)
{

	(void)pthread_mutex_lock(&u->mtx);
	if (u->dirty && u->verifier != verifier)
		u->lost = true;
	u->dirty = true;
	u->verifier = verifier;
	(void)pthread_mutex_unlock(&u->mtx);
}

static int
set_attr(uint32_t member, const struct mfh *fh, uint32_t what, mode_t mode,
    uid_t uid, gid_t gid, off_t size, const struct timespec ts[2])
{
	static const struct timespec zero[2];
	struct buf in, out;
	struct stat st;
	int i, error;

	if (ts == NULL)
		ts = zero;
	buf_init(&in);
	buf_init(&out);
	put_mfh(&in, fh);
	put_u32(&in, what);
	put_u32(&in, mode & 07777);
	put_u32(&in, uid);
	put_u32(&in, gid);
	put_u64(&in, (uint64_t)size);
	for (i = 0; i < 2; i++) {
		put_u64(&in, (uint64_t)ts[i].tv_sec);
		put_u32(&in, (uint32_t)ts[i].tv_nsec);
	}
	if ((error = mcall((int)member, OP_MSETATTR, &in, &out, true)) == 0) {
		get_attr(&out, &st);
		if (!get_done(&out))
			error = EPROTO;
	}
	buf_free(&in);
	buf_free(&out);
	return error;
}

/* The root has its attributes on every member that has names. */
static int
root_set_attr(uint32_t what, mode_t mode, uid_t uid, gid_t gid,
    const struct timespec ts[2])
{
	struct minfo mi;
	struct stat st;
	struct mfh fh;
	int i, error;

	for (i = 0; i < nname; i++)
		if ((error = member_info(i, &mi)) != 0)
			return error;
	for (i = 0; i < nname; i++)
		if ((error = part_attr(i, MEMBER_ROOTID, &st, &fh)) != 0 ||
		    (error = set_attr((uint32_t)i, &fh, what, mode, uid, gid,
		    0, ts)) != 0)
			return error;
	return 0;
}

static int
path_set_attr(const char *path, uint32_t what, mode_t mode, uid_t uid,
    gid_t gid, off_t size, const struct timespec ts[2])
{
	struct loc l;
	struct ent *e;
	int error;

	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	if (l.name[0] == '\0')
		return (what & MS_SIZE) != 0 ? -EISDIR :
		    -root_set_attr(what, mode, uid, gid, ts);
	e = xmalloc(sizeof(*e));
	if ((error = ent_get(l.dirid, l.name, e)) == 0) {
		if ((what & MS_SIZE) != 0 && e->kind == MK_DIR)
			error = EISDIR;
		else
			error = set_attr(e->member, &e->fh, what, mode, uid,
			    gid, size, ts);
	}
	free(e);
	return -error;
}

static int
fs_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{

	(void)fi;
	return path_set_attr(path, MS_MODE, mode, 0, 0, 0, NULL);
}

static int
fs_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{

	(void)fi;
	return path_set_attr(path, MS_OWNER, 0, uid, gid, 0, NULL);
}

static int
fs_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
	const struct file *f;

	if (fi == NULL)
		return path_set_attr(path, MS_SIZE, 0, 0, 0, size, NULL);
	f = (const struct file *)(uintptr_t)fi->fh;
	return -set_attr(f->u->member, &f->u->fh, MS_SIZE, 0, 0, 0, size,
	    NULL);
}

static int
fs_utimens(const char *path, const struct timespec ts[2],
    struct fuse_file_info *fi)
{

	(void)fi;
	return path_set_attr(path, MS_TIMES, 0, 0, 0, 0, ts);
}

static void
file_open(struct fuse_file_info *fi, const struct ent *e)
{
	struct file *f = xcalloc(1, sizeof(*f));

	f->u = unsynced_get(e->member, &e->fh);
	f->append = (fi->flags & O_APPEND) != 0;
	fi->fh = (uint64_t)(uintptr_t)f;
	fi->direct_io = 1;
}

static int
fs_open(const char *path, struct fuse_file_info *fi)
{
	struct loc l;
	struct ent *e;
	int error;

	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	e = xmalloc(sizeof(*e));
	error = ent_get(l.dirid, l.name, e);
	if (error == 0 && (e->kind != MK_FILE || !S_ISREG(e->st.st_mode)))
		error = e->kind == MK_DIR ? EISDIR : ENXIO;
	if (error == 0 && (fi->flags & O_TRUNC) != 0)
		error = set_attr(e->member, &e->fh, MS_SIZE, 0, 0, 0, 0, NULL);
	if (error == 0)
		file_open(fi, e);
	free(e);
	return -error;
}

static int
fs_release(const char *path, struct fuse_file_info *fi)
{
	struct file *f = (struct file *)(uintptr_t)fi->fh;

	(void)path;
	unsynced_rele(f->u);
	free(f);
	return 0;
}

static int
read_part(const struct unsynced *u, char *p, size_t size, off_t off,
    size_t *done)
{
	struct buf in, out;
	const void *data;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_mfh(&in, &u->fh);
	put_u64(&in, (uint64_t)off);
	put_u32(&in, (uint32_t)size);
	error = mcall((int)u->member, OP_MREAD, &in, &out, true);
	*done = 0;
	if (error == 0) {
		if ((data = get_data(&out, done, size)) == NULL ||
		    !get_done(&out))
			error = EPROTO;
		else
			memcpy(p, data, *done);
	}
	buf_free(&in);
	buf_free(&out);
	return error;
}

/*
 * A read() comes to us each time, but splice(), which cat uses, goes through
 * the pages of the kernel, and it would not see what another client writes
 * while the file stays open.  So these pages go away soon after the answer.
 */
#define	PAGE_MS		10

struct drop {
	char			*path;
	int64_t			when;
	STAILQ_ENTRY(drop)	link;
};

static STAILQ_HEAD(, drop) drops = STAILQ_HEAD_INITIALIZER(drops);
static struct drop *newest;	/* of the queue, if it is not empty */
static pthread_mutex_t drop_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct fuse *fuse_self;

static void
pages_note(const char *path)
{
	struct drop *d;

	(void)pthread_mutex_lock(&drop_mtx);
	if (STAILQ_EMPTY(&drops) || strcmp(newest->path, path) != 0) {
		d = xcalloc(1, sizeof(*d));
		d->path = xstrdup(path);
		STAILQ_INSERT_TAIL(&drops, d, link);
		newest = d;
	}
	newest->when = now_ms() + PAGE_MS;
	(void)pthread_mutex_unlock(&drop_mtx);
}

static void *
pages_main(void *arg)
{
	struct drop *d;

	(void)arg;
	for (;;) {
		(void)usleep(PAGE_MS * 1000);
		(void)pthread_mutex_lock(&drop_mtx);
		while ((d = STAILQ_FIRST(&drops)) != NULL &&
		    d->when <= now_ms()) {
			STAILQ_REMOVE_HEAD(&drops, link);
			(void)pthread_mutex_unlock(&drop_mtx);
			(void)fuse_invalidate_path(fuse_self, d->path);
			free(d->path);
			free(d);
			(void)pthread_mutex_lock(&drop_mtx);
		}
		(void)pthread_mutex_unlock(&drop_mtx);
	}
	return NULL;
}

static int
fs_read(const char *path, char *p, size_t size, off_t off,
    struct fuse_file_info *fi)
{
	const struct file *f = (const struct file *)(uintptr_t)fi->fh;
	size_t done = 0, want, got;
	int error = 0;

	pages_note(path);
	do {
		want = size - done > ZSO_CHUNK ? ZSO_CHUNK : size - done;
		error = read_part(f->u, p + done, want, off + (off_t)done,
		    &got);
		done += got;
	} while (error == 0 && got == want && done < size);
	return done != 0 ? (int)done : -error;
}

static int
write_part(const struct file *f, const char *p, size_t size, off_t off,
    size_t *done)
{
	struct buf in, out;
	uint64_t verifier, n;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_mfh(&in, &f->u->fh);
	put_u64(&in, (uint64_t)off);
	put_u8(&in, fuse_get_context()->uid == 0);
	put_u8(&in, f->append);
	put_data(&in, p, size);
	/* A second append would add the data twice. */
	error = mcall((int)f->u->member, OP_MWRITE, &in, &out, !f->append);
	*done = 0;
	if (error == 0) {
		verifier = get_u64(&out);
		n = get_u64(&out);
		if (!get_done(&out) || n > size)
			error = EPROTO;
		else {
			*done = (size_t)n;
			unsynced_wrote(f->u, verifier);
		}
	}
	buf_free(&in);
	buf_free(&out);
	return error;
}

static int
fs_write(const char *path, const char *p, size_t size, off_t off,
    struct fuse_file_info *fi)
{
	const struct file *f = (const struct file *)(uintptr_t)fi->fh;
	size_t done = 0, want, got;
	int error = 0;

	(void)path;
	do {
		want = size - done > ZSO_CHUNK ? ZSO_CHUNK : size - done;
		error = write_part(f, p + done, want, off + (off_t)done, &got);
		done += got;
	} while (error == 0 && got == want && done < size);
	return done != 0 ? (int)done : -error;
}

static int
fs_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
	const struct file *f = (const struct file *)(uintptr_t)fi->fh;
	struct unsynced *u = f->u;
	struct buf in, out;
	uint64_t verifier;
	int error;

	(void)path;
	(void)datasync;
	buf_init(&in);
	buf_init(&out);
	put_u8(&in, 0);
	put_mfh(&in, &u->fh);
	/* Hold back the writes, so that it is clear which ones it covers. */
	(void)pthread_mutex_lock(&u->mtx);
	error = mcall((int)u->member, OP_MFSYNC, &in, &out, true);
	if (error == 0) {
		verifier = get_u64(&out);
		if (!get_done(&out))
			error = EPROTO;
		else {
			if (u->lost || (u->dirty && u->verifier != verifier))
				error = EIO;
			/* As on a local file system, it is reported once. */
			u->dirty = u->lost = false;
		}
	}
	(void)pthread_mutex_unlock(&u->mtx);
	buf_free(&in);
	buf_free(&out);
	return -error;
}

/*
 * Making things.
 */
static void
infos_refresh(void)
{
	struct minfo mi[MEMBER_MAX];
	bool old;
	int i;

	(void)pthread_mutex_lock(&mtx);
	if ((old = now_ms() - infos_time > INFO_MS))
		infos_time = now_ms();
	(void)pthread_mutex_unlock(&mtx);
	if (!old)
		return;
	for (i = 0; i < nmember; i++)
		(void)member_info(i, &mi[i]);
	(void)pthread_mutex_lock(&mtx);
	memcpy(infos, mi, (size_t)nmember * sizeof(mi[0]));
	(void)pthread_mutex_unlock(&mtx);
}

static int
free_percent(const struct minfo *mi)
{

	return !mi->up || mi->blocks == 0 ? -1 :
	    (int)(mi->bavail / (mi->blocks / 100 + 1));
}

/*
 * Where should the data of a new file go?  To the member that has the name,
 * unless another one has clearly more room.  This is also how a member that
 * was added later gets files.
 */
static int
place(int holder)
{
	int i, best = holder;

	infos_refresh();
	(void)pthread_mutex_lock(&mtx);
	for (i = 0; i < nmember; i++)
		if (free_percent(&infos[i]) > free_percent(&infos[best]))
			best = i;
	if (free_percent(&infos[best]) < free_percent(&infos[holder]) + SPREAD)
		best = holder;
	(void)pthread_mutex_unlock(&mtx);
	return best;
}

static int
new_owner(const struct loc *l, mode_t mode, struct stat *st)
{
	const struct fuse_context *fc = fuse_get_context();
	struct stat dir = l->dir;
	int error;

	if (l->in_root && (error = root_attr(&dir)) != 0)
		return error;
	memset(st, 0, sizeof(*st));
	st->st_mode = mode & 07777;
	st->st_uid = fc->uid;
	st->st_gid = fc->gid;
	if ((dir.st_mode & S_ISGID) != 0) {
		st->st_gid = dir.st_gid;
		if (S_ISDIR(mode))
			st->st_mode |= S_ISGID;
	}
	return 0;
}

static void
put_owner(struct buf *b, const struct stat *st)
{

	put_u32(b, st->st_mode & 07777);
	put_u32(b, st->st_uid);
	put_u32(b, st->st_gid);
}

static int
create_here(int holder, const struct loc *l, const struct stat *st,
    struct ent *e)
{
	struct buf in, out;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, l->dirid);
	put_str(&in, l->name);
	put_owner(&in, st);
	error = mcall(holder, OP_MCREATE, &in, &out, false);
	if (error == 0 && (!get_ent(&out, e, holder) || !get_done(&out)))
		error = EPROTO;
	buf_free(&in);
	buf_free(&out);
	return error;
}

static int
create_there(int data, const struct loc *l, const struct stat *st,
    struct ent *e)
{
	struct member_ptr ptr = { .member = (uint32_t)data };
	struct buf in, out;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_owner(&in, st);
	error = mcall(data, OP_MCREATEOBJ, &in, &out, false);
	if (error == 0 && (!get_str(&out, ptr.oid, sizeof(ptr.oid)) ||
	    !id_ok(ptr.oid) || !get_ent(&out, e, data) || !get_done(&out)))
		error = EPROTO;
	buf_free(&in);
	buf_free(&out);
	if (error != 0)
		return error;
	error = name_putptr(l->dirid, l->name, &ptr, false);
	/* After EIO the name may be there, so the object has to stay. */
	if (error != 0 && error != EIO)
		(void)obj_unlink(&ptr);
	return error;
}

static int
fs_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
	struct loc l;
	struct stat st;
	struct ent *e;
	int holder, data, error;

	if ((error = resolve(path, &l, NULL)) != 0 ||
	    (error = new_owner(&l, mode, &st)) != 0)
		return -error;
	holder = member_of(l.dirid, l.name);
	data = place(holder);
	e = xmalloc(sizeof(*e));
	error = data == holder ? create_here(holder, &l, &st, e) :
	    create_there(data, &l, &st, e);
	/* Nothing was done.  If the member with the name is up, use that. */
	if (error == EHOSTDOWN && data != holder)
		error = create_here(holder, &l, &st, e);
	if (error == 0)
		file_open(fi, e);
	free(e);
	/* Another client was faster. */
	if (error == EEXIST && (fi->flags & O_EXCL) == 0)
		return fs_open(path, fi);
	return -error;
}

static int
fs_mknod(const char *path, mode_t mode, dev_t dev)
{
	struct fuse_file_info fi = { .flags = O_CREAT | O_EXCL };
	int error;

	(void)dev;
	if (!S_ISREG(mode))
		return -EPERM;
	if ((error = fs_create(path, mode, &fi)) == 0)
		(void)fs_release(path, &fi);
	return error;
}

static int
fs_mkdir(const char *path, mode_t mode)
{
	char id[ZSO_IDHEX];
	struct loc l;
	struct stat st;
	struct ent *e;
	int error;

	if ((error = resolve(path, &l, NULL)) != 0 ||
	    (error = new_owner(&l, mode | S_IFDIR, &st)) != 0)
		return -error;
	id_new(id);
	e = xmalloc(sizeof(*e));
	error = dir_make(l.dirid, l.name, id, &st, false, false, "", e);
	free(e);
	return -error;
}

static int
fs_symlink(const char *target, const char *path)
{
	struct loc l;
	struct stat st;
	struct buf in, out;
	int error;

	if ((error = resolve(path, &l, NULL)) != 0 ||
	    (error = new_owner(&l, 0777, &st)) != 0)
		return -error;
	buf_init(&in);
	buf_init(&out);
	put_str(&in, l.dirid);
	put_str(&in, l.name);
	put_str(&in, target);
	put_owner(&in, &st);
	error = mcall(member_of(l.dirid, l.name), OP_MSYMLINK, &in, &out,
	    false);
	buf_free(&in);
	buf_free(&out);
	return -error;
}

static int
fs_link(const char *from, const char *to)
{

	(void)from;
	(void)to;
	return -EPERM;
}

static int
fs_unlink(const char *path)
{
	struct loc l;
	int error;

	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	return -name_unlink(l.dirid, l.name, false, NULL);
}

static int
fs_rmdir(const char *path)
{
	struct loc l;
	struct ent *e;
	int error;

	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	if (l.name[0] == '\0')
		return -EBUSY;
	e = xmalloc(sizeof(*e));
	if ((error = ent_raw(l.dirid, l.name, e)) != 0)
		goto out;
	if (e->kind != MK_DIR) {
		error = ENOTDIR;
		goto out;
	}
	if ((error = dir_freeze(e->dirid)) != 0)
		goto out;
	error = name_unlink(l.dirid, l.name, true, &e->fh);
	/* If it was renamed or removed meanwhile, the caller tries again. */
	if (error == ESTALE)
		error = ENOENT;
	if (error != 0)
		dir_unfreeze(e->dirid);
out:
	free(e);
	return -error;
}

/*
 * Rename.
 */
struct move {
	struct loc	from, to;
	struct ent	src;
	char		frozen[ZSO_IDHEX];	/* a directory in the way */
	bool		noreplace;
};

static int
rename_local(struct move *m)
{
	struct member_ptr old;
	struct buf in, out;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, m->from.dirid);
	put_str(&in, m->from.name);
	put_str(&in, m->to.dirid);
	put_str(&in, m->to.name);
	put_u8(&in, m->noreplace);
	put_str(&in, m->frozen);
	error = mcall(member_of(m->from.dirid, m->from.name), OP_MRENAME, &in,
	    &out, false);
	if (error == 0 && get_u8(&out) != 0) {
		if (!get_mptr(&out, &old) || !get_done(&out))
			error = EPROTO;
		else if (m->src.kind != MK_PTR ||
		    old.member != m->src.ptr.member ||
		    strcmp(old.oid, m->src.ptr.oid) != 0)
			(void)obj_unlink(&old);
	}
	buf_free(&in);
	buf_free(&out);
	return error;
}

/*
 * The file stays where it is and the new name points to it.  First the old
 * member gives it a second name that does not depend on the directory, then
 * the new entry is made, which is the moment that counts, and then the old
 * entry goes.  A stop between these leaves two names, never none.
 */
static int
rename_file(struct move *m)
{
	struct member_ptr ptr;
	struct buf in, out;
	int holder = member_of(m->from.dirid, m->from.name);
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, m->from.dirid);
	put_str(&in, m->from.name);
	error = mcall(holder, OP_MEXPORT, &in, &out, false);
	if (error == 0) {
		if (!get_ent(&out, &m->src, holder))
			error = EPROTO;
		else if (m->src.kind == MK_PTR)
			ptr = m->src.ptr;
		else if (m->src.kind != MK_FILE)
			error = EBUSY;	/* a directory now */
		else if (!get_mptr(&out, &ptr))
			error = EPROTO;
	}
	buf_free(&in);
	buf_free(&out);
	if (error != 0)
		return error;
	error = name_putptr(m->to.dirid, m->to.name, &ptr, !m->noreplace);
	if (error != 0) {
		if (error != EIO && m->src.kind == MK_FILE)
			(void)obj_unlink(&ptr);
		return error;
	}
#ifdef ZSO_TEST_HOOKS
	if (getenv("ZSO_CRASH_RENAME") != NULL)
		_exit(9);
#endif
	error = name_unlink(m->from.dirid, m->from.name, false, &m->src.fh);
	/* Someone made a new file by the old name already. */
	return error == ESTALE || error == ENOENT ? 0 : error;
}

static int
rename_dir(struct move *m)
{
	struct ent *e = xmalloc(sizeof(*e));
	int error;

	error = dir_make(m->to.dirid, m->to.name, m->src.dirid, &m->src.st,
	    true, !m->noreplace, m->frozen, e);
	free(e);
	if (error == 0)
		error = name_unlink(m->from.dirid, m->from.name, true,
		    &m->src.fh);
	return error == ENOENT ? 0 : error;
}

/* A directory that is in the way must be empty, on all members. */
static int
clear_target(struct move *m, char *frozen)
{
	struct ent *e = xmalloc(sizeof(*e));
	int error;

	frozen[0] = '\0';
	error = ent_raw(m->to.dirid, m->to.name, e);
	if (error == ENOENT)
		error = 0;
	else if (error == 0 && m->noreplace)
		error = EEXIST;
	else if (error == 0 && e->kind != MK_DIR)
		error = m->src.kind == MK_DIR ? ENOTDIR : 0;
	else if (error == 0 && m->src.kind != MK_DIR)
		error = EISDIR;
	else if (error == 0 && strcmp(e->dirid, m->src.dirid) != 0 &&
	    (error = dir_freeze(e->dirid)) == 0)
		(void)strcpy(frozen, e->dirid);
	free(e);
	return error;
}

static int
rename_resolved(struct move *m)
{
	bool same = member_of(m->from.dirid, m->from.name) ==
	    member_of(m->to.dirid, m->to.name);
	int error;

	if ((error = clear_target(m, m->frozen)) != 0)
		return error;
	if (same)
		error = rename_local(m);
	else if (m->src.kind == MK_DIR)
		error = rename_dir(m);
	else
		error = rename_file(m);
	if (error != 0 && error != EIO && m->frozen[0] != '\0')
		dir_unfreeze(m->frozen);
	return error;
}

static int
rename_find(const char *from, const char *to, struct move *m, bool locked)
{
	struct visit v = { .avoid = "" };
	int error;

	if ((error = resolve(from, &m->from, NULL)) != 0 ||
	    (error = ent_raw(m->from.dirid, m->from.name, &m->src)) != 0)
		return error;
	if (m->src.kind == MK_DIR)
		v.avoid = m->src.dirid;
	if ((error = resolve(to, &m->to, &v)) != 0)
		return error;
	/* Another client may have moved it there since the kernel looked. */
	return locked && v.seen ? EINVAL : 0;
}

static int
fs_rename(const char *from, const char *to, unsigned int flags)
{
	struct move *m;
	struct conn *lock = NULL;
	int error;

	if ((flags & ~(unsigned int)RENAME_NOREPLACE) != 0)
		return -EINVAL;
	m = xcalloc(1, sizeof(*m));
	m->noreplace = (flags & RENAME_NOREPLACE) != 0;
	error = rename_find(from, to, m, false);
	if (error == 0 && m->src.kind == MK_DIR) {
		if ((error = mlock_get(&lock)) != 0)
			lock = NULL;
		else
			error = rename_find(from, to, m, true);
	}
	if (error == 0 && (strcmp(m->from.dirid, m->to.dirid) != 0 ||
	    strcmp(m->from.name, m->to.name) != 0))
		error = rename_resolved(m);
	if (lock != NULL)
		mlock_put(lock);
	free(m);
	return -error;
}

/*
 * Directories.  If a member is down, the names of the others are given, and
 * then an error, so that nobody takes the list for complete.
 */
static void
listing_add(void *arg, const char *name, uint8_t type, const struct ent *e)
{
	struct listing *l = arg;

	(void)e;
	if (l->n == l->cap) {
		l->cap = l->cap != 0 ? l->cap * 2 : 64;
		l->names = realloc(l->names, l->cap * sizeof(*l->names));
		if (l->names == NULL)
			err(1, "realloc");
	}
	l->names[l->n].name = xstrdup(name);
	l->names[l->n++].type = type;
}

static int
fs_opendir(const char *path, struct fuse_file_info *fi)
{
	char dirid[ZSO_IDHEX] = MEMBER_ROOTID;
	struct listing *ls;
	struct loc l;
	struct ent *e;
	int i, error;

	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	if (l.name[0] != '\0') {
		e = xmalloc(sizeof(*e));
		error = ent_raw(l.dirid, l.name, e);
		if (error == 0 && e->kind != MK_DIR)
			error = ENOTDIR;
		(void)strcpy(dirid, e->dirid);
		free(e);
		if (error != 0)
			return -error;
	}
	ls = xcalloc(1, sizeof(*ls));
	listing_add(ls, ".", DT_DIR, NULL);
	listing_add(ls, "..", DT_DIR, NULL);
	for (i = 0; i < nname; i++) {
		error = list_member(i, OP_MLISTDIR, dirid, 0, false,
		    listing_add, ls);
		if (error != 0)
			ls->error = error;
	}
	fi->fh = (uint64_t)(uintptr_t)ls;
	return 0;
}

static int
fs_readdir(const char *path, void *buf, fuse_fill_dir_t fill, off_t off,
    struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
	const struct listing *ls = (const struct listing *)(uintptr_t)fi->fh;
	const char *name;
	struct stat st;
	size_t i;

	(void)path;
	(void)flags;
	memset(&st, 0, sizeof(st));
	for (i = (size_t)off; i < ls->n + 2; i++) {
		if (i < 2) {
			name = i == 0 ? "." : "..";
			st.st_mode = S_IFDIR;
		} else {
			name = ls->names[i - 2].name;
			st.st_mode = (mode_t)ls->names[i - 2].type << 12;
		}
		if (fill(buf, name, &st, (off_t)i + 1, 0) != 0)
			return 0;
	}
	/* The names are given first, and the error to the next call. */
	return (size_t)off < ls->n + 2 ? 0 : -ls->error;
}

static int
fs_releasedir(const char *path, struct fuse_file_info *fi)
{
	struct listing *ls = (struct listing *)(uintptr_t)fi->fh;
	size_t i;

	(void)path;
	for (i = 0; i < ls->n; i++)
		free(ls->names[i].name);
	free(ls->names);
	free(ls);
	return 0;
}

static int
fs_fsyncdir(const char *path, int datasync, struct fuse_file_info *fi)
{
	char dirid[ZSO_IDHEX] = MEMBER_ROOTID;
	struct buf in, out;
	struct loc l;
	struct ent *e;
	int i, error;

	(void)datasync;
	(void)fi;
	if ((error = resolve(path, &l, NULL)) != 0)
		return -error;
	if (l.name[0] != '\0') {
		e = xmalloc(sizeof(*e));
		error = ent_raw(l.dirid, l.name, e);
		(void)strcpy(dirid, e->dirid);
		free(e);
	}
	buf_init(&in);
	buf_init(&out);
	put_u8(&in, 1);
	put_str(&in, dirid);
	for (i = 0; i < nname && error == 0; i++)
		error = mcall(i, OP_MFSYNC, &in, &out, true);
	buf_free(&in);
	buf_free(&out);
	return -error;
}

/* The sum of the members that are up. */
static int
fs_statfs(const char *path, struct statvfs *sv)
{
	const uint64_t unit = 128 * 1024;
	struct minfo mi;
	int i, up = 0;

	(void)path;
	memset(sv, 0, sizeof(*sv));
	sv->f_bsize = sv->f_frsize = unit;
	sv->f_namemax = 255;
	for (i = 0; i < nmember; i++) {
		if (member_info(i, &mi) != 0)
			continue;
		up++;
		sv->f_blocks += mi.blocks / unit * mi.frsize +
		    mi.blocks % unit * mi.frsize / unit;
		sv->f_bfree += mi.bfree / unit * mi.frsize +
		    mi.bfree % unit * mi.frsize / unit;
		sv->f_bavail += mi.bavail / unit * mi.frsize +
		    mi.bavail % unit * mi.frsize / unit;
		sv->f_files += mi.files;
		sv->f_ffree += mi.ffree;
	}
	sv->f_favail = sv->f_ffree;
	return up != 0 ? 0 : -EHOSTDOWN;
}

/*
 * Without these, the kernel would grant locks that other clients do not see.
 */
static int
fs_lock(const char *path, struct fuse_file_info *fi, int cmd,
    struct flock *fl)
{

	(void)path;
	(void)fi;
	(void)cmd;
	(void)fl;
	return -ENOLCK;
}

static int
fs_flock(const char *path, struct fuse_file_info *fi, int op)
{

	(void)path;
	(void)fi;
	/* This also comes when a file that was never locked is closed. */
	return (op & LOCK_UN) != 0 ? 0 : -ENOLCK;
}

static void *
fs_init(struct fuse_conn_info *ci, struct fuse_config *cfg)
{
	pthread_t t;

	(void)ci;
	cfg->use_ino = 1;
	cfg->entry_timeout = 0;
	cfg->attr_timeout = 0;
	cfg->negative_timeout = 0;
	cfg->direct_io = 1;
	fuse_self = fuse_get_context()->fuse;
	if (pthread_create(&t, NULL, pages_main, NULL) != 0)
		errx(1, "pthread_create");
	(void)pthread_detach(t);
	return NULL;
}

static struct fuse_operations ops = {
	.init		= fs_init,
	.getattr	= fs_getattr,
	.readlink	= fs_readlink,
	.mknod		= fs_mknod,
	.mkdir		= fs_mkdir,
	.unlink		= fs_unlink,
	.rmdir		= fs_rmdir,
	.symlink	= fs_symlink,
	.rename		= fs_rename,
	.link		= fs_link,
	.chmod		= fs_chmod,
	.chown		= fs_chown,
	.truncate	= fs_truncate,
	.utimens	= fs_utimens,
	.open		= fs_open,
	.create		= fs_create,
	.read		= fs_read,
	.write		= fs_write,
	.release	= fs_release,
	.fsync		= fs_fsync,
	.opendir	= fs_opendir,
	.readdir	= fs_readdir,
	.releasedir	= fs_releasedir,
	.fsyncdir	= fs_fsyncdir,
	.statfs		= fs_statfs,
	.lock		= fs_lock,
	.flock		= fs_flock,
};

static void
usage(void)
{

	(void)fprintf(stderr, "usage: zscalefs [-L] -k keyfile -c config "
	    "mountpoint\n"
	    "       zscalefs -C [-r] -k keyfile -c config\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	const char *key = NULL, *config = NULL;
	bool check = false, repair = false;
	int ch;

	while ((ch = getopt(argc, argv, "Cc:k:Lr")) != -1) {
		switch (ch) {
		case 'C':
			check = true;
			break;
		case 'c':
			config = optarg;
			break;
		case 'k':
			key = optarg;
			break;
		case 'L':
			/* Locks that only this client sees. */
			ops.lock = NULL;
			ops.flock = NULL;
			break;
		case 'r':
			repair = true;
			break;
		default:
			usage();
		}
	}
	if (key == NULL || config == NULL || argc - optind != (check ? 0 : 1))
		usage();
	cluster_init(config, key);
	if (check)
		return fsck(repair);
	(void)umask(0);
	char f[] = "-f", o[] = "-o", options[] = "default_permissions,"
	    "allow_other,fsname=zscalefs,subtype=zscalefs";
	char *fargv[] = { argv[0], f, o, options, argv[optind], NULL };
	return fuse_main(5, fargv, &ops, NULL);
}
