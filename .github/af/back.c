/*
 * back DIR STEP	aclmode=full and DENY ACEs that name the owner and the
 *			owning group: 512 modes (every STEP-th) by 8 masks of
 *			the owner by 8 of the group, a file for each.  Says how
 *			often the mode, somebody's access or the ACL is wrong
 *			after chmod, a second chmod, chown, chgrp, chmod there,
 *			and the way back.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/xattr.h>
#include <arpa/inet.h>
#include <stdint.h>
#else
#include <sys/acl.h>
#endif
#include <err.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	U	2101
#define	U2	2105
#define	G	3100
#define	H	3101
#define	NUSER	5

/* the owner, a member of G, one of G and H, one of H, the later owner */
static const struct { uid_t u; int n; gid_t g[2]; } us[NUSER] = {
	{ U, 1, { G } }, { 2102, 1, { G } }, { 2104, 2, { G, H } },
	{ 2103, 1, { H } }, { U2, 1, { 3105 } } };
static const char *names[NUSER] = { "owner", "G", "G+H", "H", "owner2" };

static char acl[2][4096];
static long acl_len[2];

static void
get_acl(const char *p, int i)
{
#ifdef __linux__
	acl_len[i] = getxattr(p, "system.nfs4_acl_xdr", acl[i],
	    sizeof (acl[i]));
	if (acl_len[i] < 0)
		err(1, "getxattr");
#else
	acl_t a = acl_get_file(p, ACL_TYPE_NFS4);
	char *t;

	if (a == NULL || (t = acl_to_text(a, NULL)) == NULL)
		err(1, "acl_get_file");
	strlcpy(acl[i], t, sizeof (acl[i]));
	acl_len[i] = strlen(acl[i]);
	acl_free(t);
	acl_free(a);
#endif
}

#ifdef __linux__
static uint32_t *
ace(uint32_t *p, unsigned type, unsigned flags, unsigned special, unsigned mask,
    unsigned who)
{
	*p++ = htonl(type); *p++ = htonl(flags); *p++ = htonl(special);
	*p++ = htonl(mask); *p++ = htonl(who);
	return (p);
}

static unsigned
bits(int m)
{
	return ((m & 4 ? 1 : 0) | (m & 2 ? 6 : 0) | (m & 1 ? 0x20 : 0));
}
#endif

static void
set_acl(const char *p, int od, int gd)
{
#ifdef __linux__
	uint32_t buf[64], *q = buf + 2;

	buf[0] = 0;
	if (od)
		q = ace(q, 1, 0, 0, bits(od), U);
	if (gd)
		q = ace(q, 1, 0x40, 0, bits(gd), G);
	q = ace(q, 0, 0, 1, 0x1601bf, 1);
	q = ace(q, 0, 0, 1, 0x120081, 2);
	q = ace(q, 0, 0, 1, 0x120081, 3);
	buf[1] = htonl((q - buf - 2) / 5);
	if (setxattr(p, "system.nfs4_acl_xdr", buf, (char *)q - (char *)buf,
	    0))
		err(1, "setxattr");
#else
	char t[512] = "", b[128];
	acl_t a;

#define	B(m)	m & 4 ? "r" : "", m & 2 ? "wp" : "", m & 1 ? "x" : ""
	if (od) {
		snprintf(b, sizeof (b), "user:%d:%s%s%s::deny\n", U, B(od));
		strlcat(t, b, sizeof (t));
	}
	if (gd) {
		snprintf(b, sizeof (b), "group:%d:%s%s%s::deny\n", G, B(gd));
		strlcat(t, b, sizeof (t));
	}
	strlcat(t, "owner@:rwpaARWcCos::allow\ngroup@:raRcs::allow\n"
	    "everyone@:raRcs::allow\n", sizeof (t));
	if ((a = acl_from_text(t)) == NULL)
		err(1, "acl_from_text");
	if (acl_set_file(p, ACL_TYPE_NFS4, a))
		err(1, "acl_set_file");
	acl_free(a);
#endif
}

static int
access_of(int u, const char *p)
{
	pid_t pid;
	int st, f, r = 0;

	if ((pid = fork()) == 0) {
		if (setgroups(us[u].n, us[u].g) || setgid(us[u].g[0]) ||
		    setuid(us[u].u))
			_exit(99);
		if ((f = open(p, O_RDONLY)) >= 0)
			r |= 4;
		if ((f = open(p, O_WRONLY)) >= 0)
			r |= 2;
		if (access(p, X_OK) == 0)
			r |= 1;
		_exit(r);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) > 7)
		errx(1, "child");
	return (WEXITSTATUS(st));
}

#ifndef __linux__
/*
 * Write the ACL back with DENY first.  If merge is set, put owner and group
 * for their names, and one ACE for those with the same ID.
 */
static int
sort_acl(const char *p, int merge)
{
	acl_t a, n;
	acl_entry_t e, d;
	acl_tag_t tag, dtag;
	acl_entry_type_t type, dtype;
	acl_permset_t ps, dps;
	acl_flagset_t fs;
	void *q;
	int pass, id, did, count = 0;

	if ((a = acl_get_file(p, ACL_TYPE_NFS4)) == NULL ||
	    (n = acl_init(ACL_MAX_ENTRIES)) == NULL)
		err(1, "acl");
	for (pass = 0; pass < 2; pass++) {
		for (id = ACL_FIRST_ENTRY; acl_get_entry(a, id, &e) == 1;
		    id = ACL_NEXT_ENTRY) {
			acl_get_entry_type_np(e, &type);
			if ((type == ACL_ENTRY_TYPE_DENY) != (pass == 0))
				continue;
			acl_get_tag_type(e, &tag);
			q = tag == ACL_USER || tag == ACL_GROUP ?
			    acl_get_qualifier(e) : NULL;
			if (merge && tag == ACL_USER && *(uid_t *)q == U)
				tag = ACL_USER_OBJ;
			if (merge && tag == ACL_GROUP && *(gid_t *)q == G)
				tag = ACL_GROUP_OBJ;
			acl_get_permset(e, &ps);
			for (did = ACL_FIRST_ENTRY; merge && tag != ACL_USER &&
			    tag != ACL_GROUP && acl_get_entry(n, did, &d) == 1;
			    did = ACL_NEXT_ENTRY) {
				acl_get_tag_type(d, &dtag);
				acl_get_entry_type_np(d, &dtype);
				if (dtag != tag || dtype != type)
					continue;
				acl_get_permset(d, &dps);
				*dps |= *ps;
				goto next;
			}
			if (acl_create_entry(&n, &d) || acl_set_tag_type(d, tag) ||
			    acl_set_permset(d, ps) ||
			    acl_get_flagset_np(e, &fs) ||
			    acl_set_flagset_np(d, fs) ||
			    acl_set_entry_type_np(d, type))
				err(1, "acl entry");
			if ((tag == ACL_USER || tag == ACL_GROUP) &&
			    acl_set_qualifier(d, q))
				err(1, "acl_set_qualifier");
next:
			acl_free(q);
		}
	}
	if (acl_set_file(p, ACL_TYPE_NFS4, n))
		err(1, "acl_set_file");
	acl_free(a);
	acl_free(n);
	if ((a = acl_get_file(p, ACL_TYPE_NFS4)) == NULL)
		err(1, "acl");
	for (id = ACL_FIRST_ENTRY; acl_get_entry(a, id, &e) == 1;
	    id = ACL_NEXT_ENTRY)
		count++;
	acl_free(a);
	return (count);
}
#endif

#define	NSTAGE	8
static const char *stages[NSTAGE] = { "chmod", "chown away", "chmod there",
	"chgrp away", "chmod there", "chown back, chmod",
	"sorted, chmod", " and chown away" };
static int entries[2][3];
static long nstage[NSTAGE], badmode[NSTAGE], wide[NSTAGE], narrow[NSTAGE];
static long badacl[NSTAGE];

static void
check(int s, const char *p, int m, int od, int gd, const int *want)
{
	struct stat sb;
	int u, a;

	if (stat(p, &sb))
		err(1, "stat");
	nstage[s]++;
	if ((sb.st_mode & 0777) != (mode_t)m && badmode[s]++ < 4)
		printf("  %s: %03o deny %o/%o: mode %03o\n", stages[s], m, od,
		    gd, sb.st_mode & 0777);
	for (u = 0; u < NUSER; u++) {
		a = access_of(u, p);
		if (a & ~want[u] ? wide[s]++ < 4 :
		    want[u] & ~a ? narrow[s]++ < 4 : 0)
			printf("  %s: %03o deny %o/%o: %s has %o, not %o\n",
			    stages[s], m, od, gd, names[u], a, want[u]);
	}
}

static void
do_chmod(const char *p, int m)
{
	if (chmod(p, m))
		err(1, "chmod");
}

int
main(int argc, char **argv)
{
	char p[256], first[4096];
	long first_len;
	int m, od, gd, s, f, step;

	if (argc != 3)
		return (2);
	step = atoi(argv[2]);
	for (m = 0; m < 512; m += step)
	for (od = 0; od < 8; od++)
	for (gd = 0; gd < 8; gd++) {
		int o = m >> 6, g = (m >> 3) & 7, e = m & 7;

		snprintf(p, sizeof (p), "%s/b", argv[1]);
		if ((f = open(p, O_CREAT|O_EXCL|O_RDWR, 0600)) < 0)
			err(1, "open");
		close(f);
		if (chown(p, U, G))
			err(1, "chown");
		set_acl(p, od, gd);
		do_chmod(p, m);
		check(0, p, m, od, gd, (int [NUSER]){ o, g, g, e, e });
		get_acl(p, 0);
		memcpy(first, acl[0], sizeof (first));
		first_len = acl_len[0];
		do_chmod(p, m);
		get_acl(p, 1);
		badacl[0] += acl_len[0] != acl_len[1] ||
		    memcmp(acl[0], acl[1], acl_len[0]);

		if (chown(p, U2, -1))
			err(1, "chown");
		for (s = 1; s <= 2; s++) {
			check(s, p, m, od, gd, (int [NUSER]){ g & ~od, g, g,
			    e, o });
			do_chmod(p, m);
		}
		if (chown(p, -1, H))
			err(1, "chgrp");
		for (s = 3; s <= 4; s++) {
			check(s, p, m, od, gd, (int [NUSER]){ e & ~od & ~gd,
			    e & ~gd, g & ~gd, g, o });
			do_chmod(p, m);
			get_acl(p, s - 3);
		}
		badacl[4] += acl_len[0] != acl_len[1] ||
		    memcmp(acl[0], acl[1], acl_len[0]);

		if (chown(p, U, G))
			err(1, "chown");
		do_chmod(p, m);
		check(5, p, m, od, gd, (int [NUSER]){ o, g, g, e, e });
		get_acl(p, 0);
		badacl[5] += acl_len[0] != first_len ||
		    memcmp(acl[0], first, first_len);
#ifndef __linux__
		for (int merge = 0; merge == 0; merge--) {
			for (int i = 0; i < 3; i++) {
				int n = sort_acl(p, merge);

				if (n > entries[merge][i])
					entries[merge][i] = n;
			}
			do_chmod(p, m);
			get_acl(p, 0);
			badacl[6] += acl_len[0] != first_len ||
			    memcmp(acl[0], first, first_len);
			s = 6;
			check(s, p, m, od, gd, (int [NUSER]){ o, g, g, e, e });
			if (chown(p, U2, H))
				err(1, "chown");
			check(s + 1, p, m, od, gd, (int [NUSER]){
			    e & ~od & ~gd, e & ~gd, g & ~gd, g, o });
			if (chown(p, U, G))
				err(1, "chown");
			do_chmod(p, m);
		}
#endif
		unlink(p);
	}
	for (s = 0; s < NSTAGE; s++)
		printf("%-18s %ld ACLs, %ld accesses: mode wrong %ld, "
		    "more than wanted %ld, less %ld, ACL not the same %ld\n",
		    stages[s], nstage[s], nstage[s] * NUSER * 3, badmode[s],
		    wide[s], narrow[s], badacl[s]);
	printf("entries at most after sorting it 1, 2, 3 times: merged "
	    "%d %d %d, not merged %d %d %d\n", entries[1][0], entries[1][1],
	    entries[1][2], entries[0][0], entries[0][1], entries[0][2]);
	return (0);
}
