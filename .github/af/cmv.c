/*
 * What creation under an inheritable ACL gives: the mode, the ACL, and
 * what three users can really do with the result.
 *   cmv make DIR PREFIX [special]	make the cases below DIR
 *   cmv dump DIR			mode and ACL of everything below DIR
 */
#include <sys/types.h>
#include <sys/acl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const struct { uid_t u; gid_t g; } us[] = {
	{ 2101, 3100 }, { 2102, 3100 }, { 2103, 3101 } };
#define HEAD "everyone@:full_set::allow\n"
static const struct { const char *n, *a; } cases[] = {
 { "none", "" },
 { "allow3", "owner@:full_set:fd:allow\ngroup@:rwxpaRcs:fd:allow\neveryone@:rxaRcs:fd:allow\n" },
 { "group-modify", "owner@:modify_set:fd:allow\ngroup@:modify_set:fd:allow\neveryone@::fd:allow\n" },
 { "ro-all", "everyone@:rxaRcs:fd:allow\n" },
 { "deny-w-everyone", "everyone@:wp:fd:deny\n" },
 { "deny-w-group", "group@:wp:fd:deny\n" },
 { "deny-r-everyone", "owner@:rwxp:fd:allow\neveryone@:r:fd:deny\n" },
 { "deny-rwx-everyone", "everyone@:rwxp:fd:deny\n" },
 { "deny-delete", "everyone@:d:fd:deny\n" },
 { "deny-delete_child", "everyone@:D:fd:deny\n" },
 { "deny-mix-fd", "everyone@:wpdDCo:fd:deny\n" },
 { "deny-mix-f", "everyone@:wpdDCo:f:deny\n" },
 { "deny-mix-d", "everyone@:wpdDCo:d:deny\n" },
 { "deny-mix-fdn", "everyone@:wpdDCo:fdn:deny\n" },
 { "deny-mix-fdi", "everyone@:wpdDCo:fdi:deny\n" },
 { "deny-group-allow-all", "group@:wp:fd:deny\neveryone@:rwxpaRcs:fd:allow\n" },
 { "allow-then-deny-D", "group@:full_set:fd:allow\neveryone@:dD:fd:deny\n" },
 { "deny-attr", "everyone@:aRcAW:fd:deny\n" },
 { "named-owner", "user:2101:rwxp:fd:allow\n" },
 { "named-ogroup", "group:3100:rwxp:fd:allow\n" },
 { "named-member", "user:2102:rwxp:fd:allow\n" },
 { "named-deny", "user:2102:wp:fd:deny\n" },
 { "named-other", "group:3101:rwxp:fd:allow\ngroup@:rx:fd:allow\n" },
 { "audit", "everyone@:wd:fdS:audit\n" },
};
static const mode_t umasks[] = { 000, 002, 022, 077, 070, 027 };
static const char *pfx;

static int
as(int u, mode_t um, int (*fn)(const char *, const char *), const char *a, const char *b)
{
	int st;
	pid_t p;

	fflush(stdout);
	if ((p = fork()) == 0) {
		if (setgroups(1, &us[u].g) || setgid(us[u].g) || setuid(us[u].u))
			_exit(99);
		umask(um);
		_exit(fn(a, b) == 0 ? 0 : errno);
	}
	waitpid(p, &st, 0);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : 98);
}
static mode_t fmode = 0777, dmode = 0777;
static int cl(int f) { if (f < 0) return (-1); close(f); return (0); }
static int f_mk(const char *a, const char *b) { return (cl(open(a, O_CREAT|O_EXCL|O_WRONLY, fmode))); }
static int f_md(const char *a, const char *b) { return (mkdir(a, dmode)); }
static int f_r(const char *a, const char *b) { return (cl(open(a, O_RDONLY))); }
static int f_w(const char *a, const char *b) { return (cl(open(a, O_WRONLY))); }
static int f_x(const char *a, const char *b) { return (cl(open(a, O_EXEC))); }
static int f_s(const char *a, const char *b) { return (chdir(a)); }
static int f_u(const char *a, const char *b) { return (unlink(a)); }
static int f_acl(const char *a, const char *b)
{
	acl_t x = acl_from_text(HEAD);
	return (acl_set_file(a, ACL_TYPE_NFS4, x));
}
static int f_fifo(const char *a, const char *b) { return (mkfifo(a, 0777)); }
static int f_sym(const char *a, const char *b) { return (symlink("x", a)); }
static int f_sock(const char *a, const char *b)
{
	struct sockaddr_un s = { .sun_family = AF_UNIX };
	int f = socket(AF_UNIX, SOCK_STREAM, 0);
	const char *q = strrchr(a, '/');
	char d[1024];
	snprintf(d, sizeof d, "%.*s", (int)(q - a), a);
	if (chdir(d)) return (-1);
	strlcpy(s.sun_path, q + 1, sizeof s.sun_path);
	return (bind(f, (struct sockaddr *)&s, sizeof s));
}

static void
show(const char *path)
{
	struct stat sb;
	char *t, *q, *e;
	acl_t a;

	if (lstat(path, &sb)) { printf("stat errno %d", errno); return; }
	printf("%06o %d:%d |", sb.st_mode, (int)sb.st_uid, (int)sb.st_gid);
	if ((a = acl_get_link_np(path, ACL_TYPE_NFS4)) == NULL) {
		printf(" acl errno %d", errno); return;
	}
	t = acl_to_text_np(a, NULL, ACL_TEXT_NUMERIC_IDS);
	for (q = t; (e = strsep(&q, "\n")) != NULL; ) {
		while (*e == ' ') e++;
		if (*e) printf(" %s", e);
	}
	acl_free(t); acl_free(a);
}
static char res[64];
static void put(int c, int r) { char b[2] = { r == 0 ? c : '-', 0 }; strcat(res, b); }

static void
access_file(const char *p)
{
	char b[1200];
	int u;

	res[0] = 0;
	for (u = 0; u < 3; u++) {
		put('r', as(u, 0, f_r, p, 0)); put('w', as(u, 0, f_w, p, 0));
		put('x', as(u, 0, f_x, p, 0));
		snprintf(b, sizeof b, "%s.%d", p, u);
		put('u', as(u, 0, f_u, b, 0));
		if (u) { snprintf(b, sizeof b, "%s.a%d", p, u); put('C', as(u, 0, f_acl, b, 0)); }
		strcat(res, u < 2 ? "/" : "");
	}
	printf(" | %s", res);
}
static void
access_dir(const char *p)
{
	char b[1200];
	int u, r;

	res[0] = 0;
	for (u = 0; u < 3; u++) {
		put('r', as(u, 0, f_r, p, 0)); put('s', as(u, 0, f_s, p, 0));
		snprintf(b, sizeof b, "%s/tf", p);
		put('f', r = as(u, 0, f_mk, b, 0)); unlink(b);
		snprintf(b, sizeof b, "%s/td", p);
		put('m', as(u, 0, f_md, b, 0)); rmdir(b);
		snprintf(b, sizeof b, "%s/tk", p);	/* root's, and no ACL of its own */
		cl(open(b, O_CREAT|O_WRONLY, 0644)); { acl_t a = acl_from_text("everyone@:r::allow"); acl_set_file(b, ACL_TYPE_NFS4, a); acl_free(a); }
		put('u', as(u, 0, f_u, b, 0)); unlink(b);
		strcat(res, u < 2 ? "/" : "");
	}
	printf(" | %s", res);
}
/* Make it as the first user; where that is refused, as root for him. */
static void
make(const char *key, const char *obj, const char *p, int dir, mode_t um, int acc)
{
	int r = as(0, um, dir ? f_md : f_mk, p, 0), i;
	char b[1200];

	if (r) {
		mode_t o = umask(um);
		(dir ? f_md : f_mk)(p, 0); umask(o); lchown(p, us[0].u, -1);
	}
	if (acc && !dir)
		for (i = 0; i < 3; i++) {
			mode_t o;
			snprintf(b, sizeof b, "%s.%d", p, i);
			if (as(0, um, f_mk, b, 0)) { o = umask(um); f_mk(b, 0); umask(o); lchown(b, us[0].u, -1); }
			snprintf(b, sizeof b, "%s.a%d", p, i);
			if (i && as(0, um, f_mk, b, 0)) { o = umask(um); f_mk(b, 0); umask(o); lchown(b, us[0].u, -1); }
		}
	printf("%s %s | create %s | ", key, obj, r ? "REFUSED" : "ok");
	show(p);
	if (acc) (dir ? access_dir : access_file)(p);
	printf("\n");
}
static void
one(const char *key, const char *p, int (*fn)(const char *, const char *), const char *obj, mode_t um)
{
	int r = as(0, um, fn, p, 0);
	printf("%s %s | create %s | ", key, obj, r ? "REFUSED" : "ok");
	if (r) printf("errno %d", r); else show(p);
	printf("\n");
}

int
main(int argc, char **argv)
{
	char top[600], b[1200], key[300], txt[800];
	size_t c, m;
	int special = argc > 4;
	acl_t a;

	umask(0);
	if (argc > 2 && strcmp(argv[1], "dump") == 0) {
		char *pp[] = { argv[2], NULL };
		FTS *f = fts_open(pp, FTS_PHYSICAL, NULL);
		FTSENT *e;
		while ((e = fts_read(f)) != NULL)
			if (e->fts_info != FTS_DP) { printf("%s ", e->fts_path + strlen(argv[2])); show(e->fts_accpath); printf("\n"); }
		return (0);
	}
	if (argc < 4) errx(1, "usage");
	pfx = argv[3];
	for (c = 0; c < sizeof cases / sizeof *cases; c++) {
		if (!special && strcmp(cases[c].n, "audit") == 0) continue;
		snprintf(txt, sizeof txt, "%s%s", HEAD, cases[c].a);
		if ((a = acl_from_text(txt)) == NULL) { printf("%s %s parse errno %d\n", pfx, cases[c].n, errno); continue; }
		for (m = 0; m < sizeof umasks / sizeof *umasks; m++) {
			mode_t um = umasks[m];
			snprintf(top, sizeof top, "%s/%s-%03o", argv[2], cases[c].n, um);
			if (mkdir(top, 0777) || chown(top, 0, us[0].g)) err(1, "%s", top);
			if (special) chmod(top, 02777);
			if (acl_set_file(top, ACL_TYPE_NFS4, a)) { printf("%s %s setacl errno %d\n", pfx, cases[c].n, errno); break; }
			snprintf(key, sizeof key, "%s %s um=%03o", pfx, cases[c].n, um);
			if (special) {
				snprintf(b, sizeof b, "%s/fifo", top); one(key, b, f_fifo, "fifo", um);
				snprintf(b, sizeof b, "%s/sock", top); one(key, b, f_sock, "sock", um);
				snprintf(b, sizeof b, "%s/sym", top); one(key, b, f_sym, "symlink", um);
				fmode = 0666; snprintf(b, sizeof b, "%s/f666", top); one(key, b, f_mk, "file0666", um);
				fmode = 06755; snprintf(b, sizeof b, "%s/f6755", top); one(key, b, f_mk, "file06755", um);
				dmode = 03770; snprintf(b, sizeof b, "%s/d3770", top); one(key, b, f_md, "dir03770", um);
				fmode = dmode = 0777;
				snprintf(b, sizeof b, "%s/d", top); make(key, "sgid-d1", b, 1, um, 0);
				strlcat(b, "/d", sizeof b); make(key, "sgid-d2", b, 1, um, 0);
				strlcat(b, "/f", sizeof b); make(key, "sgid-d2f", b, 0, um, 0);
				continue;
			}
			snprintf(b, sizeof b, "%s/f", top); make(key, "f1", b, 0, um, 1);
			snprintf(b, sizeof b, "%s/d", top); make(key, "d1", b, 1, um, 1);
			snprintf(b, sizeof b, "%s/d/f", top); make(key, "f2", b, 0, um, 1);
			snprintf(b, sizeof b, "%s/d/d", top); make(key, "d2", b, 1, um, 1);
			snprintf(b, sizeof b, "%s/d/d/f", top); make(key, "f3", b, 0, um, 0);
			snprintf(b, sizeof b, "%s/d/d/d", top); make(key, "d3", b, 1, um, 0);
			snprintf(b, sizeof b, "%s/d/d/d/f", top); make(key, "f4", b, 0, um, 0);
		}
	}
	return (0);
}
