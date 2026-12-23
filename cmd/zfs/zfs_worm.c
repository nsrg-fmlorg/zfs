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
 * Copyright (c) 2026, Showta Ishizaki <zakinko@snowrabbit.org>
 */

/*
 * zfs worm: commit files as WORM, and show what is known about them.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/fs/zfs.h>

#include <libzfs.h>
#include <libzfs_core.h>

#include "zfs_wormutil.h"

typedef struct worm_unit {
	char		wu_name;
	uint64_t	wu_seconds;
} worm_unit_t;

static const worm_unit_t worm_units[] = {
	{ 's',	1 },
	{ 'm',	60 },
	{ 'h',	60 * 60 },
	{ 'd',	24 * 60 * 60 },
	{ 'w',	7 * 24 * 60 * 60 },
	{ 'y',	365 * 24 * 60 * 60 },
};

/*
 * Parse a period like 30d.  Without a unit it is in seconds.
 */
static int
worm_parse_period(const char *str, uint64_t *period)
{
	uint64_t val, unit = 1;
	char *end;

	if (strcmp(str, "forever") == 0) {
		*period = ZFS_WORM_FOREVER;
		return (0);
	}
	if (!isdigit((unsigned char)str[0]))
		return (-1);

	errno = 0;
	val = strtoull(str, &end, 10);
	if (errno != 0)
		return (-1);

	if (end[0] != '\0') {
		if (end[1] != '\0')
			return (-1);
		unit = 0;
		for (size_t i = 0; i < ARRAY_SIZE(worm_units); i++) {
			if (worm_units[i].wu_name == end[0])
				unit = worm_units[i].wu_seconds;
		}
	}
	if (unit == 0 || val == 0 || val > ZFS_WORM_RETENTION_MAX / unit)
		return (-1);

	*period = val * unit;
	return (0);
}

/*
 * Print a name such that it stays on one line, whatever is in it.
 */
static void
worm_print_name(const char *name)
{
	for (const unsigned char *c = (const unsigned char *)name;
	    *c != '\0'; c++) {
		if (iscntrl(*c) || *c == '\\')
			(void) printf("\\%03o", *c);
		else
			(void) putchar(*c);
	}
}

static const char *
worm_strerror(uint32_t cmd, int error)
{
	boolean_t hold = cmd == ZFS_WORM_CMD_HOLD ||
	    cmd == ZFS_WORM_CMD_RELEASE;

	if (error == ENOSPC && cmd != ZFS_WORM_CMD_STATUS)
		return ("out of space, or the WORM log is full");
	if (error == EINVAL && (hold || cmd == ZFS_WORM_CMD_EXPIRE))
		return ("the file is not committed");
	if (error == EEXIST && hold)
		return ("there already is a hold on the file");
	if (error == ENOENT && hold)
		return ("there is no hold on the file");
	if (error == EPERM && cmd == ZFS_WORM_CMD_EXPIRE)
		return ("not privileged, there is a hold on the file, or the "
		    "file system is in compliance mode");

	switch (error) {
	case ENOTTY:
		return ("not a file on ZFS, or WORM is not supported");
	case ENOTSUP:
		return ("WORM is not enabled on the file system");
	default:
		break;
	}
	if (cmd == ZFS_WORM_CMD_EVENT && error == EINVAL)
		return ("the file is not waiting for an event, or no "
		    "retention period given and the file system has no "
		    "default");
	if (cmd == ZFS_WORM_CMD_APPEND && error == EPERM)
		return ("not the owner, retention cannot be shortened, the "
		    "file is committed for good, or it has the immutable, "
		    "append-only or nounlink flag");
	if (cmd != ZFS_WORM_CMD_COMMIT && cmd != ZFS_WORM_CMD_APPEND &&
	    error != ERANGE)
		return (strerror(error));

	switch (error) {
	case EBUSY:
	case ETXTBSY:
		return ("the file is mapped for writing");
	case EINVAL:
		return ("not a regular file, or no retention period given and "
		    "the file system has no default");
	case EMLINK:
		return ("the file has more than one hard link");
	case ERANGE:
		return ("the retention period is not within the limits of "
		    "the file system");
	case EPERM:
		return ("not the owner, retention cannot be shortened, or the "
		    "file has the immutable, append-only or nounlink flag");
	case E2BIG:
		return ("too many extended attributes");
	default:
		return (strerror(error));
	}
}

static const char *const worm_cmd_names[] = {
	[ZFS_WORM_CMD_STATUS] = "get WORM status of",
	[ZFS_WORM_CMD_COMMIT] = "commit",
	[ZFS_WORM_CMD_HOLD] = "hold",
	[ZFS_WORM_CMD_RELEASE] = "release",
	[ZFS_WORM_CMD_EXPIRE] = "remove",
	[ZFS_WORM_CMD_EVENT] = "begin the retention of",
	[ZFS_WORM_CMD_APPEND] = "commit",
};

/*
 * O_NONBLOCK is only there so that it does not hang on a FIFO.
 */
static int
worm_ioctl(const char *path, zfs_worm_args_t *zwa)
{
	int fd, error = 0;

	fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
	if (fd < 0) {
		error = errno;
		(void) fprintf(stderr, "cannot open '%s': %s\n", path,
		    strerror(error));
		return (error);
	}

	if (ioctl(fd, ZFS_IOC_WORM, zwa) != 0) {
		error = errno;
		(void) fprintf(stderr, "cannot %s '%s': %s\n",
		    worm_cmd_names[zwa->zwa_cmd], path,
		    worm_strerror(zwa->zwa_cmd, error));
	}
	(void) close(fd);

	return (error);
}

/*
 * A command with an optional period, for every file.
 */
static int
worm_do_period(int argc, char **argv, uint32_t cmd)
{
	uint64_t period = 0;
	int c, ret = 0;

	while ((c = getopt(argc, argv, ":r:")) != -1) {
		switch (c) {
		case 'r':
			if (cmd != ZFS_WORM_CMD_EVENT &&
			    strcmp(optarg, "event") == 0) {
				period = ZFS_WORM_UNTIL_EVENT;
			} else if (worm_parse_period(optarg, &period) != 0) {
				(void) fprintf(stderr,
				    "invalid retention period '%s'\n", optarg);
				return (ZFS_WORM_USAGE);
			}
			break;
		case ':':
			(void) fprintf(stderr,
			    "missing argument for '%c' option\n", optopt);
			return (ZFS_WORM_USAGE);
		default:
			(void) fprintf(stderr, "invalid option '%c'\n",
			    optopt);
			return (ZFS_WORM_USAGE);
		}
	}
	argc -= optind;
	argv += optind;
	if (argc == 0) {
		(void) fprintf(stderr, "missing file argument\n");
		return (ZFS_WORM_USAGE);
	}

	for (int i = 0; i < argc; i++) {
		zfs_worm_args_t zwa = {
			.zwa_cmd = cmd,
			.zwa_period = period,
		};

		if (worm_ioctl(argv[i], &zwa) != 0)
			ret = 1;
	}

	return (ret);
}

static int
worm_do_commit(int argc, char **argv)
{
	return (worm_do_period(argc, argv, ZFS_WORM_CMD_COMMIT));
}

static int
worm_do_append(int argc, char **argv)
{
	return (worm_do_period(argc, argv, ZFS_WORM_CMD_APPEND));
}

static int
worm_do_event(int argc, char **argv)
{
	return (worm_do_period(argc, argv, ZFS_WORM_CMD_EVENT));
}

static const char *
worm_state_name(uint64_t state)
{
	if ((state & ZFS_WORM_STATE_COMMITTED) == 0)
		return ("-");
	if (state & ZFS_WORM_STATE_HELD)
		return ("held");
	if (state & ZFS_WORM_STATE_APPEND)
		return ("append");
	if (state & ZFS_WORM_STATE_WAITING)
		return ("waiting");

	return ((state & ZFS_WORM_STATE_RETAINED) ? "retained" : "expired");
}

static void
worm_print_status(const char *path, const zfs_worm_args_t *zwa,
    boolean_t parsable)
{
	char expiry[32] = "-", remaining[32] = "-";

	if (zwa->zwa_state & ZFS_WORM_STATE_COMMITTED) {
		if (zwa->zwa_expiry == ZFS_WORM_FOREVER) {
			(void) strlcpy(expiry, "never", sizeof (expiry));
		} else if (parsable) {
			(void) snprintf(expiry, sizeof (expiry), "%" PRIu64,
			    (uint64_t)zwa->zwa_expiry);
		} else if (zwa->zwa_state & ZFS_WORM_STATE_RETAINED) {
			/* An estimate, as the clock may stand still. */
			time_t t = time(NULL) + zwa->zwa_remaining;
			struct tm tm;

			if (localtime_r(&t, &tm) != NULL)
				(void) strftime(expiry, sizeof (expiry),
				    "%Y-%m-%d_%H:%M", &tm);
		}
		if (zwa->zwa_remaining == ZFS_WORM_FOREVER)
			(void) strlcpy(remaining, "never", sizeof (remaining));
		else
			(void) snprintf(remaining, sizeof (remaining),
			    "%" PRIu64, (uint64_t)zwa->zwa_remaining);
	}

	if (parsable) {
		(void) printf("%s\t%s\t%s\t",
		    worm_state_name(zwa->zwa_state), remaining, expiry);
	} else {
		(void) printf("%-8s  %10s  %-16s  ",
		    worm_state_name(zwa->zwa_state), remaining, expiry);
	}
	worm_print_name(path);
	(void) putchar('\n');
}

static int
worm_do_status(int argc, char **argv)
{
	boolean_t parsable = B_FALSE;
	int c, ret = 0;

	while ((c = getopt(argc, argv, "p")) != -1) {
		switch (c) {
		case 'p':
			parsable = B_TRUE;
			break;
		default:
			(void) fprintf(stderr, "invalid option '%c'\n",
			    optopt);
			return (ZFS_WORM_USAGE);
		}
	}
	argc -= optind;
	argv += optind;
	if (argc == 0) {
		(void) fprintf(stderr, "missing file argument\n");
		return (ZFS_WORM_USAGE);
	}

	if (!parsable) {
		(void) printf("%-8s  %10s  %-16s  %s\n", "STATE", "REMAINING",
		    "ESTIMATED_END", "FILE");
	}
	for (int i = 0; i < argc; i++) {
		zfs_worm_args_t zwa = { .zwa_cmd = ZFS_WORM_CMD_STATUS };

		if (worm_ioctl(argv[i], &zwa) != 0)
			ret = 1;
		else
			worm_print_status(argv[i], &zwa, parsable);
	}

	return (ret);
}

/*
 * Run a command without options on every file.
 */
static int
worm_do_simple(int argc, char **argv, uint32_t cmd)
{
	int ret = 0;

	if (getopt(argc, argv, "") != -1) {
		(void) fprintf(stderr, "invalid option '%c'\n", optopt);
		return (ZFS_WORM_USAGE);
	}
	argc -= optind;
	argv += optind;
	if (argc == 0) {
		(void) fprintf(stderr, "missing file argument\n");
		return (ZFS_WORM_USAGE);
	}

	for (int i = 0; i < argc; i++) {
		zfs_worm_args_t zwa = { .zwa_cmd = cmd };

		if (worm_ioctl(argv[i], &zwa) != 0) {
			ret = 1;
		} else if (cmd == ZFS_WORM_CMD_EXPIRE &&
		    unlink(argv[i]) != 0) {
			(void) fprintf(stderr, "cannot remove '%s': %s\n",
			    argv[i], strerror(errno));
			ret = 1;
		}
	}

	return (ret);
}

/*
 * What this does before removing the file is to end its retention.
 */
static int
worm_do_remove(int argc, char **argv)
{
	return (worm_do_simple(argc, argv, ZFS_WORM_CMD_EXPIRE));
}

static int
worm_do_hold(int argc, char **argv)
{
	return (worm_do_simple(argc, argv, ZFS_WORM_CMD_HOLD));
}

static int
worm_do_release(int argc, char **argv)
{
	return (worm_do_simple(argc, argv, ZFS_WORM_CMD_RELEASE));
}

static const char *
worm_lock_strerror(int error)
{
	switch (error) {
	case EINVAL:
		return ("not a snapshot");
	case ENOENT:
		return ("no such snapshot");
	case EPERM:
		return ("not privileged, or it is locked for longer already");
	case EBUSY:
		return ("the snapshot is going to be destroyed");
	case ERANGE:
		return ("invalid period");
	case EXDEV:
		return ("not in the same pool as the first one");
	case ENOSPC:
		return ("out of space, or the WORM log is full");
	case ENOTSUP:
		return ("the worm feature is not enabled on the pool");
	default:
		return (strerror(error));
	}
}

static int
worm_do_lock(int argc, char **argv)
{
	uint64_t period = 0;
	nvlist_t *snaps, *errlist = NULL;
	int c, error;

	while ((c = getopt(argc, argv, ":r:")) != -1) {
		if (c != 'r') {
			(void) fprintf(stderr, "%s '%c'\n", c == ':' ?
			    "missing argument for option" : "invalid option",
			    optopt);
			return (ZFS_WORM_USAGE);
		}
		if (worm_parse_period(optarg, &period) != 0 || period == 0) {
			(void) fprintf(stderr, "invalid period '%s'\n",
			    optarg);
			return (ZFS_WORM_USAGE);
		}
	}
	argc -= optind;
	argv += optind;
	if (period == 0 || argc == 0) {
		(void) fprintf(stderr, "missing %s\n", period == 0 ?
		    "period" : "snapshot argument");
		return (ZFS_WORM_USAGE);
	}

	snaps = fnvlist_alloc();
	for (int i = 0; i < argc; i++)
		fnvlist_add_boolean(snaps, argv[i]);
	error = lzc_worm_lock(snaps, period, &errlist);
	if (error != 0 && nvlist_empty(errlist)) {
		(void) fprintf(stderr, "cannot lock snapshots: %s\n",
		    worm_lock_strerror(error));
	}
	for (nvpair_t *nvp = nvlist_next_nvpair(errlist, NULL); nvp != NULL;
	    nvp = nvlist_next_nvpair(errlist, nvp)) {
		(void) fprintf(stderr, "cannot lock '%s': %s\n",
		    nvpair_name(nvp),
		    worm_lock_strerror(fnvpair_value_int32(nvp)));
	}
	nvlist_free(errlist);
	nvlist_free(snaps);

	return (error != 0);
}

typedef struct worm_command {
	const char	*wc_name;
	int		(*wc_func)(int argc, char **argv);
} worm_command_t;

static const worm_command_t worm_commands[] = {
	{ "append",	worm_do_append },
	{ "commit",	worm_do_commit },
	{ "event",	worm_do_event },
	{ "fingerprint", zfs_worm_do_fingerprint },
	{ "hold",	worm_do_hold },
	{ "lock",	worm_do_lock },
	{ "log",	zfs_worm_do_log },
	{ "release",	worm_do_release },
	{ "remove",	worm_do_remove },
	{ "status",	worm_do_status },
	{ "verify",	zfs_worm_do_verify },
};

int
zfs_worm_command(int argc, char **argv)
{
	if (argc < 2) {
		(void) fprintf(stderr, "missing worm subcommand\n");
		return (ZFS_WORM_USAGE);
	}

	for (size_t i = 0; i < ARRAY_SIZE(worm_commands); i++) {
		if (strcmp(argv[1], worm_commands[i].wc_name) == 0)
			return (worm_commands[i].wc_func(argc - 1, argv + 1));
	}
	(void) fprintf(stderr, "unknown worm subcommand '%s'\n", argv[1]);

	return (ZFS_WORM_USAGE);
}
