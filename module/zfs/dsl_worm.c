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
#include <sys/dmu_send.h>
#include <sys/dmu_tx.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_synctask.h>
#include <sys/dsl_worm.h>
#include <sys/sa.h>
#include <sys/sa_impl.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_sa.h>
#include <zfs_prop.h>

/*
 * The WORM clock
 * --------------
 *
 * Whether a retention period has passed is not decided by the system clock,
 * because whoever may set that clock could end every retention at will.  The
 * pool keeps a clock of its own instead: a number of nanoseconds that advances
 * with gethrtime() while the pool is imported, and stands still while it is
 * not.  Nothing sets it, and nothing compares it with the system clock.
 *
 * It is stored in the MOS every now and then, and when the pool is exported.
 * After a crash it resumes from the last stored value, so it can lose some
 * time but never gain any.  That is the safe direction, as a slow clock only
 * makes files be retained for longer.  For the same reason, a stored value
 * that cannot be read counts as zero.
 *
 * Every dataset has a clock too, which starts at zero when WORM is enabled on
 * it, and which is what its retention is measured with.  It is not stored as
 * such.  The dsl_dir holds by how much it is behind the clock of the pool:
 *
 *	clock of the dataset = clock of the pool - delta
 *
 * so it advances whether or not the dataset is mounted, or its key loaded.
 * The delta is negative for a dataset that was received from a pool with an
 * older clock.  Raising the delta is always safe, and it is never lowered.
 * Being in the dsl_dir, it is not affected by a rollback, nor by receiving a
 * new head.
 *
 * spa_worm_clock() and dsl_worm_clock() are the only places where these are
 * read.
 */

/*
 * How often to store the clock (in seconds), which is the most it can lose in
 * a crash.
 */
static uint_t zfs_worm_clock_flush_secs = 10 * 60;

/*
 * The value stays within INT64_MAX, about 292 years, so that the difference
 * of two clocks fits a signed number.  spa_worm_clock_load() has checked the
 * base, so the sum cannot wrap.
 */
uint64_t
spa_worm_clock(spa_t *spa)
{
	uint64_t elapsed = gethrtime() - spa->spa_worm_clock_hrtime;

	return (MIN(spa->spa_worm_clock_base + elapsed, INT64_MAX));
}

void
spa_worm_clock_start(spa_t *spa)
{
	spa->spa_worm_clock_base = 0;
	spa->spa_worm_clock_synced = 0;
	spa->spa_worm_clock_hrtime = gethrtime();
}

void
spa_worm_clock_load(spa_t *spa)
{
	uint64_t clock = 0;
	int error;

	error = zap_lookup(spa->spa_meta_objset, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_WORM_CLOCK, sizeof (uint64_t), 1, &clock);
	if (error == 0 && clock > INT64_MAX)
		error = SET_ERROR(ERANGE);
	if (error != 0) {
		clock = 0;
		if (error != ENOENT) {
			spa_load_note(spa, "unable to load the WORM clock "
			    "[error=%d]", error);
		}
	}

	spa_worm_clock_start(spa);
	spa->spa_worm_clock_base = clock;
	spa->spa_worm_clock_synced = clock;
}

/*
 * Store the clock, if that is due or forced.  A pool on which WORM is not in
 * use has nothing to measure, and is left alone.
 */
static void
spa_worm_clock_sync(spa_t *spa, boolean_t force, dmu_tx_t *tx)
{
	uint64_t clock;

	if (!spa_feature_is_active(spa, SPA_FEATURE_WORM))
		return;

	clock = spa_worm_clock(spa);
	if (!force && clock - spa->spa_worm_clock_synced <
	    SEC2NSEC((uint64_t)zfs_worm_clock_flush_secs))
		return;

	VERIFY0(zap_update(spa_meta_objset(spa), DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_WORM_CLOCK, sizeof (uint64_t), 1, &clock, tx));
	spa->spa_worm_clock_synced = clock;
}

/*
 * Called for every txg from spa_sync(), and once more, with force, when the
 * pool is exported.
 */
void
spa_worm_clock_flush(spa_t *spa, uint64_t txg, boolean_t force)
{
	dmu_tx_t *tx;

	if (txg > spa_final_dirty_txg(spa))
		return;

	tx = dmu_tx_create_assigned(spa_get_dsl(spa), txg);
	spa_worm_clock_sync(spa, force, tx);
	dmu_tx_commit(tx);
}

static int
dsl_worm_delta_get(dsl_dir_t *dd, int64_t *delta)
{
	if (!dsl_dir_is_zapified(dd))
		return (SET_ERROR(ENOENT));

	return (zap_lookup(dd->dd_pool->dp_meta_objset, dd->dd_object,
	    DD_FIELD_WORM_CLOCK_DELTA, sizeof (*delta), 1, delta));
}

/*
 * Have the clock of the dataset be behind the clock of the pool by at least
 * delta.
 */
static void
dsl_worm_delta_raise(dsl_dir_t *dd, int64_t delta, dmu_tx_t *tx)
{
	dsl_pool_t *dp = dd->dd_pool;
	int64_t old;
	int error;

	ASSERT(dmu_tx_is_syncing(tx));

	error = dsl_worm_delta_get(dd, &old);
	if (error == 0 && old >= delta)
		return;

	/*
	 * If there is a delta that cannot be read, dsl_worm_clock() returns
	 * zero.  Leave it at that, as delta may be less than what it was.
	 */
	if (error != 0 && error != ENOENT)
		return;

	dsl_dir_zapify(dd, tx);
	VERIFY0(zap_update(dp->dp_meta_objset, dd->dd_object,
	    DD_FIELD_WORM_CLOCK_DELTA, sizeof (delta), 1, &delta, tx));

	/*
	 * Store the clock of the pool along with what is derived from it, or
	 * after a crash the dataset would wait for the pool to catch up.
	 */
	spa_worm_clock_sync(dp->dp_spa, B_TRUE, tx);
}

/*
 * The time on the clock of the dataset.  Without a valid delta it is zero,
 * which makes everything be retained for its whole period.
 */
uint64_t
dsl_worm_clock(dsl_dataset_t *ds)
{
	uint64_t clock = spa_worm_clock(ds->ds_dir->dd_pool->dp_spa);
	int64_t delta;

	if (dsl_worm_delta_get(ds->ds_dir, &delta) != 0)
		return (0);

	if (delta >= 0)
		return (clock > (uint64_t)delta ? clock - delta : 0);

	/* The clock is at most INT64_MAX, so the sum cannot wrap. */
	return (MIN(clock + -(uint64_t)delta, INT64_MAX));
}

/*
 * Enable the feature on the dataset, and start its clock unless it has one.
 */
void
dsl_worm_enable_sync(dsl_dataset_t *ds, dmu_tx_t *tx)
{
	spa_t *spa = ds->ds_dir->dd_pool->dp_spa;
	int64_t delta;

	if (!dsl_dataset_feature_is_active(ds, SPA_FEATURE_WORM)) {
		dsl_dataset_activate_feature(ds->ds_object, SPA_FEATURE_WORM,
		    (void *)B_TRUE, tx);
		ds->ds_feature[SPA_FEATURE_WORM] = (void *)B_TRUE;
	}

	if (dsl_worm_delta_get(ds->ds_dir, &delta) == ENOENT)
		dsl_worm_delta_raise(ds->ds_dir, spa_worm_clock(spa), tx);
}

static int
dsl_worm_enable_check(void *arg, dmu_tx_t *tx)
{
	const char *dsname = arg;
	dsl_pool_t *dp = dmu_tx_pool(tx);
	dsl_dataset_t *ds;
	int error;

	if (!spa_feature_is_enabled(dp->dp_spa, SPA_FEATURE_WORM))
		return (SET_ERROR(ENOTSUP));

	error = dsl_dataset_hold(dp, dsname, FTAG, &ds);
	if (error != 0)
		return (error);
	if (ds->ds_is_snapshot)
		error = SET_ERROR(EINVAL);
	dsl_dataset_rele(ds, FTAG);

	return (error);
}

static void
dsl_worm_enable_sync_task(void *arg, dmu_tx_t *tx)
{
	const char *dsname = arg;
	dsl_dataset_t *ds;

	VERIFY0(dsl_dataset_hold(dmu_tx_pool(tx), dsname, FTAG, &ds));
	dsl_worm_enable_sync(ds, tx);
	dsl_dataset_rele(ds, FTAG);
}

int
dsl_worm_enable(const char *dsname)
{
	return (dsl_sync_task(dsname, dsl_worm_enable_check,
	    dsl_worm_enable_sync_task, (void *)(uintptr_t)dsname, 2,
	    ZFS_SPACE_CHECK_RESERVED));
}

/*
 * A clone has the files of its origin, so it must not have a faster clock.
 */
void
dsl_worm_clone_sync(dsl_dir_t *dd, dsl_dataset_t *origin, dmu_tx_t *tx)
{
	int64_t delta;

	if (dsl_dataset_feature_is_active(origin, SPA_FEATURE_WORM) &&
	    dsl_worm_delta_get(origin->ds_dir, &delta) == 0)
		dsl_worm_delta_raise(dd, delta, tx);
}

boolean_t
dsl_worm_prop_valid(zfs_prop_t prop, uint64_t val)
{
	if (prop == ZFS_PROP_WORM)
		return (val <= ZFS_WORM_COMPLIANCE);

	return (val <= ZFS_WORM_RETENTION_MAX);
}

static int
dsl_worm_state_lookup(objset_t *os, const char *name, uint64_t *val)
{
	int error;

	error = zap_lookup(os, MASTER_NODE_OBJ, name, sizeof (*val), 1, val);
	if (error == ENOENT) {
		*val = 0;
		error = 0;
	}

	return (error);
}

/*
 * An object that is named in the master node, or zero if there is none yet.
 * Check what it is, as it may come from a stream.
 */
static int
dsl_worm_state_obj(objset_t *os, const char *name, uint64_t *obj)
{
	dmu_object_info_t doi;
	int error;

	error = dsl_worm_state_lookup(os, name, obj);
	if (error != 0 || *obj == 0)
		return (error);

	error = dmu_object_info(os, *obj, &doi);
	if (error == 0 && doi.doi_type != DMU_OTN_ZAP_METADATA)
		error = SET_ERROR(EINVAL);

	return (error);
}

int
dsl_worm_files_obj(objset_t *os, uint64_t *files)
{
	return (dsl_worm_state_obj(os, ZFS_WORM_FILES, files));
}

/*
 * Read the WORM state of a filesystem.  It may come from a stream, so do not
 * take the values for granted: whatever is out of range is replaced by the
 * strictest value, and so is everything if there is something in use that this
 * implementation does not know.
 */
int
dsl_worm_state_get(objset_t *os, dsl_worm_state_t *dws)
{
	int error;

	if ((error = zfs_get_zplprop(os, ZFS_PROP_WORM,
	    &dws->dws_mode)) != 0 ||
	    (error = zfs_get_zplprop(os, ZFS_PROP_WORMRETENTION,
	    &dws->dws_retention)) != 0 ||
	    (error = zfs_get_zplprop(os, ZFS_PROP_WORMRETENTIONMIN,
	    &dws->dws_retention_min)) != 0 ||
	    (error = zfs_get_zplprop(os, ZFS_PROP_WORMRETENTIONMAX,
	    &dws->dws_retention_max)) != 0 ||
	    (error = zfs_get_zplprop(os, ZFS_PROP_WORMAUTOCOMMIT,
	    &dws->dws_autocommit)) != 0 ||
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_UNTIL,
	    &dws->dws_until)) != 0 ||
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_CUNTIL,
	    &dws->dws_cuntil)) != 0 ||
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_SEQ,
	    &dws->dws_seq)) != 0 ||
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_REQUIRED,
	    &dws->dws_required)) != 0 ||
	    (error = dsl_worm_state_obj(os, ZFS_WORM_HOLD,
	    &dws->dws_hold)) != 0 ||
	    (error = dsl_worm_state_obj(os, ZFS_WORM_EVENT,
	    &dws->dws_event)) != 0 ||
	    (error = dsl_worm_state_obj(os, ZFS_WORM_APPENDS,
	    &dws->dws_append)) != 0)
		return (error);

	dws->dws_nholds = 0;
	if (dws->dws_hold != 0 &&
	    (error = zap_count(os, dws->dws_hold, &dws->dws_nholds)) != 0)
		return (error);
	dws->dws_nevents = 0;
	if (dws->dws_event != 0 &&
	    (error = zap_count(os, dws->dws_event, &dws->dws_nevents)) != 0)
		return (error);
	dws->dws_nappends = 0;
	if (dws->dws_append != 0 &&
	    (error = zap_count(os, dws->dws_append, &dws->dws_nappends)) != 0)
		return (error);

	if (dsl_worm_state_unknown(dws)) {
		dws->dws_mode = ZFS_WORM_COMPLIANCE;
		dws->dws_until = UINT64_MAX;
		dws->dws_cuntil = UINT64_MAX;
	}

	dws->dws_mode = MIN(dws->dws_mode, ZFS_WORM_COMPLIANCE);
	dws->dws_retention = MIN(dws->dws_retention, ZFS_WORM_RETENTION_MAX);
	dws->dws_retention_min = MIN(dws->dws_retention_min,
	    ZFS_WORM_RETENTION_MAX);
	dws->dws_retention_max = MIN(dws->dws_retention_max,
	    ZFS_WORM_RETENTION_MAX);
	dws->dws_autocommit = MIN(dws->dws_autocommit, ZFS_WORM_RETENTION_MAX);

	return (0);
}

/*
 * The same for a dataset, which need not be mounted, nor have its key loaded.
 * Where WORM was never enabled the state is all zeroes.
 */
static int
dsl_worm_ds_state_get(dsl_dataset_t *ds, dsl_worm_state_t *dws)
{
	objset_t *os;
	int error;

	memset(dws, 0, sizeof (*dws));
	if (!dsl_dataset_feature_is_active(ds, SPA_FEATURE_WORM))
		return (0);

	error = dmu_objset_from_ds(ds, &os);
	if (error != 0)
		return (error);
	if (dmu_objset_type(os) != DMU_OST_ZFS)
		return (0);

	return (dsl_worm_state_get(os, dws));
}

/*
 * Whether there may be files that have to be kept.  Those of an enterprise
 * filesystem do not stand in the way of the dataset any more once the mode has
 * been turned off, but what was committed under compliance always does.
 */
boolean_t
dsl_worm_state_retained(dsl_dataset_t *ds, const dsl_worm_state_t *dws)
{
	uint64_t clock = dsl_worm_clock(ds);

	return (dws->dws_cuntil > clock ||
	    (dws->dws_mode != ZFS_WORM_OFF &&
	    (dws->dws_until > clock || dws->dws_nholds != 0 ||
	    dws->dws_nevents != 0)));
}

/*
 * Whether ds may have something to be kept that is not in its latest snapshot.
 * What was appended to files is not counted by dws_seq, so where there are such
 * files any change counts.
 */
static boolean_t
dsl_worm_changed(dsl_dataset_t *ds, const dsl_worm_state_t *dws,
    const dsl_worm_state_t *sdws)
{
	return (dws->dws_seq != sdws->dws_seq || (dws->dws_nappends != 0 &&
	    dsl_dataset_modified_since_snap(ds, ds->ds_prev)));
}

/*
 * Check whether a head dataset can be destroyed.  Its snapshots always can, as
 * the head has every file of theirs that has to be kept.  For the same reason
 * a clone can be destroyed in which nothing was committed since it was
 * created.  What is left of an incomplete receive was never in use.
 */
int
dsl_worm_destroy_check(dsl_dataset_t *ds)
{
	dsl_worm_state_t dws, odws;
	int error;

	if (DS_IS_INCONSISTENT(ds))
		return (0);

	error = dsl_worm_ds_state_get(ds, &dws);
	if (error != 0 || !dsl_worm_state_retained(ds, &dws))
		return (error);

	if (dsl_dir_is_clone(ds->ds_dir)) {
		error = dsl_worm_ds_state_get(ds->ds_prev, &odws);
		if (error != 0)
			return (error);
		if (!dsl_worm_changed(ds, &dws, &odws) &&
		    !dsl_worm_state_unknown(&dws))
			return (0);
	}
	dsl_worm_refused(ds, 0, DSL_WORM_REFUSED_DESTROY);

	return (SET_ERROR(ZFS_ERR_WORM_RETAINED));
}

/*
 * Check whether a dataset can be reverted to its latest snapshot, which it
 * cannot if that would lose files that have to be kept, or the compliance mode.
 */
int
dsl_worm_rollback_check(dsl_dataset_t *ds)
{
	dsl_worm_state_t dws, sdws;
	int error;

	if ((error = dsl_worm_ds_state_get(ds, &dws)) != 0 ||
	    (error = dsl_worm_ds_state_get(ds->ds_prev, &sdws)) != 0)
		return (error);

	if ((dws.dws_mode == ZFS_WORM_COMPLIANCE &&
	    sdws.dws_mode != ZFS_WORM_COMPLIANCE) ||
	    (dsl_worm_changed(ds, &dws, &sdws) &&
	    dsl_worm_state_retained(ds, &dws))) {
		dsl_worm_refused(ds, 0, DSL_WORM_REFUSED_ROLLBACK);
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));
	}

	return (0);
}

typedef struct dsl_worm_until_arg {
	uint64_t	dwua_until;
} dsl_worm_until_arg_t;

static void
dsl_worm_until_raise(dsl_pool_t *dp, uint64_t until, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t old;
	int error;

	error = zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_WORM_CUNTIL, sizeof (old), 1, &old);
	if (error == ENOENT || (error == 0 && old < until)) {
		VERIFY0(zap_update(mos, DMU_POOL_DIRECTORY_OBJECT,
		    DMU_POOL_WORM_CUNTIL, sizeof (until), 1, &until, tx));
	}
}

static void
dsl_worm_compliance_until_sync(void *arg, dmu_tx_t *tx)
{
	dsl_worm_until_arg_t *dwua = arg;

	dsl_worm_until_raise(dmu_tx_pool(tx), dwua->dwua_until, tx);
	kmem_free(dwua, sizeof (*dwua));
}

/*
 * Note in the MOS, on the clock of the pool, until when something is retained
 * in compliance mode anywhere.  That is for when the pool is being imported,
 * and the datasets cannot be looked at yet.
 */
void
dsl_worm_compliance_until(dsl_dataset_t *ds, uint64_t expiry, dmu_tx_t *tx)
{
	dsl_worm_until_arg_t *dwua = kmem_alloc(sizeof (*dwua), KM_SLEEP);
	int64_t delta;

	/*
	 * Neither sum can wrap: the magnitude of delta is at most INT64_MAX,
	 * and so is expiry in the second one.
	 */
	if (expiry > INT64_MAX || dsl_worm_delta_get(ds->ds_dir, &delta) != 0)
		dwua->dwua_until = UINT64_MAX;
	else if (delta >= 0)
		dwua->dwua_until = expiry + delta;
	else
		dwua->dwua_until = expiry - MIN(expiry, -(uint64_t)delta);

	dsl_sync_task_nowait(ds->ds_dir->dd_pool,
	    dsl_worm_compliance_until_sync, dwua, tx);
}

/*
 * Rewinding to a checkpoint would lose what was committed since.
 */
int
dsl_worm_checkpoint_rewind_check(spa_t *spa)
{
	objset_t *mos = spa->spa_meta_objset;
	uint64_t clock = 0, until;
	int error;

	error = zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_WORM_CUNTIL, sizeof (until), 1, &until);
	if (error == ENOENT)
		return (0);
	if (error != 0)
		return (error);

	/* Without a clock it is as if no time had passed. */
	(void) zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_WORM_CLOCK, sizeof (clock), 1, &clock);
	if (clock > INT64_MAX || until > clock)
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));

	return (0);
}

/*
 * Sending and receiving
 * ---------------------
 *
 * The files in a stream say when they expire on the clock of the sender.  That
 * is not changed, or incremental streams would not match any more.  What the
 * receiver does is to have the clock of its dataset show no more than the
 * clock of the sender did when the stream was made.  From there it advances
 * with the clock of the receiving pool, so whatever time is left stays left,
 * over any number of pools.
 *
 * An incremental stream must not change or remove the files that are retained
 * on the receiving side, no matter whether the sender thinks that they have
 * expired.  Which ones these are is told by the snapshot the stream is based
 * on, not by the stream.  When it is raw the files themselves cannot be looked
 * at, but WORM_FILES can.
 *
 * Holds are not compared.  They follow the sender, as releasing one takes no
 * more than receiving a stream does.  The same goes for the event that a file
 * is waiting for, except that the period that begins with it has to end no
 * earlier than the minimum period after the commit.
 *
 * Files that can be appended to are an exception, as they do change.  Whatever
 * the stream writes to them is let through at first, except that a raw one must
 * not write before the last block that was there.  Then, once everything has
 * been received, what was there before is compared.  For a raw stream that is
 * not possible, so the end of what the last block had is up to the sender.
 *
 * Attributes like the owner, which are in the same record as the expiry, are
 * not compared.
 */
typedef struct dsl_worm_touched {
	list_node_t	dwt_node;
	uint64_t	dwt_object;
	uint64_t	dwt_offset;	/* nothing was written before this */
} dsl_worm_touched_t;

int
dsl_worm_send_info(dsl_dataset_t *ds, uint64_t *clock, uint64_t *required)
{
	dsl_worm_state_t dws;
	int error;

	error = dsl_worm_ds_state_get(ds, &dws);
	if (error != 0)
		return (error);

	*clock = dsl_worm_clock(ds);
	*required = dws.dws_required;

	return (0);
}

/*
 * Check what the stream says about itself.
 */
int
dsl_worm_recv_info(nvlist_t *nvl, uint64_t *clock)
{
	uint64_t required;

	if (nvl == NULL ||
	    nvlist_lookup_uint64(nvl, BEGINNV_WORM_CLOCK, clock) != 0 ||
	    nvlist_lookup_uint64(nvl, BEGINNV_WORM_REQUIRED, &required) != 0 ||
	    *clock > INT64_MAX)
		return (SET_ERROR(EINVAL));
	if ((required & ~DSL_WORM_REQUIRED_KNOWN) != 0)
		return (SET_ERROR(ENOTSUP));

	return (0);
}

/*
 * Check whether a filesystem can be replaced by something unrelated.
 */
int
dsl_worm_replace_check(dsl_dataset_t *ds)
{
	dsl_worm_state_t dws;
	int error;

	error = dsl_worm_ds_state_get(ds, &dws);
	if (error == 0 && (dws.dws_mode == ZFS_WORM_COMPLIANCE ||
	    dsl_worm_state_retained(ds, &dws)))
		error = SET_ERROR(ZFS_ERR_WORM_RETAINED);

	return (error);
}

/*
 * Prepare for receiving into ds, a new clone of what is to be protected.  Its
 * origin is held along with it.
 */
int
dsl_worm_recv_open(dsl_dataset_t *ds, dsl_worm_recv_t *dwr)
{
	dsl_dataset_t *base = ds->ds_prev;
	dsl_worm_state_t dws;
	int error;

	if (!dsl_dataset_feature_is_active(base, SPA_FEATURE_WORM))
		return (0);

	if ((error = dsl_worm_ds_state_get(base, &dws)) != 0 ||
	    (error = dmu_objset_from_ds(base, &dwr->dwr_os)) != 0)
		return (error);
	if (dsl_worm_state_unknown(&dws))
		return (SET_ERROR(ENOTSUP));

	/* This does not advance, which can only refuse more than needed. */
	dwr->dwr_clock = dsl_worm_clock(base);
	dwr->dwr_event = dws.dws_event;
	dwr->dwr_append = dws.dws_append;
	list_create(&dwr->dwr_touched, sizeof (dsl_worm_touched_t),
	    offsetof(dsl_worm_touched_t, dwt_node));
	dwr->dwr_min = dws.dws_retention_min;

	return (dsl_worm_files_obj(dwr->dwr_os, &dwr->dwr_files));
}

boolean_t
dsl_worm_recv_retained(dsl_worm_recv_t *dwr, uint64_t object)
{
	uint64_t expiry;
	int error;

	if (dwr->dwr_files == 0)
		return (B_FALSE);

	if (object == 0 || object != dwr->dwr_last_obj) {
		error = zap_lookup_int_key(dwr->dwr_os, dwr->dwr_files, object,
		    &expiry);
		dwr->dwr_last_obj = object;
		dwr->dwr_last_retained = error != ENOENT &&
		    (error != 0 || expiry > dwr->dwr_clock);
	}

	return (dwr->dwr_last_retained);
}

void
dsl_worm_recv_close(dsl_worm_recv_t *dwr)
{
	dsl_worm_touched_t *dwt;

	if (dwr->dwr_os == NULL)
		return;

	while ((dwt = list_remove_head(&dwr->dwr_touched)) != NULL)
		kmem_free(dwt, sizeof (*dwt));
	list_destroy(&dwr->dwr_touched);
	dwr->dwr_os = NULL;
}

/*
 * Whether the file could be appended to in the snapshot.
 */
static int
dsl_worm_recv_appendable(const dsl_worm_recv_t *dwr, uint64_t object)
{
	uint64_t since;
	int error;

	if (dwr->dwr_append == 0)
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));

	error = zap_lookup_int_key(dwr->dwr_os, dwr->dwr_append, object,
	    &since);

	return (error == ENOENT ? SET_ERROR(ZFS_ERR_WORM_RETAINED) : error);
}

/*
 * Check whether the stream can change an object from offset on.  Records come
 * in the order of the objects, so what was touched last is most likely the one.
 */
int
dsl_worm_recv_write_check(dsl_worm_recv_t *dwr, uint64_t object,
    uint64_t offset)
{
	dsl_worm_touched_t *dwt;
	dmu_object_info_t doi;
	int error;

	if (!dsl_worm_recv_retained(dwr, object))
		return (0);

	for (dwt = list_tail(&dwr->dwr_touched); dwt != NULL;
	    dwt = list_prev(&dwr->dwr_touched, dwt)) {
		if (dwt->dwt_object <= object)
			break;
	}
	if (dwt != NULL && dwt->dwt_object == object &&
	    dwt->dwt_offset <= offset)
		return (0);

	if ((error = dsl_worm_recv_appendable(dwr, object)) != 0 ||
	    (error = dmu_object_info(dwr->dwr_os, object, &doi)) != 0)
		return (error);
	if (dwr->dwr_raw && doi.doi_max_offset > doi.doi_data_block_size &&
	    offset < doi.doi_max_offset - doi.doi_data_block_size)
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));

	if (dwt == NULL || dwt->dwt_object != object) {
		dsl_worm_touched_t *new = kmem_alloc(sizeof (*new), KM_SLEEP);

		new->dwt_object = object;
		list_insert_after(&dwr->dwr_touched, dwt, new);
		dwt = new;
	}
	dwt->dwt_offset = offset;

	return (0);
}

/*
 * The size of a file, for which there need not be a znode.  All layouts begin
 * with the same attributes, see zpl_get_file_info().
 */
static int
dsl_worm_file_size(objset_t *os, uint64_t object, uint64_t *size)
{
	const sa_hdr_phys_t *sap;
	sa_hdr_phys_t sa;
	dmu_object_info_t doi;
	dmu_buf_t *db;
	int error, hdrsize;

	error = dmu_bonus_hold(os, object, FTAG, &db);
	if (error != 0)
		return (error);

	dmu_object_info_from_db(db, &doi);
	sap = db->db_data;
	error = SET_ERROR(EINVAL);
	if (doi.doi_bonus_type != DMU_OT_SA ||
	    doi.doi_bonus_size < sizeof (sa) + SA_SIZE_OFFSET + sizeof (*size))
		goto out;

	sa = *sap;
	if (sa.sa_magic == BSWAP_32(SA_MAGIC))
		sa.sa_layout_info = BSWAP_16(sa.sa_layout_info);
	else if (sa.sa_magic != SA_MAGIC)
		goto out;
	hdrsize = sa_hdrsize(&sa);
	if (hdrsize < sizeof (sa) ||
	    doi.doi_bonus_size < hdrsize + SA_SIZE_OFFSET + sizeof (*size))
		goto out;

	memcpy(size, (const char *)sap + hdrsize + SA_SIZE_OFFSET,
	    sizeof (*size));
	if (sa.sa_magic != SA_MAGIC)
		*size = BSWAP_64(*size);
	error = 0;
out:
	dmu_buf_rele(db, FTAG);
	return (error);
}

/*
 * Check that a file still begins with what was there from offset on.
 */
static int
dsl_worm_recv_compare(const dsl_worm_recv_t *dwr, objset_t *os,
    uint64_t object, uint64_t offset)
{
	uint64_t size, newsize, len;
	char *old, *new;
	int error;

	if ((error = dsl_worm_file_size(dwr->dwr_os, object, &size)) != 0 ||
	    (error = dsl_worm_file_size(os, object, &newsize)) != 0)
		return (error);
	if (newsize < size)
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));

	old = vmem_alloc(SPA_OLD_MAXBLOCKSIZE, KM_SLEEP);
	new = vmem_alloc(SPA_OLD_MAXBLOCKSIZE, KM_SLEEP);
	for (; error == 0 && offset < size; offset += len) {
		len = MIN(size - offset, SPA_OLD_MAXBLOCKSIZE);
		error = dmu_read(dwr->dwr_os, object, offset, len, old,
		    DMU_READ_PREFETCH);
		if (error == 0) {
			error = dmu_read(os, object, offset, len, new,
			    DMU_READ_PREFETCH);
		}
		if (error == 0 && memcmp(old, new, len) != 0)
			error = SET_ERROR(ZFS_ERR_WORM_RETAINED);
	}
	vmem_free(new, SPA_OLD_MAXBLOCKSIZE);
	vmem_free(old, SPA_OLD_MAXBLOCKSIZE);

	return (error);
}

/*
 * Compare what the stream has written to.  If it was resumed, that is only
 * known for the last part of it, so compare every file that can be appended to.
 */
static int
dsl_worm_recv_compare_all(dsl_worm_recv_t *dwr, objset_t *os)
{
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t object;
	int error = 0;

	if (!dwr->dwr_resumed) {
		for (dsl_worm_touched_t *dwt = list_head(&dwr->dwr_touched);
		    error == 0 && dwt != NULL;
		    dwt = list_next(&dwr->dwr_touched, dwt)) {
			error = dsl_worm_recv_compare(dwr, os, dwt->dwt_object,
			    dwt->dwt_offset);
		}
		return (error);
	}

	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, dwr->dwr_os, dwr->dwr_append);
	    (error = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		object = zfs_strtonum(za->za_name, NULL);
		if (!dsl_worm_recv_retained(dwr, object))
			continue;
		error = dsl_worm_recv_compare(dwr, os, object, 0);
		if (error != 0)
			break;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);

	return (error == ENOENT ? 0 : error);
}

/*
 * The snapshot is not owned by anybody, so its key is not there for reading its
 * files unless that is asked for.
 */
static int
dsl_worm_recv_verify_appended(dsl_worm_recv_t *dwr, objset_t *os)
{
	dsl_dataset_t *base = dmu_objset_ds(dwr->dwr_os);
	dsl_pool_t *dp = dmu_objset_pool(dwr->dwr_os);
	spa_t *spa = dp->dp_spa;
	int error;

	if (dwr->dwr_append == 0 || dwr->dwr_raw)
		return (0);
	if (!dwr->dwr_resumed && list_is_empty(&dwr->dwr_touched))
		return (0);

	if (!dwr->dwr_os->os_encrypted)
		return (dsl_worm_recv_compare_all(dwr, os));

	dsl_pool_config_enter(dp, FTAG);
	error = spa_keystore_create_mapping(spa, base, FTAG, NULL);
	dsl_pool_config_exit(dp, FTAG);
	if (error != 0)
		return (error);
	error = dsl_worm_recv_compare_all(dwr, os);
	(void) spa_keystore_remove_mapping(spa, base->ds_object, FTAG);

	return (error);
}

/*
 * Until when a file has to be retained that is until expiry now.
 */
static int
dsl_worm_recv_least(const dsl_worm_recv_t *dwr, const char *name,
    uint64_t expiry, uint64_t *least)
{
	uint64_t since;
	int error;

	*least = expiry;
	if (dwr->dwr_event == 0)
		return (0);

	error = zap_lookup(dwr->dwr_os, dwr->dwr_event, name, sizeof (since),
	    1, &since);
	if (error == 0) {
		/* The minimum is at most ZFS_WORM_RETENTION_MAX. */
		*least = MIN(since, INT64_MAX) + dwr->dwr_min * NANOSEC;
	}

	return (error == ENOENT ? 0 : error);
}

/*
 * Check that everything that was retained still is, and for no less time.
 */
int
dsl_worm_recv_verify(dsl_worm_recv_t *dwr, objset_t *os)
{
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t files, expiry, least;
	int error;

	if (dwr->dwr_files == 0 && !dsl_dataset_feature_is_active(
	    dmu_objset_ds(os), SPA_FEATURE_WORM))
		return (0);

	/*
	 * What was written by dmu_lightweight_write_by_dnode() cannot be read
	 * before it is synced.  Until then it looks as if the stream had
	 * changed nothing.
	 */
	txg_wait_synced(dmu_objset_pool(os), 0);
	if (dwr->dwr_files == 0)
		return (0);

	error = dsl_worm_files_obj(os, &files);
	if (error != 0)
		return (error);
	if (files == 0)
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));
	if ((error = dsl_worm_recv_verify_appended(dwr, os)) != 0)
		return (error);

	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, dwr->dwr_os, dwr->dwr_files);
	    (error = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		if (za->za_first_integer <= dwr->dwr_clock)
			continue;
		error = dsl_worm_recv_least(dwr, za->za_name,
		    za->za_first_integer, &least);
		if (error != 0)
			break;
		error = zap_lookup(os, files, za->za_name, sizeof (expiry), 1,
		    &expiry);
		if (error == ENOENT || (error == 0 && expiry < least))
			error = SET_ERROR(ZFS_ERR_WORM_RETAINED);
		if (error != 0)
			break;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);

	return (error == ENOENT ? 0 : error);
}

/*
 * Check whether what was received can take the place of the head.
 */
int
dsl_worm_recv_end_check(dsl_dataset_t *head, dsl_dataset_t *newds)
{
	dsl_worm_state_t dws, bdws, ndws;
	int error;

	if (!dsl_dataset_feature_is_active(head, SPA_FEATURE_WORM))
		return (0);
	if (newds->ds_prev == NULL)
		return (dsl_worm_replace_check(head));

	if ((error = dsl_worm_ds_state_get(head, &dws)) != 0 ||
	    (error = dsl_worm_ds_state_get(newds->ds_prev, &bdws)) != 0 ||
	    (error = dsl_worm_ds_state_get(newds, &ndws)) != 0)
		return (error);

	if (dws.dws_mode == ZFS_WORM_COMPLIANCE &&
	    ndws.dws_mode != ZFS_WORM_COMPLIANCE)
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));
	if (!dsl_worm_state_retained(head, &dws))
		return (0);

	/*
	 * Nothing was committed on this side since the common snapshot, and
	 * what the stream says must not be less than what is known.
	 */
	if (dws.dws_seq != bdws.dws_seq || (dws.dws_nappends != 0 &&
	    dsl_dataset_modified_since_snap(head, newds->ds_prev)) ||
	    ndws.dws_seq < dws.dws_seq ||
	    ndws.dws_until < dws.dws_until || ndws.dws_cuntil < dws.dws_cuntil)
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));

	return (0);
}

/*
 * Set the clock of ds, which is about to become what newds is.
 */
void
dsl_worm_recv_end_sync(dsl_dataset_t *ds, dsl_dataset_t *newds,
    uint64_t clock, dmu_tx_t *tx)
{
	spa_t *spa = ds->ds_dir->dd_pool->dp_spa;
	dsl_worm_state_t dws;
	int64_t delta;

	/* Both are at most INT64_MAX. */
	delta = (int64_t)spa_worm_clock(spa) - (int64_t)clock;
	dsl_worm_delta_raise(ds->ds_dir, delta, tx);

	if (dsl_worm_ds_state_get(newds, &dws) != 0)
		dws.dws_cuntil = UINT64_MAX;
	if (dws.dws_cuntil != 0)
		dsl_worm_compliance_until(ds, dws.dws_cuntil, tx);
}

/*
 * Locked snapshots
 * ----------------
 *
 * A snapshot cannot be changed anyway, so all that a lock has to do is to keep
 * it from being destroyed until some time.  That time can only be moved to
 * later.  It is measured with the clock of the pool, as this works for volumes
 * and for file systems without WORM too, which have no clock of their own.
 *
 * It is in the ZAP of the dataset of the snapshot, and there it stays when it
 * has passed, until the snapshot is destroyed.  Each lock is a reference to the
 * feature, so the pool cannot be written to by an implementation that would
 * not know about it.  Locks are not part of what is sent.
 */
typedef struct dsl_worm_lock_arg {
	nvlist_t	*dwla_snaps;
	uint64_t	dwla_period;
	nvlist_t	*dwla_errlist;
	nvlist_t	*dwla_log;
} dsl_worm_lock_arg_t;

/*
 * Until when the snapshot is locked.  This is ENOENT if it never was.
 */
int
dsl_worm_lock_get(dsl_dataset_t *ds, uint64_t *expiry)
{
	if (!dsl_dataset_is_zapified(ds))
		return (SET_ERROR(ENOENT));

	return (zap_lookup(ds->ds_dir->dd_pool->dp_meta_objset, ds->ds_object,
	    DS_FIELD_WORM_LOCK, sizeof (*expiry), 1, expiry));
}

/*
 * For how many seconds it is still locked, or ENOENT if it is not.
 */
int
dsl_worm_lock_remaining(dsl_dataset_t *ds, uint64_t *secs)
{
	uint64_t clock = spa_worm_clock(dsl_dataset_get_spa(ds));
	uint64_t expiry;
	int error;

	error = dsl_worm_lock_get(ds, &expiry);
	if (error == ENOENT || (error == 0 && expiry <= clock))
		return (SET_ERROR(ENOENT));

	if (error != 0 || expiry == UINT64_MAX)
		*secs = ZFS_WORM_FOREVER;
	else
		*secs = NSEC2SEC(expiry - clock + NANOSEC - 1);

	return (0);
}

/*
 * Check whether a snapshot can be destroyed.  If it was locked that needs a
 * record.
 */
int
dsl_worm_lock_destroy_check(dsl_dataset_t *ds)
{
	uint64_t expiry;

	if (dsl_worm_lock_get(ds, &expiry) == ENOENT)
		return (0);
	if (dsl_worm_lock_remaining(ds, &expiry) != ENOENT) {
		dsl_worm_refused(ds, 0, DSL_WORM_REFUSED_DESTROY);
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));
	}

	return (dsl_worm_log_check(dsl_dataset_get_spa(ds)));
}

/*
 * Take the lock off a snapshot that is being destroyed, or is going to be as
 * soon as nothing uses it any more.  Without nvl it is not known by whom.
 */
void
dsl_worm_lock_destroy_sync(dsl_dataset_t *ds, const nvlist_t *nvl,
    dmu_tx_t *tx)
{
	spa_t *spa = dsl_dataset_get_spa(ds);
	nvlist_t *copy;
	uint64_t expiry;

	if (dsl_worm_lock_get(ds, &expiry) != 0)
		return;

	if (nvl != NULL) {
		copy = fnvlist_dup(nvl);
	} else {
		copy = dsl_worm_log_begin("destroy");
		fnvlist_remove(copy, ZFS_WORM_LOG_UID);
		fnvlist_remove(copy, ZFS_WORM_LOG_PID);
		fnvlist_remove(copy, ZFS_WORM_LOG_COMMAND);
	}
	fnvlist_add_uint64(copy, ZFS_WORM_LOG_EXPIRY, NSEC2SEC(expiry));
	dsl_worm_log_end(ds, copy, 0, tx);

	VERIFY0(zap_remove(spa_meta_objset(spa), ds->ds_object,
	    DS_FIELD_WORM_LOCK, tx));
	spa_feature_decr(spa, SPA_FEATURE_WORM, tx);
}

/*
 * The new expiry of a lock.  This cannot wrap, see zfs_worm_commit_impl().
 */
static uint64_t
dsl_worm_lock_expiry(spa_t *spa, uint64_t period)
{
	if (period == ZFS_WORM_FOREVER)
		return (UINT64_MAX);

	return (spa_worm_clock(spa) + period * NANOSEC);
}

static int
dsl_worm_lock_check_one(const dsl_worm_lock_arg_t *dwla, const char *name,
    dmu_tx_t *tx)
{
	dsl_pool_t *dp = dmu_tx_pool(tx);
	dsl_dataset_t *ds;
	uint64_t old;
	int error;

	error = dsl_dataset_hold(dp, name, FTAG, &ds);
	if (error != 0)
		return (error);

	if (!ds->ds_is_snapshot) {
		error = SET_ERROR(EINVAL);
	} else if (DS_IS_DEFER_DESTROY(ds)) {
		error = SET_ERROR(EBUSY);
	} else {
		error = dsl_worm_lock_get(ds, &old);
		if (error == ENOENT)
			error = 0;
		else if (error == 0 && old >
		    dsl_worm_lock_expiry(dp->dp_spa, dwla->dwla_period))
			error = SET_ERROR(EPERM);
	}
	dsl_dataset_rele(ds, FTAG);

	return (error);
}

static int
dsl_worm_lock_check(void *arg, dmu_tx_t *tx)
{
	dsl_worm_lock_arg_t *dwla = arg;
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;
	nvpair_t *pair;
	int error, rv = 0;

	if (!spa_feature_is_enabled(spa, SPA_FEATURE_WORM))
		return (SET_ERROR(ENOTSUP));
	if (dwla->dwla_period == 0 || (dwla->dwla_period != ZFS_WORM_FOREVER &&
	    dwla->dwla_period > ZFS_WORM_RETENTION_MAX))
		return (SET_ERROR(ERANGE));
	if ((error = dsl_worm_log_check(spa)) != 0)
		return (error);

	/* dsl_sync_task() may call the check more than once. */
	while ((pair = nvlist_next_nvpair(dwla->dwla_errlist, NULL)) != NULL)
		fnvlist_remove_nvpair(dwla->dwla_errlist, pair);

	for (pair = nvlist_next_nvpair(dwla->dwla_snaps, NULL); pair != NULL;
	    pair = nvlist_next_nvpair(dwla->dwla_snaps, pair)) {
		error = dsl_worm_lock_check_one(dwla, nvpair_name(pair), tx);
		if (error != 0) {
			fnvlist_add_int32(dwla->dwla_errlist,
			    nvpair_name(pair), error);
			rv = error;
		}
	}

	return (rv);
}

static void
dsl_worm_lock_sync_one(const dsl_worm_lock_arg_t *dwla, const char *name,
    dmu_tx_t *tx)
{
	dsl_pool_t *dp = dmu_tx_pool(tx);
	spa_t *spa = dp->dp_spa;
	dsl_dataset_t *ds;
	nvlist_t *nvl;
	uint64_t old, expiry;

	VERIFY0(dsl_dataset_hold(dp, name, FTAG, &ds));

	if (dsl_worm_lock_get(ds, &old) == ENOENT) {
		old = 0;
		dsl_dataset_zapify(ds, tx);
		spa_feature_incr(spa, SPA_FEATURE_WORM, tx);
	}
	expiry = MAX(old, dsl_worm_lock_expiry(spa, dwla->dwla_period));
	VERIFY0(zap_update(dp->dp_meta_objset, ds->ds_object,
	    DS_FIELD_WORM_LOCK, sizeof (expiry), 1, &expiry, tx));

	/*
	 * Neither a crash nor a checkpoint can take the lock back.  The clock
	 * is stored along with it, as a lock may be the first use of it.
	 */
	spa_worm_clock_sync(spa, B_TRUE, tx);
	dsl_worm_until_raise(dp, expiry, tx);

	nvl = fnvlist_dup(dwla->dwla_log);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_PERIOD, dwla->dwla_period);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_EXPIRY, NSEC2SEC(expiry));
	dsl_worm_log_end(ds, nvl, 0, tx);

	dsl_dataset_rele(ds, FTAG);
}

static void
dsl_worm_lock_sync(void *arg, dmu_tx_t *tx)
{
	dsl_worm_lock_arg_t *dwla = arg;

	for (nvpair_t *pair = nvlist_next_nvpair(dwla->dwla_snaps, NULL);
	    pair != NULL; pair = nvlist_next_nvpair(dwla->dwla_snaps, pair))
		dsl_worm_lock_sync_one(dwla, nvpair_name(pair), tx);
}

/*
 * Lock all of the snapshots that are the keys of snaps, or none.
 */
int
dsl_worm_lock(nvlist_t *snaps, uint64_t period, nvlist_t *errlist)
{
	dsl_worm_lock_arg_t dwla = {
		.dwla_snaps = snaps,
		.dwla_period = period,
		.dwla_errlist = errlist,
	};
	nvpair_t *first = nvlist_next_nvpair(snaps, NULL);
	int error;

	if (first == NULL)
		return (0);

	dwla.dwla_log = dsl_worm_log_begin("lock");
	error = dsl_sync_task(nvpair_name(first), dsl_worm_lock_check,
	    dsl_worm_lock_sync, &dwla, 3 * fnvlist_num_pairs(snaps),
	    ZFS_SPACE_CHECK_NORMAL);
	fnvlist_free(dwla.dwla_log);

	return (error);
}

ZFS_MODULE_PARAM(zfs, zfs_, worm_clock_flush_secs, UINT, ZMOD_RW,
	"How often to store the WORM clock of a pool (in seconds)");
