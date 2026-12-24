/*
 * zscalefs -C: find what a client or a member left behind when it stopped in
 * the middle of an operation that needs more than one member.
 *
 * No file is ever lost by such a stop, but there can be a second name, or an
 * object without a name.  What has data and no name gets one in the root.
 */
#include <sys/queue.h>

#include <err.h>
#include <errno.h>
#include <search.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cluster.h"

#define	YOUNG_S		3600	/* may belong to an operation under way */
#define	KEYLEN		(ZSO_IDHEX + 8)

struct key {
	char	s[KEYLEN];
};

/* A file that has a link in o/ as well, by its inode. */
struct linked {
	uint32_t	member;
	ino_t		ino;
	char		dirid[ZSO_IDHEX];
	char		name[ZSO_NAMEMAX + 1];
	struct mfh	fh;
};

struct dir {
	char			id[ZSO_IDHEX];
	STAILQ_ENTRY(dir)	link;
};

struct walk {
	int		member;
	const char	*dirid;
};

static STAILQ_HEAD(, dir) queue = STAILQ_HEAD_INITIALIZER(queue);
static void *dirs;		/* ids of directories that have a name */
static void *objs;		/* "member oid" of objects that have one */
static void *links;		/* struct linked */
static bool repair;
static int problems, fixed;
static long nfiles, ndirs;

static int
key_cmp(const void *a, const void *b)
{

	return strcmp(((const struct key *)a)->s, ((const struct key *)b)->s);
}

static int
linked_cmp(const void *a, const void *b)
{
	const struct linked *x = a, *y = b;

	if (x->member != y->member)
		return x->member < y->member ? -1 : 1;
	return x->ino == y->ino ? 0 : x->ino < y->ino ? -1 : 1;
}

static void
linked_add(const struct walk *w, const char *name, const struct ent *e)
{
	struct linked *l = xcalloc(1, sizeof(*l));
	struct linked **found;

	l->member = (uint32_t)w->member;
	l->ino = e->st.st_ino;
	(void)snprintf(l->dirid, sizeof(l->dirid), "%s", w->dirid);
	(void)snprintf(l->name, sizeof(l->name), "%s", name);
	l->fh = e->fh;
	if ((found = tsearch(l, &links, linked_cmp)) == NULL)
		err(1, "tsearch");
	if (*found != l)
		free(l);
}

static const struct linked *
linked_find(uint32_t member, ino_t ino)
{
	const struct linked l = { .member = member, .ino = ino };
	struct linked **found = tfind(&l, &links, linked_cmp);

	return found != NULL ? *found : NULL;
}

static struct key
obj_key(uint32_t member, const char *oid)
{
	struct key k;

	(void)snprintf(k.s, sizeof(k.s), "%u %s", member, oid);
	return k;
}

/* Returns false if it was there. */
static bool
key_add(void **tree, const char *s)
{
	struct key *k = xcalloc(1, sizeof(*k));
	struct key **found;

	(void)snprintf(k->s, sizeof(k->s), "%s", s);
	if ((found = tsearch(k, tree, key_cmp)) == NULL)
		err(1, "tsearch");
	if (*found == k)
		return true;
	free(k);
	return false;
}

static bool
key_has(void **tree, const char *s)
{
	struct key k;

	(void)snprintf(k.s, sizeof(k.s), "%s", s);
	return tfind(&k, tree, key_cmp) != NULL;
}

static void
result(bool tried, int error)
{

	problems++;
	if (!repair || !tried)
		return;
	if (error == 0) {
		fixed++;
		(void)printf("\tfixed\n");
	} else
		(void)printf("\tnot fixed: %s\n", strerror(error));
}

static void
dir_push(const char *id)
{
	struct dir *d = xcalloc(1, sizeof(*d));

	(void)strcpy(d->id, id);
	STAILQ_INSERT_TAIL(&queue, d, link);
}

static void
see_entry(void *arg, const char *name, uint8_t type, const struct ent *e)
{
	const struct walk *w = arg;
	struct ent *o;
	int error;

	(void)type;
	if (member_of(w->dirid, name) != w->member) {
		(void)printf("%s/%s: is on member %d, and belongs to %d\n",
		    w->dirid, name, w->member, member_of(w->dirid, name));
		result(false, 0);
		return;
	}
	switch (e->kind) {
	case MK_DIR:
		ndirs++;
		if (key_add(&dirs, e->dirid)) {
			dir_push(e->dirid);
			break;
		}
		(void)printf("%s/%s: second name of directory %s\n", w->dirid,
		    name, e->dirid);
		result(true, repair ? name_unlink(w->dirid, name, true,
		    &e->fh) : 0);
		break;
	case MK_PTR:
		nfiles++;
		if (!key_add(&objs, obj_key(e->ptr.member, e->ptr.oid).s)) {
			(void)printf("%s/%s: second name of object %u %s\n",
			    w->dirid, name, e->ptr.member, e->ptr.oid);
			result(false, 0);
			break;
		}
		o = xmalloc(sizeof(*o));
		if ((error = obj_get(e->ptr.member, e->ptr.oid, o)) != 0) {
			(void)printf("%s/%s: object %u %s: %s\n", w->dirid,
			    name, e->ptr.member, e->ptr.oid, strerror(error));
			result(false, 0);
		}
		free(o);
		break;
	case MK_FILE:
		nfiles++;
		if (e->st.st_nlink > 1 && !S_ISDIR(e->st.st_mode))
			linked_add(w, name, e);
		break;
	default:
		(void)printf("%s/%s: can not be read\n", w->dirid, name);
		result(false, 0);
	}
}

static void
walk_dirs(void)
{
	struct walk w;
	struct dir *d;
	int error;

	(void)key_add(&dirs, MEMBER_ROOTID);
	dir_push(MEMBER_ROOTID);
	while ((d = STAILQ_FIRST(&queue)) != NULL) {
		STAILQ_REMOVE_HEAD(&queue, link);
		w.dirid = d->id;
		for (w.member = 0; w.member < nname; w.member++) {
			error = list_member(w.member, OP_MLISTDIR, d->id, 0,
			    true, see_entry, &w);
			if (error != 0)
				errx(1, "member %d: %s", w.member,
				    strerror(error));
		}
		free(d);
	}
}

/* Ids are collected first, because a repair changes the list. */
struct ids {
	char	(*id)[ZSO_IDHEX];
	size_t	n, cap;
};

static void
see_id(void *arg, const char *name, uint8_t type, const struct ent *e)
{
	struct ids *ids = arg;

	(void)type;
	(void)e;
	if (!id_ok(name))
		return;
	if (ids->n == ids->cap) {
		ids->cap = ids->cap != 0 ? ids->cap * 2 : 256;
		ids->id = realloc(ids->id, ids->cap * sizeof(*ids->id));
		if (ids->id == NULL)
			err(1, "realloc");
	}
	(void)strcpy(ids->id[ids->n++], name);
}

static void
lost_name(char *name, size_t size, const char *id)
{

	(void)snprintf(name, size, "lost+found-%s", id);
}

static void
check_dir(const char *id)
{
	const struct stat st = { .st_mode = 0700 };
	struct ent *e;
	char name[64];
	int error = 0;

	if (key_has(&dirs, id))
		return;
	(void)printf("directory %s: has no name\n", id);
	if (repair) {
		/* If it is empty everywhere, this is all. */
		if ((error = dir_freeze(id)) == ENOTEMPTY) {
			e = xmalloc(sizeof(*e));
			lost_name(name, sizeof(name), id);
			error = dir_make(MEMBER_ROOTID, name, id, &st, true,
			    false, "", e);
			free(e);
		}
		(void)key_add(&dirs, id);
	}
	result(true, error);
}

/*
 * A rename to another member stopped before the old name was removed.  Both
 * names are the same file.  Do the last step.
 */
static void
check_moved(int member, const char *oid)
{
	const struct linked *l;
	struct ent *e = xmalloc(sizeof(*e));

	if (obj_get((uint32_t)member, oid, e) == 0 && e->st.st_nlink > 1 &&
	    (l = linked_find((uint32_t)member, e->st.st_ino)) != NULL) {
		(void)printf("%s/%s: second name of object %d %s\n",
		    l->dirid, l->name, member, oid);
		result(true, repair ? name_unlink(l->dirid, l->name, false,
		    &l->fh) : 0);
	}
	free(e);
}

static void
check_obj(int member, const char *oid)
{
	struct member_ptr ptr = { .member = (uint32_t)member };
	struct ent *e;
	char name[64];
	int error;

	if (key_has(&objs, obj_key(ptr.member, oid).s)) {
		check_moved(member, oid);
		return;
	}
	(void)strcpy(ptr.oid, oid);
	e = xmalloc(sizeof(*e));
	error = obj_get(ptr.member, oid, e);
	if (error == ENOENT || (error == 0 &&
	    e->st.st_ctim.tv_sec > time(NULL) - YOUNG_S &&
	    getenv("ZSO_FSCK_YOUNG") == NULL)) {
		free(e);
		return;
	}
	(void)printf("object %d %s: has no name\n", member, oid);
	if (repair && error == 0) {
		/* With a second link, it still has its name in d/. */
		if (e->st.st_nlink > 1 || e->st.st_size == 0)
			error = obj_unlink(&ptr);
		else {
			lost_name(name, sizeof(name), oid);
			error = name_putptr(MEMBER_ROOTID, name, &ptr, false);
		}
	}
	free(e);
	result(true, error);
}

static void
check_frozen(const char *id)
{

	if (!key_has(&dirs, id))
		return;
	(void)printf("directory %s: a rmdir was not finished\n", id);
	if (repair)
		dir_unfreeze(id);
	result(true, 0);
}

static void
check_ids(int member, uint32_t which)
{
	struct ids ids = { .id = NULL };
	size_t i;
	int error;

	error = list_member(member, OP_MLISTRAW, NULL, which, false, see_id,
	    &ids);
	if (error != 0)
		errx(1, "member %d: %s", member, strerror(error));
	for (i = 0; i < ids.n; i++) {
		if (which == 0)
			check_dir(ids.id[i]);
		else if (which == 1)
			check_obj(member, ids.id[i]);
		else
			check_frozen(ids.id[i]);
	}
	free(ids.id);
}

int
fsck(bool fix)
{
	struct minfo mi;
	int i;

	repair = fix;
	/* What is on a member that is down would look lost. */
	for (i = 0; i < nmember; i++)
		if (member_info(i, &mi) != 0)
			errx(1, "member %d is down", i);
	walk_dirs();
	for (i = 0; i < nname; i++) {
		check_ids(i, 2);
		check_ids(i, 0);
	}
	for (i = 0; i < nmember; i++)
		check_ids(i, 1);
	(void)printf("%ld files, %ld directories, %d problems, %d fixed\n",
	    nfiles, ndirs, problems, fixed);
	return problems == fixed ? 0 : 1;
}
