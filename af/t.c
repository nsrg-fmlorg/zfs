/* What chmod, chown and chgrp do to named DENY entries on UFS. */
#include <sys/param.h>
#include <sys/acl.h>
#include <sys/stat.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	OWNER	2101
#define	GRP	2201
#define	XGRP	2202		/* another group */
#define	NUID	2109		/* no DENY names these */
#define	NGID	2209

struct subj { uid_t uid; int ng; gid_t g[3]; const char *name; };
/* The first group is the effective one. */
static const struct subj S[] = {
	{ OWNER, 1, { 2300 }, "owner" },
	{ OWNER, 2, { 2300, XGRP }, "owner in the other group" },
	{ OWNER, 2, { 2300, GRP }, "owner in the group" },
	{ 2102, 2, { 2300, GRP }, "member 2102" },
	{ 2103, 2, { 2300, GRP }, "member 2103" },
	{ 2103, 3, { 2300, GRP, XGRP }, "member 2103 of both" },
	{ 2102, 1, { 2300 }, "other 2102" },
	{ 2104, 1, { 2300 }, "other 2104" },
	{ 2104, 2, { 2300, XGRP }, "other 2104 in the other group" },
};
#define	NS	nitems(S)

struct ent { int user, deny, perm, flags; unsigned id; };	/* id 0: @ */
static struct ent E[16];
static int NE;

static void
root(void)
{
	gid_t g = 0;

	if (seteuid(0) || setgroups(1, &g))
		err(1, "root");
}

static void
be(const struct subj *s)
{

	if (setgroups(s->ng, s->g) || setegid(s->g[0]) || seteuid(s->uid))
		err(1, "be");
}

static int
in(const struct subj *s, gid_t g)
{
	int i;

	for (i = 0; i < s->ng; i++)
		if (s->g[i] == g)
			return (1);
	return (0);
}

static int
acc(const char *f, const struct subj *s)
{
	int r = 0;

	be(s);
	if (eaccess(f, R_OK) == 0) r |= 4;
	if (eaccess(f, W_OK) == 0) r |= 2;
	if (eaccess(f, X_OK) == 0) r |= 1;
	root();
	return (r);
}

static int
bits(int p)
{

	return ((p & 4 ? ACL_READ_DATA : 0) | (p & 2 ? ACL_WRITE_DATA |
	    ACL_APPEND_DATA : 0) | (p & 1 ? ACL_EXECUTE : 0) |
	    (p & 8 ? ACL_DELETE_CHILD : 0));
}

static void
add(acl_t *a, acl_tag_t tag, uid_t id, int perm, int deny, int flags)
{
	acl_entry_t e;
	acl_permset_t p;
	acl_flagset_t f;
	unsigned int b;

	if (acl_create_entry(a, &e) || acl_set_tag_type(e, tag) ||
	    ((tag == ACL_USER || tag == ACL_GROUP) &&
	    acl_set_qualifier(e, &id)) || acl_get_permset(e, &p) ||
	    acl_clear_perms(p))
		err(1, "add");
	/* These take one bit at a time. */
	for (b = 1; b < 0x10000; b <<= 1)
		if ((perm & b) && acl_add_perm(p, b))
			err(1, "perm %x", b);
	if (acl_set_permset(e, p) || acl_set_entry_type_np(e, deny ?
	    ACL_ENTRY_TYPE_DENY : ACL_ENTRY_TYPE_ALLOW))
		err(1, "type");
	if (acl_get_flagset_np(e, &f) || acl_clear_flags_np(f))
		err(1, "flags");
	for (b = 1; b < 0x100; b <<= 1)
		if ((flags & b) && acl_add_flag_np(f, b))
			err(1, "flag %x", b);
	if (acl_set_flagset_np(e, f))
		err(1, "set flags");
}

/* Named entries from E, then owner@, group@ and everyone@ with all rights. */
static void
put(const char *f)
{
	acl_t a = acl_init(32);
	int i, rest = ACL_READ_ACL | ACL_READ_ATTRIBUTES | ACL_SYNCHRONIZE;

	for (i = 0; i < NE; i++)
		add(&a, E[i].user ? ACL_USER : ACL_GROUP, E[i].id,
		    bits(E[i].perm), E[i].deny, E[i].flags);
	add(&a, ACL_USER_OBJ, 0, bits(6) | rest | ACL_WRITE_ACL, 0, 0);
	add(&a, ACL_GROUP_OBJ, 0, bits(6) | rest, 0, 0);
	add(&a, ACL_EVERYONE, 0, bits(4) | rest, 0, 0);
	if (acl_set_file(f, ACL_TYPE_NFS4, a))
		err(1, "acl_set_file");
	acl_free(a);
}

static void
show(const char *f)
{
	acl_t a = acl_get_file(f, ACL_TYPE_NFS4);
	char *t = acl_to_text_np(a, NULL, ACL_TEXT_NUMERIC_IDS);

	printf("%s", t);
	acl_free(t);
	acl_free(a);
}

/*
 * What the rule promises: the mode, less what is denied by name; the owner
 * and the owning group have what the mode says for them.  A DENY for another
 * group holds for the owner too.
 */
static int
want(const struct subj *s, int mode, uid_t uid, gid_t gid)
{
	int i, r;

	if (s->uid == uid)
		r = mode >> 6;
	else
		r = in(s, gid) ? mode >> 3 : mode;
	r &= 7;
	for (i = 0; i < NE; i++) {
		if (!E[i].deny || (E[i].flags & ACL_ENTRY_INHERIT_ONLY))
			continue;
		if (E[i].user && E[i].id == s->uid && s->uid != uid)
			r &= ~E[i].perm;
		if (!E[i].user && E[i].id != gid && in(s, E[i].id))
			r &= ~E[i].perm;
	}
	return (r);
}

struct res { long n, wide, narrow, let; };
static int shown;

static void
check(const char *f, int mode, uid_t uid, gid_t gid, struct res *r)
{
	size_t i;
	int got, w;

	for (i = 0; i < NS; i++) {
		w = want(&S[i], mode, uid, gid);
		got = acc(f, &S[i]);
		r->n++;
		if (got & ~w) r->wide++;
		if (w & ~got) r->narrow++;
		if (got != w && shown < 6) {
			shown++;
			printf("! mode %03o owner %d group %d %s: %d, not %d\n",
			    mode, uid, gid, S[i].name, got, w);
			show(f);
		}
	}
}

static void
pr(const char *t, const struct res *r, long badmode)
{

	printf("%-34s checks %8ld wider %6ld narrower %6ld wrong mode %ld\n",
	    t, r->n, r->wide, r->narrow, badmode);
	fflush(stdout);
}

static int
mode_of(const char *f)
{
	struct stat st;

	if (stat(f, &st))
		err(1, "stat");
	return (st.st_mode & 07777);
}

/* DENY first, as an SMB client writes it. */
static void
sortacl(const char *f)
{
	acl_t a = acl_get_file(f, ACL_TYPE_NFS4), b = acl_init(64);
	acl_entry_t e, n;
	acl_entry_type_t ty;
	int pass, id;

	for (pass = 0; pass < 2; pass++)
		for (id = ACL_FIRST_ENTRY; acl_get_entry(a, id, &e) == 1;
		    id = ACL_NEXT_ENTRY) {
			acl_get_entry_type_np(e, &ty);
			if ((ty == ACL_ENTRY_TYPE_DENY) != (pass == 0))
				continue;
			if (acl_create_entry(&b, &n) || acl_copy_entry(n, e))
				err(1, "copy");
		}
	if (acl_set_file(f, ACL_TYPE_NFS4, b))
		err(1, "sorted");
	acl_free(a);
	acl_free(b);
}

static int
falls(int m)
{
	int u = m >> 6, g = m >> 3 & 7, o = m & 7;

	return (((g | o) & ~u) == 0 && (o & ~g) == 0);
}

int
main(int ac, char **av)
{
	const char *f = "f", *d = "d";
	struct res r, r2, r3, sr;
	long bad, i, n = ac > 1 ? atol(av[1]) : 20000;
	int dir, m, u, g, k;

	umask(0);
	/* Every mode, with every DENY that names the owner and the group. */
	for (dir = 0; dir < 2; dir++) {
		const char *p = dir ? d : f;

		memset(&r, 0, sizeof(r)); r2 = r3 = sr = r; bad = 0; shown = 0;
		for (m = 0; m < 512; m++) for (u = 0; u < 8; u++)
		for (g = 0; g < 8; g++) {
			NE = 0;
			if (u) E[NE++] = (struct ent){ 1, 1, u, 0, OWNER };
			if (g) E[NE++] = (struct ent){ 0, 1, g, 0, GRP };
			if (chown(p, OWNER, GRP)) err(1, "chown");
			put(p);
			if (chmod(p, m)) err(1, "chmod");
			bad += mode_of(p) != m;
			check(p, m, OWNER, GRP, &r);
			if (chown(p, NUID, -1)) err(1, "chown");
			check(p, m, NUID, GRP, &r2);
			if (chown(p, -1, NGID)) err(1, "chgrp");
			bad += mode_of(p) != m;
			check(p, m, NUID, NGID, &r3);
		}
		pr(dir ? "dir: chmod" : "file: chmod", &r, bad);
		pr("  then chown", &r2, 0);
		pr("  then chgrp", &r3, 0);
	}

	/* Anything goes, and chmod twice. */
	srandom(20261223);
	for (dir = 0; dir < 2; dir++) {
		const char *p = dir ? d : f;

		memset(&r, 0, sizeof(r)); sr = r; bad = 0; shown = 0;
		for (i = 0; i < n; i++) {
			NE = random() % 7;
			for (k = 0; k < NE; k++) {
				E[k].user = random() % 2;
				E[k].deny = random() % 3 != 0;
				E[k].perm = random() % 7 + 1;
				E[k].id = E[k].user ? OWNER + random() % 4 :
				    GRP + random() % 2;
				E[k].flags = 0;
				if (dir && random() % 2)
					E[k].flags = (random() % 3 + 1) *
					    ACL_ENTRY_FILE_INHERIT |
					    (random() % 2 ?
					    ACL_ENTRY_INHERIT_ONLY : 0);
			}
			if (chown(p, OWNER, GRP)) err(1, "chown");
			put(p);
			if (chmod(p, random() & 0777)) err(1, "chmod");
			m = random() & 0777;
			if (chmod(p, m)) err(1, "chmod");
			bad += mode_of(p) != m;
			check(p, m, OWNER, GRP, &r);
			/* Sorted: only where nothing names owner or group. */
			for (k = 0; k < NE; k++)
				if (E[k].deny && E[k].id == (E[k].user ?
				    OWNER : GRP))
					break;
			if (k == NE && falls(m)) {
				sortacl(p);
				check(p, m, OWNER, GRP, &sr);
			}
		}
		pr(dir ? "dir: random" : "file: random", &r, bad);
		pr("  then DENY first", &sr, 0);
	}

	/* Deleting from a directory, with DELETE_CHILD denied by name. */
	memset(&r, 0, sizeof(r)); shown = 0;
	for (m = 0; m < 512; m++) for (u = 0; u < 2; u++)
	for (g = 0; g < 2; g++) for (k = 0; k < (int)NS; k++) {
		int got, w, sticky;

		for (sticky = 0; sticky < 2; sticky++) {
			NE = 0;
			if (u) E[NE++] = (struct ent){ 1, 1, 8, 0, OWNER };
			if (g) E[NE++] = (struct ent){ 0, 1, 8, 0, GRP };
			if (chown(d, OWNER, GRP)) err(1, "chown");
			put(d);
			if (chmod(d, m | (sticky ? S_ISVTX : 0)))
				err(1, "chmod");
			close(open("d/x", O_CREAT, 0600));
			w = (want(&S[k], m, OWNER, GRP) & 3) == 3 &&
			    (!sticky || S[k].uid == OWNER);
			be(&S[k]);
			got = unlink("d/x") == 0;
			root();
			unlink("d/x");
			r.n++;
			r.wide += got && !w;
			r.narrow += w && !got;
			if (got != w && shown < 4) {
				shown++;
				printf("! delete mode %04o %s: %d, not %d\n",
				    m | (sticky ? 01000 : 0), S[k].name, got,
				    w);
				show(d);
			}
		}
	}
	pr("dir: delete", &r, 0);

	/* As many entries as one can set. */
	{
		acl_t a = acl_init(124);

		for (k = 0; k < 123; k++)
			add(&a, ACL_USER, OWNER, bits(k % 7 + 1), 1,
			    ACL_ENTRY_FILE_INHERIT |
			    ACL_ENTRY_DIRECTORY_INHERIT);
		add(&a, ACL_EVERYONE, 0, bits(5), 0, 0);
		if (chown(d, OWNER, GRP) || acl_set_file(d, ACL_TYPE_NFS4, a))
			err(1, "many");
		for (m = 0, bad = 0, k = 0; m < 512; m++)
			if (chmod(d, m))
				k++;
			else
				bad += mode_of(d) != m;
		printf("124 entries, 512 chmods: failed %d wrong mode %ld\n",
		    k, bad);
	}
	return (0);
}
