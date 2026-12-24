/*
 * The client side of a scale-out cluster: members, names and objects.
 */
#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cluster.h"

#define	POOLMAX		16
#define	DIAL_MS		2000
#define	RPC_MS		10000
#define	DOWN_MS		2000	/* do not try again for so long */

struct member {
	char		*addr;
	pthread_mutex_t	mtx;
	uint64_t	epoch;		/* see op_hello() in member.c */
	int64_t		down_until;
	struct conn	*pool[POOLMAX];
	int		npool;
	bool		checked;	/* it is the member we think */
};

int nmember;
int nname;

static struct member member[MEMBER_MAX];
static char cluster[ZSO_IDHEX];
static char myid[ZSO_IDHEX];
static SSL_CTX *ctx;

/*
 * Connections.
 */
static bool
conn_dead(const struct conn *c)
{
	struct pollfd pfd = { .fd = c->fd, .events = POLLIN | POLLRDHUP };

	/* Nothing is outstanding, so anything to read is the end. */
	return poll(&pfd, 1, 0) != 0;
}

static struct conn *
member_dial(struct member *m, uint64_t epoch)
{
	struct buf in, out;
	struct conn *c;
	int error;

	if ((c = conn_dial(ctx, m->addr, DIAL_MS)) == NULL)
		return NULL;
	conn_timeout(c, RPC_MS);
	buf_init(&in);
	buf_init(&out);
	put_u32(&in, ZSO_PROTO);
	put_str(&in, cluster);
	put_str(&in, myid);
	put_u64(&in, epoch);
	error = conn_call(c, OP_HELLO, &in, &out);
	buf_free(&in);
	buf_free(&out);
	if (error != 0) {
		if (error == ENODEV)
			warnx("%s: belongs to another cluster", m->addr);
		conn_free(c);
		return NULL;
	}
	return c;
}

static struct conn *
conn_get(struct member *m, uint64_t *epoch)
{
	struct conn *c = NULL;
	bool down;

	(void)pthread_mutex_lock(&m->mtx);
	while (c == NULL && m->npool > 0) {
		c = m->pool[--m->npool];
		if (conn_dead(c)) {
			conn_free(c);
			c = NULL;
		}
	}
	*epoch = m->epoch;
	down = now_ms() < m->down_until;
	(void)pthread_mutex_unlock(&m->mtx);
	if (c != NULL || down)
		return c;
	if ((c = member_dial(m, *epoch)) == NULL) {
		(void)pthread_mutex_lock(&m->mtx);
		m->down_until = now_ms() + DOWN_MS;
		(void)pthread_mutex_unlock(&m->mtx);
	}
	return c;
}

static void
conn_put(struct member *m, struct conn *c, uint64_t epoch)
{

	(void)pthread_mutex_lock(&m->mtx);
	if (epoch == m->epoch && m->npool < POOLMAX) {
		m->pool[m->npool++] = c;
		c = NULL;
	}
	(void)pthread_mutex_unlock(&m->mtx);
	conn_free(c);
}

/*
 * We do not know if the member has done what we sent, or is going to.  With a
 * new epoch, it is done before the next request, or never.
 */
static void
conn_lost(struct member *m, struct conn *c, uint64_t epoch)
{

	conn_free(c);
	(void)pthread_mutex_lock(&m->mtx);
	if (epoch == m->epoch) {
		m->epoch++;
		while (m->npool > 0)
			conn_free(m->pool[--m->npool]);
	}
	(void)pthread_mutex_unlock(&m->mtx);
}

/*
 * Ask a member.  "again" says that the request can be sent a second time
 * without harm.  EHOSTDOWN means that nothing was done, EIO that we can not
 * know.
 */
int
mcall(int i, enum zso_op op, const struct buf *in, struct buf *out, bool again)
{
	struct member *m = &member[i];
	struct conn *c;
	uint64_t epoch;
	int try, error;

	if (i < 0 || i >= nmember)
		return EIO;
	for (try = 0; try < 2; try++) {
		if ((c = conn_get(m, &epoch)) == NULL)
			return try == 0 || again ? EHOSTDOWN : EIO;
		if ((error = conn_call(c, op, in, out)) != -1) {
			conn_put(m, c, epoch);
			return error;
		}
		conn_lost(m, c, epoch);
		if (!again)
			return EIO;
	}
	return EHOSTDOWN;
}

/* The lock for renames of directories; it is held by the connection. */
int
mlock_get(struct conn **cp)
{
	struct buf in, out;
	uint64_t epoch;
	int error;

	(void)pthread_mutex_lock(&member[0].mtx);
	epoch = member[0].epoch;
	(void)pthread_mutex_unlock(&member[0].mtx);
	if ((*cp = member_dial(&member[0], epoch)) == NULL)
		return EHOSTDOWN;
	buf_init(&in);
	buf_init(&out);
	if ((error = conn_call(*cp, OP_MLOCK, &in, &out)) != 0) {
		conn_free(*cp);
		error = error == -1 ? EHOSTDOWN : error;
	}
	buf_free(&in);
	buf_free(&out);
	return error;
}

void
mlock_put(struct conn *c)
{

	conn_free(c);
}

int
member_info(int i, struct minfo *mi)
{
	char id[ZSO_IDHEX];
	struct buf in, out;
	uint32_t index, names;
	int error;

	memset(mi, 0, sizeof(*mi));
	buf_init(&in);
	buf_init(&out);
	if ((error = mcall(i, OP_MINFO, &in, &out, true)) == 0) {
		(void)get_str(&out, id, sizeof(id));
		index = get_u32(&out);
		names = get_u32(&out);
		mi->frsize = get_u64(&out);
		mi->blocks = get_u64(&out);
		mi->bfree = get_u64(&out);
		mi->bavail = get_u64(&out);
		mi->files = get_u64(&out);
		mi->ffree = get_u64(&out);
		if (!get_done(&out) || mi->frsize == 0)
			error = EPROTO;
		else if (index != (uint32_t)i || strcmp(id, cluster) != 0 ||
		    (nname != 0 && names != (uint32_t)nname)) {
			warnx("%s: is member %u of %u, not %d of %d",
			    member[i].addr, index, names, i, nname);
			error = ENODEV;
		} else {
			nname = (int)names;
			mi->up = true;
		}
	}
	buf_free(&in);
	buf_free(&out);
	return error;
}

/*
 * Lines of the configuration: "cluster <id>", then "member <address>" for
 * each member in the order of their index.  New members go to the end.
 */
static void
read_config(const char *file)
{
	char line[512], key[16], value[256];
	FILE *fp;

	if ((fp = fopen(file, "r")) == NULL)
		err(1, "%s", file);
	while (fgets(line, sizeof(line), fp) != NULL) {
		if (line[0] == '#' || line[strspn(line, " \t\n")] == '\0')
			continue;
		if (sscanf(line, "%15s %255s", key, value) != 2)
			errx(1, "%s: %s", file, line);
		if (strcmp(key, "cluster") == 0 && id_ok(value))
			(void)strcpy(cluster, value);
		else if (strcmp(key, "member") == 0 && nmember < MEMBER_MAX)
			member[nmember++].addr = xstrdup(value);
		else
			errx(1, "%s: %s", file, line);
	}
	(void)fclose(fp);
	if (cluster[0] == '\0' || nmember == 0)
		errx(1, "%s: no cluster or no member", file);
}

void
cluster_init(const char *config, const char *key)
{
	struct minfo mi;
	int i, up = 0;

	read_config(config);
	ctx = tls_init(key, false);
	id_new(myid);
	for (i = 0; i < nmember; i++) {
		(void)pthread_mutex_init(&member[i].mtx, NULL);
		member[i].epoch = 1;
	}
	for (i = 0; i < nmember; i++) {
		switch (member_info(i, &mi)) {
		case 0:
			up++;
			break;
		case ENODEV:
			exit(1);
		default:
			warnx("%s: down", member[i].addr);
		}
	}
	if (up == 0)
		errx(1, "no member answers");
	if (nname > nmember)
		errx(1, "%s: %d members, but %d have names", config, nmember,
		    nname);
}

/* This is a part of the format: all clients must agree, always. */
int
member_of(const char *dirid, const char *name)
{
	uint64_t h = 14695981039346656037ULL;
	const char *p;

	for (p = dirid; *p != '\0'; p++)
		h = (h ^ (uint8_t)*p) * 1099511628211ULL;
	for (p = name; *p != '\0'; p++)
		h = (h ^ (uint8_t)*p) * 1099511628211ULL;
	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdULL;
	h ^= h >> 33;
	return (int)(h % (uint64_t)nname);
}

/*
 * Entries.
 */
void
put_mfh(struct buf *b, const struct mfh *fh)
{

	put_u32(b, fh->type);
	put_data(b, fh->data, fh->len);
}

static bool
get_mfh(struct buf *b, struct mfh *fh)
{
	const void *p;
	size_t n;

	memset(fh, 0, sizeof(*fh));
	fh->type = get_u32(b);
	if ((p = get_data(b, &n, sizeof(fh->data))) == NULL)
		return false;
	fh->len = (uint32_t)n;
	memcpy(fh->data, p, n);
	return true;
}

bool
get_mptr(struct buf *b, struct member_ptr *ptr)
{

	ptr->member = get_u32(b);
	return get_str(b, ptr->oid, sizeof(ptr->oid)) && id_ok(ptr->oid) &&
	    ptr->member < MEMBER_MAX;
}

bool
get_ent(struct buf *b, struct ent *e, int from)
{

	memset(e, 0, offsetof(struct ent, target));
	e->target[0] = '\0';
	e->member = (uint32_t)from;
	e->kind = get_u8(b);
	if (e->kind == MK_BAD)
		return !b->err;
	get_attr(b, &e->st);
	if (!get_mfh(b, &e->fh))
		return false;
	switch (e->kind) {
	case MK_DIR:
		return get_str(b, e->dirid, sizeof(e->dirid)) &&
		    id_ok(e->dirid);
	case MK_PTR:
		return get_mptr(b, &e->ptr);
	case MK_FILE:
		return get_str(b, e->target, sizeof(e->target));
	default:
		return false;
	}
}

static int
call_ent(int i, enum zso_op op, const struct buf *in, struct ent *e)
{
	struct buf out;
	int error;

	buf_init(&out);
	if ((error = mcall(i, op, in, &out, true)) == 0 &&
	    (!get_ent(&out, e, i) || !get_done(&out)))
		error = EPROTO;
	buf_free(&out);
	return error;
}

/* The entry as it is, which may be a pointer. */
int
ent_raw(const char *dirid, const char *name, struct ent *e)
{
	struct buf in;
	int error;

	buf_init(&in);
	put_str(&in, dirid);
	put_str(&in, name);
	error = call_ent(member_of(dirid, name), OP_MENTRY, &in, e);
	buf_free(&in);
	return error;
}

int
obj_get(uint32_t i, const char *oid, struct ent *e)
{
	struct buf in;
	int error;

	buf_init(&in);
	put_str(&in, oid);
	error = call_ent((int)i, OP_MOBJ, &in, e);
	buf_free(&in);
	return error;
}

int
ent_follow(struct ent *e)
{
	struct member_ptr ptr = e->ptr;
	int error;

	if (e->kind != MK_PTR)
		return 0;
	if ((error = obj_get(ptr.member, ptr.oid, e)) != 0)
		return error;
	if (e->kind != MK_FILE)
		return EIO;
	e->has_ptr = true;
	e->ptr = ptr;
	return 0;
}

int
ent_get(const char *dirid, const char *name, struct ent *e)
{
	int try, error;

	/* The object can go away between the two questions. */
	for (try = 0; try < 3; try++) {
		if ((error = ent_raw(dirid, name, e)) != 0)
			return error;
		if ((error = ent_follow(e)) != ENOENT)
			return error;
	}
	/* The name is there and the file is not.  See fsck. */
	return EIO;
}

int
obj_unlink(const struct member_ptr *ptr)
{
	struct buf in, out;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, ptr->oid);
	error = mcall((int)ptr->member, OP_MUNLINKOBJ, &in, &out, true);
	buf_free(&in);
	buf_free(&out);
	return error == ENOENT ? 0 : error;
}

/* The answer to an operation that removed a name, maybe of an object. */
static int
drop_old(struct buf *out, const struct member_ptr *keep)
{
	struct member_ptr old;

	if (get_u8(out) == 0)
		return get_done(out) ? 0 : EPROTO;
	if (!get_mptr(out, &old) || !get_done(out))
		return EPROTO;
	/* If this fails the object is left over, and fsck finds it. */
	if (keep == NULL || old.member != keep->member ||
	    strcmp(old.oid, keep->oid) != 0)
		(void)obj_unlink(&old);
	return 0;
}

/* With a handle, only if the entry is still that file. */
int
name_unlink(const char *dirid, const char *name, bool dir,
    const struct mfh *check)
{
	static const struct mfh none;
	struct buf in, out;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, dirid);
	put_str(&in, name);
	put_u8(&in, dir);
	put_u8(&in, check != NULL);
	put_mfh(&in, check != NULL ? check : &none);
	error = mcall(member_of(dirid, name), OP_MUNLINK, &in, &out,
	    check != NULL);
	if (error == 0 && check == NULL)
		error = drop_old(&out, NULL);
	buf_free(&in);
	buf_free(&out);
	return error;
}

int
name_putptr(const char *dirid, const char *name, const struct member_ptr *ptr,
    bool replace)
{
	struct buf in, out;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, dirid);
	put_str(&in, name);
	put_u32(&in, ptr->member);
	put_str(&in, ptr->oid);
	put_u8(&in, replace);
	error = mcall(member_of(dirid, name), OP_MPUTPTR, &in, &out, false);
	if (error == 0)
		error = drop_old(&out, ptr);
	buf_free(&in);
	buf_free(&out);
	return error;
}

int
dir_make(const char *dirid, const char *name, const char *id,
    const struct stat *st, bool moved, bool replace, const char *frozen,
    struct ent *e)
{
	struct buf in, out;
	int i = member_of(dirid, name), error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, dirid);
	put_str(&in, name);
	put_str(&in, id);
	put_u32(&in, st->st_mode & 07777);
	put_u32(&in, st->st_uid);
	put_u32(&in, st->st_gid);
	put_u8(&in, moved);
	put_u8(&in, replace);
	put_str(&in, frozen);
	if ((error = mcall(i, OP_MMKDIR, &in, &out, false)) == 0 &&
	    (!get_ent(&out, e, i) || !get_done(&out)))
		error = EPROTO;
	buf_free(&in);
	buf_free(&out);
	return error;
}

static int
freeze_op(enum zso_op op, int i, const char *dirid)
{
	struct buf in, out;
	int error;

	buf_init(&in);
	buf_init(&out);
	put_str(&in, dirid);
	error = mcall(i, op, &in, &out, true);
	buf_free(&in);
	buf_free(&out);
	return error;
}

void
dir_unfreeze(const char *dirid)
{
	int i;

	for (i = 0; i < nname; i++)
		(void)freeze_op(OP_MUNFREEZE, i, dirid);
}

/* Make sure that the directory is empty and stays so, on all members. */
int
dir_freeze(const char *dirid)
{
	int i, error;

	for (i = 0; i < nname; i++) {
		if ((error = freeze_op(OP_MFREEZE, i, dirid)) != 0) {
			dir_unfreeze(dirid);
			return error;
		}
	}
	return 0;
}

/*
 * Lists.
 */
static int
list_part(int i, enum zso_op op, const struct buf *in, bool full, list_fn *fn,
    void *arg, uint64_t *pos, bool *eof)
{
	char name[ZSO_NAMEMAX + 1];
	struct ent *e = xmalloc(sizeof(*e));
	struct buf out;
	uint64_t before = *pos;
	uint8_t type;
	bool some = false;
	int error;

	buf_init(&out);
	if ((error = mcall(i, op, in, &out, true)) != 0)
		goto done;
	while (get_u8(&out) == 1) {
		if (!get_str(&out, name, sizeof(name)) || !name_ok(name)) {
			error = EPROTO;
			goto done;
		}
		type = get_u8(&out);
		if (full && !get_ent(&out, e, i)) {
			error = EPROTO;
			goto done;
		}
		fn(arg, name, type, full ? e : NULL);
		some = true;
	}
	*eof = get_u8(&out) != 0;
	*pos = get_u64(&out);
	if (!get_done(&out) || (!*eof && (!some || *pos == before)))
		error = EPROTO;
done:
	buf_free(&out);
	free(e);
	return error;
}

/* OP_MLISTDIR with a dirid, or OP_MLISTRAW with one of the tops. */
int
list_member(int i, enum zso_op op, const char *dirid, uint32_t which, bool full,
    list_fn *fn, void *arg)
{
	struct buf in;
	uint64_t pos = 0;
	bool eof = false;
	int error = 0;

	buf_init(&in);
	while (error == 0 && !eof) {
		buf_reset(&in);
		if (op == OP_MLISTDIR)
			put_str(&in, dirid);
		else
			put_u32(&in, which);
		put_u64(&in, pos);
		if (op == OP_MLISTDIR)
			put_u8(&in, full);
		error = list_part(i, op, &in, full, fn, arg, &pos, &eof);
	}
	buf_free(&in);
	return error;
}
