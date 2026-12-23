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
#include <sys/dsl_worm.h>
#include <sys/sa.h>
#include <sys/spa.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/zfs_vfsops.h>
#include <sys/zfs_worm.h>
#include <sys/zfs_znode.h>
#include <sys/zthr.h>

/*
 * Committing files that are not changed any more
 * ----------------------------------------------
 *
 * With the wormautocommit property, a file is committed once it has not been
 * changed for that long.  Every mounted filesystem with WORM has a thread for
 * that, which makes a pass every zfs_worm_autocommit_interval seconds.
 *
 * First it looks for the files that may have been changed since the last pass,
 * which is cheap, as only blocks of dnodes that were written since have to be
 * read.  For every such file there is a note in WORM_PENDING, with what it
 * looks like and since when that is so on the WORM clock of the dataset.  The
 * ctime only serves to tell whether the file was changed.  How long ago that
 * was does not depend on the system clock, nor on whether the filesystem was
 * mounted in the meantime.
 *
 * Then it commits the files that have been the same for long enough.  Files
 * that are open for writing are left for a later pass.
 *
 * The master node has:
 *
 *	WORM_PENDING	the ZAP with the notes, by object number
 *	WORM_SCAN	the guid of the pool and the txg up to which there are
 *			notes.  In any other pool the scan starts over.
 *
 * Neither is needed to protect anything.
 */
static uint_t zfs_worm_autocommit_interval = 60;

/* What to do between entering and leaving the filesystem. */
#define	ZFS_WORM_SCAN_BATCH	256
#define	ZFS_WORM_DUE_BATCH	64

#define	ZFS_WORM_PENDING_INTS	(sizeof (zfs_worm_note_t) / sizeof (uint64_t))

typedef struct zfs_worm_auto {
	zfsvfs_t	*zwu_zfsvfs;
	zthr_t		*zwu_zthr;
	uint64_t	zwu_gen;	/* z_worm_scan_gen of this pass */
	uint64_t	zwu_pending;	/* object of WORM_PENDING, or zero */
	uint64_t	zwu_period;	/* in nanoseconds */
	boolean_t	zwu_noted;	/* there are new notes */
} zfs_worm_auto_t;

/*
 * Enter the filesystem to continue the pass.  This fails if the filesystem has
 * been rolled back or received since the pass began.
 */
static int
zfs_worm_auto_enter(zfs_worm_auto_t *zwu)
{
	zfsvfs_t *zfsvfs = zwu->zwu_zfsvfs;
	int error;

	if (zthr_iscancelled(zwu->zwu_zthr))
		return (SET_ERROR(EINTR));
	if ((error = zfs_enter(zfsvfs, FTAG)) != 0)
		return (error);
	if (zfsvfs->z_worm_scan_gen != zwu->zwu_gen) {
		zfs_exit(zfsvfs, FTAG);
		return (SET_ERROR(ESTALE));
	}

	return (0);
}

static void
zfs_worm_auto_exit(zfs_worm_auto_t *zwu)
{
	zfs_exit(zwu->zwu_zfsvfs, FTAG);
}

/*
 * What a file looks like now, without instantiating it.  This fails for what
 * cannot be committed.
 */
static int
zfs_worm_auto_look(zfsvfs_t *zfsvfs, uint64_t obj, zfs_worm_note_t *zwn)
{
	objset_t *os = zfsvfs->z_os;
	dmu_object_info_t doi;
	sa_bulk_attr_t bulk[4];
	sa_handle_t *hdl;
	uint64_t pflags, links;
	int count = 0;
	int error;

	error = dmu_object_info(os, obj, &doi);
	if (error != 0)
		return (error);
	if (doi.doi_type != DMU_OT_PLAIN_FILE_CONTENTS ||
	    doi.doi_bonus_type != DMU_OT_SA)
		return (SET_ERROR(EINVAL));

	error = sa_handle_get(os, obj, NULL, SA_HDL_PRIVATE, &hdl);
	if (error != 0)
		return (error);
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_FLAGS(zfsvfs), NULL, &pflags,
	    sizeof (pflags));
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_LINKS(zfsvfs), NULL, &links,
	    sizeof (links));
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_CTIME(zfsvfs), NULL,
	    zwn->zwn_ctime, sizeof (zwn->zwn_ctime));
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_SIZE(zfsvfs), NULL,
	    &zwn->zwn_size, sizeof (zwn->zwn_size));
	error = sa_bulk_lookup(hdl, bulk, count);
	sa_handle_destroy(hdl);

	if (error == 0 && ((pflags & (ZFS_WORM | ZFS_XATTR)) != 0 ||
	    links == 0))
		error = SET_ERROR(EINVAL);

	return (error);
}

static void
zfs_worm_auto_key(uint64_t obj, char *key, size_t size)
{
	(void) snprintf(key, size, "%llx", (u_longlong_t)obj);
}

/*
 * Look up the note of a file.  Notes can come from a stream, so whatever does
 * not have the right form counts as missing.
 */
static int
zfs_worm_auto_lookup(zfs_worm_auto_t *zwu, uint64_t obj, zfs_worm_note_t *zwn)
{
	char key[20];
	int error;

	if (zwu->zwu_pending == 0)
		return (SET_ERROR(ENOENT));

	zfs_worm_auto_key(obj, key, sizeof (key));
	error = zap_lookup(zwu->zwu_zfsvfs->z_os, zwu->zwu_pending, key,
	    sizeof (uint64_t), ZFS_WORM_PENDING_INTS, zwn);
	if (error == EINVAL || error == EOVERFLOW)
		error = SET_ERROR(ENOENT);

	return (error);
}

static int
zfs_worm_auto_store(zfs_worm_auto_t *zwu, uint64_t obj,
    const zfs_worm_note_t *zwn)
{
	objset_t *os = zwu->zwu_zfsvfs->z_os;
	char key[20];
	dmu_tx_t *tx;
	int error;

	zfs_worm_auto_key(obj, key, sizeof (key));

	tx = dmu_tx_create(os);
	if (zwu->zwu_pending == 0)
		dmu_tx_hold_zap(tx, MASTER_NODE_OBJ, B_TRUE,
		    ZFS_WORM_PENDING);
	dmu_tx_hold_zap(tx, zwu->zwu_pending != 0 ? zwu->zwu_pending :
	    DMU_NEW_OBJECT, B_TRUE, NULL);
	error = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (error != 0) {
		dmu_tx_abort(tx);
		return (error);
	}

	if (zwu->zwu_pending == 0) {
		uint64_t pending = zap_create(os, DMU_OTN_ZAP_ENC_METADATA,
		    DMU_OT_NONE, 0, tx);

		error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_PENDING,
		    sizeof (pending), 1, &pending, tx);
		if (error == 0)
			zwu->zwu_pending = pending;
	}
	if (error == 0) {
		error = zap_update(os, zwu->zwu_pending, key,
		    sizeof (uint64_t), ZFS_WORM_PENDING_INTS, zwn, tx);
	}
	dmu_tx_commit(tx);

	return (error);
}

static void
zfs_worm_auto_drop(zfs_worm_auto_t *zwu, uint64_t obj)
{
	objset_t *os = zwu->zwu_zfsvfs->z_os;
	char key[20];
	dmu_tx_t *tx;

	zfs_worm_auto_key(obj, key, sizeof (key));

	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, zwu->zwu_pending, B_FALSE, key);
	if (dmu_tx_assign(tx, DMU_TX_WAIT) != 0) {
		dmu_tx_abort(tx);
		return;
	}
	(void) zap_remove(os, zwu->zwu_pending, key, tx);
	dmu_tx_commit(tx);
}

/*
 * Make a note of a file that may have been changed, unless there already is
 * one that says the same.
 */
static int
zfs_worm_auto_note(zfs_worm_auto_t *zwu, uint64_t obj)
{
	zfsvfs_t *zfsvfs = zwu->zwu_zfsvfs;
	zfs_worm_note_t new, old;
	int error;

	if (zfs_worm_auto_look(zfsvfs, obj, &new) != 0)
		return (0);

	error = zfs_worm_auto_lookup(zwu, obj, &old);
	if (error == 0 && zfs_worm_note_same(&new, &old))
		return (0);
	if (error != 0 && error != ENOENT)
		return (error);

	new.zwn_clock = dsl_worm_clock(dmu_objset_ds(zfsvfs->z_os));
	zwu->zwu_noted = B_TRUE;

	return (zfs_worm_auto_store(zwu, obj, &new));
}

/*
 * The txg up to which there are notes.
 */
static uint64_t
zfs_worm_auto_scan_txg(zfsvfs_t *zfsvfs)
{
	uint64_t scan[2];

	if (zfsvfs->z_worm_scan_txg == 0 &&
	    zap_lookup(zfsvfs->z_os, MASTER_NODE_OBJ, ZFS_WORM_SCAN,
	    sizeof (scan[0]), ARRAY_SIZE(scan), scan) == 0 &&
	    scan[0] == spa_guid(dmu_objset_spa(zfsvfs->z_os)))
		zfsvfs->z_worm_scan_txg = scan[1];

	return (zfsvfs->z_worm_scan_txg);
}

/*
 * Remember up to where there are notes.  When there was nothing to note this
 * is not stored, or an idle filesystem would be written to forever.
 */
static int
zfs_worm_auto_scan_done(zfs_worm_auto_t *zwu, uint64_t txg)
{
	zfsvfs_t *zfsvfs = zwu->zwu_zfsvfs;
	objset_t *os = zfsvfs->z_os;
	uint64_t scan[2] = { spa_guid(dmu_objset_spa(os)), txg };
	dmu_tx_t *tx;
	int error;

	zfsvfs->z_worm_scan_txg = txg;
	if (!zwu->zwu_noted)
		return (0);

	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, MASTER_NODE_OBJ, B_TRUE, ZFS_WORM_SCAN);
	error = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (error != 0) {
		dmu_tx_abort(tx);
		return (error);
	}
	error = zap_update(os, MASTER_NODE_OBJ, ZFS_WORM_SCAN,
	    sizeof (scan[0]), ARRAY_SIZE(scan), scan, tx);
	dmu_tx_commit(tx);

	return (error);
}

/*
 * Make notes of everything that was changed since the last pass.
 */
static int
zfs_worm_auto_scan(zfs_worm_auto_t *zwu)
{
	zfsvfs_t *zfsvfs = zwu->zwu_zfsvfs;
	uint64_t obj = 0, from = 0, to = 0;
	boolean_t done = B_FALSE;
	int error = 0;

	while (error == 0 && !done) {
		if ((error = zfs_worm_auto_enter(zwu)) != 0)
			return (error);

		if (to == 0) {
			/*
			 * Of what is on disk now nothing is missed.  The rest
			 * is for the next pass.
			 */
			to = spa_last_synced_txg(dmu_objset_spa(zfsvfs->z_os));
			from = zfs_worm_auto_scan_txg(zfsvfs);
		}

		for (int i = 0; error == 0 && i < ZFS_WORM_SCAN_BATCH; i++) {
			error = dmu_object_next(zfsvfs->z_os, &obj, B_FALSE,
			    from);
			if (error == 0)
				error = zfs_worm_auto_note(zwu, obj);
			else if (error == ESRCH)
				done = B_TRUE;
		}
		if (done)
			error = zfs_worm_auto_scan_done(zwu, to);

		zfs_worm_auto_exit(zwu);
	}

	return (error);
}

/*
 * Collect some files whose time has come.  Returns how many there are.
 */
static uint_t
zfs_worm_auto_due(zfs_worm_auto_t *zwu, uint64_t *cookie, uint64_t *objs)
{
	objset_t *os = zwu->zwu_zfsvfs->z_os;
	uint64_t clock = dsl_worm_clock(dmu_objset_ds(os));
	zap_attribute_t *za = zap_attribute_alloc();
	zfs_worm_note_t zwn;
	zap_cursor_t zc;
	uint64_t obj;
	uint_t count = 0;

	for (zap_cursor_init_serialized(&zc, os, zwu->zwu_pending, *cookie);
	    count < ZFS_WORM_DUE_BATCH && zap_cursor_retrieve(&zc, za) == 0;
	    zap_cursor_advance(&zc)) {
		obj = zfs_strtonum(za->za_name, NULL);
		if (zfs_worm_auto_lookup(zwu, obj, &zwn) == 0 &&
		    zwn.zwn_clock <= clock &&
		    clock - zwn.zwn_clock >= zwu->zwu_period)
			objs[count++] = obj;
	}
	*cookie = zap_cursor_serialize(&zc);
	zap_cursor_fini(&zc);
	zap_attribute_free(za);

	return (count);
}

/*
 * Commit a file, and drop the note unless it makes sense to try again.  If the
 * file cannot be committed as it is, a change of it leads to a new note.
 */
static int
zfs_worm_auto_commit(zfs_worm_auto_t *zwu, uint64_t obj)
{
	zfsvfs_t *zfsvfs = zwu->zwu_zfsvfs;
	zfs_worm_note_t zwn;
	znode_t *zp;
	int error;

	if ((error = zfs_worm_auto_enter(zwu)) != 0)
		return (error);
	if ((error = zfs_worm_auto_lookup(zwu, obj, &zwn)) != 0) {
		zfs_worm_auto_exit(zwu);
		return (0);
	}
	error = zfs_zget(zfsvfs, obj, &zp);
	zfs_worm_auto_exit(zwu);

	if (error == 0) {
		error = zfs_worm_autocommit_file(zp, &zwn);
		zrele(zp);
	}

	switch (error) {
	case EBUSY:
	case EIO:
	case EDQUOT:
	case ENOSPC:
	case EROFS:
		return (0);
	default:
		break;
	}

	if ((error = zfs_worm_auto_enter(zwu)) != 0)
		return (error);
	zfs_worm_auto_drop(zwu, obj);
	zfs_worm_auto_exit(zwu);

	return (0);
}

static int
zfs_worm_auto_commit_due(zfs_worm_auto_t *zwu)
{
	uint64_t *objs;
	uint64_t cookie = 0;
	uint_t count;
	int error;

	if (zwu->zwu_pending == 0)
		return (0);

	objs = kmem_alloc(ZFS_WORM_DUE_BATCH * sizeof (uint64_t), KM_SLEEP);
	do {
		if ((error = zfs_worm_auto_enter(zwu)) != 0)
			break;
		count = zfs_worm_auto_due(zwu, &cookie, objs);
		zfs_worm_auto_exit(zwu);

		for (uint_t i = 0; error == 0 && i < count; i++)
			error = zfs_worm_auto_commit(zwu, objs[i]);
	} while (error == 0 && count == ZFS_WORM_DUE_BATCH);
	kmem_free(objs, ZFS_WORM_DUE_BATCH * sizeof (uint64_t));

	return (error);
}

/*
 * Set up a pass.  This fails if there is nothing to be done.
 */
static int
zfs_worm_auto_begin(zfs_worm_auto_t *zwu)
{
	zfsvfs_t *zfsvfs = zwu->zwu_zfsvfs;
	dsl_worm_state_t dws;
	dmu_object_info_t doi;
	int error;

	if ((error = zfs_enter(zfsvfs, FTAG)) != 0)
		return (error);

	zwu->zwu_gen = zfsvfs->z_worm_scan_gen;
	zwu->zwu_noted = B_FALSE;

	if (zfs_is_readonly(zfsvfs) || !zfsvfs->z_use_sa)
		error = SET_ERROR(EROFS);
	if (error == 0)
		error = dsl_worm_state_get(zfsvfs->z_os, &dws);
	if (error == 0 && (dws.dws_mode == ZFS_WORM_OFF ||
	    dws.dws_autocommit == 0 || dsl_worm_state_unknown(&dws) ||
	    MAX(dws.dws_retention, dws.dws_retention_min) == 0))
		error = SET_ERROR(ENOTSUP);
	if (error != 0)
		goto out;

	zwu->zwu_period = SEC2NSEC(dws.dws_autocommit);
	error = zap_lookup(zfsvfs->z_os, MASTER_NODE_OBJ, ZFS_WORM_PENDING,
	    sizeof (uint64_t), 1, &zwu->zwu_pending);
	if (error == ENOENT) {
		zwu->zwu_pending = 0;
		error = 0;
	} else if (error == 0) {
		error = dmu_object_info(zfsvfs->z_os, zwu->zwu_pending, &doi);
		if (error == 0 && doi.doi_type != DMU_OTN_ZAP_ENC_METADATA)
			error = SET_ERROR(EINVAL);
	}
out:
	zfs_exit(zfsvfs, FTAG);
	return (error);
}

static boolean_t
zfs_worm_auto_checkfunc(void *arg, zthr_t *zthr)
{
	zfs_worm_auto_t *zwu = arg;
	zfsvfs_t *zfsvfs = zwu->zwu_zfsvfs;

	(void) zthr;
	return (gethrtime() - zfsvfs->z_worm_auto_time >=
	    SEC2NSEC((hrtime_t)zfs_worm_autocommit_interval));
}

static void
zfs_worm_auto_func(void *arg, zthr_t *zthr)
{
	zfs_worm_auto_t *zwu = arg;
	fstrans_cookie_t cookie = spl_fstrans_mark();

	zwu->zwu_zthr = zthr;
	if (zfs_worm_auto_begin(zwu) == 0 && zfs_worm_auto_scan(zwu) == 0)
		(void) zfs_worm_auto_commit_due(zwu);
	zwu->zwu_zfsvfs->z_worm_auto_time = gethrtime();

	spl_fstrans_unmark(cookie);
}

/*
 * Start the thread of a mounted filesystem, if it has WORM.
 */
void
zfs_worm_auto_start(zfsvfs_t *zfsvfs)
{
	zfs_worm_auto_t *zwu;

	if (zfsvfs->z_issnap || zfsvfs->z_use_hold ||
	    !spa_writeable(dmu_objset_spa(zfsvfs->z_os)) ||
	    !dsl_dataset_feature_is_active(dmu_objset_ds(zfsvfs->z_os),
	    SPA_FEATURE_WORM))
		return;

	mutex_enter(&zfsvfs->z_lock);
	if (zfsvfs->z_worm_auto != NULL) {
		mutex_exit(&zfsvfs->z_lock);
		return;
	}

	zwu = kmem_zalloc(sizeof (*zwu), KM_SLEEP);
	zwu->zwu_zfsvfs = zfsvfs;
	zfsvfs->z_worm_auto_time = gethrtime();
	zfsvfs->z_worm_auto = zwu;
	zwu->zwu_zthr = zthr_create_timer("z_worm_auto",
	    zfs_worm_auto_checkfunc, zfs_worm_auto_func, zwu,
	    SEC2NSEC((hrtime_t)MAX(zfs_worm_autocommit_interval, 1)) / 4,
	    minclsyspri);
	mutex_exit(&zfsvfs->z_lock);
}

/*
 * Stop the thread, before the filesystem is unmounted.  It must not have a
 * reference to any file by then.
 */
void
zfs_worm_auto_stop(zfsvfs_t *zfsvfs)
{
	zfs_worm_auto_t *zwu = zfsvfs->z_worm_auto;

	if (zwu == NULL)
		return;

	zthr_cancel(zwu->zwu_zthr);
	zthr_destroy(zwu->zwu_zthr);
	zfsvfs->z_worm_auto = NULL;
	kmem_free(zwu, sizeof (*zwu));
}

ZFS_MODULE_PARAM(zfs, zfs_, worm_autocommit_interval, UINT, ZMOD_RW,
	"How often to look for WORM files to commit (in seconds)");
