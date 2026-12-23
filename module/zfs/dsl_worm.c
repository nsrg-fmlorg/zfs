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
#include <sys/dsl_dir.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_synctask.h>
#include <sys/dsl_worm.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/zfs_znode.h>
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
static uint64_t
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
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_UNTIL,
	    &dws->dws_until)) != 0 ||
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_CUNTIL,
	    &dws->dws_cuntil)) != 0 ||
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_SEQ,
	    &dws->dws_seq)) != 0 ||
	    (error = dsl_worm_state_lookup(os, ZFS_WORM_REQUIRED,
	    &dws->dws_required)) != 0)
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
static boolean_t
dsl_worm_state_retained(dsl_dataset_t *ds, const dsl_worm_state_t *dws)
{
	uint64_t clock = dsl_worm_clock(ds);

	return (dws->dws_cuntil > clock ||
	    (dws->dws_mode != ZFS_WORM_OFF && dws->dws_until > clock));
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
		if (odws.dws_seq == dws.dws_seq &&
		    !dsl_worm_state_unknown(&dws))
			return (0);
	}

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
	    (dws.dws_seq != sdws.dws_seq && dsl_worm_state_retained(ds, &dws)))
		return (SET_ERROR(ZFS_ERR_WORM_RETAINED));

	return (0);
}

typedef struct dsl_worm_until_arg {
	uint64_t	dwua_until;
} dsl_worm_until_arg_t;

static void
dsl_worm_compliance_until_sync(void *arg, dmu_tx_t *tx)
{
	dsl_worm_until_arg_t *dwua = arg;
	objset_t *mos = dmu_tx_pool(tx)->dp_meta_objset;
	uint64_t until;
	int error;

	error = zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_WORM_CUNTIL, sizeof (until), 1, &until);
	if (error == ENOENT || (error == 0 && until < dwua->dwua_until)) {
		VERIFY0(zap_update(mos, DMU_POOL_DIRECTORY_OBJECT,
		    DMU_POOL_WORM_CUNTIL, sizeof (until), 1,
		    &dwua->dwua_until, tx));
	}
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

ZFS_MODULE_PARAM(zfs, zfs_, worm_clock_flush_secs, UINT, ZMOD_RW,
	"How often to store the WORM clock of a pool (in seconds)");
