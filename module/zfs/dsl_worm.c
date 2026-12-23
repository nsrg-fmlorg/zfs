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
#include <sys/dmu_tx.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_worm.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zap.h>
#include <sys/zfeature.h>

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

ZFS_MODULE_PARAM(zfs, zfs_, worm_clock_flush_secs, UINT, ZMOD_RW,
	"How often to store the WORM clock of a pool (in seconds)");
