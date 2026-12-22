#define	_GNU_SOURCE
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	XN	"system.nfs4_acl_xdr"
#define	MAXA	64
#define	NC	16

struct a { uint32_t t, f, i, m, w; };

static int
xset(const char *p, const struct a *v, int n)
{
	uint32_t b[2 + 5 * MAXA], *q = b;
	int k;

	*q++ = htonl(0);
	*q++ = htonl(n);
	for (k = 0; k < n; k++) {
		*q++ = htonl(v[k].t); *q++ = htonl(v[k].f);
		*q++ = htonl(v[k].i); *q++ = htonl(v[k].m);
		*q++ = htonl(v[k].w);
	}
	if (setxattr(p, XN, b, (char *)q - (char *)b, 0) != 0)
		return (errno);
	return (0);
}

/* returns count, or -errno */
static int
xget(const char *p, struct a *v)
{
	static uint32_t b[4096];
	ssize_t r;
	int k, n;

	r = getxattr(p, XN, b, sizeof (b));
	if (r < 0)
		return (-errno);
	n = ntohl(b[1]);
	if (n > MAXA)
		n = MAXA;
	for (k = 0; k < n; k++) {
		uint32_t *q = b + 2 + 5 * k;
		v[k].t = ntohl(q[0]); v[k].f = ntohl(q[1]);
		v[k].i = ntohl(q[2]); v[k].m = ntohl(q[3]);
		v[k].w = ntohl(q[4]);
	}
	return (n);
}

static void
show(const char *tag, const char *p)
{
	struct a v[MAXA];
	int k, n = xget(p, v);

	if (n < 0) {
		printf("nx: %s get %s: errno %d (%s)\n", tag, p, -n,
		    strerror(-n));
		return;
	}
	printf("nx: %s get %s: count %d\n", tag, p, n);
	for (k = 0; k < n; k++)
		printf("nx: %s  %2d type 0x%x flag 0x%x iflag %u mask 0x%08x "
		    "who 0x%x\n", tag, k, v[k].t, v[k].f, v[k].i, v[k].m,
		    v[k].w);
}

static void
mk(const char *p)
{
	int fd = open(p, O_CREAT | O_WRONLY, 0644);

	if (fd < 0) {
		printf("nx: open %s: %s\n", p, strerror(errno));
		exit(1);
	}
	close(fd);
}

static void
pset(const char *tag, const char *p, const struct a *v, int n)
{
	int e = xset(p, v, n);

	printf("nx: %s set %s %d aces: %s errno %d (%s)\n", tag, p, n,
	    e ? "FAIL" : "ok", e, e ? strerror(e) : "-");
}

/* n named entries, then optionally one of type lt as the last */
static int
tail(struct a *v, int n, int lt)
{
	int k;

	memset(v, 0, sizeof (*v) * (n + 1));
	for (k = 0; k < n; k++)
		v[k].w = 0x6000 + k;
	v[n].t = lt;
	v[n].m = 0x1;
	v[n].w = 4242;
	return (n + 1);
}

static void
sp_fill(struct a *v, int i)
{
	int k;

	memset(v, 0, sizeof (*v) * 9);
	v[0].m = 0x00010000; v[0].w = 0x41410000 + i;
	v[1].m = 0x42420000 + i; v[1].w = 0x43430000 + i;
	for (k = 2; k < 9; k++)
		v[k].w = 0x6000 + k;
}

static char sdir[512];

static const char *
sp(int i)
{
	static char b[600];

	snprintf(b, sizeof (b), "%s/s%d", sdir, i);
	return (b);
}

static int
sp_make(int i)
{
	struct a v[9];
	int e;

	sp_fill(v, i);
	e = xset(sp(i), v, 9);
	if (e == 0 && chmod(sp(i), 0644) != 0)
		e = errno;
	return (e);
}

static int
spray(int n)
{
	struct a v[MAXA];
	int i, bad = 0;

	for (i = 0; i < n; i++) {
		mk(sp(i));
		if (sp_make(i) != 0)
			bad++;
	}
	for (i = 0; i < n; i++) {
		int c = xget(sp(i), v);
		if (c != 12 || v[0].w != 0x41410000 + i ||
		    v[1].m != 0x42420000 + i)
			bad++;
	}
	printf("nx: spray %d files, bad %d\n", n, bad);
	show("spray0", sp(0));
	return (bad);
}

static void
pin(void)
{
	cpu_set_t s;

	CPU_ZERO(&s);
	CPU_SET(0, &s);
	if (sched_setaffinity(0, sizeof (s), &s) != 0)
		printf("nx: setaffinity: %s\n", strerror(errno));
}

/*
 * Look at every spray file; report those whose first two entries are not
 * what was set.  Returns how many differ; *who gets the last one.
 */
static int
scan(const char *tag, int t, int n, struct a *e0, struct a *e1, int *who)
{
	struct a v[MAXA];
	int i, c, d = 0;

	for (i = 0; i < n; i++) {
		c = xget(sp(i), v);
		if (c < 0) {
			printf("nx: %s trial %d file %d: errno %d\n", tag, t,
			    i, -c);
			d++; *who = i;
			memset(e0, 0xee, sizeof (*e0));
			memset(e1, 0xee, sizeof (*e1));
			continue;
		}
		if (v[0].t == 0 && v[0].f == 0 && v[0].m == 0x00010000 &&
		    v[0].w == 0x41410000 + i && v[1].t == 0 && v[1].f == 0 &&
		    v[1].m == 0x42420000 + i && v[1].w == 0x43430000 + i)
			continue;
		printf("nx: %s trial %d file %d changed: e0 type 0x%x flag "
		    "0x%x mask 0x%08x who 0x%x; e1 type 0x%x flag 0x%x mask "
		    "0x%08x who 0x%x\n", tag, t, i, v[0].t, v[0].f, v[0].m,
		    v[0].w, v[1].t, v[1].f, v[1].m, v[1].w);
		d++; *who = i; *e0 = v[0]; *e1 = v[1];
	}
	return (d);
}

int
main(int argc, char **argv)
{
	struct a v[MAXA], g[MAXA], e0, e1;
	char p[600];
	int i, j, n, e, t, d, who;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 3)
		return (2);
	if (strcmp(argv[1], "setget") == 0) {
		mk(argv[2]);
		for (i = 3, n = 0; i < argc && n < MAXA; i++, n++) {
			unsigned long x[5];
			char *s = argv[i], *q;
			for (j = 0; j < 5; j++) {
				x[j] = strtoul(s, &q, 0);
				s = (*q == ':') ? q + 1 : q;
			}
			v[n].t = x[0]; v[n].f = x[1]; v[n].i = x[2];
			v[n].m = x[3]; v[n].w = x[4];
		}
		pset("setget", argv[2], v, n);
		show("setget", argv[2]);
		return (0);
	}
	if (strcmp(argv[1], "ctl") == 0 || strcmp(argv[1], "d1") == 0) {
		int lt = argv[1][0] == 'd' ? 5 : 0;
		int mode = argc > 3 ? strtol(argv[3], NULL, 8) : 0644;

		mk(argv[2]);
		n = tail(v, 12, lt);
		pset(argv[1], argv[2], v, n);
		e = chmod(argv[2], mode) ? errno : 0;
		printf("nx: %s chmod %o: errno %d\n", argv[1], mode, e);
		for (i = 0; i < 3; i++)
			show(argv[1], argv[2]);
		return (0);
	}
	if (strcmp(argv[1], "e3") != 0 && strcmp(argv[1], "e2") != 0)
		return (2);
	if (argc < 5)
		return (2);
	snprintf(sdir, sizeof (sdir), "%s", argv[2]);
	n = atoi(argv[3]);
	pin();
	snprintf(p, sizeof (p), "%s/v", sdir);
	mk(p);
	if (argv[1][1] == '3') {
		uint32_t om, em;
		int hit = 0, match = 0, multi = 0;

		i = tail(v, 12, 5);
		pset("e3", p, v, i);
		e = chmod(p, 0644) ? errno : 0;
		printf("nx: e3 chmod: errno %d\n", e);
		if (spray(n) != 0)
			return (1);
		xget(sp(0), v);
		om = v[9].m; em = v[11].m;
		printf("nx: e3 mode masks owner 0x%08x group 0x%08x everyone "
		    "0x%08x\n", om, v[10].m, em);
		for (t = 0; t < atoi(argv[4]); t++) {
			int a = n - 1 - (t % NC);

			chmod(sp(a), 0664);
			e = xget(p, v);
			d = scan("e3", t, n, &e0, &e1, &who);
			if (d > 0) {
				hit++;
				if (d > 1)
					multi++;
				if (e0.t == (om & 0xffff) &&
				    e0.m == 0x1000 && e1.t == 0x2040 &&
				    e1.m == 0xffffffff && e1.w == em)
					match++;
				for (i = 0; i < n; i++)
					sp_make(i);
			} else
				sp_make(a);
			if (t == 0)
				printf("nx: e3 victim get rc %d\n", e);
		}
		printf("nx: e3 summary: trials %d, a neighbour changed in %d, "
		    "changed to the predicted bytes in %d, more than one "
		    "file in %d\n", t, hit, match, multi);
		return (0);
	} else {
		int hit = 0, copied = 0, refused = 0;

		if (spray(n) != 0)
			return (1);
		memset(v, 0, sizeof (v));
		v[0].t = 5; v[0].m = 1; v[0].w = 4242;
		for (i = 1; i < 16; i++)
			v[i].w = 0x6000 + i;
		for (t = 0; t < atoi(argv[4]); t++) {
			int a = n - 1 - (t % NC);
			int c = n - 1 - ((t + 7) % NC);

			chmod(sp(a), 0664);
			e = xset(p, v, 16);
			if (e != 0) {
				refused++;
				sp_make(a);
				continue;
			}
			chmod(sp(c), 0664);
			(void) xget(p, g);
			d = scan("e2", t, n, &e0, &e1, &who);
			if (d > 0) {
				hit++;
				j = e0.w - 0x41410000;
				if (j >= 0 && j < n && j != who &&
				    e0.m == 0x00010000 &&
				    e1.m == 0x42420000 + j &&
				    e1.w == 0x43430000 + j) {
					copied++;
					printf("nx: e2 trial %d: file %d now "
					    "holds the words set on file %d\n",
					    t, who, j);
				}
				for (i = 0; i < n; i++)
					sp_make(i);
			} else {
				sp_make(a);
				sp_make(c);
			}
		}
		printf("nx: e2 summary: trials %d, set refused %d, a "
		    "neighbour changed in %d, changed to words chosen on "
		    "another file in %d\n", t, refused, hit, copied);
		return (0);
	}
}
