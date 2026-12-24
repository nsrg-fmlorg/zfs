// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://www.illumos.org/license/CDDL.
 */

/*
 * Copyright (c) 2026, Showta Ishizaki
 */

/*
 * zmove - move a file system or volume that is in use to another pool, here
 * or on another machine.
 *
 * The dataset is copied with incremental sends, each of which has less to
 * catch up on than the one before.  Then, for the last one, writes are held
 * back in the kernel.  If anything goes wrong up to that point, they are let
 * go, and the source stays in service as if nothing had happened.
 *
 * Which of the two is the one to use is never a matter of what zmove
 * remembers, but of two properties on disk:
 *
 *   source	:phase	copying		in service
 *			fenced		read-only, the destination may be active
 *			moved		read-only, the destination is active
 *   destination
 *		:phase	receiving	read-only, a copy
 *			active		in service
 *
 * The source is made read-only before the destination is activated, and it
 * becomes writable again only when the destination is known not to be active
 * and not to become so.  So there is never a moment when both can be written
 * to, not even after a crash, and "zmove recover" can always tell what to do.
 * Within one machine the kernel does the change in one step, see lzc_switch().
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>

#include <libzfs.h>
#include <libzfs_core.h>
#include <sys/zfs_ioctl.h>

#include "zmove.h"

#define	P_PREFIX	"org.openzfs.zmove:"
#define	P_ID		P_PREFIX "id"
#define	P_PEER		P_PREFIX "peer"
#define	P_PHASE		P_PREFIX "phase"
#define	P_REQUEST	P_PREFIX "request"
#define	P_RSH		P_PREFIX "rsh"
#define	P_HOOK		P_PREFIX "hook"
#define	P_READONLY	P_PREFIX "readonly"
#define	P_CANMOUNT	P_PREFIX "canmount"

#define	PH_COPYING	"copying"
#define	PH_FENCED	"fenced"
#define	PH_MOVED	"moved"
#define	PH_RECEIVING	"receiving"
#define	PH_ACTIVE	"active"

#define	HOLD_TAG	"zmove"
#define	INHERITED	"-"

/* Exit codes, see zmove(8) */
#define	EXIT_MOVED	0
#define	EXIT_KEPT	1
#define	EXIT_USAGE	2
#define	EXIT_UNKNOWN	3

#define	CMD_TIMEOUT_MS	(60 * 1000)

/* How often to try for the lock of a zmove that may be dying. */
#define	LOCK_TRIES	100

typedef struct prop {
	struct prop *p_next;
	char *p_name;
	char *p_value;
	char *p_source;
} prop_t;

typedef struct snap {
	struct snap *s_next;
	char *s_name;		/* what follows the '@' */
	char *s_guid;
} snap_t;

typedef struct move {
	libzfs_handle_t *m_zfs;
	const char *m_src;
	const char *m_dst;
	const char *m_rsh;	/* NULL if the destination is here */
	char *m_hook;
	char *m_id;
	int m_lockfd;
	int m_holdfd;		/* writes are held as long as it is open */
	boolean_t m_volume;
	boolean_t m_encrypted;
	boolean_t m_wait;	/* for "zmove cutover" */
	boolean_t m_destroy;
	uint64_t m_window;	/* ms the writes may be held for */
	uint64_t m_interval;
	int m_attempts;
	char *m_readonly;	/* of the source, or INHERITED */
	char *m_canmount;	/* of the source */
	uint64_t m_started;	/* when the cutover began */
} move_t;

typedef enum cutover {
	CUTOVER_DONE,
	CUTOVER_FAILED,		/* the source is back in service */
	CUTOVER_FATAL,		/* so it is, and trying again is no use */
	CUTOVER_UNKNOWN		/* the destination may be active */
} cutover_t;

static __attribute__((format(printf, 1, 2))) void
say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	(void) vprintf(fmt, ap);
	va_end(ap);
	(void) printf("\n");
	(void) fflush(stdout);
}

static __attribute__((format(printf, 1, 2))) void
warn(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	(void) fprintf(stderr, "zmove: ");
	(void) vfprintf(stderr, fmt, ap);
	(void) fprintf(stderr, "\n");
	va_end(ap);
}

static __attribute__((noreturn)) void
usage(void)
{
	(void) fprintf(stderr,
	    "usage: zmove start [-Dvw] [-a attempts] [-H hook] [-i seconds]\n"
	    "           [-r rsh] [-t seconds] source destination\n"
	    "       zmove cutover source\n"
	    "       zmove abort source\n"
	    "       zmove recover [-Dv] source\n"
	    "       zmove status [source]\n");
	exit(EXIT_USAGE);
}

/*
 * Commands on either side
 */

static uint64_t
timeout_ms(uint64_t ms)
{
	return (now_ms() + ms);
}

/* Run a command where the destination is. */
static int
dst_run(move_t *m, cmd_t *cmd, uint64_t deadline, char **outp)
{
	return (cmd_run(cmd_remote(m->m_rsh, cmd), deadline, outp));
}

/* Whether it can't be told if a command was, or still will be, run. */
static boolean_t
is_unknown(move_t *m, int error)
{
	return (error < 0 || (m->m_rsh != NULL && error == RUN_RSH_ERROR));
}

/*
 * Cut off and return the first field of *linep, up to sep.
 */
static char *
next_field(char **linep, char sep)
{
	char *field = *linep;
	char *end;

	if (field == NULL)
		return (NULL);
	end = strchr(field, sep);
	if (end != NULL)
		*end++ = '\0';
	*linep = end;
	return (field);
}

static void
free_props(prop_t *props)
{
	while (props != NULL) {
		prop_t *next = props->p_next;

		free(props->p_name);
		free(props->p_value);
		free(props->p_source);
		free(props);
		props = next;
	}
}

/*
 * The properties of a dataset, here or where the destination is.
 */
static int
get_props(move_t *m, boolean_t dst, const char *what, prop_t **propsp)
{
	cmd_t *cmd = cmd_new("zfs", "get", "-Hp", "-o",
	    "property,value,source", what, dst ? m->m_dst : m->m_src, NULL);
	char *out, *rest;
	prop_t **tail = propsp;
	int error;

	*propsp = NULL;
	if (dst)
		error = dst_run(m, cmd, timeout_ms(CMD_TIMEOUT_MS), &out);
	else
		error = cmd_run(cmd, timeout_ms(CMD_TIMEOUT_MS), &out);
	if (error != 0) {
		free(out);
		return (error);
	}

	rest = out;
	while (rest != NULL && *rest != '\0') {
		char *line = next_field(&rest, '\n');
		char *name = next_field(&line, '\t');
		char *value = next_field(&line, '\t');
		char *source = next_field(&line, '\t');
		prop_t *p;

		if (source == NULL || line != NULL) {
			warn("can't make sense of property '%s', its value "
			    "may contain a tab or newline", name);
			free(out);
			free_props(*propsp);
			*propsp = NULL;
			return (RUN_FAILED);
		}
		p = xmalloc(sizeof (prop_t));
		p->p_name = xstrdup(name);
		p->p_value = xstrdup(value);
		p->p_source = xstrdup(source);
		*tail = p;
		tail = &p->p_next;
	}
	free(out);
	return (0);
}

static const prop_t *
find_prop(const prop_t *props, const char *name)
{
	for (; props != NULL; props = props->p_next) {
		if (strcmp(props->p_name, name) == 0)
			return (props);
	}
	return (NULL);
}

static const char *
prop_value(const prop_t *props, const char *name)
{
	const prop_t *p = find_prop(props, name);

	return (p != NULL ? p->p_value : "-");
}

/* "received" counts as well: it was set on this very dataset. */
static boolean_t
prop_is_local(const prop_t *p)
{
	return (strcmp(p->p_source, "local") == 0 ||
	    strcmp(p->p_source, "received") == 0);
}

/* The value of one of our own properties, which must not be inherited. */
static const char *
own_prop(const prop_t *props, const char *name)
{
	const prop_t *p = find_prop(props, name);

	return (p != NULL && prop_is_local(p) ? p->p_value : "-");
}

static void
free_snaps(snap_t *snaps)
{
	while (snaps != NULL) {
		snap_t *next = snaps->s_next;

		free(snaps->s_name);
		free(snaps->s_guid);
		free(snaps);
		snaps = next;
	}
}

/*
 * The snapshots of a dataset, oldest first.
 */
static int
get_snaps(move_t *m, boolean_t dst, uint64_t deadline, snap_t **snapsp)
{
	cmd_t *cmd = cmd_new("zfs", "list", "-Hp", "-d", "1", "-t", "snapshot",
	    "-o", "name,guid", "-s", "createtxg", dst ? m->m_dst : m->m_src,
	    NULL);
	char *out, *rest;
	snap_t **tail = snapsp;
	int error;

	*snapsp = NULL;
	if (dst)
		error = dst_run(m, cmd, deadline, &out);
	else
		error = cmd_run(cmd, deadline, &out);
	rest = out;
	while (error == 0 && rest != NULL && *rest != '\0') {
		char *line = next_field(&rest, '\n');
		char *name = next_field(&line, '\t');
		char *at = strchr(name, '@');
		snap_t *s;

		if (at == NULL || line == NULL) {
			error = RUN_FAILED;
			break;
		}
		s = xmalloc(sizeof (snap_t));
		s->s_name = xstrdup(at + 1);
		s->s_guid = xstrdup(line);
		*tail = s;
		tail = &s->s_next;
	}
	free(out);
	return (error);
}

static const snap_t *
last_snap(const snap_t *snaps)
{
	while (snaps != NULL && snaps->s_next != NULL)
		snaps = snaps->s_next;
	return (snaps);
}

static const snap_t *
find_snap_guid(const snap_t *snaps, const char *guid)
{
	for (; snaps != NULL; snaps = snaps->s_next) {
		if (strcmp(snaps->s_guid, guid) == 0)
			return (snaps);
	}
	return (NULL);
}

static boolean_t
is_our_snap(const char *name)
{
	return (strncmp(name, "zmove-", strlen("zmove-")) == 0);
}

/*
 * Set properties, given as "name=value" up to a NULL.
 */
static cmd_t *
set_cmd(const char *dsname, va_list ap)
{
	cmd_t *cmd = cmd_new("zfs", "set", "-u", NULL);
	const char *arg;

	while ((arg = va_arg(ap, const char *)) != NULL)
		cmd_add(cmd, arg);
	cmd_add(cmd, dsname);
	return (cmd);
}

static __attribute__((sentinel)) int
src_set(move_t *m, ...)
{
	cmd_t *cmd;
	va_list ap;

	va_start(ap, m);
	cmd = set_cmd(m->m_src, ap);
	va_end(ap);
	return (cmd_run(cmd, 0, NULL));
}

static __attribute__((sentinel)) int
dst_set(move_t *m, ...)
{
	cmd_t *cmd;
	va_list ap;

	va_start(ap, m);
	cmd = set_cmd(m->m_dst, ap);
	va_end(ap);
	return (dst_run(m, cmd, timeout_ms(CMD_TIMEOUT_MS), NULL));
}

/*
 * Whether the source is read-only and in some phase on disk, no matter what
 * zfs(8) said about setting that: it may have failed at something else, such
 * as remounting.  "zfs get" is no help, it tells how the source is mounted.
 */
static boolean_t
src_is(move_t *m, boolean_t readonly, const char *phase)
{
	zfs_handle_t *zhp = zfs_open(m->m_zfs, m->m_src, ZFS_TYPE_DATASET);
	nvlist_t *nvl;
	const char *found = "";
	uint64_t value = 0;

	if (zhp == NULL)
		return (B_FALSE);
	if (nvlist_lookup_nvlist(zfs_get_all_props(zhp), "readonly",
	    &nvl) == 0)
		(void) nvlist_lookup_uint64(nvl, ZPROP_VALUE, &value);
	if (nvlist_lookup_nvlist(zfs_get_user_props(zhp), P_PHASE, &nvl) == 0)
		(void) nvlist_lookup_string(nvl, ZPROP_VALUE, &found);
	readonly = ((value != 0) == readonly);
	if (phase != NULL && strcmp(found, phase) != 0)
		readonly = B_FALSE;
	zfs_close(zhp);
	return (readonly);
}

/*
 * Back to what a property was, where INHERITED means it was not set.
 */
static int
src_restore_prop(move_t *m, const char *name, const char *value)
{
	cmd_t *cmd;
	char *arg;
	int error;

	if (strcmp(value, INHERITED) == 0) {
		cmd = cmd_new("zfs", "inherit", name, m->m_src, NULL);
	} else {
		arg = xasprintf("%s=%s", name, value);
		cmd = cmd_new("zfs", "set", arg, m->m_src, NULL);
		free(arg);
	}
	error = cmd_run(cmd, 0, NULL);
	return (error);
}

/*
 * Hooks tell whatever serves the dataset to others what is going on.  They
 * run on this machine, and reach the other one by $ZMOVE_RSH.
 */
static int
run_hook(move_t *m, const char *phase, uint64_t deadline)
{
	if (m->m_hook == NULL)
		return (0);
	return (cmd_run(cmd_new(m->m_hook, phase, m->m_src, m->m_dst, NULL),
	    deadline, NULL));
}

static void
hook_environment(move_t *m)
{
	(void) setenv("ZMOVE_RSH", m->m_rsh != NULL ? m->m_rsh : "", 1);
	(void) setenv("ZMOVE_ID", m->m_id, 1);
	(void) setenv("ZMOVE_TYPE", m->m_volume ? "volume" : "filesystem", 1);
}

/* A hook without a slash is one of those that come with zmove. */
static char *
hook_path(const char *hook)
{
	if (strchr(hook, '/') != NULL)
		return (xstrdup(hook));
	return (xasprintf("%s/%s", ZMOVE_HOOKDIR, hook));
}

/*
 * Copying
 */

/*
 * What a dataset has when it is created on the other side.  Nothing must be
 * able to modify it, or the next incremental send would not fit.
 */
static void
add_recv_props(move_t *m, cmd_t *cmd)
{
	char *id = xasprintf("%s=%s", P_ID, m->m_id);

	cmd_add(cmd, "-o");
	cmd_add(cmd, "readonly=on");
	cmd_add(cmd, "-o");
	cmd_add(cmd, m->m_volume ? "volmode=none" : "canmount=noauto");
	cmd_add(cmd, "-o");
	cmd_add(cmd, id);
	cmd_add(cmd, "-o");
	cmd_add(cmd, P_PHASE "=" PH_RECEIVING);
	free(id);
}

/*
 * One send and receive, from the snapshot "from", or NULL for all of "to".
 */
static int
send_snap(move_t *m, const char *from, const char *to, uint64_t deadline)
{
	cmd_t *send = cmd_new("zfs", "send", "-L", "-e", "-c", NULL);
	cmd_t *recv = cmd_new("zfs", "recv", "-s", "-u", NULL);
	char *name = xasprintf("%s@%s", m->m_src, to);

	/* Raw, so that the other machine needs no key to receive. */
	if (m->m_encrypted)
		cmd_add(send, "-w");
	if (from != NULL) {
		char *snap = xasprintf("@%s", from);

		cmd_add(send, "-I");
		cmd_add(send, snap);
		free(snap);
	} else {
		add_recv_props(m, recv);
	}
	cmd_add(send, name);
	cmd_add(recv, m->m_dst);
	free(name);
	return (cmd_pipe(send, cmd_remote(m->m_rsh, recv), deadline));
}

/*
 * Go on with a receive that was interrupted.
 */
static int
resume_send(move_t *m, const char *token, uint64_t deadline)
{
	int error;

	error = cmd_pipe(cmd_new("zfs", "send", "-t", token, NULL),
	    cmd_remote(m->m_rsh, cmd_new("zfs", "recv", "-s", "-u", m->m_dst,
	    NULL)), deadline);
	if (error > 0 && !is_unknown(m, error)) {
		/* Perhaps the snapshot is gone.  Start over with this one. */
		(void) dst_run(m, cmd_new("zfs", "recv", "-A", m->m_dst, NULL),
		    timeout_ms(CMD_TIMEOUT_MS), NULL);
	}
	return (error);
}

/*
 * Whether the destination exists: 1, 0, or -1 if it can't be reached.
 */
static int
dst_exists(move_t *m)
{
	char *out, *parent, *slash;
	int error, found = 0;

	/* Listing the parent tells "gone" from "can't tell". */
	parent = xstrdup(m->m_dst);
	slash = strrchr(parent, '/');
	if (slash == NULL) {
		free(parent);
		return (-1);
	}
	*slash = '\0';
	error = dst_run(m, cmd_new("zfs", "list", "-H", "-d", "1", "-t",
	    "filesystem,volume", "-o", "name", parent, NULL),
	    timeout_ms(CMD_TIMEOUT_MS), &out);
	free(parent);
	if (error != 0) {
		free(out);
		return (-1);
	}
	for (char *rest = out; rest != NULL; ) {
		if (strcmp(next_field(&rest, '\n'), m->m_dst) == 0)
			found = 1;
	}
	free(out);
	return (found);
}

/*
 * Bring the destination up to the source's snapshot "target".
 */
static int
copy_to(move_t *m, const char *target, uint64_t deadline)
{
	/* An interrupted receive, everything up to target, and a retry. */
	for (int i = 0; i < 6; i++) {
		snap_t *src = NULL, *dst = NULL;
		const snap_t *last, *common;
		prop_t *props = NULL;
		const char *token;
		boolean_t done;
		int exists, error;

		exists = dst_exists(m);
		if (exists == -1)
			return (RUN_FAILED);
		error = get_snaps(m, B_FALSE, deadline, &src);
		if (error != 0)
			return (error);

		if (!exists) {
			/* The oldest first, for -I to send the others. */
			error = (src == NULL) ? RUN_FAILED :
			    send_snap(m, NULL, src->s_name, deadline);
			free_snaps(src);
			if (error != 0)
				return (error);
			continue;
		}

		error = get_props(m, B_TRUE, "receive_resume_token", &props);
		if (error != 0) {
			free_snaps(src);
			return (error);
		}
		token = prop_value(props, "receive_resume_token");
		if (strcmp(token, "-") != 0) {
			error = resume_send(m, token, deadline);
			free_props(props);
			free_snaps(src);
			if (error < 0)
				return (error);
			continue;
		}
		free_props(props);

		error = get_snaps(m, B_TRUE, deadline, &dst);
		if (error != 0) {
			free_snaps(src);
			return (error);
		}
		last = last_snap(dst);
		common = (last == NULL) ? NULL :
		    find_snap_guid(src, last->s_guid);
		done = (common != NULL && strcmp(common->s_name, target) == 0);
		if (common == NULL) {
			warn("the latest snapshot of %s does not exist on %s",
			    m->m_dst, m->m_src);
			error = RUN_FAILED;
		} else if (!done) {
			error = send_snap(m, common->s_name, target, deadline);
		}
		free_snaps(src);
		free_snaps(dst);
		if (done || error != 0)
			return (error);
	}
	return (RUN_FAILED);
}

/*
 * Take a snapshot of the source that nobody else removes.
 */
static char *
take_snap(move_t *m)
{
	static int count;
	char *name = xasprintf("zmove-%s-%llx-%d", m->m_id,
	    (u_longlong_t)time(NULL), count++);
	char *full = xasprintf("%s@%s", m->m_src, name);
	int error;

	error = cmd_run(cmd_new("zfs", "snapshot", full, NULL), 0, NULL);
	if (error == 0) {
		error = cmd_run(cmd_new("zfs", "hold", HOLD_TAG, full, NULL),
		    0, NULL);
	}
	free(full);
	if (error != 0) {
		free(name);
		return (NULL);
	}
	return (name);
}

/*
 * Destroy our own snapshots, save for the one named keep.
 */
static void
destroy_our_snaps(move_t *m, boolean_t dst, const char *keep)
{
	const char *dsname = dst ? m->m_dst : m->m_src;
	snap_t *snaps;

	if (get_snaps(m, dst, timeout_ms(CMD_TIMEOUT_MS), &snaps) != 0)
		return;
	for (snap_t *s = snaps; s != NULL; s = s->s_next) {
		char *full;
		cmd_t *cmd;

		if (!is_our_snap(s->s_name) ||
		    (keep != NULL && strcmp(s->s_name, keep) == 0))
			continue;
		full = xasprintf("%s@%s", dsname, s->s_name);
		if (!dst) {
			char *out;

			/* It has none if we were stopped in between. */
			(void) cmd_run(cmd_new("sh", "-c",
			    "zfs release \"$1\" \"$2\" 2>&1", "sh", HOLD_TAG,
			    full, NULL), 0, &out);
			free(out);
		}
		cmd = cmd_new("zfs", "destroy", full, NULL);
		if (dst)
			(void) dst_run(m, cmd, timeout_ms(CMD_TIMEOUT_MS),
			    NULL);
		else
			(void) cmd_run(cmd, 0, NULL);
		free(full);
	}
	free_snaps(snaps);
}

/*
 * Properties
 */

/* Those that zmove deals with itself, or that come with the data. */
static boolean_t
is_special_prop(zfs_prop_t prop)
{
	switch (prop) {
	case ZFS_PROP_READONLY:
	case ZFS_PROP_CANMOUNT:
	case ZFS_PROP_VOLMODE:
	case ZFS_PROP_VOLSIZE:
	case ZFS_PROP_VERSION:
	case ZFS_PROP_KEYLOCATION:
	case ZFS_PROP_ZONED:
		return (B_TRUE);
	default:
		return (B_FALSE);
	}
}

/*
 * A quota that is met on the source could be exceeded by the copy, if that
 * takes a little more space on the other pool.  That would stop the receive,
 * so they come last.
 */
static boolean_t
is_quota_prop(zfs_prop_t prop)
{
	return (prop == ZFS_PROP_QUOTA || prop == ZFS_PROP_REFQUOTA);
}

/*
 * Make the properties of the destination what they are on the source.  What
 * the source inherits is set on the destination if that inherits something
 * else, as those who use the dataset should not notice it was moved.
 */
static int
copy_props(move_t *m, boolean_t quotas)
{
	prop_t *src, *dst;
	cmd_t *cmd;
	int count = 0;
	int error;

	error = get_props(m, B_FALSE, "all", &src);
	if (error != 0)
		return (error);
	error = get_props(m, B_TRUE, "all", &dst);
	if (error != 0) {
		free_props(src);
		return (error);
	}

	cmd = cmd_new("zfs", "set", "-u", NULL);
	for (const prop_t *p = src; p != NULL; p = p->p_next) {
		zfs_prop_t prop = zfs_name_to_prop(p->p_name);
		const prop_t *q = find_prop(dst, p->p_name);
		const char *value = p->p_value;
		char *arg;

		if (prop == ZPROP_USERPROP) {
			if (!zfs_prop_user(p->p_name) || !prop_is_local(p) ||
			    strncmp(p->p_name, P_PREFIX, strlen(P_PREFIX)) == 0)
				continue;
		} else if (zfs_prop_readonly(prop) || is_special_prop(prop)) {
			continue;
		}
		if (quotas != is_quota_prop(prop))
			continue;

		if (q != NULL && strcmp(q->p_value, value) == 0 &&
		    (!prop_is_local(p) || prop_is_local(q)))
			continue;
		if (is_quota_prop(prop) && strcmp(value, "0") == 0)
			value = "none";

		arg = xasprintf("%s=%s", p->p_name, value);
		cmd_add(cmd, arg);
		free(arg);
		count++;
	}
	free_props(src);
	free_props(dst);

	if (count == 0) {
		cmd_free(cmd);
		return (0);
	}
	cmd_add(cmd, m->m_dst);
	return (dst_run(m, cmd, timeout_ms(CMD_TIMEOUT_MS), NULL));
}

/*
 * Copying as raw data needs no key, but using it does.
 */
static int
check_key(move_t *m)
{
	prop_t *props;
	const char *location;
	boolean_t loaded;
	int error;

	if (!m->m_encrypted)
		return (0);

	error = get_props(m, B_TRUE, "keystatus,keylocation", &props);
	if (error != 0)
		return (error);
	loaded = (strcmp(prop_value(props, "keystatus"), "available") == 0);
	location = prop_value(props, "keylocation");
	if (!loaded && strcmp(location, "prompt") != 0 &&
	    strcmp(location, "none") != 0 && strcmp(location, "-") != 0) {
		error = dst_run(m, cmd_new("zfs", "load-key", m->m_dst, NULL),
		    timeout_ms(CMD_TIMEOUT_MS), NULL);
		loaded = (error == 0);
	}
	free_props(props);
	if (!loaded) {
		warn("the key of %s is not loaded.  Load it with zfs load-key, "
		    "then start again.", m->m_dst);
		return (RUN_FAILED);
	}
	return (0);
}

/*
 * The cutover
 */

static void
sleep_ms(uint64_t ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

	(void) nanosleep(&ts, NULL);
}

static boolean_t
props_mounted(const prop_t *props)
{
	return (strcmp(prop_value(props, "mounted"), "yes") == 0);
}

/*
 * The phase the destination is in, for the caller to free: "gone" if it does
 * not exist, or NULL if that can't be found out.
 */
static char *
dst_phase(move_t *m)
{
	prop_t *props;
	char *phase;

	switch (dst_exists(m)) {
	case -1:
		return (NULL);
	case 0:
		return (xstrdup("gone"));
	}
	if (get_props(m, B_TRUE, "all", &props) != 0)
		return (NULL);
	if (strcmp(own_prop(props, P_ID), m->m_id) != 0)
		phase = xstrdup("gone");
	else
		phase = xstrdup(own_prop(props, P_PHASE));
	free_props(props);
	return (phase);
}

/*
 * Put the source back into service.  Only to be called when the destination
 * is not active, and can't become so.
 */
static int
unfence(move_t *m)
{
	int error;

	zmove_uninterruptible = B_TRUE;
	error = src_restore_prop(m, "readonly", m->m_readonly);
	if (!m->m_volume && error == 0)
		error = src_restore_prop(m, "canmount", m->m_canmount);
	if (error == 0)
		error = src_set(m, P_PHASE "=" PH_COPYING, NULL);
	if (m->m_holdfd != -1) {
		(void) close(m->m_holdfd);
		m->m_holdfd = -1;
	}
	if (run_hook(m, "resume", 0) != 0)
		warn("the hook failed to resume service of %s", m->m_src);
	zmove_uninterruptible = B_FALSE;
	if (error != 0) {
		warn("%s is still read-only, run \"zmove recover %s\"",
		    m->m_src, m->m_src);
	}
	return (error);
}

/*
 * A command to activate the destination may still be on its way.  It knows
 * the destination by its name, so it can't do harm once that has changed.
 */
static int
revoke_dst(move_t *m)
{
	char *name = xasprintf("%s.zmove-%llx", m->m_dst,
	    (u_longlong_t)time(NULL));
	cmd_t *cmd;
	int error;

	/* A volume can't be renamed with -u. */
	if (m->m_volume)
		cmd = cmd_new("zfs", "rename", m->m_dst, name, NULL);
	else
		cmd = cmd_new("zfs", "rename", "-u", m->m_dst, name, NULL);
	error = dst_run(m, cmd, timeout_ms(CMD_TIMEOUT_MS), NULL);
	if (error == 0) {
		warn("the copy is now named %s.  Continue with that as the "
		    "destination, or destroy it.", name);
	}
	free(name);
	return (error);
}

/*
 * The names of the properties that make the destination the one in use, as
 * numbers for lzc_switch().
 */
static nvlist_t *
switch_props(const prop_t *props, boolean_t volume)
{
	static const zfs_prop_t names[] = {
		ZFS_PROP_READONLY, ZFS_PROP_CANMOUNT, ZFS_PROP_VOLMODE
	};
	nvlist_t *nvl = fnvlist_alloc();

	for (int i = 0; i < ARRAY_SIZE(names); i++) {
		const char *name = zfs_prop_to_name(names[i]);
		uint64_t value;

		if (names[i] == (volume ? ZFS_PROP_CANMOUNT : ZFS_PROP_VOLMODE))
			continue;
		VERIFY0(zfs_prop_string_to_index(names[i],
		    prop_value(props, name), &value));
		fnvlist_add_uint64(nvl, name, value);
	}
	fnvlist_add_string(nvl, P_PHASE, PH_ACTIVE);
	return (nvl);
}

/*
 * Have the kernel continue on the destination, in one step.  Returns ENOENT
 * if the source is not in use, so that there is nothing to continue.
 */
static int
activate_switch(move_t *m, const prop_t *props)
{
	nvlist_t *nvl = switch_props(props, m->m_volume);
	int error;

	error = lzc_switch(m->m_src, m->m_dst, nvl);
	nvlist_free(nvl);
	return (error);
}

/*
 * Activate the destination with zfs(8), and mount it if the source was.
 */
static int
activate_set(move_t *m, const prop_t *props)
{
	char *readonly = xasprintf("readonly=%s",
	    prop_value(props, "readonly"));
	char *other = m->m_volume ?
	    xasprintf("volmode=%s", prop_value(props, "volmode")) :
	    xasprintf("canmount=%s", prop_value(props, "canmount"));
	int error;

	error = dst_set(m, readonly, other, P_PHASE "=" PH_ACTIVE, NULL);
	free(readonly);
	free(other);
	return (error);
}

/*
 * Wait for the device of a volume, or mount a file system.
 */
static int
bring_up_dst(move_t *m, const prop_t *props)
{
	char *out;
	int error;

	if (m->m_volume) {
		char *dev;

		if (strcmp(prop_value(props, "volmode"), "none") == 0)
			return (0);
		dev = xasprintf("/dev/zvol/%s", m->m_dst);
		error = dst_run(m, cmd_new("sh", "-c",
		    "i=0; until [ -e \"$1\" ]; do [ $i -lt 600 ] || exit 1; "
		    "i=$((i + 1)); sleep 0.05; done", "sh", dev, NULL),
		    timeout_ms(CMD_TIMEOUT_MS), NULL);
		free(dev);
		return (error);
	}

	if (!props_mounted(props))
		return (0);
	/* It may be mounted already, if this is a recovery. */
	error = dst_run(m, cmd_new("zfs", "get", "-H", "-o", "value",
	    "mounted", m->m_dst, NULL), timeout_ms(CMD_TIMEOUT_MS), &out);
	if (error == 0 && strncmp(out, "yes", 3) != 0) {
		error = dst_run(m, cmd_new("zfs", "mount", m->m_dst, NULL),
		    timeout_ms(CMD_TIMEOUT_MS), NULL);
	}
	free(out);
	return (error);
}

/*
 * The destination was activated, but can't be brought into service.  Nobody
 * has used it yet, so make it a copy again.
 */
static int
deactivate_dst(move_t *m)
{
	snap_t *snaps;
	char *full;
	int error;

	/* The source can't be used as long as clients may be here. */
	error = run_hook(m, "deactivate", timeout_ms(CMD_TIMEOUT_MS));
	if (error != 0)
		return (error);
	if (!m->m_volume) {
		char *out;

		(void) dst_run(m, cmd_new("sh", "-c",
		    "zfs unmount \"$1\" 2>&1", "sh", m->m_dst, NULL),
		    timeout_ms(CMD_TIMEOUT_MS), &out);
		free(out);
	}
	error = dst_set(m, "readonly=on",
	    m->m_volume ? "volmode=none" : "canmount=noauto",
	    P_PHASE "=" PH_RECEIVING, NULL);
	if (error != 0)
		return (error);

	/* Mounting alone may have modified it. */
	error = get_snaps(m, B_TRUE, timeout_ms(CMD_TIMEOUT_MS), &snaps);
	if (error == 0 && snaps != NULL) {
		full = xasprintf("%s@%s", m->m_dst, last_snap(snaps)->s_name);
		(void) dst_run(m, cmd_new("zfs", "rollback", full, NULL),
		    timeout_ms(CMD_TIMEOUT_MS), NULL);
		free(full);
	}
	free_snaps(snaps);
	return (0);
}

/*
 * After a command to activate the destination went wrong: find out whether
 * it is active, and make sure it stays that way.  Clients are waiting, but
 * that is better than telling them something wrong.
 */
static cutover_t
settle(move_t *m, int error)
{
	boolean_t unknown = is_unknown(m, error);
	boolean_t warned = B_FALSE;

	for (;;) {
		char *phase = dst_phase(m);

		if (phase != NULL && strcmp(phase, PH_ACTIVE) == 0) {
			free(phase);
			return (CUTOVER_DONE);
		}
		if (phase != NULL) {
			boolean_t gone = (strcmp(phase, "gone") == 0);

			free(phase);
			if (gone || !unknown)
				return (CUTOVER_FAILED);
			if (revoke_dst(m) == 0)
				return (CUTOVER_FATAL);
		}
		if (!warned) {
			warn("can't find out whether %s is active.  Trying "
			    "again until interrupted.", m->m_dst);
			warned = B_TRUE;
		}
		if (zmove_interrupted)
			return (CUTOVER_UNKNOWN);
		sleep_ms(1000);
	}
}

/*
 * Make the source read-only, on disk.  Whoever is waiting to write to it now
 * will not succeed, unless unfence() is called before m_holdfd is closed.
 */
static boolean_t
fence(move_t *m)
{
	/*
	 * A file system that is about to be switched must not have its mount
	 * changed.  There, it is canmount which keeps it from being used
	 * after a crash.
	 */
	if (m->m_rsh == NULL && !m->m_volume) {
		return (src_set(m, "canmount=noauto", P_PHASE "=" PH_FENCED,
		    NULL) == 0);
	}
	if (m->m_volume)
		(void) src_set(m, "readonly=on", P_PHASE "=" PH_FENCED, NULL);
	else
		(void) src_set(m, "readonly=on", "canmount=noauto",
		    P_PHASE "=" PH_FENCED, NULL);
	return (src_is(m, B_TRUE, PH_FENCED));
}

/*
 * Hold the writes to the source.  If it is not in use nobody waits for them,
 * and it can be made read-only right away.
 */
static int
hold_writes(move_t *m)
{
	int error;

	m->m_holdfd = open(ZFS_DEV, O_RDWR | O_CLOEXEC);
	if (m->m_holdfd == -1) {
		warn("can't open %s: %s", ZFS_DEV, strerror(errno));
		return (-1);
	}
	error = lzc_hold_writes(m->m_src, m->m_holdfd);
	if (error == 0)
		return (0);

	(void) close(m->m_holdfd);
	m->m_holdfd = -1;
	if (error == EROFS)
		return (0);
	if (error == ENOENT) {
		(void) src_set(m, "readonly=on", NULL);
		return (src_is(m, B_TRUE, NULL) ? 0 : -1);
	}
	warn("can't hold writes to %s: %s", m->m_src, strerror(error));
	return (-1);
}

static cutover_t
cutover(move_t *m)
{
	prop_t *props;
	cutover_t result;
	uint64_t deadline;
	char *last;
	int error;

	/* Everything that can be done before the clock starts. */
	if (copy_props(m, B_FALSE) != 0) {
		warn("can't set the properties of %s", m->m_dst);
		return (CUTOVER_FATAL);
	}
	if (check_key(m) != 0)
		return (CUTOVER_FATAL);
	if (get_props(m, B_FALSE, "all", &props) != 0)
		return (CUTOVER_FAILED);

	m->m_started = now_ms();
	deadline = m->m_started + m->m_window;

	if (run_hook(m, "quiesce", deadline) != 0) {
		warn("the hook failed to quiesce %s", m->m_src);
		goto failed;
	}
	if (hold_writes(m) != 0)
		goto failed;

	last = take_snap(m);
	if (last == NULL)
		goto failed;
	error = copy_to(m, last, deadline);
	free(last);
	if (error != 0) {
		warn("%s", error == RUN_TIMEOUT ?
		    "the last changes take too long to send" :
		    "can't send the last changes");
		goto failed;
	}
	if (now_ms() >= deadline || zmove_interrupted)
		goto failed;

	/* The point of no return begins. */
	zmove_uninterruptible = B_TRUE;
	if (!fence(m)) {
		warn("can't make %s read-only", m->m_src);
		goto failed;
	}

	error = ENOENT;
	if (m->m_rsh == NULL) {
		error = activate_switch(m, props);
		if (error != 0 && error != ENOENT)
			warn("can't switch: %s", strerror(error));
	}
	if (error == ENOENT) {
		/* In service elsewhere, or not at all. */
		if (m->m_rsh == NULL && !m->m_volume)
			(void) src_set(m, "readonly=on", NULL);
		error = activate_set(m, props);
	}
	if (error != 0) {
		result = settle(m, error);
		if (result == CUTOVER_FATAL || result == CUTOVER_FAILED)
			(void) unfence(m);
		if (result != CUTOVER_DONE) {
			zmove_uninterruptible = B_FALSE;
			free_props(props);
			return (result);
		}
	}

	if (bring_up_dst(m, props) != 0 ||
	    run_hook(m, "activate", timeout_ms(CMD_TIMEOUT_MS)) != 0) {
		/*
		 * Within one machine users are on the destination already,
		 * but on another one nobody is, as long as the hook has not
		 * let them.
		 */
		warn("can't bring %s into service", m->m_dst);
		if (m->m_rsh != NULL && deactivate_dst(m) == 0) {
			(void) unfence(m);
			zmove_uninterruptible = B_FALSE;
			free_props(props);
			return (CUTOVER_FATAL);
		}
		if (m->m_rsh != NULL) {
			zmove_uninterruptible = B_FALSE;
			free_props(props);
			return (CUTOVER_UNKNOWN);
		}
	}

	if (m->m_holdfd != -1) {
		(void) close(m->m_holdfd);
		m->m_holdfd = -1;
	}
	say("%s is in service, writes were held for %llu ms", m->m_dst,
	    (u_longlong_t)(now_ms() - m->m_started));
	free_props(props);
	return (CUTOVER_DONE);

failed:
	free_props(props);
	(void) unfence(m);
	return (zmove_interrupted ? CUTOVER_FATAL : CUTOVER_FAILED);
}

/*
 * After the cutover
 */

/*
 * Snapshots that were destroyed on the source in the meantime are not wanted
 * on the destination either, and those that were held there are to be held
 * here.  This ends at our own latest one: those after it were taken of what
 * is in service now.
 */
static void
copy_snap_changes(move_t *m)
{
	snap_t *src, *dst;
	const snap_t *ours = NULL;

	if (get_snaps(m, B_FALSE, timeout_ms(CMD_TIMEOUT_MS), &src) != 0)
		return;
	if (get_snaps(m, B_TRUE, timeout_ms(CMD_TIMEOUT_MS), &dst) != 0) {
		free_snaps(src);
		return;
	}
	for (const snap_t *s = dst; s != NULL; s = s->s_next) {
		if (is_our_snap(s->s_name))
			ours = s;
	}
	for (snap_t *s = dst; ours != NULL && s != ours; s = s->s_next) {
		const snap_t *t = find_snap_guid(src, s->s_guid);
		char *to = xasprintf("%s@%s", m->m_dst, s->s_name);
		char *from, *out;

		if (t == NULL) {
			(void) dst_run(m, cmd_new("zfs", "destroy", to, NULL),
			    timeout_ms(CMD_TIMEOUT_MS), NULL);
			free(to);
			continue;
		}
		if (strcmp(t->s_name, s->s_name) != 0) {
			char *new = xasprintf("%s@%s", m->m_dst, t->s_name);

			(void) dst_run(m, cmd_new("zfs", "rename", to, new,
			    NULL), timeout_ms(CMD_TIMEOUT_MS), NULL);
			free(to);
			to = new;
		}

		from = xasprintf("%s@%s", m->m_src, t->s_name);
		if (!is_our_snap(t->s_name) && cmd_run(cmd_new("zfs", "holds",
		    "-H", from, NULL), timeout_ms(CMD_TIMEOUT_MS), &out) == 0) {
			char *rest = out;

			while (rest != NULL && *rest != '\0') {
				char *line = next_field(&rest, '\n');
				char *tag;

				(void) next_field(&line, '\t');
				tag = next_field(&line, '\t');
				if (tag == NULL)
					break;
				(void) dst_run(m, cmd_new("zfs", "hold", tag,
				    to, NULL), timeout_ms(CMD_TIMEOUT_MS),
				    NULL);
			}
			free(out);
		}
		free(from);
		free(to);
	}
	free_snaps(src);
	free_snaps(dst);
}

static void
clear_state(move_t *m, boolean_t dst)
{
	static const char *const names[] = {
		P_PEER, P_PHASE, P_REQUEST, P_RSH, P_HOOK, P_READONLY,
		P_CANMOUNT, P_ID
	};

	for (int i = 0; i < ARRAY_SIZE(names); i++) {
		cmd_t *cmd = cmd_new("zfs", "inherit", names[i],
		    dst ? m->m_dst : m->m_src, NULL);

		if (dst)
			(void) dst_run(m, cmd, timeout_ms(CMD_TIMEOUT_MS),
			    NULL);
		else
			(void) cmd_run(cmd, 0, NULL);
	}
}

/*
 * What is left to do on the destination.  Once clear_state() is done, it is a
 * dataset like any other.
 */
static void
finish_dst(move_t *m)
{
	/* Whether it is inherited makes a difference later on. */
	if (strcmp(m->m_readonly, INHERITED) == 0) {
		prop_t *before, *after;

		if (get_props(m, B_TRUE, "readonly", &before) == 0) {
			(void) dst_run(m, cmd_new("zfs", "inherit", "readonly",
			    m->m_dst, NULL), timeout_ms(CMD_TIMEOUT_MS), NULL);
			if (get_props(m, B_TRUE, "readonly", &after) == 0) {
				if (strcmp(prop_value(before, "readonly"),
				    prop_value(after, "readonly")) != 0)
					(void) dst_set(m, "readonly=off", NULL);
				free_props(after);
			}
			free_props(before);
		}
	}
	if (copy_props(m, B_TRUE) != 0)
		warn("can't set the quotas of %s", m->m_dst);

	copy_snap_changes(m);
	destroy_our_snaps(m, B_TRUE, NULL);
	clear_state(m, B_TRUE);
}

/*
 * The destination is active.  Nothing here may fail the move, and all of it
 * can be done again by "zmove recover".
 */
static void
finish(move_t *m)
{
	char *found;
	boolean_t done, unfinished = B_FALSE;

	zmove_uninterruptible = B_TRUE;

	/*
	 * The switch left the source unused, so now it can be made read-only.
	 * It has to be before the phase says so.
	 */
	if (m->m_volume) {
		(void) src_set(m, "readonly=on", P_PHASE "=" PH_MOVED, NULL);
	} else {
		(void) src_set(m, "readonly=on", "canmount=noauto",
		    P_PHASE "=" PH_MOVED, NULL);
	}
	/* With that, "active" is no longer needed to know what to do. */
	if (!src_is(m, B_TRUE, PH_MOVED)) {
		warn("can't tell %s that it was moved, run \"zmove recover "
		    "%s\"", m->m_src, m->m_src);
		zmove_uninterruptible = B_FALSE;
		return;
	}
	if (run_hook(m, "finish", timeout_ms(CMD_TIMEOUT_MS)) != 0) {
		warn("the hook failed to clean up after %s", m->m_src);
		unfinished = B_TRUE;
	}
	if (!m->m_volume) {
		prop_t *props;

		if (get_props(m, B_FALSE, "mounted", &props) == 0) {
			if (props_mounted(props) && cmd_run(cmd_new("zfs",
			    "unmount", m->m_src, NULL),
			    timeout_ms(CMD_TIMEOUT_MS), NULL) != 0) {
				warn("%s is still mounted, read-only",
				    m->m_src);
			}
			free_props(props);
		}
	}

	/* If a zmove before us got here, users may have changed it since. */
	found = dst_phase(m);
	done = (found == NULL || strcmp(found, "gone") == 0);
	if (found == NULL)
		unfinished = B_TRUE;
	free(found);
	if (!done)
		finish_dst(m);
	destroy_our_snaps(m, B_FALSE, NULL);

	if (unfinished) {
		warn("%s was moved, but run \"zmove recover %s\" to clean up",
		    m->m_src, m->m_src);
	} else if (m->m_destroy && dst_exists(m) != 1) {
		warn("can't find %s, so %s is not destroyed", m->m_dst,
		    m->m_src);
	} else if (!m->m_destroy) {
		say("%s is read-only and no longer in use, destroy it when "
		    "it is no longer needed", m->m_src);
	} else if (cmd_run(cmd_new("zfs", "destroy", "-r", m->m_src, NULL),
	    0, NULL) != 0) {
		warn("%s is no longer in use, but can't be destroyed",
		    m->m_src);
	}
	zmove_uninterruptible = B_FALSE;
}

/*
 * Subcommands
 */

/*
 * One zmove at a time for each source.
 */
static boolean_t
lock_source(move_t *m)
{
	prop_t *props;
	char *path;

	if (get_props(m, B_FALSE, "guid", &props) != 0)
		return (B_FALSE);
	path = xasprintf("/var/run/zmove.%s.lock", prop_value(props, "guid"));
	free_props(props);
	m->m_lockfd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
	    0600);
	free(path);
	return (m->m_lockfd != -1 &&
	    flock(m->m_lockfd, LOCK_EX | LOCK_NB) == 0);
}

/*
 * After lock_source() failed: a zmove that was killed has the lock until it is
 * gone, which takes a moment if it was in the kernel.
 */
static boolean_t
wait_for_lock(move_t *m)
{
	if (m->m_lockfd == -1)
		return (B_FALSE);
	for (int i = 0; i < LOCK_TRIES; i++) {
		sleep_ms(100);
		if (flock(m->m_lockfd, LOCK_EX | LOCK_NB) == 0)
			return (B_TRUE);
		if (zmove_interrupted)
			break;
	}
	return (B_FALSE);
}

/*
 * What can't be moved, or not yet.
 */
static boolean_t
check_source(move_t *m, const prop_t *props)
{
	const char *type = prop_value(props, "type");
	const char *worm = prop_value(props, "worm");
	char *out, *rest;
	int count = 0;

	if (strcmp(type, "filesystem") != 0 && strcmp(type, "volume") != 0) {
		warn("%s is not a file system or volume", m->m_src);
		return (B_FALSE);
	}
	if (strcmp(prop_value(props, "zoned"), "on") == 0 ||
	    strcmp(prop_value(props, "jailed"), "on") == 0) {
		warn("%s is delegated to a container", m->m_src);
		return (B_FALSE);
	}
	if (props_mounted(props) &&
	    strcmp(prop_value(props, "mountpoint"), "/") == 0) {
		warn("%s is the root file system, and zmove needs to write "
		    "there", m->m_src);
		return (B_FALSE);
	}
	/* A stream does not carry what retention depends on. */
	if (strcmp(worm, "-") != 0 && strcmp(worm, "off") != 0) {
		warn("%s has WORM files, whose retention would be lost",
		    m->m_src);
		return (B_FALSE);
	}

	/*
	 * They would inherit that their parent is read-only, and be left
	 * behind when it is gone.
	 */
	if (cmd_run(cmd_new("zfs", "list", "-H", "-d", "1", "-t",
	    "filesystem,volume", "-o", "name", m->m_src, NULL),
	    timeout_ms(CMD_TIMEOUT_MS), &out) != 0) {
		free(out);
		return (B_FALSE);
	}
	for (rest = out; rest != NULL && *rest != '\0'; count++)
		(void) next_field(&rest, '\n');
	free(out);
	if (count > 1) {
		warn("%s has children, move those first", m->m_src);
		return (B_FALSE);
	}

	if (cmd_run(cmd_new("zfs", "list", "-H", "-d", "1", "-t", "bookmark",
	    "-o", "name", m->m_src, NULL), timeout_ms(CMD_TIMEOUT_MS),
	    &out) == 0 && *out != '\0') {
		warn("the bookmarks of %s will not be moved, backups that "
		    "start from one need a full send", m->m_src);
	}
	free(out);
	return (B_TRUE);
}

static char *
saved_value(const prop_t *props, const char *name)
{
	const prop_t *p = find_prop(props, name);

	if (p == NULL || !prop_is_local(p))
		return (xstrdup(INHERITED));
	return (xstrdup(p->p_value));
}

static char *
new_id(void)
{
	uint32_t id[2] = { 0, 0 };
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

	if (fd == -1 || read(fd, id, sizeof (id)) != sizeof (id)) {
		warn("can't read /dev/urandom");
		exit(EXIT_KEPT);
	}
	(void) close(fd);
	return (xasprintf("%08x%08x", id[0], id[1]));
}

/*
 * Begin a move, or continue one that was given up.
 */
static boolean_t
begin(move_t *m, const char *hook)
{
	prop_t *props;
	const char *phase;
	boolean_t resumed = B_FALSE;
	char *args[7];
	int exists, error;

	if (get_props(m, B_FALSE, "all", &props) != 0)
		return (B_FALSE);
	if (!check_source(m, props)) {
		free_props(props);
		return (B_FALSE);
	}
	m->m_volume = (strcmp(prop_value(props, "type"), "volume") == 0);
	m->m_encrypted = (strcmp(prop_value(props, "encryption"), "-") != 0 &&
	    strcmp(prop_value(props, "encryption"), "off") != 0);
	if (hook != NULL)
		m->m_hook = hook_path(hook);

	phase = own_prop(props, P_PHASE);
	if (strcmp(phase, PH_COPYING) == 0) {
		resumed = B_TRUE;
		m->m_id = xstrdup(own_prop(props, P_ID));
		m->m_readonly = xstrdup(own_prop(props, P_READONLY));
		m->m_canmount = xstrdup(own_prop(props, P_CANMOUNT));
	} else if (strcmp(phase, "-") == 0) {
		m->m_id = new_id();
		m->m_readonly = saved_value(props, "readonly");
		/* It is not inherited, so there is always a value. */
		m->m_canmount = xstrdup(prop_value(props, "canmount"));
	} else {
		warn("%s is %s, see \"zmove recover\"", m->m_src, phase);
		free_props(props);
		return (B_FALSE);
	}

	exists = dst_exists(m);
	if (exists == -1) {
		warn("can't find the parent of %s", m->m_dst);
		free_props(props);
		return (B_FALSE);
	}
	if (exists) {
		char *found = dst_phase(m);
		boolean_t ours = (found != NULL &&
		    strcmp(found, PH_RECEIVING) == 0);

		free(found);
		if (!ours) {
			warn("%s exists already", m->m_dst);
			free_props(props);
			return (B_FALSE);
		}
	} else {
		char *parent = xstrdup(m->m_dst);
		char *out;
		uint64_t used = strtoull(prop_value(props, "used"), NULL, 10);

		*strrchr(parent, '/') = '\0';
		error = dst_run(m, cmd_new("zfs", "get", "-Hp", "-o", "value",
		    "available", parent, NULL), timeout_ms(CMD_TIMEOUT_MS),
		    &out);
		if (error == 0 && strtoull(out, NULL, 10) < used) {
			warn("%s has not enough space for %s", parent,
			    m->m_src);
			error = -1;
		}
		free(out);
		free(parent);
		if (error != 0) {
			free_props(props);
			return (B_FALSE);
		}
	}
	free_props(props);

	args[0] = xasprintf("%s=%s", P_ID, m->m_id);
	args[1] = xasprintf("%s=%s", P_PEER, m->m_dst);
	args[2] = xasprintf("%s=%s", P_RSH, m->m_rsh != NULL ? m->m_rsh : "-");
	args[3] = xasprintf("%s=%s", P_HOOK,
	    m->m_hook != NULL ? m->m_hook : "-");
	args[4] = xasprintf("%s=%s", P_READONLY, m->m_readonly);
	args[5] = xasprintf("%s=%s", P_CANMOUNT, m->m_canmount);
	args[6] = xasprintf("%s=%s", P_REQUEST, "-");
	error = src_set(m, args[0], args[1], args[2], args[3], args[4],
	    args[5], args[6], P_PHASE "=" PH_COPYING, NULL);
	for (int i = 0; i < ARRAY_SIZE(args); i++)
		free(args[i]);
	if (error != 0)
		return (B_FALSE);

	hook_environment(m);
	if (resumed) {
		say("continuing to move %s to %s", m->m_src, m->m_dst);
		/* zmove may have been killed during a cutover. */
		if (unfence(m) != 0)
			return (B_FALSE);
	}
	if (run_hook(m, "prepare", timeout_ms(CMD_TIMEOUT_MS)) != 0) {
		warn("the hook can't be used for %s", m->m_src);
		return (B_FALSE);
	}
	return (B_TRUE);
}

/*
 * Look for "zmove cutover" and "zmove abort".
 */
static char *
get_request(move_t *m)
{
	prop_t *props;
	char *request;

	if (get_props(m, B_FALSE, P_REQUEST, &props) != 0)
		return (xstrdup("-"));
	request = xstrdup(own_prop(props, P_REQUEST));
	free_props(props);
	return (request);
}

/*
 * Remove everything but the source, which is in service.
 */
static int
clean_up_copy(move_t *m)
{
	char *phase = dst_phase(m);
	int error = 0;

	if (phase == NULL) {
		warn("can't reach %s", m->m_dst);
		return (EXIT_KEPT);
	}
	if (strcmp(phase, PH_ACTIVE) == 0) {
		warn("%s is active, see \"zmove recover\"", m->m_dst);
		free(phase);
		return (EXIT_KEPT);
	}
	if (strcmp(phase, PH_RECEIVING) == 0) {
		error = dst_run(m, cmd_new("zfs", "destroy", "-r", m->m_dst,
		    NULL), 0, NULL);
	}
	free(phase);
	(void) run_hook(m, "abort", timeout_ms(CMD_TIMEOUT_MS));
	destroy_our_snaps(m, B_FALSE, NULL);
	clear_state(m, B_FALSE);
	if (error != 0) {
		warn("can't destroy %s", m->m_dst);
		return (EXIT_KEPT);
	}
	say("%s stays where it is", m->m_src);
	return (EXIT_MOVED);
}

static int
do_move(move_t *m)
{
	uint64_t took = UINT64_MAX;
	int attempts = 0;
	int error;

	for (int round = 0; ; round++) {
		uint64_t start = now_ms();
		uint64_t before = took;
		char *request, *snap;
		boolean_t requested, aborted;

		snap = take_snap(m);
		if (snap == NULL)
			return (EXIT_KEPT);
		error = copy_to(m, snap, 0);
		if (error == 0)
			destroy_our_snaps(m, B_FALSE, snap);
		free(snap);
		if (zmove_interrupted || error != 0) {
			warn("%s stays in service, start again to continue",
			    m->m_src);
			return (EXIT_KEPT);
		}
		took = now_ms() - start;
		say("round %d took %llu ms", round, (u_longlong_t)took);

		request = get_request(m);
		requested = (strcmp(request, "cutover") == 0);
		aborted = (strcmp(request, "abort") == 0);
		free(request);
		if (aborted)
			return (clean_up_copy(m));
		if (m->m_wait && !requested) {
			sleep_ms(m->m_interval);
			continue;
		}

		/*
		 * Go on as long as it gets faster and is not fast enough.
		 * After that, the window is there to tell whether it was.
		 */
		if (took > m->m_window / 4 && took < before / 10 * 9)
			continue;

		switch (cutover(m)) {
		case CUTOVER_DONE:
			finish(m);
			return (EXIT_MOVED);
		case CUTOVER_UNKNOWN:
			warn("%s may be active, so %s stays read-only.  Run "
			    "\"zmove recover %s\" when it can be reached.",
			    m->m_dst, m->m_src, m->m_src);
			return (EXIT_UNKNOWN);
		case CUTOVER_FATAL:
			warn("%s is back in service", m->m_src);
			return (EXIT_KEPT);
		case CUTOVER_FAILED:
			break;
		}

		attempts++;
		warn("cutover %d of %d failed after %llu ms, %s is back in "
		    "service", attempts, m->m_attempts,
		    (u_longlong_t)(now_ms() - m->m_started), m->m_src);
		if (attempts >= m->m_attempts) {
			warn("giving up, start again to continue");
			return (EXIT_KEPT);
		}
		sleep_ms(m->m_interval);
		took = UINT64_MAX;
	}
}

/*
 * Fill in what "zmove start" has left in the properties of the source.
 */
static char *
load_state(move_t *m)
{
	prop_t *props;
	const char *value;
	char *phase;

	if (get_props(m, B_FALSE, "all", &props) != 0)
		return (NULL);
	value = own_prop(props, P_PHASE);
	if (strcmp(value, "-") == 0) {
		warn("%s is not being moved", m->m_src);
		free_props(props);
		return (NULL);
	}
	phase = xstrdup(value);
	m->m_id = xstrdup(own_prop(props, P_ID));
	m->m_dst = xstrdup(own_prop(props, P_PEER));
	m->m_readonly = xstrdup(own_prop(props, P_READONLY));
	m->m_canmount = xstrdup(own_prop(props, P_CANMOUNT));
	value = own_prop(props, P_RSH);
	m->m_rsh = (strcmp(value, "-") == 0) ? NULL : xstrdup(value);
	value = own_prop(props, P_HOOK);
	m->m_hook = (strcmp(value, "-") == 0) ? NULL : xstrdup(value);
	m->m_volume = (strcmp(prop_value(props, "type"), "volume") == 0);
	m->m_encrypted = (strcmp(prop_value(props, "encryption"), "-") != 0 &&
	    strcmp(prop_value(props, "encryption"), "off") != 0);
	free_props(props);
	hook_environment(m);
	return (phase);
}

/*
 * zmove or the machine died.  Bring the one that is to be used into service.
 */
static int
do_recover(move_t *m)
{
	prop_t *props;
	char *phase, *found;
	boolean_t active, fenced, moved;
	int error;

	if (!lock_source(m) && !wait_for_lock(m)) {
		warn("zmove is still at work on %s", m->m_src);
		return (EXIT_KEPT);
	}
	phase = load_state(m);
	if (phase == NULL)
		return (EXIT_KEPT);
	fenced = (strcmp(phase, PH_COPYING) != 0);
	moved = (strcmp(phase, PH_MOVED) == 0);
	free(phase);

	found = dst_phase(m);
	if (moved && found != NULL && strcmp(found, PH_ACTIVE) != 0) {
		/* All that may be left to do is here. */
		free(found);
		say("%s was moved to %s", m->m_src, m->m_dst);
		finish(m);
		return (EXIT_MOVED);
	}
	if (found == NULL && fenced) {
		warn("can't find out whether %s is active, so %s stays "
		    "read-only", m->m_dst, m->m_src);
		return (EXIT_UNKNOWN);
	}
	active = (found != NULL && strcmp(found, PH_ACTIVE) == 0);
	free(found);

	if (active) {
		if (get_props(m, B_TRUE, "all", &props) != 0)
			return (EXIT_UNKNOWN);
		error = 0;
		if (m->m_encrypted)
			error = check_key(m);
		if (error == 0 && m->m_volume) {
			error = bring_up_dst(m, props);
		} else if (error == 0 && !props_mounted(props) &&
		    strcmp(prop_value(props, "canmount"), "on") == 0) {
			error = dst_run(m, cmd_new("zfs", "mount", m->m_dst,
			    NULL), timeout_ms(CMD_TIMEOUT_MS), NULL);
		}
		free_props(props);
		if (error == 0) {
			error = run_hook(m, "activate",
			    timeout_ms(CMD_TIMEOUT_MS));
		}
		if (error != 0) {
			warn("%s is the one to use, but can't be brought into "
			    "service", m->m_dst);
			return (EXIT_UNKNOWN);
		}
		say("%s is in service", m->m_dst);
		finish(m);
		return (EXIT_MOVED);
	}

	/* Not active, and with nobody left to make it so but a late rsh. */
	if (fenced && m->m_rsh != NULL && dst_exists(m) == 1 &&
	    revoke_dst(m) != 0)
		return (EXIT_UNKNOWN);
	if (unfence(m) != 0)
		return (EXIT_UNKNOWN);
	if (!m->m_volume && get_props(m, B_FALSE, "all", &props) == 0) {
		if (!props_mounted(props) &&
		    strcmp(prop_value(props, "canmount"), "on") == 0) {
			(void) cmd_run(cmd_new("zfs", "mount", m->m_src, NULL),
			    0, NULL);
		}
		free_props(props);
	}
	say("%s is in service, start again to continue", m->m_src);
	return (EXIT_KEPT);
}

static int
do_abort(move_t *m)
{
	char *phase;

	if (!lock_source(m))
		return (src_set(m, P_REQUEST "=abort", NULL) == 0 ?
		    EXIT_MOVED : EXIT_KEPT);

	phase = load_state(m);
	if (phase == NULL)
		return (EXIT_KEPT);
	if (strcmp(phase, PH_COPYING) != 0) {
		warn("%s is %s, see \"zmove recover\"", m->m_src, phase);
		return (EXIT_KEPT);
	}
	free(phase);
	if (unfence(m) != 0)
		return (EXIT_KEPT);
	return (clean_up_copy(m));
}

static int
do_cutover(move_t *m)
{
	if (lock_source(m)) {
		warn("zmove is not at work on %s", m->m_src);
		return (EXIT_KEPT);
	}
	return (src_set(m, P_REQUEST "=cutover", NULL) == 0 ?
	    EXIT_MOVED : EXIT_KEPT);
}

static int
do_status(const char *src)
{
	cmd_t *cmd = cmd_new("zfs", "get", "-H", "-t", "filesystem,volume",
	    "-s", "local,received", "-o", "name,property,value",
	    P_PHASE "," P_PEER, NULL);

	if (src != NULL)
		cmd_add(cmd, src);
	return (cmd_run(cmd, 0, NULL) == 0 ? EXIT_MOVED : EXIT_KEPT);
}

static void
on_signal(int sig)
{
	(void) sig;
	zmove_interrupted = 1;
}

static uint64_t
seconds_arg(const char *arg)
{
	char *end;
	double value = strtod(arg, &end);

	if (end == arg || *end != '\0' || !(value > 0 && value <= 86400)) {
		warn("bad number of seconds '%s'", arg);
		usage();
	}
	return ((uint64_t)(value * 1000));
}

int
main(int argc, char **argv)
{
	move_t m = {
		.m_lockfd = -1,
		.m_holdfd = -1,
		.m_window = 30 * 1000,
		.m_interval = 10 * 1000,
		.m_attempts = 3,
	};
	struct sigaction sa = { .sa_handler = on_signal };
	const char *hook = NULL;
	const char *command;
	int c, status;

	if (argc < 2)
		usage();
	command = argv[1];
	argc--;
	argv++;

	while ((c = getopt(argc, argv, "a:DH:i:r:t:vw")) != -1) {
		switch (c) {
		case 'a':
			m.m_attempts = atoi(optarg);
			if (m.m_attempts < 1)
				usage();
			break;
		case 'D':
			m.m_destroy = B_TRUE;
			break;
		case 'H':
			hook = optarg;
			break;
		case 'i':
			m.m_interval = seconds_arg(optarg);
			break;
		case 'r':
			m.m_rsh = optarg;
			break;
		case 't':
			m.m_window = seconds_arg(optarg);
			break;
		case 'v':
			zmove_verbose++;
			break;
		case 'w':
			m.m_wait = B_TRUE;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	(void) sigemptyset(&sa.sa_mask);
	(void) sigaction(SIGINT, &sa, NULL);
	(void) sigaction(SIGTERM, &sa, NULL);
	(void) sigaction(SIGHUP, &sa, NULL);
	(void) signal(SIGPIPE, SIG_IGN);

	if (strcmp(command, "status") == 0) {
		if (argc > 1)
			usage();
		return (do_status(argc == 1 ? argv[0] : NULL));
	}
	if (argc != (strcmp(command, "start") == 0 ? 2 : 1))
		usage();
	m.m_src = argv[0];
	if (!zfs_name_valid(m.m_src, ZFS_TYPE_FILESYSTEM)) {
		warn("bad name '%s'", m.m_src);
		usage();
	}

	/* This sets up the table of properties, too. */
	if ((m.m_zfs = libzfs_init()) == NULL) {
		warn("can't talk to the ZFS module: %s", strerror(errno));
		return (EXIT_KEPT);
	}

	if (strcmp(command, "start") == 0) {
		m.m_dst = argv[1];
		if (!zfs_name_valid(m.m_dst, ZFS_TYPE_FILESYSTEM) ||
		    strchr(m.m_dst, '/') == NULL) {
			warn("bad destination '%s'", m.m_dst);
			usage();
		}
		if (m.m_rsh == NULL && strcmp(m.m_src, m.m_dst) == 0)
			usage();
		if (!lock_source(&m)) {
			warn("can't lock %s, zmove may be at work on it",
			    m.m_src);
			status = EXIT_KEPT;
		} else {
			status = begin(&m, hook) ? do_move(&m) : EXIT_KEPT;
		}
	} else if (strcmp(command, "cutover") == 0) {
		status = do_cutover(&m);
	} else if (strcmp(command, "abort") == 0) {
		status = do_abort(&m);
	} else if (strcmp(command, "recover") == 0) {
		status = do_recover(&m);
	} else {
		usage();
	}
	libzfs_fini(m.m_zfs);
	return (status);
}
