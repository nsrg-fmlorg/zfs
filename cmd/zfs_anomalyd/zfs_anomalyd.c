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
 * Copyright (c) 2026 Showta Ishizaki. All rights reserved.
 */

/*
 * zfs_anomalyd watches the kstats of datasets for signs that their files are
 * being encrypted, and takes and holds a snapshot when it finds them.  See
 * anomaly_score.c for how it tells.
 *
 * A dataset is watched if the user property org.openzfs:anomaly says so:
 *
 *	monitor		notify only
 *	snapshot, on	take a snapshot and notify
 *	readonly	also set readonly=on
 *
 * What was seen so far is kept in a state file, by the guid of the dataset.
 */

#include <sys/types.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libzfs.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif

#include "anomaly_score.h"

#define	PROP_MODE		"org.openzfs:anomaly"
#define	PROP_BYTES		"org.openzfs:anomaly_bytes"
#define	PROP_SNAPSHOT		"org.openzfs:anomaly_snapshot"
#define	HOLD_TAG		"org.openzfs:anomaly"
#define	SNAP_PREFIX		"anomaly-"
#define	KIND_SUSPECT		"suspect"
#define	KIND_ALARM		"alarm"

#define	DEFAULT_INTERVAL	5
#define	DEFAULT_LEARN_SECS	(7 * 24 * 3600)
#define	DEFAULT_STATE_FILE	"/var/lib/zfs-anomalyd/state"
#define	DEFAULT_NOTIFY		ZFSEXECDIR "/zfs-anomaly-notify"

#define	RESCAN_SECS		60
#define	SAVE_SECS		600
/*
 * The time between snapshots of the same kind of a dataset.  A suspicion that
 * did not turn into an alarm by then is dropped.
 */
#define	DEFAULT_COOLDOWN	600
/* No more snapshots than this are held for a dataset */
#define	MAX_HELD		6
/* No snapshot is taken with less than this available */
#define	MIN_AVAIL_PERCENT	5

#define	STATE_HEADER		"zfs_anomalyd 1"
#define	STATE_MAX_ENTRIES	100000

typedef enum {
	MODE_OFF,
	MODE_MONITOR,
	MODE_SNAPSHOT,
	MODE_READONLY
} an_mode_t;

typedef struct an_dataset {
	struct an_dataset *ad_next;
	uint64_t ad_guid;
	/* What is learned, and since when.  This is saved. */
	time_t ad_since;
	anomaly_learner_t ad_learner;
	/* The rest is only valid if this was seen in the last scan. */
	boolean_t ad_present;
	char ad_name[ZFS_MAX_DATASET_NAME_LEN];
	uint64_t ad_objsetid;
	an_mode_t ad_mode;
	anomaly_tuning_t ad_tuning;
	boolean_t ad_have_last;
	anomaly_counters_t ad_last;
	anomaly_history_t *ad_history;
	/* On the monotonic clock; 0 if there was none */
	time_t ad_suspected;
	time_t ad_alarmed;
	char ad_suspect_snap[ZFS_MAX_DATASET_NAME_LEN];
} an_dataset_t;

static libzfs_handle_t *g_zfs;
static an_dataset_t *g_datasets;
static uint_t g_interval = DEFAULT_INTERVAL;
static time_t g_cooldown = DEFAULT_COOLDOWN;
static uint64_t g_learn_secs = DEFAULT_LEARN_SECS;
static const char *g_state_file = DEFAULT_STATE_FILE;
static const char *g_notify = DEFAULT_NOTIFY;
static boolean_t g_foreground;
static boolean_t g_verbose;
static volatile sig_atomic_t g_exit;
static volatile sig_atomic_t g_rescan;

static void
an_log(int priority, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	if (g_foreground) {
		(void) vfprintf(stderr, fmt, ap);
		(void) fputc('\n', stderr);
	} else {
		vsyslog(priority, fmt, ap);
	}
	va_end(ap);
}

static time_t
monotonic(void)
{
	struct timespec ts;

	(void) clock_gettime(CLOCK_MONOTONIC, &ts);
	/* Never 0, which stands for never */
	return (ts.tv_sec + 1);
}

static an_dataset_t *
dataset_find(uint64_t guid)
{
	an_dataset_t *ad;

	for (ad = g_datasets; ad != NULL; ad = ad->ad_next) {
		if (ad->ad_guid == guid)
			break;
	}
	return (ad);
}

static an_dataset_t *
dataset_add(uint64_t guid)
{
	an_dataset_t *ad = calloc(1, sizeof (*ad));

	if (ad == NULL)
		return (NULL);
	ad->ad_guid = guid;
	ad->ad_since = time(NULL);
	ad->ad_next = g_datasets;
	g_datasets = ad;
	return (ad);
}

/*
 * The state file
 */

static void
state_load(void)
{
	char line[512];
	uint_t entries = 0;
	int fd;
	FILE *fp;

	fd = open(g_state_file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || (fp = fdopen(fd, "r")) == NULL) {
		if (fd >= 0)
			(void) close(fd);
		if (errno != ENOENT)
			an_log(LOG_WARNING, "cannot read %s: %s",
			    g_state_file, strerror(errno));
		return;
	}

	if (fgets(line, sizeof (line), fp) == NULL ||
	    strcmp(line, STATE_HEADER "\n") != 0) {
		an_log(LOG_WARNING, "%s is not a state file, ignored",
		    g_state_file);
		(void) fclose(fp);
		return;
	}

	while (entries++ < STATE_MAX_ENTRIES &&
	    fgets(line, sizeof (line), fp) != NULL) {
		uint64_t guid, since;
		anomaly_peaks_t p;
		anomaly_evidence_t *f = &p.ap_peak[AW_FAST];
		anomaly_evidence_t *s = &p.ap_peak[AW_SLOW];
		an_dataset_t *ad;

		if (sscanf(line, "%" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64
		    " %" SCNu64 " %" SCNu64, &guid, &since, &f->ae_bytes,
		    &f->ae_files, &s->ae_bytes, &s->ae_files) != 6 ||
		    guid == 0 || dataset_find(guid) != NULL)
			continue;
		if ((ad = dataset_add(guid)) == NULL)
			break;
		/* A clock that was wrong must not make learning last. */
		ad->ad_since = MIN((time_t)MIN(since, INT32_MAX), time(NULL));
		ad->ad_learner.al_peaks = p;
	}
	(void) fclose(fp);
}

static void
state_save(void)
{
	char tmp[PATH_MAX];
	int fd;
	FILE *fp;
	boolean_t ok;

	if (snprintf(tmp, sizeof (tmp), "%s.tmp", g_state_file) >=
	    (int)sizeof (tmp))
		return;

	(void) unlink(tmp);
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	    0600);
	if (fd < 0 || (fp = fdopen(fd, "w")) == NULL) {
		an_log(LOG_WARNING, "cannot write %s: %s", tmp,
		    strerror(errno));
		if (fd >= 0)
			(void) close(fd);
		return;
	}

	(void) fprintf(fp, "%s\n", STATE_HEADER);
	for (an_dataset_t *ad = g_datasets; ad != NULL; ad = ad->ad_next) {
		const anomaly_peaks_t *p = &ad->ad_learner.al_peaks;
		const anomaly_evidence_t *f = &p->ap_peak[AW_FAST];
		const anomaly_evidence_t *s = &p->ap_peak[AW_SLOW];

		(void) fprintf(fp, "%" PRIu64 " %" PRIu64 " %" PRIu64 " %"
		    PRIu64 " %" PRIu64 " %" PRIu64 "\n", ad->ad_guid,
		    (uint64_t)ad->ad_since, f->ae_bytes, f->ae_files,
		    s->ae_bytes, s->ae_files);
	}
	ok = (fflush(fp) == 0 && !ferror(fp) && fsync(fd) == 0);
	if (fclose(fp) != 0)
		ok = B_FALSE;
	if (!ok || rename(tmp, g_state_file) != 0) {
		an_log(LOG_WARNING, "cannot write %s: %s", g_state_file,
		    strerror(errno));
		(void) unlink(tmp);
	}
}

/*
 * Finding the datasets to watch
 */

static const char *
user_prop(zfs_handle_t *zhp, const char *name, const char **source)
{
	nvlist_t *props = zfs_get_user_props(zhp);
	nvlist_t *prop;
	const char *value;

	if (props == NULL || nvlist_lookup_nvlist(props, name, &prop) != 0 ||
	    nvlist_lookup_string(prop, ZPROP_VALUE, &value) != 0)
		return (NULL);
	if (source != NULL &&
	    nvlist_lookup_string(prop, ZPROP_SOURCE, source) != 0)
		*source = "";
	return (value);
}

static an_mode_t
parse_mode(const char *value)
{
	if (value == NULL || strcmp(value, "off") == 0)
		return (MODE_OFF);
	if (strcmp(value, "monitor") == 0)
		return (MODE_MONITOR);
	if (strcmp(value, "on") == 0 || strcmp(value, "snapshot") == 0)
		return (MODE_SNAPSHOT);
	if (strcmp(value, "readonly") == 0)
		return (MODE_READONLY);
	/* It was meant to be watched, so do the least of that. */
	return (MODE_MONITOR);
}

static uint_t reap_snapshots(zfs_handle_t *, time_t);

static int
scan_cb(zfs_handle_t *zhp, void *arg)
{
	an_mode_t mode = parse_mode(user_prop(zhp, PROP_MODE, NULL));
	const char *bytes = user_prop(zhp, PROP_BYTES, NULL);
	uint64_t guid = zfs_prop_get_int(zhp, ZFS_PROP_GUID);
	uint64_t min_bytes;
	char compress[ZFS_MAXPROPLEN];
	an_dataset_t *ad;

	(void) zfs_iter_filesystems(zhp, scan_cb, arg);

	if (mode == MODE_OFF)
		goto out;

	ad = dataset_find(guid);
	if (ad == NULL)
		ad = dataset_add(guid);
	if (ad == NULL)
		goto out;
	if (ad->ad_history == NULL) {
		ad->ad_history = anomaly_history_create(g_interval);
		if (ad->ad_history == NULL)
			goto out;
		/* An earlier run may have left some. */
		(void) reap_snapshots(zhp, time(NULL) - g_cooldown);
	}

	(void) strlcpy(ad->ad_name, zfs_get_name(zhp), sizeof (ad->ad_name));
	ad->ad_objsetid = zfs_prop_get_int(zhp, ZFS_PROP_OBJSETID);
	ad->ad_mode = mode;
	ad->ad_tuning.at_min_files = ANOMALY_MIN_FILES;
	ad->ad_tuning.at_min_bytes = ANOMALY_MIN_BYTES;
	if (bytes != NULL &&
	    zfs_nicestrtonum(NULL, bytes, &min_bytes) == 0 && min_bytes > 0 &&
	    min_bytes <= (1ULL << 50))
		ad->ad_tuning.at_min_bytes = min_bytes;
	ad->ad_tuning.at_compressed =
	    (zfs_prop_get(zhp, ZFS_PROP_COMPRESSION, compress,
	    sizeof (compress), NULL, NULL, 0, B_TRUE) != 0 ||
	    strcmp(compress, "off") != 0);
	ad->ad_present = B_TRUE;
out:
	zfs_close(zhp);
	return (0);
}

static void
scan(void)
{
	an_dataset_t *ad;

	for (ad = g_datasets; ad != NULL; ad = ad->ad_next)
		ad->ad_present = B_FALSE;

	(void) zfs_iter_root(g_zfs, scan_cb, NULL);

	for (ad = g_datasets; ad != NULL; ad = ad->ad_next) {
		if (ad->ad_present || ad->ad_history == NULL)
			continue;
		anomaly_history_destroy(ad->ad_history);
		ad->ad_history = NULL;
		ad->ad_have_last = B_FALSE;
	}
}

/*
 * Reading the counters.  There are none while a dataset is not in use.
 */

#ifdef __FreeBSD__
static int
read_counters(const an_dataset_t *ad, anomaly_counters_t *ac)
{
	char name[ZFS_MAX_DATASET_NAME_LEN + 128];
	int poollen = strcspn(ad->ad_name, "/");

	for (int c = 0; c < AC_COUNT; c++) {
		size_t len = sizeof (ac->ac[c]);

		(void) snprintf(name, sizeof (name),
		    "kstat.zfs.%.*s.dataset.objset-0x%" PRIx64 ".%s", poollen,
		    ad->ad_name, ad->ad_objsetid, anomaly_counter_names[c]);
		if (sysctlbyname(name, &ac->ac[c], &len, NULL, 0) != 0 ||
		    len != sizeof (ac->ac[c]))
			return (-1);
	}
	return (0);
}
#else
static int
read_counters(const an_dataset_t *ad, anomaly_counters_t *ac)
{
	char path[ZFS_MAX_DATASET_NAME_LEN + 128];
	char line[ZFS_MAX_DATASET_NAME_LEN + 128];
	char name[64];
	uint64_t value;
	uint_t seen = 0;
	FILE *fp;

	(void) snprintf(path, sizeof (path),
	    "/proc/spl/kstat/zfs/%.*s/objset-0x%" PRIx64,
	    (int)strcspn(ad->ad_name, "/"), ad->ad_name, ad->ad_objsetid);
	if ((fp = fopen(path, "re")) == NULL)
		return (-1);

	while (fgets(line, sizeof (line), fp) != NULL) {
		if (sscanf(line, "%63s %*u %" SCNu64, name, &value) != 2)
			continue;
		for (int c = 0; c < AC_COUNT; c++) {
			if (strcmp(name, anomaly_counter_names[c]) == 0) {
				ac->ac[c] = value;
				seen |= 1U << c;
			}
		}
	}
	(void) fclose(fp);
	return (seen == (1U << AC_COUNT) - 1 ? 0 : -1);
}
#endif

/*
 * Acting on what was found
 */

typedef struct snap_scan {
	time_t ss_expired;	/* destroy suspects created before this */
	uint_t ss_held;
} snap_scan_t;

/*
 * Is this a snapshot we took?  The property has to be set on the snapshot
 * itself, neither inherited nor received.
 */
static boolean_t
snapshot_is_ours(zfs_handle_t *zhp, const char *kind)
{
	const char *name = zfs_get_name(zhp);
	const char *at = strchr(name, '@');
	const char *source;
	const char *value = user_prop(zhp, PROP_SNAPSHOT, &source);

	return (at != NULL && value != NULL && strcmp(value, kind) == 0 &&
	    strcmp(source, name) == 0 &&
	    strncmp(at + 1, SNAP_PREFIX, strlen(SNAP_PREFIX)) == 0);
}

static int
snap_scan_cb(zfs_handle_t *zhp, void *arg)
{
	snap_scan_t *ss = arg;
	boolean_t suspect = snapshot_is_ours(zhp, KIND_SUSPECT);

	if (suspect || snapshot_is_ours(zhp, KIND_ALARM)) {
		if (zfs_prop_get_int(zhp, ZFS_PROP_USERREFS) != 0)
			ss->ss_held++;
		else if (suspect && (time_t)zfs_prop_get_int(zhp,
		    ZFS_PROP_CREATION) < ss->ss_expired)
			(void) zfs_destroy(zhp, B_FALSE);
	}
	zfs_close(zhp);
	return (0);
}

/* Drop old suspicions and count the snapshots that are held. */
static uint_t
reap_snapshots(zfs_handle_t *zhp, time_t expired)
{
	snap_scan_t ss = { .ss_expired = expired };

	(void) zfs_iter_snapshots(zhp, B_FALSE, snap_scan_cb, &ss, 0, 0);
	return (ss.ss_held);
}

static boolean_t
space_is_short(zfs_handle_t *zhp)
{
	uint64_t avail = zfs_prop_get_int(zhp, ZFS_PROP_AVAILABLE);
	uint64_t used = zfs_prop_get_int(zhp, ZFS_PROP_USED);

	return (avail < (avail + used) / 100 * MIN_AVAIL_PERCENT);
}

/* The dataset may have been renamed or replaced since the last scan. */
static zfs_handle_t *
dataset_open(an_dataset_t *ad)
{
	zfs_handle_t *zhp = zfs_open(g_zfs, ad->ad_name,
	    ZFS_TYPE_FILESYSTEM | ZFS_TYPE_VOLUME);

	if (zhp != NULL &&
	    zfs_prop_get_int(zhp, ZFS_PROP_GUID) != ad->ad_guid) {
		zfs_close(zhp);
		zhp = NULL;
	}
	if (zhp == NULL)
		g_rescan = 1;
	return (zhp);
}

static int
snapshot_take(an_dataset_t *ad, const char *kind, char *snap, size_t snaplen)
{
	char stamp[32];
	time_t now = time(NULL);
	struct tm tm;
	nvlist_t *props;
	int error;

	(void) gmtime_r(&now, &tm);
	(void) strftime(stamp, sizeof (stamp), "%Y%m%dT%H%M%SZ", &tm);
	if (snprintf(snap, snaplen, "%s@" SNAP_PREFIX "%s-%s", ad->ad_name,
	    kind, stamp) >= (int)snaplen)
		return (ENAMETOOLONG);

	props = fnvlist_alloc();
	fnvlist_add_string(props, PROP_SNAPSHOT, kind);
	error = zfs_snapshot(g_zfs, snap, B_FALSE, props);
	fnvlist_free(props);
	return (error);
}

static int
snapshot_hold(zfs_handle_t *zhp, const char *snap)
{
	return (zfs_hold(zhp, strchr(snap, '@') + 1, HOLD_TAG, B_FALSE, -1));
}

/*
 * A suspicion was right.  Its snapshot is no longer one to be destroyed, even
 * once somebody releases the hold.
 */
static int
suspect_confirm(zfs_handle_t *zhp, const char *snap)
{
	zfs_handle_t *szhp;
	int error;

	if ((error = snapshot_hold(zhp, snap)) != 0)
		return (error);
	szhp = zfs_open(g_zfs, snap, ZFS_TYPE_SNAPSHOT);
	if (szhp != NULL) {
		(void) zfs_prop_set(szhp, PROP_SNAPSHOT, KIND_ALARM);
		zfs_close(szhp);
	}
	return (0);
}

/*
 * Run the notifier without waiting for it.  It gets what there is to say as
 * arguments, and no shell sees them.
 */
static void
notify(const an_dataset_t *ad, const char *action, const char *snap,
    uint_t score)
{
	char scorestr[16];
	pid_t pid;

	an_log(LOG_ALERT, "%s: files look like they are being encrypted "
	    "(score %u); %s%s%s", ad->ad_name, score, action,
	    snap[0] != '\0' ? ": " : "", snap);

	if (g_notify[0] == '\0')
		return;
	(void) snprintf(scorestr, sizeof (scorestr), "%u", score);
	pid = fork();
	if (pid == 0) {
		(void) execl(g_notify, g_notify, ad->ad_name, action, snap,
		    scorestr, (char *)NULL);
		_exit(127);
	}
	if (pid < 0)
		an_log(LOG_ERR, "cannot run %s: %s", g_notify,
		    strerror(errno));
}

/*
 * Something may be going on.  Every second counts for the files that are still
 * whole, so take a snapshot now, and see later if it is worth keeping.
 */
static void
suspect(an_dataset_t *ad, time_t now)
{
	zfs_handle_t *zhp;

	if (ad->ad_suspected != 0 && now - ad->ad_suspected < g_cooldown)
		return;
	ad->ad_suspected = now;
	if (ad->ad_mode < MODE_SNAPSHOT || (zhp = dataset_open(ad)) == NULL)
		return;

	if (reap_snapshots(zhp, time(NULL) - g_cooldown) < MAX_HELD &&
	    !space_is_short(zhp) &&
	    snapshot_take(ad, KIND_SUSPECT, ad->ad_suspect_snap,
	    sizeof (ad->ad_suspect_snap)) != 0)
		ad->ad_suspect_snap[0] = '\0';
	zfs_close(zhp);
}

static void
alarm_raise(an_dataset_t *ad, time_t now, uint_t score)
{
	char snap[ZFS_MAX_DATASET_NAME_LEN] = "";
	const char *action = "no snapshot taken, only monitoring";
	zfs_handle_t *zhp;
	uint_t held;

	ad->ad_alarmed = now;
	if (ad->ad_mode < MODE_SNAPSHOT) {
		notify(ad, action, snap, score);
		return;
	}
	if ((zhp = dataset_open(ad)) == NULL) {
		notify(ad, "no snapshot taken, dataset is gone", snap, score);
		return;
	}

	/*
	 * The earliest snapshot has the most files that are whole.  It exists
	 * already, so neither limit applies to it.
	 */
	if (ad->ad_suspect_snap[0] != '\0' &&
	    suspect_confirm(zhp, ad->ad_suspect_snap) != 0)
		ad->ad_suspect_snap[0] = '\0';

	held = reap_snapshots(zhp, 0);
	if (held >= MAX_HELD) {
		action = "no further snapshot taken, too many are held";
	} else if (space_is_short(zhp)) {
		action = "no further snapshot taken, space is short";
	} else if (snapshot_take(ad, KIND_ALARM, snap, sizeof (snap)) != 0) {
		snap[0] = '\0';
		action = "taking a snapshot failed";
	} else if (snapshot_hold(zhp, snap) != 0) {
		action = "snapshot taken but not held";
	} else {
		action = "snapshot taken and held";
	}
	if (ad->ad_suspect_snap[0] != '\0')
		(void) strlcpy(snap, ad->ad_suspect_snap, sizeof (snap));
	ad->ad_suspect_snap[0] = '\0';

	if (ad->ad_mode == MODE_READONLY &&
	    zfs_prop_set(zhp, zfs_prop_to_name(ZFS_PROP_READONLY), "on") != 0)
		an_log(LOG_ERR, "%s: cannot set readonly=on", ad->ad_name);

	notify(ad, action, snap, score);
	zfs_close(zhp);
}

/* A suspicion came to nothing: its snapshot goes. */
static void
suspicion_expire(an_dataset_t *ad)
{
	zfs_handle_t *zhp;

	ad->ad_suspect_snap[0] = '\0';
	if ((zhp = dataset_open(ad)) == NULL)
		return;
	(void) reap_snapshots(zhp, time(NULL) - g_cooldown);
	zfs_close(zhp);
}

static void
judge(an_dataset_t *ad, time_t now)
{
	anomaly_evidence_t ae[AW_COUNT];
	uint_t score = 0;

	ad->ad_tuning.at_learning =
	    (uint64_t)(time(NULL) - ad->ad_since) < g_learn_secs;

	for (int w = 0; w < AW_COUNT; w++) {
		const anomaly_counters_t *sum =
		    anomaly_history_sum(ad->ad_history, w);

		anomaly_weigh(sum, &ad->ad_tuning, &ae[w]);
		score = MAX(score, anomaly_score(&ae[w], w,
		    &ad->ad_learner.al_peaks, &ad->ad_tuning));
	}

	if (g_verbose) {
		const uint64_t *s =
		    anomaly_history_sum(ad->ad_history, AW_FAST)->ac;

		(void) printf("%s score=%u bytes=%" PRIu64 " files=%" PRIu64,
		    ad->ad_name, score, ae[AW_FAST].ae_bytes,
		    ae[AW_FAST].ae_files);
		for (int c = 0; c < AC_COUNT; c++)
			(void) printf(" %s=%" PRIu64,
			    anomaly_counter_names[c], s[c]);
		(void) printf("\n");
		(void) fflush(stdout);
	}

	if (score >= ANOMALY_SCORE_ALARM) {
		if (ad->ad_alarmed == 0 ||
		    now - ad->ad_alarmed >= g_cooldown)
			alarm_raise(ad, now, score);
		/* The same data is not to raise another alarm. */
		anomaly_history_clear(ad->ad_history);
		anomaly_unlearn(&ad->ad_learner);
		return;
	}
	if (score >= ANOMALY_SCORE_SUSPECT)
		suspect(ad, now);
	else if (ad->ad_suspect_snap[0] != '\0' &&
	    now - ad->ad_suspected > g_cooldown)
		suspicion_expire(ad);

	anomaly_learn(&ad->ad_learner, ae, g_interval);
}

static void
sample(an_dataset_t *ad, time_t now)
{
	anomaly_counters_t cur, delta;

	if (read_counters(ad, &cur) != 0) {
		/* Not mounted.  What was seen before stays in the windows. */
		ad->ad_have_last = B_FALSE;
		return;
	}
	if (!ad->ad_have_last) {
		ad->ad_last = cur;
		ad->ad_have_last = B_TRUE;
		return;
	}

	/* Counters start over when a dataset is mounted again. */
	for (int c = 0; c < AC_COUNT; c++) {
		delta.ac[c] = cur.ac[c] >= ad->ad_last.ac[c] ?
		    cur.ac[c] - ad->ad_last.ac[c] : cur.ac[c];
	}
	ad->ad_last = cur;
	anomaly_history_add(ad->ad_history, &delta);
	judge(ad, now);
}

static void
on_signal(int sig)
{
	if (sig == SIGHUP)
		g_rescan = 1;
	else
		g_exit = 1;
}

static void
run(void)
{
	time_t scanned = 0, saved = monotonic();

	while (!g_exit) {
		time_t now = monotonic();

		if (g_rescan || scanned == 0 || now - scanned >= RESCAN_SECS) {
			g_rescan = 0;
			scan();
			scanned = now;
		}
		for (an_dataset_t *ad = g_datasets; ad != NULL;
		    ad = ad->ad_next) {
			if (ad->ad_present)
				sample(ad, now);
		}
		if (now - saved >= SAVE_SECS) {
			state_save();
			saved = now;
		}
		while (waitpid(-1, NULL, WNOHANG) > 0)
			;
		if (!g_exit && !g_rescan)
			(void) poll(NULL, 0, g_interval * 1000);
	}
	state_save();
}

static uint64_t
parse_number(const char *arg, uint64_t min, uint64_t max, const char *what)
{
	char *end;
	unsigned long long value;

	errno = 0;
	value = strtoull(arg, &end, 10);
	if (errno != 0 || !isdigit((unsigned char)arg[0]) || *end != '\0' ||
	    value < min || value > max)
		errx(2, "%s must be from %" PRIu64 " to %" PRIu64, what, min,
		    max);
	return (value);
}

static __attribute__((noreturn)) void
usage(void)
{
	(void) fprintf(stderr, "usage: zfs_anomalyd [-Fv] [-c cooldown] "
	    "[-i interval]\n\t[-l learn-seconds] [-n notify-program] "
	    "[-s state-file]\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_signal };
	int c;

	while ((c = getopt(argc, argv, "Fc:i:l:n:s:v")) != -1) {
		switch (c) {
		case 'F':
			g_foreground = B_TRUE;
			break;
		case 'c':
			g_cooldown = parse_number(optarg, 1, 24 * 3600,
			    "cooldown");
			break;
		case 'i':
			g_interval = parse_number(optarg, 1, 60, "interval");
			break;
		case 'l':
			g_learn_secs = parse_number(optarg, 0,
			    365 * 24 * 3600, "learning time");
			break;
		case 'n':
			g_notify = optarg;
			break;
		case 's':
			g_state_file = optarg;
			break;
		case 'v':
			g_verbose = B_TRUE;
			break;
		default:
			usage();
		}
	}
	if (optind != argc)
		usage();
	/* It is opened again after the working directory was left. */
	if (g_state_file[0] != '/' ||
	    (g_notify[0] != '\0' && g_notify[0] != '/'))
		errx(2, "paths must be absolute");

	if ((g_zfs = libzfs_init()) == NULL)
		errx(1, "%s", libzfs_error_init(errno));
	libzfs_print_on_error(g_zfs, B_FALSE);

	if (!g_foreground) {
		openlog("zfs_anomalyd", LOG_PID, LOG_DAEMON);
		if (daemon(0, 0) != 0)
			err(1, "cannot become a daemon");
	}

	(void) sigaction(SIGHUP, &sa, NULL);
	(void) sigaction(SIGINT, &sa, NULL);
	(void) sigaction(SIGTERM, &sa, NULL);

	state_load();
	run();

	libzfs_fini(g_zfs);
	closelog();
	return (0);
}
