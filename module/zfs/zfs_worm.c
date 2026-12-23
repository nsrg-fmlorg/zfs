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

#include <sys/dmu.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_tx.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_worm.h>
#include <sys/policy.h>
#include <sys/sa.h>
#include <sys/stat.h>
#include <sys/txg.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/zfs_dir.h>
#include <sys/zfs_vfsops.h>
#include <sys/zfs_vnops.h>
#include <sys/zfs_worm.h>
#include <sys/zfs_znode.h>
#include <zfs_prop.h>

/*
 * WORM files
 * ----------
 *
 * Committing a file sets ZFS_WORM in its pflags, and ZPL_RETAIN to the time at
 * which it expires, on the WORM clock of the dataset (see dsl_worm.c).  When
 * that happened is in ZPL_WORM_COMMIT, by the system clock and by the WORM
 * clock.  It only serves to tell, and does not change with an extension.  From
 * then on nothing about the file can be changed, not even after it expired:
 * all it can be is removed.  Its extended attributes are part of it, so if
 * they are files, the attribute directory and everything in it get the same.
 *
 * Neither ZFS_IMMUTABLE nor the immutable flag of the VFS is used for this,
 * as with those the VFS would not let the file be removed after it expired.
 *
 * A file can also be committed so that it can still be appended to, which is
 * ZFS_WORM_APPEND.  That is lifted by the next, final commit.  Only zfs_write()
 * and opening the file make a difference between the two.
 *
 * The commit holds the teardown lock as writer.  All other operations hold it
 * as readers for as long as they run, so they are either done or have not yet
 * looked at the flag, and each of them needs to check only once.  What is
 * mapped does not go through that lock, and is up to the platform code.
 *
 * The master node of the filesystem has, in addition to the properties:
 *
 *	WORM_FILES	a ZAP with the time at which each of the files expires,
 *			by object number.  Its type is not encrypted, so that
 *			a raw receive can tell which files it must not change.
 *	WORM_UNTIL	the highest of them that there ever was
 *	WORM_CUNTIL	the same, of what was committed in compliance mode
 *	WORM_SEQ	incremented by every commit.  If it is the same in two
 *			snapshots, both have the same files committed.
 *	WORM_REQUIRED	see DSL_WORM_REQUIRED_KNOWN
 *	WORM_HOLD	a ZAP with the files that are held, by object number.
 *			They cannot be removed even when they have expired.
 *	WORM_EVENT	a ZAP with the objects whose retention only begins with
 *			an event, and the time at which they were committed.
 *			Until then they never expire.  They are not taken into
 *			account in WORM_UNTIL and WORM_CUNTIL.
 *	WORM_APPEND	a ZAP with the files that can be appended to, for the
 *			same reason as WORM_FILES
 *	WORM_PENDING, WORM_SCAN
 *			see zfs_worm_auto.c
 */

/*
 * How many objects can be committed at once, that is, the file plus its
 * extended attributes.  They all have to fit in one transaction.
 */
#define	ZFS_WORM_MAX_OBJS	1024

/*
 * Serializes changes of the WORM state in the master node.  The teardown lock
 * is not enough for that, as an unmounted filesystem can have more than one
 * zfsvfs.
 */
static kmutex_t zfs_worm_state_lock;

/*
 * On a compliance filesystem, a property can only be changed to something that
 * is at least as strict.
 */
static boolean_t
zfs_worm_prop_allowed(const dsl_worm_state_t *dws, zfs_prop_t prop,
    uint64_t val)
{
	if (dws->dws_mode != ZFS_WORM_COMPLIANCE)
		return (B_TRUE);

	switch (prop) {
	case ZFS_PROP_WORM:
		return (val == ZFS_WORM_COMPLIANCE);
	case ZFS_PROP_WORMRETENTION:
		return (val >= dws->dws_retention);
	case ZFS_PROP_WORMRETENTIONMIN:
		return (val >= dws->dws_retention_min);
	case ZFS_PROP_WORMRETENTIONMAX:
		return (val == 0 || (dws->dws_retention_max != 0 &&
		    val >= dws->dws_retention_max));
	case ZFS_PROP_WORMAUTOCOMMIT:
		return (dws->dws_autocommit == 0 ||
		    (val != 0 && val <= dws->dws_autocommit));
	default:
		return (B_FALSE);
	}
}

/*
 * The value of ZPL_RETAIN in nanoseconds.  Anything that is not a valid time
 * is taken as one that never comes, as the clock is at most INT64_MAX.
 */
static uint64_t
zfs_worm_decode(const uint64_t retain[2])
{
	if (retain[1] >= NANOSEC || retain[0] >= INT64_MAX / NANOSEC)
		return (UINT64_MAX);

	return (retain[0] * NANOSEC + retain[1]);
}

static uint64_t
zfs_worm_expiry(znode_t *zp)
{
	uint64_t retain[2];

	if (sa_lookup(zp->z_sa_hdl, SA_ZPL_RETAIN(ZTOZSB(zp)), retain,
	    sizeof (retain)) != 0)
		return (UINT64_MAX);

	return (zfs_worm_decode(retain));
}

/*
 * Begin a record about a file.  Its path goes into the MOS, so do not give away
 * that of an encrypted one.
 */
static nvlist_t *
zfs_worm_log_begin(znode_t *zp, const char *op)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	nvlist_t *nvl = dsl_worm_log_begin(op);
	char *path;

	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_OBJECT, zp->z_id);
	if (zfsvfs->z_os->os_encrypted)
		return (nvl);

	path = vmem_alloc(MAXPATHLEN, KM_SLEEP);
	if (zfs_obj_to_path(zfsvfs->z_os, zp->z_id, path, MAXPATHLEN) == 0)
		fnvlist_add_string(nvl, ZFS_WORM_LOG_PATH, path);
	vmem_free(path, MAXPATHLEN);

	return (nvl);
}

static void
zfs_worm_log_end(znode_t *zp, nvlist_t *nvl, int result, dmu_tx_t *tx)
{
	dsl_worm_log_end(dmu_objset_ds(ZTOZSB(zp)->z_os), nvl, result, tx);
}

/*
 * Whether there is a hold on the file.  If that is not known there is.
 */
static boolean_t
zfs_worm_held(znode_t *zp, const dsl_worm_state_t *dws)
{
	uint64_t since;

	return (dws->dws_hold != 0 && zap_lookup_int_key(ZTOZSB(zp)->z_os,
	    dws->dws_hold, zp->z_id, &since) != ENOENT);
}

/*
 * Count that something was refused, and say so.
 */
int
zfs_worm_refuse(znode_t *zp, dsl_worm_refusal_t what)
{
	dsl_worm_refused(dmu_objset_ds(ZTOZSB(zp)->z_os), zp->z_id, what);

	return (SET_ERROR(EPERM));
}

/*
 * Whether it is too early to remove the file.  Like zfs_worm_frozen(), this
 * does not stand in the way of replaying the ZIL.
 */
static boolean_t
zfs_worm_retained(znode_t *zp)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_worm_state_t dws;

	if (!zfs_worm_frozen(zp))
		return (B_FALSE);

	return (zfs_worm_expiry(zp) > dsl_worm_clock(dmu_objset_ds(os)) ||
	    dsl_worm_state_get(os, &dws) != 0 ||
	    dsl_worm_state_unknown(&dws) || zfs_worm_held(zp, &dws));
}

/*
 * Check whether a file can be opened for writing.  A committed one only can to
 * append to it.  The flag may come from a stream, so do not rely on that alone:
 * WORM_APPEND is what was checked when it was received.
 */
int
zfs_worm_check_open(znode_t *zp, boolean_t append)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_worm_state_t dws;
	uint64_t since;

	if (!zfs_worm_frozen(zp))
		return (0);
	if (!append || !zfs_worm_append_only(zp) ||
	    dsl_worm_state_get(os, &dws) != 0 || dws.dws_append == 0 ||
	    zap_lookup_int_key(os, dws.dws_append, zp->z_id, &since) != 0)
		return (zfs_worm_refuse(zp, DSL_WORM_REFUSED_WRITE));

	return (0);
}

static int
zfs_worm_check_expired(znode_t *zp)
{
	if (!zfs_worm_frozen(zp))
		return (0);
	if (zfs_worm_retained(zp))
		return (zfs_worm_refuse(zp, DSL_WORM_REFUSED_REMOVE));

	return (dsl_worm_log_check(dmu_objset_spa(ZTOZSB(zp)->z_os)));
}

/*
 * Check whether zp can be removed from dzp.  An extended attribute only goes
 * away together with its file.
 */
int
zfs_worm_check_remove(znode_t *dzp, znode_t *zp)
{
	if (zfs_worm_frozen(dzp))
		return (zfs_worm_refuse(dzp, DSL_WORM_REFUSED_CHANGE));

	return (zfs_worm_check_expired(zp));
}

/*
 * Records about the removal of files.  This begins one if the file needs it,
 * while it still has its name.
 */
nvlist_t *
zfs_worm_remove_begin(znode_t *zp)
{
	nvlist_t *nvl;

	if ((zp->z_pflags & (ZFS_WORM | ZFS_XATTR)) != ZFS_WORM)
		return (NULL);

	nvl = zfs_worm_log_begin(zp, "remove");
	if (ZTOZSB(zp)->z_replay) {
		fnvlist_add_boolean(nvl, ZFS_WORM_LOG_REPLAY);
		fnvlist_remove(nvl, ZFS_WORM_LOG_UID);
		fnvlist_remove(nvl, ZFS_WORM_LOG_PID);
		fnvlist_remove(nvl, ZFS_WORM_LOG_COMMAND);
	}
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_EXPIRY,
	    NSEC2SEC(zfs_worm_expiry(zp)));

	return (nvl);
}

void
zfs_worm_remove_end(znode_t *zp, nvlist_t *nvl, int result, dmu_tx_t *tx)
{
	if (nvl != NULL)
		zfs_worm_log_end(zp, nvl, result, tx);
}

/*
 * A committed file cannot be renamed, as its name is part of the record.  For
 * the same reason, no directory with something in it can be renamed while
 * there are retained files in the filesystem.
 */
static int
zfs_worm_check_rename_source(znode_t *zp)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_dataset_t *ds = dmu_objset_ds(os);
	dsl_worm_state_t dws;
	int error;

	if (zfs_worm_frozen(zp))
		return (zfs_worm_refuse(zp, DSL_WORM_REFUSED_RENAME));

	if (!S_ISDIR(zp->z_mode) || ZTOZSB(zp)->z_replay ||
	    !dsl_dataset_feature_is_active(ds, SPA_FEATURE_WORM))
		return (0);

	error = dsl_worm_state_get(os, &dws);
	if (error != 0)
		return (error);
	if ((dws.dws_until > dsl_worm_clock(ds) || dws.dws_nholds != 0 ||
	    dws.dws_nevents != 0) &&
	    !zfs_dirempty(zp))
		return (zfs_worm_refuse(zp, DSL_WORM_REFUSED_RENAME));

	return (0);
}

/*
 * Check whether szp can be renamed.  If there is a tzp it is replaced, or, for
 * an exchange, renamed to where szp was.
 */
int
zfs_worm_check_rename(znode_t *szp, znode_t *tzp, boolean_t exchange)
{
	int error;

	error = zfs_worm_check_rename_source(szp);
	if (error == 0 && tzp != NULL) {
		if (exchange)
			error = zfs_worm_check_rename_source(tzp);
		else
			error = zfs_worm_check_expired(tzp);
	}

	return (error);
}

typedef struct zfs_worm_objs {
	znode_t	**zwo_zp;
	uint_t	zwo_count;
} zfs_worm_objs_t;

static void
zfs_worm_objs_rele(zfs_worm_objs_t *zwo)
{
	/* the first one is held by the caller */
	for (uint_t i = 1; i < zwo->zwo_count; i++)
		zfs_zrele_async(zwo->zwo_zp[i]);
	vmem_free(zwo->zwo_zp, ZFS_WORM_MAX_OBJS * sizeof (znode_t *));
}

static int
zfs_worm_objs_add(zfs_worm_objs_t *zwo, zfsvfs_t *zfsvfs, uint64_t obj)
{
	int error;

	if (zwo->zwo_count == ZFS_WORM_MAX_OBJS)
		return (SET_ERROR(E2BIG));

	error = zfs_zget(zfsvfs, obj, &zwo->zwo_zp[zwo->zwo_count]);
	if (error == 0)
		zwo->zwo_count++;

	return (error);
}

/*
 * Collect the file and its extended attributes.
 */
static int
zfs_worm_objs_get(znode_t *zp, zfs_worm_objs_t *zwo)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	uint64_t xattr;
	zap_cursor_t zc;
	zap_attribute_t *za;
	int error;

	zwo->zwo_zp = vmem_alloc(ZFS_WORM_MAX_OBJS * sizeof (znode_t *),
	    KM_SLEEP);
	zwo->zwo_zp[0] = zp;
	zwo->zwo_count = 1;

	error = sa_lookup(zp->z_sa_hdl, SA_ZPL_XATTR(zfsvfs), &xattr,
	    sizeof (xattr));
	if (error == ENOENT || (error == 0 && xattr == 0))
		return (0);
	if (error == 0)
		error = zfs_worm_objs_add(zwo, zfsvfs, xattr);
	if (error != 0)
		goto out;

	za = zap_attribute_long_alloc();
	for (zap_cursor_init(&zc, zfsvfs->z_os, xattr);
	    (error = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		error = zfs_worm_objs_add(zwo, zfsvfs,
		    ZFS_DIRENT_OBJ(za->za_first_integer));
		if (error != 0)
			break;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (error == ENOENT)
		error = 0;
out:
	if (error != 0)
		zfs_worm_objs_rele(zwo);

	return (error);
}

/*
 * What is to become of a file.
 */
typedef struct zfs_worm_change {
	uint64_t	zwc_expiry;
	boolean_t	zwc_event;	/* does not begin before the event */
	boolean_t	zwc_append;	/* can be appended to */
} zfs_worm_change_t;

static int
zfs_worm_mark(znode_t *zp, uint64_t files, uint64_t expiry, boolean_t append,
    dmu_tx_t *tx)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	uint64_t retain[2] = { expiry / NANOSEC, expiry % NANOSEC };
	uint64_t pflags = (zp->z_pflags & ~ZFS_WORM_APPEND) | ZFS_WORM |
	    (append ? ZFS_WORM_APPEND : 0);
	uint64_t commit[2];
	sa_bulk_attr_t bulk[3];
	int count = 0;
	int error;

	error = zap_update_int_key(zfsvfs->z_os, files, zp->z_id, expiry, tx);
	if (error != 0)
		return (error);

	mutex_enter(&zp->z_lock);
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_RETAIN(zfsvfs), NULL, retain,
	    sizeof (retain));
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_FLAGS(zfsvfs), NULL, &pflags,
	    sizeof (pflags));
	if ((zp->z_pflags & ZFS_WORM) == 0 ||
	    (zfs_worm_append_only(zp) && !append)) {
		commit[0] = gethrestime_sec();
		commit[1] = NSEC2SEC(dsl_worm_clock(
		    dmu_objset_ds(zfsvfs->z_os)));
		SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_WORM_COMMIT(zfsvfs), NULL,
		    commit, sizeof (commit));
	}
	error = sa_bulk_update(zp->z_sa_hdl, bulk, count, tx);
	if (error == 0)
		zp->z_pflags = pflags;
	mutex_exit(&zp->z_lock);

	return (error);
}

/*
 * Account for a commit in the master node.  This is done before any of the
 * files is marked: should that fail, the dataset is protected for longer than
 * necessary, instead of a file being less protected than it says.
 */
static int
zfs_worm_account(objset_t *os, uint64_t expiry, uint64_t *files, dmu_tx_t *tx)
{
	dsl_worm_state_t dws;
	uint64_t until, seq;
	int error;

	mutex_enter(&zfs_worm_state_lock);
	error = dsl_worm_state_get(os, &dws);
	if (error != 0)
		goto out;

	if (*files == 0) {
		*files = zap_create(os, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
		    tx);
		error = zap_add(os, MASTER_NODE_OBJ, ZFS_WORM_FILES,
		    sizeof (*files), 1, files, tx);
		if (error != 0)
			goto out;
	}

	seq = dws.dws_seq + 1;
	error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_SEQ, sizeof (seq), 1,
	    &seq, tx);
	if (error != 0)
		goto out;

	until = MAX(dws.dws_until, expiry);
	error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_UNTIL,
	    sizeof (until), 1, &until, tx);
	if (error != 0 || dws.dws_mode != ZFS_WORM_COMPLIANCE)
		goto out;

	until = MAX(dws.dws_cuntil, expiry);
	error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_CUNTIL,
	    sizeof (until), 1, &until, tx);
	if (error == 0)
		dsl_worm_compliance_until(dmu_objset_ds(os), expiry, tx);
out:
	mutex_exit(&zfs_worm_state_lock);
	return (error);
}

/*
 * Have the objects wait for an event, or not any more.
 */
static int
zfs_worm_event_store(objset_t *os, const zfs_worm_objs_t *zwo, boolean_t event,
    dmu_tx_t *tx)
{
	uint64_t clock = dsl_worm_clock(dmu_objset_ds(os));
	dsl_worm_state_t dws;
	int error;

	mutex_enter(&zfs_worm_state_lock);
	error = dsl_worm_state_get(os, &dws);
	if (error != 0 || (!event && dws.dws_event == 0))
		goto out;

	if (dws.dws_event == 0) {
		dws.dws_event = zap_create(os, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE, 0, tx);
		error = zap_add(os, MASTER_NODE_OBJ, ZFS_WORM_EVENT,
		    sizeof (dws.dws_event), 1, &dws.dws_event, tx);
		if (error != 0)
			goto out;
	}
	if (event) {
		dws.dws_required |= DSL_WORM_REQUIRED_EVENT;
		error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_REQUIRED,
		    sizeof (dws.dws_required), 1, &dws.dws_required, tx);
	}
	for (uint_t i = 0; error == 0 && i < zwo->zwo_count; i++) {
		uint64_t obj = zwo->zwo_zp[i]->z_id;

		if (event) {
			error = zap_add_int_key(os, dws.dws_event, obj, clock,
			    tx);
			if (error == EEXIST)
				error = 0;
		} else {
			error = zap_remove_int(os, dws.dws_event, obj, tx);
			if (error == ENOENT)
				error = 0;
		}
	}
out:
	mutex_exit(&zfs_worm_state_lock);
	return (error);
}

/*
 * Keep WORM_APPEND the same as the flag of the file.
 */
static int
zfs_worm_append_store(znode_t *zp, boolean_t append, dmu_tx_t *tx)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	uint64_t now = gethrestime_sec();
	dsl_worm_state_t dws;
	int error;

	if (zfs_worm_append_only(zp) == append)
		return (0);

	mutex_enter(&zfs_worm_state_lock);
	error = dsl_worm_state_get(os, &dws);
	if (error == 0 && dws.dws_append == 0) {
		dws.dws_append = zap_create(os, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE, 0, tx);
		error = zap_add(os, MASTER_NODE_OBJ, ZFS_WORM_APPENDS,
		    sizeof (dws.dws_append), 1, &dws.dws_append, tx);
	}
	if (error == 0 && append)
		error = zap_add_int_key(os, dws.dws_append, zp->z_id, now, tx);
	else if (error == 0)
		error = zap_remove_int(os, dws.dws_append, zp->z_id, tx);
	mutex_exit(&zfs_worm_state_lock);

	return (error);
}

static int
zfs_worm_commit_objs(zfs_worm_objs_t *zwo, const zfs_worm_change_t *zwc,
    nvlist_t *nvl, uint64_t *txg)
{
	uint64_t expiry = zwc->zwc_expiry;
	boolean_t event = zwc->zwc_event;
	objset_t *os = ZTOZSB(zwo->zwo_zp[0])->z_os;
	dsl_worm_state_t dws;
	uint64_t files;
	dmu_tx_t *tx;
	int error;

	error = dsl_worm_files_obj(os, &files);
	if (error == 0)
		error = dsl_worm_state_get(os, &dws);
	if (error != 0) {
		fnvlist_free(nvl);
		return (error);
	}

	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, MASTER_NODE_OBJ, B_TRUE, NULL);
	dmu_tx_hold_zap(tx, files != 0 ? files : DMU_NEW_OBJECT, B_TRUE, NULL);
	if (event || dws.dws_event != 0) {
		dmu_tx_hold_zap(tx, dws.dws_event != 0 ? dws.dws_event :
		    DMU_NEW_OBJECT, B_TRUE, NULL);
	}
	if (zwc->zwc_append || dws.dws_append != 0) {
		dmu_tx_hold_zap(tx, dws.dws_append != 0 ? dws.dws_append :
		    DMU_NEW_OBJECT, B_TRUE, NULL);
	}
	for (uint_t i = 0; i < zwo->zwo_count; i++)
		dmu_tx_hold_sa(tx, zwo->zwo_zp[i]->z_sa_hdl, B_TRUE);
	error = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (error != 0) {
		dmu_tx_abort(tx);
		fnvlist_free(nvl);
		return (error);
	}

	error = zfs_worm_account(os, event ? 0 : expiry, &files, tx);
	if (error == 0)
		error = zfs_worm_event_store(os, zwo, event, tx);
	if (error == 0) {
		error = zfs_worm_append_store(zwo->zwo_zp[0], zwc->zwc_append,
		    tx);
	}

	/* The file itself comes last, as it is the one that is looked at. */
	for (uint_t i = zwo->zwo_count; error == 0 && i-- > 0; ) {
		error = zfs_worm_mark(zwo->zwo_zp[i], files, expiry,
		    i == 0 && zwc->zwc_append, tx);
	}

	zfs_worm_log_end(zwo->zwo_zp[0], nvl, error, tx);

	*txg = dmu_tx_get_txg(tx);
	dmu_tx_commit(tx);

	return (error);
}

/*
 * The period to use for a commit: the one that was asked for, if it is within
 * the limits of the dataset, or else the default, made to fit them.
 */
static int
zfs_worm_period(const dsl_worm_state_t *dws, uint64_t *period)
{
	uint64_t min = dws->dws_retention_min;
	uint64_t max = dws->dws_retention_max;

	if (max == 0)
		max = ZFS_WORM_RETENTION_MAX;

	if (*period == 0) {
		*period = MAX(MIN(dws->dws_retention, max), min);
		if (*period == 0)
			return (SET_ERROR(EINVAL));
		return (0);
	}
	/* The limits apply when the event comes. */
	if (*period == ZFS_WORM_UNTIL_EVENT)
		return (0);
	/* Without an end is only possible if there is no limit. */
	if (*period == ZFS_WORM_FOREVER && dws->dws_retention_max == 0)
		return (0);
	if (*period < min || *period > max)
		return (SET_ERROR(ERANGE));

	return (0);
}

/*
 * Whether the file is of a kind that can be committed.  With more than one
 * link, removing the others would be a change of the file.
 */
static int
zfs_worm_check_commit(znode_t *zp)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);

	if (zfs_is_readonly(zfsvfs))
		return (SET_ERROR(EROFS));
	if (!zp->z_is_sa || !dsl_dataset_feature_is_active(
	    dmu_objset_ds(zfsvfs->z_os), SPA_FEATURE_WORM))
		return (SET_ERROR(ENOTSUP));
	if (!S_ISREG(zp->z_mode) || (zp->z_pflags & ZFS_XATTR))
		return (SET_ERROR(EINVAL));
	if (zp->z_unlinked)
		return (SET_ERROR(ENOENT));
	if (ZTONLNK(zp) != 1)
		return (SET_ERROR(EMLINK));
	/* These could not be cleared again when the file has expired. */
	if (zp->z_pflags & (ZFS_IMMUTABLE | ZFS_APPENDONLY | ZFS_NOUNLINK))
		return (SET_ERROR(EPERM));

	return (0);
}

/*
 * Whether the file is waiting for an event.
 */
static boolean_t
zfs_worm_waiting(znode_t *zp, const dsl_worm_state_t *dws)
{
	uint64_t since;

	return (dws->dws_event != 0 && zap_lookup_int_key(ZTOZSB(zp)->z_os,
	    dws->dws_event, zp->z_id, &since) == 0);
}

/*
 * What a commit makes of a file.  Without a period, the final commit of one
 * that can be appended to does not make it expire earlier.
 */
static int
zfs_worm_plan(znode_t *zp, const dsl_worm_state_t *dws, uint64_t *period,
    zfs_worm_change_t *zwc)
{
	boolean_t frozen = zfs_worm_frozen(zp);
	boolean_t appendable = frozen && zfs_worm_append_only(zp);
	boolean_t asked = *period != 0;
	uint64_t clock = dsl_worm_clock(dmu_objset_ds(ZTOZSB(zp)->z_os));
	uint64_t old = 0;
	int error;

	/* There is no way back from a final commit. */
	if (frozen && zwc->zwc_append && !appendable)
		return (SET_ERROR(EPERM));
	if ((error = zfs_worm_period(dws, period)) != 0)
		return (error);

	/*
	 * This cannot wrap: the clock is at most INT64_MAX, and the period at
	 * most ZFS_WORM_RETENTION_MAX.
	 */
	zwc->zwc_event = *period == ZFS_WORM_UNTIL_EVENT;
	if (*period == ZFS_WORM_FOREVER || zwc->zwc_event)
		zwc->zwc_expiry = UINT64_MAX;
	else
		zwc->zwc_expiry = clock + *period * NANOSEC;
	if (!frozen)
		return (0);

	old = zfs_worm_expiry(zp);
	if (appendable && !asked && zwc->zwc_expiry < old) {
		zwc->zwc_expiry = old;
		zwc->zwc_event = zfs_worm_waiting(zp, dws);
		return (0);
	}
	if (zwc->zwc_event || zwc->zwc_expiry < old)
		return (SET_ERROR(EPERM));

	return (0);
}

static int
zfs_worm_commit_impl(znode_t *zp, uint64_t period, boolean_t append,
    const char *op, uint64_t *txg)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	zfs_worm_change_t zwc = { .zwc_append = append };
	nvlist_t *nvl;
	dsl_worm_state_t dws;
	zfs_worm_objs_t zwo;
	int error;

	if ((error = zfs_verify_zp(zp)) != 0 ||
	    (error = zfs_worm_check_commit(zp)) != 0 ||
	    (error = dsl_worm_state_get(os, &dws)) != 0)
		return (error);
	if (dws.dws_mode == ZFS_WORM_OFF || dsl_worm_state_unknown(&dws))
		return (SET_ERROR(ENOTSUP));
	if ((error = zfs_worm_plan(zp, &dws, &period, &zwc)) != 0 ||
	    (error = dsl_worm_log_check(dmu_objset_spa(os))) != 0)
		return (error);

	if ((error = zfs_worm_objs_get(zp, &zwo)) != 0)
		return (error);

	if (zfs_worm_frozen(zp) && zfs_worm_append_only(zp) == append)
		op = "extend";
	nvl = zfs_worm_log_begin(zp, op);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_PERIOD, period);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_EXPIRY,
	    NSEC2SEC(zwc.zwc_expiry));
	error = zfs_worm_commit_objs(&zwo, &zwc, nvl, txg);
	zfs_worm_objs_rele(&zwo);

	return (error);
}

/*
 * Commit a file, or extend the retention of one that already is.  The caller
 * has checked the permission, written back what was changed through mappings,
 * and seen to it that no more is changed that way.
 *
 * This returns once it is on disk.  It does not go through the ZIL, which also
 * means that anything that was logged before is on disk by then.
 */
int
zfs_worm_commit(znode_t *zp, uint64_t period, boolean_t append)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	objset_t *os = zfsvfs->z_os;
	uint64_t txg = 0;
	int error;

	ZFS_TEARDOWN_ENTER_WRITE(zfsvfs, FTAG);
	if (zfsvfs->z_unmounted)
		error = SET_ERROR(EIO);
	else
		error = zfs_worm_commit_impl(zp, period, append,
		    append ? "append" : "commit", &txg);
	ZFS_TEARDOWN_EXIT(zfsvfs, FTAG);

	if (error == 0)
		txg_wait_synced(dmu_objset_pool(os), txg);

	return (error);
}

/*
 * Put a hold on a file, or release it.  As with a commit, the sequence number
 * goes up with a hold, so that no rollback can take it back.
 */
static int
zfs_worm_hold_store(objset_t *os, uint64_t obj, boolean_t hold, dmu_tx_t *tx)
{
	dsl_worm_state_t dws;
	uint64_t now = gethrestime_sec();
	int error;

	mutex_enter(&zfs_worm_state_lock);
	error = dsl_worm_state_get(os, &dws);
	if (error != 0)
		goto out;

	if (!hold) {
		error = zap_remove_int(os, dws.dws_hold, obj, tx);
		goto out;
	}

	if (dws.dws_hold == 0) {
		dws.dws_hold = zap_create(os, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE, 0, tx);
		error = zap_add(os, MASTER_NODE_OBJ, ZFS_WORM_HOLD,
		    sizeof (dws.dws_hold), 1, &dws.dws_hold, tx);
	}
	dws.dws_required |= DSL_WORM_REQUIRED_HOLD;
	if (error == 0) {
		error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_REQUIRED,
		    sizeof (dws.dws_required), 1, &dws.dws_required, tx);
	}
	dws.dws_seq++;
	if (error == 0) {
		error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_SEQ,
		    sizeof (dws.dws_seq), 1, &dws.dws_seq, tx);
	}
	if (error == 0)
		error = zap_add_int_key(os, dws.dws_hold, obj, now, tx);
out:
	mutex_exit(&zfs_worm_state_lock);
	return (error);
}

static int
zfs_worm_hold_impl(znode_t *zp, boolean_t hold, uint64_t *txg)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_worm_state_t dws;
	nvlist_t *nvl;
	dmu_tx_t *tx;
	int error;

	if (zfs_is_readonly(ZTOZSB(zp)))
		return (SET_ERROR(EROFS));
	if ((error = zfs_verify_zp(zp)) != 0 ||
	    (error = dsl_worm_state_get(os, &dws)) != 0 ||
	    (error = dsl_worm_log_check(dmu_objset_spa(os))) != 0)
		return (error);
	if (dsl_worm_state_unknown(&dws))
		return (SET_ERROR(ENOTSUP));
	if (!zfs_worm_frozen(zp) || (zp->z_pflags & ZFS_XATTR) != 0)
		return (SET_ERROR(EINVAL));
	if (zfs_worm_held(zp, &dws) == hold)
		return (hold ? SET_ERROR(EEXIST) : SET_ERROR(ENOENT));

	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, MASTER_NODE_OBJ, B_TRUE, NULL);
	dmu_tx_hold_zap(tx, dws.dws_hold != 0 ? dws.dws_hold : DMU_NEW_OBJECT,
	    hold, NULL);
	error = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (error != 0) {
		dmu_tx_abort(tx);
		return (error);
	}

	nvl = zfs_worm_log_begin(zp, hold ? "hold" : "release");
	error = zfs_worm_hold_store(os, zp->z_id, hold, tx);
	zfs_worm_log_end(zp, nvl, error, tx);
	*txg = dmu_tx_get_txg(tx);
	dmu_tx_commit(tx);

	return (error);
}

/*
 * End the retention of a file before its time, so that it can be removed.  For
 * anybody else this file has expired, nothing about it becomes writable.
 * There is no such thing in compliance mode, and a hold has to be released
 * first.
 */
static int
zfs_worm_expire_impl(znode_t *zp, uint64_t *txg)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_worm_state_t dws;
	zfs_worm_change_t zwc = { 0 };
	zfs_worm_objs_t zwo;
	uint64_t clock, expiry;
	nvlist_t *nvl;
	int error;

	if (zfs_is_readonly(ZTOZSB(zp)))
		return (SET_ERROR(EROFS));
	if ((error = zfs_verify_zp(zp)) != 0 ||
	    (error = dsl_worm_state_get(os, &dws)) != 0 ||
	    (error = dsl_worm_log_check(dmu_objset_spa(os))) != 0)
		return (error);
	if (!zfs_worm_frozen(zp) || (zp->z_pflags & ZFS_XATTR) != 0)
		return (SET_ERROR(EINVAL));
	if (dws.dws_mode == ZFS_WORM_COMPLIANCE || zfs_worm_held(zp, &dws))
		return (SET_ERROR(EPERM));

	clock = dsl_worm_clock(dmu_objset_ds(os));
	expiry = zfs_worm_expiry(zp);
	if (expiry <= clock)
		return (0);

	if ((error = zfs_worm_objs_get(zp, &zwo)) != 0)
		return (error);

	nvl = zfs_worm_log_begin(zp, "expire");
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_EXPIRY, NSEC2SEC(expiry));
	zwc.zwc_expiry = clock;
	zwc.zwc_append = zfs_worm_append_only(zp);
	error = zfs_worm_commit_objs(&zwo, &zwc, nvl, txg);
	zfs_worm_objs_rele(&zwo);

	return (error);
}

/*
 * The event that the file is waiting for has come.
 */
static int
zfs_worm_event_impl(znode_t *zp, uint64_t period, uint64_t *txg)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_worm_state_t dws;
	zfs_worm_change_t zwc = {
		.zwc_expiry = UINT64_MAX,
		.zwc_append = zfs_worm_append_only(zp),
	};
	zfs_worm_objs_t zwo;
	nvlist_t *nvl;
	int error;

	if (zfs_is_readonly(ZTOZSB(zp)))
		return (SET_ERROR(EROFS));
	if ((error = zfs_verify_zp(zp)) != 0 ||
	    (error = dsl_worm_state_get(os, &dws)) != 0 ||
	    (error = dsl_worm_log_check(dmu_objset_spa(os))) != 0)
		return (error);
	if (dsl_worm_state_unknown(&dws))
		return (SET_ERROR(ENOTSUP));
	if (!zfs_worm_frozen(zp) || (zp->z_pflags & ZFS_XATTR) != 0 ||
	    period == ZFS_WORM_UNTIL_EVENT || !zfs_worm_waiting(zp, &dws))
		return (SET_ERROR(EINVAL));
	if ((error = zfs_worm_period(&dws, &period)) != 0 ||
	    (error = zfs_worm_objs_get(zp, &zwo)) != 0)
		return (error);

	if (period != ZFS_WORM_FOREVER) {
		zwc.zwc_expiry = dsl_worm_clock(dmu_objset_ds(os)) +
		    period * NANOSEC;
	}
	nvl = zfs_worm_log_begin(zp, "event");
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_PERIOD, period);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_EXPIRY,
	    NSEC2SEC(zwc.zwc_expiry));
	error = zfs_worm_commit_objs(&zwo, &zwc, nvl, txg);
	zfs_worm_objs_rele(&zwo);

	return (error);
}

/*
 * Carry out one of the commands that take privilege, no matter who owns the
 * file.
 */
int
zfs_worm_admin(znode_t *zp, uint32_t cmd, uint64_t period, cred_t *cr)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	objset_t *os = zfsvfs->z_os;
	uint64_t txg = 0;
	int error;

	if ((error = secpolicy_zfs(cr)) != 0)
		return (error);

	ZFS_TEARDOWN_ENTER_WRITE(zfsvfs, FTAG);
	if (zfsvfs->z_unmounted)
		error = SET_ERROR(EIO);
	else if (cmd == ZFS_WORM_CMD_EXPIRE)
		error = zfs_worm_expire_impl(zp, &txg);
	else if (cmd == ZFS_WORM_CMD_EVENT)
		error = zfs_worm_event_impl(zp, period, &txg);
	else
		error = zfs_worm_hold_impl(zp, cmd == ZFS_WORM_CMD_HOLD, &txg);
	ZFS_TEARDOWN_EXIT(zfsvfs, FTAG);

	if (error == 0)
		txg_wait_synced(dmu_objset_pool(os), txg);

	return (error);
}

/*
 * Commit a file that has not been changed since the note was made, with the
 * default period.  What this returns is only of interest to the thread that
 * calls it.  It does not wait until the commit is on disk, as nobody was told
 * that the file is committed: after a crash the note is still there.
 */
int
zfs_worm_autocommit(znode_t *zp, const zfs_worm_note_t *zwn)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	dsl_worm_state_t dws;
	zfs_worm_note_t now;
	uint64_t txg;
	int error;

	ZFS_TEARDOWN_ENTER_WRITE(zfsvfs, FTAG);
	if (zfsvfs->z_unmounted)
		error = SET_ERROR(EIO);
	else if ((error = zfs_verify_zp(zp)) == 0 && zfs_worm_frozen(zp))
		error = SET_ERROR(EEXIST);
	if (error == 0)
		error = dsl_worm_state_get(zfsvfs->z_os, &dws);
	if (error == 0 && dws.dws_autocommit == 0)
		error = SET_ERROR(EBUSY);
	if (error == 0) {
		now.zwn_size = zp->z_size;
		error = sa_lookup(zp->z_sa_hdl, SA_ZPL_CTIME(zfsvfs),
		    now.zwn_ctime, sizeof (now.zwn_ctime));
	}
	if (error == 0 && !zfs_worm_note_same(&now, zwn))
		error = SET_ERROR(ESTALE);
	if (error == 0)
		error = zfs_worm_commit_impl(zp, 0, B_FALSE, "autocommit",
		    &txg);
	ZFS_TEARDOWN_EXIT(zfsvfs, FTAG);

	return (error);
}

/*
 * Check what comes from userland, so that what is not defined yet can be told
 * from what was left uninitialized.
 */
int
zfs_worm_check_args(const zfs_worm_args_t *zwa)
{
	if (zwa->zwa_cmd > ZFS_WORM_CMD_EVENT || zwa->zwa_flags != 0)
		return (SET_ERROR(EINVAL));
	for (int i = 0; i < ARRAY_SIZE(zwa->zwa_pad); i++) {
		if (zwa->zwa_pad[i] != 0)
			return (SET_ERROR(EINVAL));
	}

	return (0);
}

int
zfs_worm_status(znode_t *zp, zfs_worm_args_t *zwa)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	dsl_worm_state_t dws;
	uint64_t clock, expiry, commit[2];
	int error;

	if ((error = zfs_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		return (error);
	error = dsl_worm_state_get(zfsvfs->z_os, &dws);
	if (error != 0)
		goto out;

	clock = dsl_worm_clock(dmu_objset_ds(zfsvfs->z_os));
	zwa->zwa_mode = dws.dws_mode;
	zwa->zwa_clock = NSEC2SEC(clock);
	zwa->zwa_state = 0;
	zwa->zwa_expiry = 0;
	zwa->zwa_remaining = 0;
	zwa->zwa_commit_time = 0;
	zwa->zwa_commit_clock = 0;
	zwa->zwa_object = zp->z_id;
	zwa->zwa_dataset = dsl_dataset_phys(
	    dmu_objset_ds(zfsvfs->z_os))->ds_guid;
	if (!zfs_worm_frozen(zp))
		goto out;

	expiry = zfs_worm_expiry(zp);
	error = sa_lookup(zp->z_sa_hdl, SA_ZPL_WORM_COMMIT(zfsvfs), commit,
	    sizeof (commit));
	if (error != 0)
		goto out;
	zwa->zwa_commit_time = commit[0];
	zwa->zwa_commit_clock = commit[1];
	zwa->zwa_state |= ZFS_WORM_STATE_COMMITTED;
	zwa->zwa_expiry = expiry == UINT64_MAX ? ZFS_WORM_FOREVER :
	    NSEC2SEC(expiry);
	if (zfs_worm_held(zp, &dws)) {
		zwa->zwa_state |= ZFS_WORM_STATE_HELD |
		    ZFS_WORM_STATE_RETAINED;
	}
	if (zfs_worm_waiting(zp, &dws))
		zwa->zwa_state |= ZFS_WORM_STATE_WAITING;
	if (zfs_worm_append_only(zp))
		zwa->zwa_state |= ZFS_WORM_STATE_APPEND;
	if (expiry > clock) {
		zwa->zwa_state |= ZFS_WORM_STATE_RETAINED;
		zwa->zwa_remaining = expiry == UINT64_MAX ? ZFS_WORM_FOREVER :
		    NSEC2SEC(expiry - clock + NANOSEC - 1);
	}
out:
	zfs_exit(zfsvfs, FTAG);
	return (error);
}

/*
 * Take a file that is about to be freed out of WORM_FILES and WORM_APPEND.  Not
 * doing that would do no harm, but its object number can be used again.
 */
void
zfs_worm_forget_hold(znode_t *zp, dmu_tx_t *tx)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_worm_state_t dws;
	uint64_t files;

	if ((zp->z_pflags & ZFS_WORM) != 0 &&
	    dsl_worm_files_obj(os, &files) == 0 && files != 0)
		dmu_tx_hold_zap(tx, files, B_FALSE, NULL);
	if (zfs_worm_append_only(zp) && dsl_worm_state_get(os, &dws) == 0 &&
	    dws.dws_append != 0)
		dmu_tx_hold_zap(tx, dws.dws_append, B_FALSE, NULL);
}

void
zfs_worm_forget(znode_t *zp, dmu_tx_t *tx)
{
	objset_t *os = ZTOZSB(zp)->z_os;
	dsl_worm_state_t dws;
	uint64_t files;

	if ((zp->z_pflags & ZFS_WORM) != 0 &&
	    dsl_worm_files_obj(os, &files) == 0 && files != 0)
		(void) zap_remove_int(os, files, zp->z_id, tx);
	if (zfs_worm_append_only(zp) && dsl_worm_state_get(os, &dws) == 0 &&
	    dws.dws_append != 0)
		(void) zap_remove_int(os, dws.dws_append, zp->z_id, tx);
}

int
zfs_worm_set_prop(zfsvfs_t *zfsvfs, zfs_prop_t prop, uint64_t val)
{
	objset_t *os = zfsvfs->z_os;
	const char *propname = zfs_prop_to_name(prop);
	dsl_worm_state_t dws;
	uint64_t old;
	nvlist_t *nvl;
	dmu_tx_t *tx;
	int error;

	if (!dsl_worm_prop_valid(prop, val))
		return (SET_ERROR(EINVAL));
	if ((error = dsl_worm_log_check(dmu_objset_spa(os))) != 0)
		return (error);

	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, MASTER_NODE_OBJ, B_TRUE, propname);
	error = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (error != 0) {
		dmu_tx_abort(tx);
		return (error);
	}

	mutex_enter(&zfs_worm_state_lock);
	error = dsl_worm_state_get(os, &dws);
	if (error == 0 && dsl_worm_state_unknown(&dws))
		error = SET_ERROR(ENOTSUP);
	if (error == 0 && !zfs_worm_prop_allowed(&dws, prop, val))
		error = SET_ERROR(ZFS_ERR_WORM_RETAINED);
	if (error == 0)
		error = zfs_get_zplprop(os, prop, &old);
	if (error == 0) {
		error = zap_update(os, MASTER_NODE_OBJ, propname,
		    sizeof (val), 1, &val, tx);
	}
	if (error == 0 && dsl_dataset_feature_is_active(dmu_objset_ds(os),
	    SPA_FEATURE_WORM)) {
		nvl = dsl_worm_log_begin("set");
		fnvlist_add_string(nvl, ZFS_WORM_LOG_PROPERTY, propname);
		fnvlist_add_uint64(nvl, ZFS_WORM_LOG_OLD, old);
		fnvlist_add_uint64(nvl, ZFS_WORM_LOG_NEW, val);
		dsl_worm_log_end(dmu_objset_ds(os), nvl, 0, tx);
	}
	mutex_exit(&zfs_worm_state_lock);

	dmu_tx_commit(tx);
	return (error);
}

void
zfs_worm_init(void)
{
	mutex_init(&zfs_worm_state_lock, NULL, MUTEX_DEFAULT, NULL);
}

void
zfs_worm_fini(void)
{
	mutex_destroy(&zfs_worm_state_lock);
}
