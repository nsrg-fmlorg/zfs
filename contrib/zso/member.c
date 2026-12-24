/*
 * A member of a scale-out cluster.
 *
 * The directory that is served looks like this:
 *
 *	cluster		"id index name-members"
 *	d/<dirid>/	the entries of a directory that belong to this member
 *	o/<oid>		files whose name is elsewhere, or was renamed
 *	t/<dirid>	there is, or will be, no such directory any more
 *	tmp/		things that get their name when they are complete
 *
 * An entry in d/<dirid> is the file itself, or a symbolic link, or
 *
 *	a directory (always empty) with trusted.zso.dir = the id of the
 *	subdirectory that it stands for, and with its owner and mode;
 *	an empty file with trusted.zso.ptr = "member oid", when the file is
 *	in o/ of that member.
 *
 * Which member an entry belongs to depends on the directory and the name
 * only, so there is one place that knows if a name exists.  If that member is
 * down, the answer is "down", never "no such file".
 */
#include <sys/queue.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "member.h"
#include "zsod.h"

#define	XATTR_DIR	"trusted.zso.dir"
#define	XATTR_PTR	"trusted.zso.ptr"
#define	NSTRIPE		256
#define	LIST_BYTES	(200 * 1024)
#define	LOCK_WAIT_MS	8000

#ifndef RENAME_NOREPLACE
#define	RENAME_NOREPLACE	(1 << 0)
#endif

/* A client, over all its connections. */
struct peer {
	char			id[ZSO_IDHEX];
	uint64_t		epoch;
	pthread_rwlock_t	rw;
	LIST_ENTRY(peer)	link;
};

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static LIST_HEAD(, peer) peers = LIST_HEAD_INITIALIZER(peers);
static pthread_mutex_t rename_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t stripe[NSTRIPE];	/* by dirid */
static struct member_info info;
static uint64_t verifier;

static pthread_rwlock_t *
stripe_of(const char *dirid)
{
	unsigned int v;

	return sscanf(dirid, "%2x", &v) == 1 ? &stripe[v % NSTRIPE] :
	    &stripe[0];
}

static void
stripes_lock(const char *a, const char *b)
{
	pthread_rwlock_t *x = stripe_of(a), *y = stripe_of(b);

	(void)pthread_rwlock_wrlock(x < y ? x : y);
	if (x != y)
		(void)pthread_rwlock_wrlock(x < y ? y : x);
}

static void
stripes_unlock(const char *a, const char *b)
{
	pthread_rwlock_t *x = stripe_of(a), *y = stripe_of(b);

	(void)pthread_rwlock_unlock(x);
	if (x != y)
		(void)pthread_rwlock_unlock(y);
}

/*
 * Paths, relative to the root, which is the working directory.  The parts
 * were checked with id_ok() and name_ok().
 */
struct path {
	char	s[ZSO_NAMEMAX + 64];
};

static struct path
path_of(const char *top, const char *id, const char *name)
{
	struct path p;

	(void)snprintf(p.s, sizeof(p.s), "%s/%s%s%s", top, id,
	    name != NULL ? "/" : "", name != NULL ? name : "");
	return p;
}

static int
sync_path(const char *path)
{
	int fd, error = 0;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd == -1)
		return errno;
	if (fsync(fd) != 0)
		error = errno;
	(void)close(fd);
	return error;
}

/* The part of the directory that is here.  It is made when it is needed. */
static int
dir_need(const char *dirid)
{
	struct path t = path_of("t", dirid, NULL);
	struct path d = path_of("d", dirid, NULL);

	if (access(t.s, F_OK) == 0)
		return ENOENT;
	return mkdir(d.s, 0700) == 0 || errno == EEXIST ? 0 : errno;
}

/*
 * Entries.
 */
struct entry {
	enum member_kind	kind;
	struct stat		st;
	char			dirid[ZSO_IDHEX];
	struct member_ptr	ptr;
	char			target[PATH_MAX + 1];
	struct fh		fh;
};

static int
xattr_id(const char *path, const char *name, char *buf, size_t size)
{
	ssize_t n;

	if ((n = lgetxattr(path, name, buf, size - 1)) == -1)
		return errno;
	buf[n] = '\0';
	return 0;
}

static int
read_ptr(const char *path, struct member_ptr *ptr)
{
	char s[64];
	int error, end = 0;

	if ((error = xattr_id(path, XATTR_PTR, s, sizeof(s))) != 0)
		return error;
	if (sscanf(s, "%u %32[0-9a-f]%n", &ptr->member, ptr->oid, &end) != 2 ||
	    s[end] != '\0' || !id_ok(ptr->oid) ||
	    ptr->member >= MEMBER_MAX)
		return EIO;
	return 0;
}

static int
read_entry(const char *path, struct entry *e)
{
	ssize_t n;
	int fd, error;

	memset(e, 0, sizeof(*e));
	fd = open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
	if (fd == -1)
		return errno;
	error = fstat(fd, &e->st) != 0 ? errno : fh_get(fd, &e->fh);
	(void)close(fd);
	if (error != 0)
		return error;
	e->kind = MK_FILE;
	if (S_ISDIR(e->st.st_mode)) {
		e->kind = MK_DIR;
		error = xattr_id(path, XATTR_DIR, e->dirid, sizeof(e->dirid));
		if (error == 0 && !id_ok(e->dirid))
			error = EIO;
	} else if (S_ISLNK(e->st.st_mode)) {
		n = readlink(path, e->target, sizeof(e->target) - 1);
		error = n == -1 ? errno : 0;
	} else if (S_ISREG(e->st.st_mode) && e->st.st_size == 0) {
		error = read_ptr(path, &e->ptr);
		if (error == 0)
			e->kind = MK_PTR;
		else if (error == ENODATA)
			error = 0;
	}
	return error;
}

static void
put_ptr(struct buf *b, const struct member_ptr *ptr)
{

	put_u32(b, ptr->member);
	put_str(b, ptr->oid);
}

static void
put_entry(struct buf *b, const struct entry *e)
{

	put_u8(b, (uint8_t)e->kind);
	put_attr(b, &e->st);
	put_fh(b, &e->fh);
	if (e->kind == MK_DIR)
		put_str(b, e->dirid);
	else if (e->kind == MK_PTR)
		put_ptr(b, &e->ptr);
	else
		put_str(b, e->target);
}

static int
reply_entry(const char *path, struct buf *out)
{
	struct entry *e = xmalloc(sizeof(*e));
	int error;

	if ((error = read_entry(path, e)) == 0)
		put_entry(out, e);
	free(e);
	return error;
}

/* The pointer that an operation is about to remove, or none. */
static void
old_ptr(const char *path, struct buf *out)
{
	struct member_ptr ptr;
	struct stat st;

	if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_size == 0 && read_ptr(path, &ptr) == 0) {
		put_u8(out, 1);
		put_ptr(out, &ptr);
	} else
		put_u8(out, 0);
}

static bool
get_id(struct buf *b, char *id)
{

	return get_str(b, id, ZSO_IDHEX) && id_ok(id);
}

static bool
get_name(struct buf *b, char *name)
{

	return get_str(b, name, ZSO_NAMEMAX + 1) && name_ok(name);
}

static bool
get_ptr(struct buf *b, struct member_ptr *ptr)
{

	ptr->member = get_u32(b);
	return get_id(b, ptr->oid) && ptr->member < MEMBER_MAX;
}

struct owner {
	mode_t	mode;
	uid_t	uid;
	gid_t	gid;
};

static void
get_owner(struct buf *b, struct owner *o)
{

	o->mode = get_u32(b) & 07777;
	o->uid = get_u32(b);
	o->gid = get_u32(b);
}

static int
set_owner(const char *path, const struct owner *o)
{

	/* chown() clears setuid, so the mode comes last. */
	if (lchown(path, o->uid, o->gid) != 0)
		return errno;
	return chmod(path, o->mode) == 0 ? 0 : errno;
}

/*
 * May a rename put a directory at this path?  If there is one already, only if
 * the client has frozen that one, so that it is empty on all members.
 */
static int
check_replaced(const char *path, const char *frozen)
{
	struct stat st;
	char id[ZSO_IDHEX];
	int error;

	if (lstat(path, &st) != 0)
		return errno == ENOENT ? 0 : errno;
	if (!S_ISDIR(st.st_mode))
		return 0;
	if ((error = xattr_id(path, XATTR_DIR, id, sizeof(id))) != 0)
		return error;
	return strcmp(id, frozen) == 0 ? 0 : EBUSY;
}

static bool
get_frozen(struct buf *b, char *id)
{

	return get_str(b, id, ZSO_IDHEX) && (id[0] == '\0' || id_ok(id));
}

/* Give a finished thing in tmp/ its name, or remove it. */
static int
publish(const char *tmp, const char *path, bool replace)
{
	int error;

	if (syscall(SYS_renameat2, AT_FDCWD, tmp, AT_FDCWD, path,
	    replace ? 0 : RENAME_NOREPLACE) == 0)
		return 0;
	error = errno;
	if (unlink(tmp) != 0)
		(void)rmdir(tmp);
	return error;
}

/*
 * Operations on names.
 */
static int
op_entry(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX], name[ZSO_NAMEMAX + 1];

	if (!get_id(in, dirid) || !get_name(in, name) || !get_done(in))
		return EPROTO;
	return reply_entry(path_of("d", dirid, name).s, out);
}

static int
op_obj(struct buf *in, struct buf *out)
{
	char oid[ZSO_IDHEX];

	if (!get_id(in, oid) || !get_done(in))
		return EPROTO;
	return reply_entry(path_of("o", oid, NULL).s, out);
}

static int
make_file(const char *path, const struct owner *o)
{
	int fd, error;

	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	    0);
	if (fd == -1)
		return errno;
	(void)close(fd);
	if ((error = set_owner(path, o)) != 0)
		(void)unlink(path);
	return error;
}

static int
op_create(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX], name[ZSO_NAMEMAX + 1], id[ZSO_IDHEX];
	struct owner o;
	struct path p, tmp;
	int error;

	if (!get_id(in, dirid) || !get_name(in, name))
		return EPROTO;
	get_owner(in, &o);
	if (!get_done(in))
		return EPROTO;
	p = path_of("d", dirid, name);
	id_new(id);
	tmp = path_of("tmp", id, NULL);
	(void)pthread_rwlock_rdlock(stripe_of(dirid));
	if ((error = dir_need(dirid)) == 0 &&
	    (error = make_file(tmp.s, &o)) == 0 &&
	    (error = publish(tmp.s, p.s, false)) == 0)
		error = reply_entry(p.s, out);
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	return error;
}

/* A file without a name.  The client puts a pointer to it somewhere. */
static int
op_createobj(struct buf *in, struct buf *out)
{
	char oid[ZSO_IDHEX];
	struct owner o;
	struct path p;
	int error;

	get_owner(in, &o);
	if (!get_done(in))
		return EPROTO;
	id_new(oid);
	p = path_of("o", oid, NULL);
	if ((error = make_file(p.s, &o)) != 0 ||
	    (error = sync_path(p.s)) != 0 || (error = sync_path("o")) != 0)
		return error;
	put_str(out, oid);
	return reply_entry(p.s, out);
}

/*
 * Make the entry of a subdirectory.  With "replace" this is the second part
 * of a rename, so it has to be on disk before the old entry goes.
 */
static int
op_mkdir(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX], name[ZSO_NAMEMAX + 1], id[ZSO_IDHEX];
	char frozen[ZSO_IDHEX];
	struct owner o;
	struct path p, tmp;
	bool moved, replace;
	int error;

	if (!get_id(in, dirid) || !get_name(in, name) || !get_id(in, id))
		return EPROTO;
	get_owner(in, &o);
	moved = get_u8(in) != 0;
	replace = get_u8(in) != 0;
	if (!get_frozen(in, frozen) || !get_done(in))
		return EPROTO;
	p = path_of("d", dirid, name);
	tmp = path_of("tmp", id, NULL);
	(void)pthread_rwlock_wrlock(stripe_of(dirid));
	if ((error = dir_need(dirid)) != 0 ||
	    (replace && (error = check_replaced(p.s, frozen)) != 0))
		goto out;
	if (mkdir(tmp.s, 0700) != 0) {
		error = errno;
		goto out;
	}
	if (lsetxattr(tmp.s, XATTR_DIR, id, strlen(id), 0) != 0 ||
	    (errno = set_owner(tmp.s, &o)) != 0) {
		error = errno;
		(void)rmdir(tmp.s);
		goto out;
	}
	if ((error = publish(tmp.s, p.s, replace)) == 0 && moved &&
	    (error = sync_path(p.s)) == 0)
		error = sync_path(path_of("d", dirid, NULL).s);
	if (error == 0)
		error = reply_entry(p.s, out);
out:
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	return error;
}

static int
op_symlink(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX], name[ZSO_NAMEMAX + 1], id[ZSO_IDHEX];
	char target[PATH_MAX];
	struct owner o;
	struct path p, tmp;
	int error;

	if (!get_id(in, dirid) || !get_name(in, name) ||
	    !get_str(in, target, sizeof(target)))
		return EPROTO;
	get_owner(in, &o);
	if (!get_done(in))
		return EPROTO;
	p = path_of("d", dirid, name);
	id_new(id);
	tmp = path_of("tmp", id, NULL);
	(void)pthread_rwlock_rdlock(stripe_of(dirid));
	if ((error = dir_need(dirid)) != 0)
		goto out;
	if (symlink(target, tmp.s) != 0) {
		error = errno;
		goto out;
	}
	if (lchown(tmp.s, o.uid, o.gid) != 0) {
		error = errno;
		(void)unlink(tmp.s);
		goto out;
	}
	if ((error = publish(tmp.s, p.s, false)) == 0)
		error = reply_entry(p.s, out);
out:
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	return error;
}

/*
 * Make an entry that points to an object.  This is on disk when it returns,
 * because the client removes the old name next.
 */
static int
op_putptr(struct buf *in, struct buf *out)
{
	const struct owner o = { .mode = 0600 };
	char dirid[ZSO_IDHEX], name[ZSO_NAMEMAX + 1], id[ZSO_IDHEX];
	char s[64];
	struct member_ptr ptr;
	struct path p, tmp;
	bool replace;
	int error;

	if (!get_id(in, dirid) || !get_name(in, name) || !get_ptr(in, &ptr))
		return EPROTO;
	replace = get_u8(in) != 0;
	if (!get_done(in))
		return EPROTO;
	(void)snprintf(s, sizeof(s), "%u %s", ptr.member, ptr.oid);
	p = path_of("d", dirid, name);
	id_new(id);
	tmp = path_of("tmp", id, NULL);
	/* For writing: the old pointer must be the one that we replace. */
	(void)pthread_rwlock_wrlock(stripe_of(dirid));
	if ((error = dir_need(dirid)) != 0 ||
	    (error = make_file(tmp.s, &o)) != 0)
		goto out;
	if (lsetxattr(tmp.s, XATTR_PTR, s, strlen(s), 0) != 0) {
		error = errno;
		(void)unlink(tmp.s);
		goto out;
	}
	old_ptr(p.s, out);
	if ((error = publish(tmp.s, p.s, replace)) == 0 &&
	    (error = sync_path(p.s)) == 0)
		error = sync_path(path_of("d", dirid, NULL).s);
out:
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	return error;
}

/* Both names belong to this member, so the kernel does it all. */
static int
op_rename(struct buf *in, struct buf *out)
{
	char d1[ZSO_IDHEX], n1[ZSO_NAMEMAX + 1];
	char d2[ZSO_IDHEX], n2[ZSO_NAMEMAX + 1];
	char frozen[ZSO_IDHEX];
	struct path from, to;
	bool noreplace;
	int error;

	if (!get_id(in, d1) || !get_name(in, n1) || !get_id(in, d2) ||
	    !get_name(in, n2))
		return EPROTO;
	noreplace = get_u8(in) != 0;
	if (!get_frozen(in, frozen) || !get_done(in))
		return EPROTO;
	from = path_of("d", d1, n1);
	to = path_of("d", d2, n2);
	stripes_lock(d1, d2);
	if ((error = dir_need(d2)) == 0 &&
	    (error = check_replaced(to.s, frozen)) == 0) {
		if (strcmp(from.s, to.s) != 0)
			old_ptr(to.s, out);
		else
			put_u8(out, 0);
		if (syscall(SYS_renameat2, AT_FDCWD, from.s, AT_FDCWD, to.s,
		    noreplace ? RENAME_NOREPLACE : 0) != 0)
			error = errno;
	}
	stripes_unlock(d1, d2);
	return error;
}

/*
 * The first part of a rename to another member: a second name, in o/, that
 * the new entry can point to.  The old name stays for now.
 */
static int
op_export(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX], name[ZSO_NAMEMAX + 1];
	struct entry *e = xmalloc(sizeof(*e));
	struct path p;
	int error;

	if (!get_id(in, dirid) || !get_name(in, name) || !get_done(in)) {
		free(e);
		return EPROTO;
	}
	p = path_of("d", dirid, name);
	(void)pthread_rwlock_wrlock(stripe_of(dirid));
	if ((error = read_entry(p.s, e)) == 0 && e->kind == MK_FILE) {
		id_new(e->ptr.oid);
		e->ptr.member = info.index;
		if (linkat(AT_FDCWD, p.s, AT_FDCWD,
		    path_of("o", e->ptr.oid, NULL).s, 0) != 0)
			error = errno;
		else
			error = sync_path("o");
		/* The file too, or the pointer may outlive its data. */
		if (error == 0 && S_ISREG(e->st.st_mode))
			error = sync_path(p.s);
	}
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	if (error == 0) {
		put_entry(out, e);
		if (e->kind == MK_FILE)
			put_ptr(out, &e->ptr);
	}
	free(e);
	return error;
}

/*
 * Remove an entry.  With a handle, only if it is still that file: this is the
 * last part of a rename, and someone may have made a new file by that name.
 */
static int
op_unlink(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX], name[ZSO_NAMEMAX + 1];
	struct entry *e;
	struct path p;
	struct fh fh;
	bool dir, check;
	int error;

	if (!get_id(in, dirid) || !get_name(in, name))
		return EPROTO;
	dir = get_u8(in) != 0;
	check = get_u8(in) != 0;
	if (!get_fh(in, &fh) || !get_done(in))
		return EPROTO;
	e = xmalloc(sizeof(*e));
	p = path_of("d", dirid, name);
	(void)pthread_rwlock_wrlock(stripe_of(dirid));
	if ((error = read_entry(p.s, e)) != 0)
		goto out;
	if (check && (e->fh.h.handle_bytes != fh.h.handle_bytes ||
	    memcmp(e->fh.h.f_handle, fh.h.f_handle, fh.h.handle_bytes) != 0))
		error = ESTALE;
	else if (dir != (e->kind == MK_DIR))
		error = dir ? ENOTDIR : EISDIR;
	else if ((dir ? rmdir(p.s) : unlink(p.s)) != 0)
		error = errno;
	if (error == 0) {
		put_u8(out, e->kind == MK_PTR);
		if (e->kind == MK_PTR)
			put_ptr(out, &e->ptr);
	}
out:
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	free(e);
	return error;
}

static int
op_unlinkobj(struct buf *in)
{
	char oid[ZSO_IDHEX];

	if (!get_id(in, oid) || !get_done(in))
		return EPROTO;
	return unlink(path_of("o", oid, NULL).s) == 0 ? 0 : errno;
}

/*
 * The first part of rmdir: if our part of the directory is empty, nothing can
 * be made in it from now on.  Only when all members agree, the entry goes.
 */
static int
op_freeze(struct buf *in)
{
	char dirid[ZSO_IDHEX];
	struct path d, t;
	int fd, error = 0;

	if (!get_id(in, dirid) || !get_done(in))
		return EPROTO;
	if (strcmp(dirid, MEMBER_ROOTID) == 0)
		return EBUSY;
	d = path_of("d", dirid, NULL);
	t = path_of("t", dirid, NULL);
	(void)pthread_rwlock_wrlock(stripe_of(dirid));
	fd = open(t.s, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (fd == -1)
		error = errno;
	else if (rmdir(d.s) != 0 && errno != ENOENT) {
		error = errno == EEXIST ? ENOTEMPTY : errno;
		(void)unlink(t.s);
	} else if (fsync(fd) != 0)
		error = errno;
	if (fd != -1)
		(void)close(fd);
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	return error;
}

static int
op_unfreeze(struct buf *in)
{
	char dirid[ZSO_IDHEX];
	int error;

	if (!get_id(in, dirid) || !get_done(in))
		return EPROTO;
	(void)pthread_rwlock_wrlock(stripe_of(dirid));
	error = unlink(path_of("t", dirid, NULL).s) == 0 || errno == ENOENT ?
	    0 : errno;
	(void)pthread_rwlock_unlock(stripe_of(dirid));
	return error;
}

/*
 * Lists.  An entry is a byte 1, the name and a type; with "full" also what
 * op_entry() answers.
 */
struct linux_dirent64 {
	uint64_t	d_ino;
	int64_t		d_off;
	unsigned short	d_reclen;
	unsigned char	d_type;
	char		d_name[];
};

static int
list_path(const char *path, uint64_t pos, bool full, struct buf *out)
{
	_Alignas(struct linux_dirent64) char ents[32768];
	const struct linux_dirent64 *d;
	struct path p;
	long n = 0, off;
	int fd, error = 0;

	fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd == -1 && errno != ENOENT)
		return errno;
	if (fd != -1 && lseek(fd, (off_t)pos, SEEK_SET) == -1)
		error = errno;
	while (fd != -1 && error == 0 && out->len < LIST_BYTES &&
	    (n = syscall(SYS_getdents64, fd, ents, sizeof(ents))) > 0) {
		for (off = 0; off < n; off += d->d_reclen) {
			d = (const void *)(ents + off);
			pos = (uint64_t)d->d_off;
			if (!name_ok(d->d_name))
				continue;
			put_u8(out, 1);
			put_str(out, d->d_name);
			/* A plain file may be a pointer to something else. */
			put_u8(out, d->d_type == DT_REG ? DT_UNKNOWN :
			    d->d_type);
			if (!full)
				continue;
			if ((size_t)snprintf(p.s, sizeof(p.s), "%s/%s", path,
			    d->d_name) >= sizeof(p.s) ||
			    reply_entry(p.s, out) != 0)
				put_u8(out, MK_BAD);
		}
	}
	if (n == -1)
		error = errno;
	put_u8(out, 0);
	put_u8(out, n == 0);
	put_u64(out, pos);
	if (fd != -1)
		(void)close(fd);
	return error;
}

static int
op_listdir(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX];
	uint64_t pos;
	bool full;

	if (!get_id(in, dirid))
		return EPROTO;
	pos = get_u64(in);
	full = get_u8(in) != 0;
	if (!get_done(in))
		return EPROTO;
	return list_path(path_of("d", dirid, NULL).s, pos, full, out);
}

/* The ids in d, o or t, for fsck. */
static int
op_listraw(struct buf *in, struct buf *out)
{
	static const char *const top[] = { "d", "o", "t" };
	uint32_t which;
	uint64_t pos;

	which = get_u32(in);
	pos = get_u64(in);
	if (!get_done(in) || which >= sizeof(top) / sizeof(top[0]))
		return EPROTO;
	return list_path(top[which], pos, false, out);
}

/* When the entries that are here changed.  For the root, also its owner. */
static int
op_dirtime(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX];
	struct stat st;
	struct fh fh;
	int fd, error;

	if (!get_id(in, dirid) || !get_done(in))
		return EPROTO;
	fd = open(path_of("d", dirid, NULL).s, O_PATH | O_CLOEXEC);
	if (fd == -1)
		return errno;
	error = fstat(fd, &st) != 0 ? errno : fh_get(fd, &fh);
	(void)close(fd);
	if (error == 0) {
		put_attr(out, &st);
		put_fh(out, &fh);
	}
	return error;
}

/*
 * Operations on handles.
 */
static int
op_setattr(struct buf *in, struct buf *out)
{
	struct timespec ts[2];
	char path[64];
	struct stat st;
	struct owner o;
	struct fh fh;
	uint32_t what;
	off_t size;
	int fd, i, error;

	if (!get_fh(in, &fh))
		return EPROTO;
	what = get_u32(in);
	get_owner(in, &o);
	size = (off_t)get_u64(in);
	for (i = 0; i < 2; i++) {
		ts[i].tv_sec = (time_t)get_u64(in);
		ts[i].tv_nsec = (long)get_u32(in);
	}
	if (!get_done(in) || size < 0)
		return EPROTO;
	if ((error = fh_open(&fh, &st, &fd)) != 0)
		return error;
	(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	if (((what & MS_OWNER) != 0 && fchownat(fd, "", o.uid, o.gid,
	    AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) != 0) ||
	    ((what & MS_MODE) != 0 && chmod(path, o.mode) != 0) ||
	    ((what & MS_SIZE) != 0 && truncate(path, size) != 0) ||
	    ((what & MS_TIMES) != 0 && utimensat(fd, "", ts,
	    AT_EMPTY_PATH) != 0) || fstat(fd, &st) != 0)
		error = errno;
	else
		put_attr(out, &st);
	(void)close(fd);
	return error;
}

static int
open_data(struct buf *in, int flags, int *fdp)
{
	struct stat st;
	struct fh fh;
	int pfd, error;

	if (!get_fh(in, &fh))
		return EPROTO;
	if ((error = fh_open(&fh, &st, &pfd)) != 0)
		return error;
	if (!S_ISREG(st.st_mode))
		error = EINVAL;
	else if ((*fdp = fd_reopen(pfd, flags)) == -1)
		error = errno;
	(void)close(pfd);
	return error;
}

static int
op_read(struct buf *in, struct buf *out)
{
	uint64_t off;
	uint32_t len;
	uint8_t *p;
	ssize_t n;
	int fd, error;

	if ((error = open_data(in, O_RDONLY, &fd)) != 0)
		return error;
	off = get_u64(in);
	len = get_u32(in);
	if (!get_done(in) || len > ZSO_CHUNK || off > (uint64_t)INT64_MAX - len) {
		(void)close(fd);
		return EPROTO;
	}
	p = xmalloc(len);
	if ((n = pread(fd, p, len, (off_t)off)) == -1)
		error = errno;
	else
		put_data(out, p, (size_t)n);
	free(p);
	(void)close(fd);
	return error;
}

/* We write as root, so the kernel does not clear these for us. */
static void
drop_suid(int fd)
{
	struct stat st;

	if (fstat(fd, &st) == 0 && ((st.st_mode & S_ISUID) != 0 ||
	    (st.st_mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP)))
		(void)fchmod(fd, st.st_mode & 07777 &
		    ~(mode_t)(S_ISUID | S_ISGID));
}

/*
 * Every answer about data has the verifier.  If it is not the same at the
 * fsync as at the write, the write may have been lost in a crash.
 */
static int
op_write(struct buf *in, struct buf *out)
{
	const void *p;
	uint64_t off;
	size_t len;
	ssize_t n;
	bool root, append;
	int fd, error;

	if ((error = open_data(in, O_WRONLY, &fd)) != 0)
		return error;
	off = get_u64(in);
	root = get_u8(in) != 0;
	append = get_u8(in) != 0;
	p = get_data(in, &len, ZSO_CHUNK);
	if (p == NULL || !get_done(in) || off > (uint64_t)INT64_MAX - len) {
		(void)close(fd);
		return EPROTO;
	}
	if (!root)
		drop_suid(fd);
	if (append && fcntl(fd, F_SETFL, O_APPEND) != 0)
		error = errno;
	else if ((n = append ? write(fd, p, len) :
	    pwrite(fd, p, len, (off_t)off)) == -1)
		error = errno;
	else {
		put_u64(out, verifier);
		put_u64(out, (uint64_t)n);
	}
	(void)close(fd);
	return error;
}

static int
op_fsync(struct buf *in, struct buf *out)
{
	char dirid[ZSO_IDHEX];
	int fd, error;

	if (get_u8(in) != 0) {
		if (!get_id(in, dirid) || !get_done(in))
			return EPROTO;
		error = sync_path(path_of("d", dirid, NULL).s);
		return error == ENOENT ? 0 : error;
	}
	if ((error = open_data(in, O_RDONLY, &fd)) != 0)
		return error;
	if (!get_done(in))
		error = EPROTO;
	else if (fsync(fd) != 0)
		error = errno;
	else
		put_u64(out, verifier);
	(void)close(fd);
	return error;
}

static int
op_info(struct buf *out)
{
	struct statvfs sv;

	if (fstatvfs(rootfd, &sv) != 0)
		return errno;
	put_str(out, info.cluster);
	put_u32(out, info.index);
	put_u32(out, info.nname);
	put_u64(out, sv.f_frsize);
	put_u64(out, sv.f_blocks);
	put_u64(out, sv.f_bfree);
	put_u64(out, sv.f_bavail);
	put_u64(out, sv.f_files);
	put_u64(out, sv.f_ffree);
	return 0;
}

/*
 * One rename of a directory at a time, in the whole cluster, or two of them
 * could make a loop.  The lock goes when the connection does.
 */
static int
op_lock(struct client *cl)
{
	int64_t end = now_ms() + LOCK_WAIT_MS;

	if (cl->locked)
		return 0;
	while (pthread_mutex_trylock(&rename_mtx) != 0) {
		if (now_ms() > end)
			return EBUSY;
		(void)usleep(10000);
	}
	cl->locked = true;
	return 0;
}

/*
 * A client that gives up a connection opens new ones with a higher epoch.
 * What still comes over the old ones must not be done any more: it could undo
 * something newer.  This waits for what is being done now.
 */
static int
op_hello(struct client *cl, struct buf *in)
{
	char id[ZSO_IDHEX], cluster[ZSO_IDHEX];
	struct peer *p;
	uint64_t epoch;
	int error = 0;

	if (get_u32(in) != ZSO_PROTO || !get_id(in, cluster) ||
	    !get_id(in, id))
		return EPROTO;
	epoch = get_u64(in);
	if (!get_done(in) || cl->peer != NULL)
		return EPROTO;
	if (strcmp(cluster, info.cluster) != 0)
		return ENODEV;
	(void)pthread_mutex_lock(&mtx);
	LIST_FOREACH(p, &peers, link)
		if (strcmp(p->id, id) == 0)
			break;
	if (p == NULL) {
		p = xcalloc(1, sizeof(*p));
		(void)strcpy(p->id, id);
		(void)pthread_rwlock_init(&p->rw, NULL);
		LIST_INSERT_HEAD(&peers, p, link);
	}
	(void)pthread_mutex_unlock(&mtx);
	(void)pthread_rwlock_wrlock(&p->rw);
	if (epoch < p->epoch)
		error = ESTALE;
	else
		p->epoch = epoch;
	(void)pthread_rwlock_unlock(&p->rw);
	if (error == 0) {
		cl->peer = p;
		cl->epoch = epoch;
	}
	return error;
}

static int
dispatch(uint32_t op, struct buf *in, struct buf *out)
{

	switch (op) {
	case OP_MINFO:
		return op_info(out);
	case OP_MENTRY:
		return op_entry(in, out);
	case OP_MOBJ:
		return op_obj(in, out);
	case OP_MCREATE:
		return op_create(in, out);
	case OP_MCREATEOBJ:
		return op_createobj(in, out);
	case OP_MMKDIR:
		return op_mkdir(in, out);
	case OP_MSYMLINK:
		return op_symlink(in, out);
	case OP_MPUTPTR:
		return op_putptr(in, out);
	case OP_MRENAME:
		return op_rename(in, out);
	case OP_MEXPORT:
		return op_export(in, out);
	case OP_MUNLINK:
		return op_unlink(in, out);
	case OP_MUNLINKOBJ:
		return op_unlinkobj(in);
	case OP_MFREEZE:
		return op_freeze(in);
	case OP_MUNFREEZE:
		return op_unfreeze(in);
	case OP_MLISTDIR:
		return op_listdir(in, out);
	case OP_MLISTRAW:
		return op_listraw(in, out);
	case OP_MDIRTIME:
		return op_dirtime(in, out);
	case OP_MSETATTR:
		return op_setattr(in, out);
	case OP_MREAD:
		return op_read(in, out);
	case OP_MWRITE:
		return op_write(in, out);
	case OP_MFSYNC:
		return op_fsync(in, out);
	default:
		return EOPNOTSUPP;
	}
}

int
member_op(struct client *cl, uint32_t op, struct buf *in, struct buf *out)
{
	int error;

	if (op == OP_HELLO)
		return op_hello(cl, in);
	if (cl->peer == NULL)
		return -1;
	/* This waits, so it must not hold the lock of the client. */
	if (op == OP_MLOCK)
		return op_lock(cl);
	(void)pthread_rwlock_rdlock(&cl->peer->rw);
	error = cl->epoch == cl->peer->epoch ? dispatch(op, in, out) : -1;
	(void)pthread_rwlock_unlock(&cl->peer->rw);
	return error;
}

void
member_close(struct client *cl)
{

	/* The thread that took it is the one that runs here. */
	if (cl->locked)
		(void)pthread_mutex_unlock(&rename_mtx);
}

static void
make_verifier(void)
{
	char boot[64] = "";
	struct zso_ver v;
	struct stat st;
	const char *p;
	FILE *fp;

	if ((fp = fopen("/proc/sys/kernel/random/boot_id", "r")) == NULL ||
	    fgets(boot, sizeof(boot), fp) == NULL || fstat(rootfd, &st) != 0)
		err(1, "boot_id");
	(void)fclose(fp);
	verifier = 14695981039346656037ULL ^ st.st_dev;
	for (p = boot; *p != '\0'; p++)
		verifier = (verifier ^ (uint8_t)*p) * 1099511628211ULL;
	/* A ZFS that can tell also covers a forced export and import. */
	if (ioctl(rootfd, ZSO_IOC_GETCHANGE, &v) == 0)
		verifier ^= v.mount_id;
}

static void
clear_tmp(void)
{
	const struct dirent *de;
	struct path p;
	DIR *dp;

	if ((dp = opendir("tmp")) == NULL)
		err(1, "tmp");
	while ((de = readdir(dp)) != NULL) {
		if (!id_ok(de->d_name))
			continue;
		p = path_of("tmp", de->d_name, NULL);
		if (unlink(p.s) != 0)
			(void)rmdir(p.s);
	}
	(void)closedir(dp);
}

static bool
parse_info(const char *s, char sep)
{
	char rest;
	int n = 0;

	if (strlen(s) < ZSO_IDHEX || s[ZSO_IDHEX - 1] != sep)
		return false;
	memcpy(info.cluster, s, ZSO_IDHEX - 1);
	info.cluster[ZSO_IDHEX - 1] = '\0';
	n = sscanf(s + ZSO_IDHEX, sep == ':' ? "%u:%u%c" : "%u %u%c",
	    &info.index, &info.nname, &rest);
	return (n == 2 || (n == 3 && rest == '\n')) && id_ok(info.cluster) &&
	    info.index < MEMBER_MAX && info.nname >= 1 &&
	    info.nname <= MEMBER_MAX;
}

void
member_init(void)
{
	char s[128];
	FILE *fp;
	int i;

	if ((fp = fopen("cluster", "r")) == NULL)
		err(1, "not formatted (zsod -F)");
	if (fgets(s, sizeof(s), fp) == NULL || !parse_info(s, ' '))
		errx(1, "cluster: bad contents");
	(void)fclose(fp);
	for (i = 0; i < NSTRIPE; i++)
		(void)pthread_rwlock_init(&stripe[i], NULL);
	make_verifier();
	clear_tmp();
}

void
member_format(const char *spec)
{
	static const char *const dirs[] = { "d", "o", "t", "tmp" };
	const struct dirent *de;
	size_t i;
	DIR *dp;
	int fd;

	if (!parse_info(spec, ':'))
		errx(1, "%s: need cluster-id:index:name-members", spec);
	if ((dp = opendir(".")) == NULL)
		err(1, "opendir");
	while ((de = readdir(dp)) != NULL)
		if (name_ok(de->d_name) && strcmp(de->d_name, ".zfs") != 0)
			errx(1, "the directory is not empty");
	(void)closedir(dp);
	if (chmod(".", 0700) != 0)
		err(1, "chmod");
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (mkdir(dirs[i], 0700) != 0)
			err(1, "%s", dirs[i]);
	if (mkdir("d/" MEMBER_ROOTID, 0755) != 0)
		err(1, "mkdir");
	fd = open("cluster", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd == -1 || dprintf(fd, "%s %u %u\n", info.cluster, info.index,
	    info.nname) < 0 || fsync(fd) != 0)
		err(1, "cluster");
	(void)close(fd);
	if (fsync(rootfd) != 0)
		err(1, "fsync");
}
