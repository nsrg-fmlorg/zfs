// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Copyright (c) 2026, Showta Ishizaki
 */

/*
 * zcoldd serves a block device whose contents live in an S3 compatible object
 * store, over the NBD protocol on a local socket.  It is meant for a cold vdev
 * of a pool.
 */

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nbd.h"
#include "store.h"

#define	SAFE_CHARS	"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ" \
	"0123456789-._"

static volatile sig_atomic_t quit, upload;

static void
on_signal(int sig)
{
	if (sig == SIGUSR1)
		upload = 1;
	else
		quit = 1;
}

static void
usage(void)
{
	(void) fprintf(stderr,
	    "usage: zcoldd [-c size | -R] [-F] [-a cafile] [-d seconds]\n"
	    "           [-l size] [-n uploads] [-p prefix] [-r region]\n"
	    "           [-t seconds] -b bucket -s statedir -u url socket\n");
	exit(2);
}

static uint64_t
parse_num(const char *str, int size, uint64_t min, uint64_t max)
{
	static const char units[] = "KMGTP";
	unsigned long long v;
	const char *u;
	int shift = 0;
	char *end;

	errno = 0;
	v = strtoull(str, &end, 10);
	if (size && *end != '\0' && (u = strchr(units, *end)) != NULL) {
		shift = 10 * (int)(u - units + 1);
		end++;
	}
	if (errno != 0 || str[0] < '0' || str[0] > '9' || *end != '\0' ||
	    v > UINT64_MAX >> shift || v << shift < min || v << shift > max) {
		warnlog("bad number: %s", str);
		usage();
	}
	return (v << shift);
}

/* Names become part of URLs as they are. */
static void
check_name(const char *what, const char *name, const char *extra)
{
	char ok[sizeof (SAFE_CHARS) + 2];

	(void) snprintf(ok, sizeof (ok), "%s%s", SAFE_CHARS, extra);
	if (strlen(name) > 255 || name[strspn(name, ok)] != '\0') {
		warnlog("bad %s: %s", what, name);
		usage();
	}
}

/*
 * The keys come from the environment, where other users can't see them.
 */
static char *
credentials(void)
{
	const char *id = getenv("AWS_ACCESS_KEY_ID");
	const char *secret = getenv("AWS_SECRET_ACCESS_KEY");
	size_t len;
	char *up;

	if (id == NULL || secret == NULL || strchr(id, ':') != NULL) {
		warnlog("AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY must be "
		    "in the environment");
		exit(1);
	}
	len = strlen(id) + strlen(secret) + 2;
	if ((up = malloc(len)) == NULL) {
		warnlog("out of memory");
		exit(1);
	}
	(void) snprintf(up, len, "%s:%s", id, secret);
	return (up);
}

static int
listen_on(const char *path)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	struct stat sb;
	mode_t mask;
	int fd, err;

	if (strlen(path) >= sizeof (sun.sun_path)) {
		warnlog("%s: name too long", path);
		return (-1);
	}
	(void) strcpy(sun.sun_path, path);
	/* The lock on the state says that no other instance uses this. */
	if (lstat(path, &sb) == 0 && S_ISSOCK(sb.st_mode))
		(void) unlink(path);

	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) {
		warnlog("socket: %s", strerror(errno));
		return (-1);
	}
	mask = umask(0177);
	err = bind(fd, (struct sockaddr *)&sun, sizeof (sun));
	(void) umask(mask);
	if (err != 0 || listen(fd, 16) != 0) {
		warnlog("%s: %s", path, strerror(errno));
		(void) close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * The kernel may need this process to write out dirty memory, so it must not
 * wait for that itself.
 */
static void
avoid_memory_deadlock(void)
{
#ifdef PR_SET_IO_FLUSHER
	if (prctl(PR_SET_IO_FLUSHER, 1, 0, 0, 0) != 0)
		warnlog("can't become an I/O flusher: %s", strerror(errno));
#endif
#ifdef MCL_ONFAULT
	if (mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT) != 0)
		warnlog("can't lock memory: %s", strerror(errno));
#endif
}

static void
serve(int lfd, const s3_conf_t *conf)
{
	struct pollfd pfd = { .fd = lfd, .events = POLLIN };

	while (!quit) {
		int n = poll(&pfd, 1, 1000);

		if (upload) {
			upload = 0;
			store_upload_all();
		}
		if (n > 0) {
			int fd = accept(lfd, NULL, NULL);

			if (fd >= 0)
				nbd_serve(fd, conf);
		}
	}
}

static void
catch_signals(void)
{
	struct sigaction sa = { .sa_handler = on_signal };

	(void) sigaction(SIGTERM, &sa, NULL);
	(void) sigaction(SIGINT, &sa, NULL);
	(void) sigaction(SIGUSR1, &sa, NULL);
	sa.sa_handler = SIG_IGN;
	(void) sigaction(SIGPIPE, &sa, NULL);
}

int
main(int argc, char **argv)
{
	store_conf_t conf = {
		.stc_s3.sc_region = "us-east-1",
		.stc_prefix = "",
		.stc_limit = 10ULL << 30,
		.stc_delay = 30,
		.stc_timeout = 30,
		.stc_uploads = 4,
	};
	store_mode_t mode = STORE_OPEN;
	char prefix[260];
	int c, lfd;

	while ((c = getopt(argc, argv, "a:b:c:d:Fl:n:p:r:Rs:t:u:")) != -1) {
		switch (c) {
		case 'a':
			conf.stc_s3.sc_cacert = optarg;
			break;
		case 'b':
			check_name("bucket", optarg, "");
			conf.stc_s3.sc_bucket = optarg;
			break;
		case 'c':
			mode = STORE_CREATE;
			conf.stc_size = parse_num(optarg, 1, STORE_MIN_SIZE,
			    STORE_MAX_SIZE) & ~(uint64_t)(CHUNK_SIZE - 1);
			break;
		case 'd':
			conf.stc_delay = parse_num(optarg, 0, 0, 86400);
			break;
		case 'F':
			conf.stc_force = 1;
			break;
		case 'l':
			conf.stc_limit = parse_num(optarg, 1, 16 << 20,
			    STORE_MAX_SIZE);
			break;
		case 'n':
			conf.stc_uploads = parse_num(optarg, 0, 1, 64);
			break;
		case 'p':
			check_name("prefix", optarg, "/");
			(void) snprintf(prefix, sizeof (prefix), "%s%s",
			    optarg, optarg[0] == '\0' ||
			    optarg[strlen(optarg) - 1] == '/' ? "" : "/");
			conf.stc_prefix = prefix;
			break;
		case 'r':
			check_name("region", optarg, "");
			conf.stc_s3.sc_region = optarg;
			break;
		case 'R':
			mode = STORE_RECOVER;
			break;
		case 's':
			conf.stc_dir = optarg;
			break;
		case 't':
			conf.stc_timeout = parse_num(optarg, 0, 1, 3600);
			break;
		case 'u':
			while (optarg[0] != '\0' &&
			    optarg[strlen(optarg) - 1] == '/')
				optarg[strlen(optarg) - 1] = '\0';
			conf.stc_s3.sc_url = optarg;
			break;
		default:
			usage();
		}
	}
	if (argc - optind != 1 || conf.stc_dir == NULL ||
	    conf.stc_s3.sc_url == NULL || conf.stc_s3.sc_bucket == NULL ||
	    (mode == STORE_RECOVER && conf.stc_size != 0))
		usage();
	conf.stc_s3.sc_userpwd = credentials();

	catch_signals();
	if (s3_global_init() != 0) {
		warnlog("can't initialize libcurl");
		return (1);
	}
	avoid_memory_deadlock();
	if (store_open(&conf, mode) != 0 || (lfd = listen_on(argv[optind])) < 0)
		return (1);
	warnlog("serving %llu bytes on %s", (unsigned long long)store_size(),
	    argv[optind]);
	serve(lfd, &conf.stc_s3);
	(void) unlink(argv[optind]);
	store_close();
	return (0);
}
