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
#include <sys/sha2.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/zfs_context.h>
#include <sys/zfs_ratelimit.h>
#include <sys/sysevent/eventdefs.h>

/*
 * The WORM log
 * ------------
 *
 * A pool with WORM datasets has a log of everything that was done to WORM
 * files, and to what protects them: who did it, when, and to what.  There is
 * one per pool, in the MOS.  There it does not depend on the key of a dataset,
 * and is not affected when the dataset is rolled back, received or destroyed.
 *
 * A record is written in the txg of the operation it is about, so there cannot
 * be one without the other, whenever the system crashes.  What the ZIL brings
 * back after a crash had its record lost too, and gets a new one, but the ZIL
 * does not tell who it was.  Syncing context is the only writer, which is what
 * gives the records an order.
 *
 * Every record has a SHA-256 of itself and the one before it, so nothing can
 * be changed, inserted or taken out in the middle without all that follow
 * having to be made up again.  That does not help against somebody who can
 * write to the disks, unless the last hash is kept elsewhere.
 *
 * Nothing is ever taken out of the log.  When it reaches zfs_worm_log_max_bytes
 * it is full, and whatever needs a record fails until the limit is raised.
 *
 * On disk a record is a dsl_worm_log_rec_t in big endian, followed by an
 * nvlist in XDR encoding with the names in sys/fs/zfs.h, and padded to a
 * multiple of 8 bytes.  The path of a file is left out if the dataset is
 * encrypted, as the MOS is not.
 */

/*
 * This can be exceeded by what is on its way when it is reached.
 */
static uint64_t zfs_worm_log_max_bytes = 1ULL << 30;

/*
 * The bonus buffer of the log.
 */
typedef struct dsl_worm_log_phys {
	uint64_t	wlp_version;
	uint64_t	wlp_end;	/* where the next record goes */
	uint64_t	wlp_count;
	uint64_t	wlp_hash[4];	/* of the last record */
} dsl_worm_log_phys_t;

#define	DSL_WORM_LOG_VERSION	1ULL

static int
dsl_worm_log_hold(spa_t *spa, uint64_t *obj, dmu_buf_t **dbp, const void *tag)
{
	objset_t *mos = spa->spa_meta_objset;
	dmu_object_info_t doi;
	dsl_worm_log_phys_t *wlp;
	int error;

	error = zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT, DMU_POOL_WORM_LOG,
	    sizeof (*obj), 1, obj);
	if (error != 0)
		return (error);
	error = dmu_bonus_hold(mos, *obj, tag, dbp);
	if (error != 0)
		return (error);

	dmu_object_info_from_db(*dbp, &doi);
	wlp = (*dbp)->db_data;
	if (doi.doi_type != DMU_OTN_UINT8_METADATA ||
	    doi.doi_bonus_type != DMU_OTN_UINT64_METADATA ||
	    doi.doi_bonus_size < sizeof (*wlp) ||
	    wlp->wlp_version != DSL_WORM_LOG_VERSION ||
	    wlp->wlp_end > INT64_MAX) {
		dmu_buf_rele(*dbp, tag);
		return (SET_ERROR(EIO));
	}

	return (0);
}

static void
dsl_worm_log_create(spa_t *spa, dmu_tx_t *tx)
{
	objset_t *mos = spa->spa_meta_objset;
	dsl_worm_log_phys_t *wlp;
	dmu_buf_t *db;
	uint64_t obj;

	obj = dmu_object_alloc(mos, DMU_OTN_UINT8_METADATA,
	    SPA_OLD_MAXBLOCKSIZE, DMU_OTN_UINT64_METADATA, sizeof (*wlp), tx);
	VERIFY0(zap_add(mos, DMU_POOL_DIRECTORY_OBJECT, DMU_POOL_WORM_LOG,
	    sizeof (obj), 1, &obj, tx));

	VERIFY0(dmu_bonus_hold(mos, obj, FTAG, &db));
	dmu_buf_will_dirty(db, tx);
	wlp = db->db_data;
	memset(wlp, 0, sizeof (*wlp));
	wlp->wlp_version = DSL_WORM_LOG_VERSION;
	dmu_buf_rele(db, FTAG);
}

/*
 * Check whether something that needs a record can be done.
 */
int
dsl_worm_log_check(spa_t *spa)
{
	dsl_worm_log_phys_t *wlp;
	dmu_buf_t *db;
	uint64_t obj;
	int error;

	error = dsl_worm_log_hold(spa, &obj, &db, FTAG);
	if (error == ENOENT)
		return (0);
	if (error != 0)
		return (error);

	wlp = db->db_data;
	if (wlp->wlp_end >= zfs_worm_log_max_bytes)
		error = SET_ERROR(ENOSPC);
	dmu_buf_rele(db, FTAG);

	return (error);
}

/*
 * The same for something that is done to a dataset, if that has WORM.
 */
int
dsl_worm_log_ds_check(dsl_dataset_t *ds)
{
	if (!dsl_dataset_feature_is_active(ds, SPA_FEATURE_WORM))
		return (0);

	return (dsl_worm_log_check(dsl_dataset_get_spa(ds)));
}

static void
dsl_worm_log_append(objset_t *mos, uint64_t obj, dsl_worm_log_phys_t *wlp,
    nvlist_t *nvl, dmu_tx_t *tx)
{
	dsl_worm_log_rec_t *rec;
	char *packed = NULL;
	size_t len, size;
	uint8_t hash[SHA256_DIGEST_LENGTH];
	SHA2_CTX ctx;

	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_SEQ, wlp->wlp_count);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_TXG, dmu_tx_get_txg(tx));

	VERIFY0(nvlist_pack(nvl, &packed, &len, NV_ENCODE_XDR, KM_SLEEP));
	size = sizeof (*rec) + P2ROUNDUP(len, sizeof (uint64_t));
	rec = vmem_zalloc(size, KM_SLEEP);
	rec->wlr_len = BE_64((uint64_t)len);
	memcpy(rec + 1, packed, len);

	/* This covers the hash before this one, which is what makes a chain. */
	for (int i = 0; i < ARRAY_SIZE(rec->wlr_hash); i++)
		rec->wlr_hash[i] = BE_64(wlp->wlp_hash[i]);
	SHA2Init(SHA256, &ctx);
	SHA2Update(&ctx, rec, size);
	SHA2Final(hash, &ctx);
	memcpy(rec->wlr_hash, hash, sizeof (hash));

	dmu_write(mos, obj, wlp->wlp_end, size, rec, tx, DMU_READ_PREFETCH);
	for (int i = 0; i < ARRAY_SIZE(rec->wlr_hash); i++)
		wlp->wlp_hash[i] = BE_64(rec->wlr_hash[i]);
	wlp->wlp_end += size;
	wlp->wlp_count++;

	vmem_free(rec, size);
	fnvlist_pack_free(packed, len);
}

static void
dsl_worm_log_sync(void *arg, dmu_tx_t *tx)
{
	nvlist_t *nvl = arg;
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;
	dmu_buf_t *db;
	uint64_t obj;
	int error;

	error = dsl_worm_log_hold(spa, &obj, &db, FTAG);
	if (error == ENOENT) {
		dsl_worm_log_create(spa, tx);
		error = dsl_worm_log_hold(spa, &obj, &db, FTAG);
	}
	if (error == 0) {
		dmu_buf_will_dirty(db, tx);
		dsl_worm_log_append(spa->spa_meta_objset, obj, db->db_data,
		    nvl, tx);
		dmu_buf_rele(db, FTAG);
	} else {
		/* Only if it broke since dsl_worm_log_check(). */
		cmn_err(CE_WARN, "pool '%s': WORM log cannot be written, "
		    "error %d", spa_name(spa), error);
	}

	fnvlist_free(nvl);
}

/*
 * Begin a record, with who does it.  This has to be called by the thread that
 * was asked to, which for a sync task means before it is dispatched.
 */
nvlist_t *
dsl_worm_log_begin(const char *op)
{
	nvlist_t *nvl = fnvlist_alloc();

	fnvlist_add_string(nvl, ZFS_WORM_LOG_OP, op);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_UID, crgetruid(CRED()));
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_PID, getpid());
	fnvlist_add_string(nvl, ZFS_WORM_LOG_COMMAND, getcomm());
	fnvlist_add_string(nvl, ZFS_WORM_LOG_HOST, utsname()->nodename);

	return (nvl);
}

/*
 * Have the record written in the txg of tx, and free it.
 */
void
dsl_worm_log_end(dsl_dataset_t *ds, nvlist_t *nvl, int result, dmu_tx_t *tx)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];

	dsl_dataset_name(ds, name);
	fnvlist_add_string(nvl, ZFS_WORM_LOG_DATASET, name);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_GUID,
	    dsl_dataset_phys(ds)->ds_guid);
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_TIME, gethrestime_sec());
	/* What is done to a snapshot goes by the clock of the pool. */
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_CLOCK, NSEC2SEC(
	    ds->ds_is_snapshot ? spa_worm_clock(dsl_dataset_get_spa(ds)) :
	    dsl_worm_clock(ds)));
	fnvlist_add_uint64(nvl, ZFS_WORM_LOG_RESULT, result);

	if (dmu_tx_is_syncing(tx))
		dsl_worm_log_sync(nvl, tx);
	else
		dsl_sync_task_nowait(dmu_tx_pool(tx), dsl_worm_log_sync, nvl,
		    tx);
}

/*
 * Write a record from the sync func of a sync task, if the dataset has WORM.
 * This takes a copy of nvl, so the caller of the sync task has to free it, no
 * matter whether that succeeds.  A channel program does not have one.
 */
void
dsl_worm_log_ds(dsl_dataset_t *ds, const char *op, const nvlist_t *nvl,
    dmu_tx_t *tx)
{
	nvlist_t *copy;

	if (!dsl_dataset_feature_is_active(ds, SPA_FEATURE_WORM))
		return;

	if (nvl != NULL) {
		copy = fnvlist_dup(nvl);
	} else {
		copy = dsl_worm_log_begin(op);
		fnvlist_remove(copy, ZFS_WORM_LOG_UID);
		fnvlist_remove(copy, ZFS_WORM_LOG_PID);
		fnvlist_add_string(copy, ZFS_WORM_LOG_COMMAND, "zfs program");
	}
	dsl_worm_log_end(ds, copy, 0, tx);
}

/*
 * Read a part of the log, and tell where it ends.  It is up to the caller to
 * find the records in it.
 */
int
dsl_worm_log_read(spa_t *spa, uint64_t offset, uint64_t *size, void *buf,
    uint64_t *end)
{
	dmu_buf_t *db;
	uint64_t obj;
	int error;

	/* Whoever starts to read gets everything that was done before. */
	if (offset == 0)
		txg_wait_synced(spa_get_dsl(spa), 0);

	error = dsl_worm_log_hold(spa, &obj, &db, FTAG);
	if (error == ENOENT) {
		*end = 0;
		*size = 0;
		return (offset == 0 ? 0 : SET_ERROR(EINVAL));
	}
	if (error != 0)
		return (error);
	*end = ((dsl_worm_log_phys_t *)db->db_data)->wlp_end;
	dmu_buf_rele(db, FTAG);

	if (offset > *end)
		return (SET_ERROR(EINVAL));
	*size = MIN(*size, *end - offset);
	if (*size == 0)
		return (0);

	return (dmu_read(spa->spa_meta_objset, obj, offset, *size, buf,
	    DMU_READ_PREFETCH));
}

/*
 * What was refused
 * ----------------
 *
 * This is not in the log, as anybody could fill that up then.  There are
 * counters instead, and events, of which there can be no more than some per
 * second.  Asking whether something would be possible does not count.
 */
static uint_t zfs_worm_refused_events_per_second = 20;

static kstat_named_t dsl_worm_refused_stats[DSL_WORM_REFUSED_TYPES] = {
	[DSL_WORM_REFUSED_WRITE] =	{ "write",	KSTAT_DATA_UINT64 },
	[DSL_WORM_REFUSED_CHANGE] =	{ "change",	KSTAT_DATA_UINT64 },
	[DSL_WORM_REFUSED_REMOVE] =	{ "remove",	KSTAT_DATA_UINT64 },
	[DSL_WORM_REFUSED_RENAME] =	{ "rename",	KSTAT_DATA_UINT64 },
	[DSL_WORM_REFUSED_DESTROY] =	{ "destroy",	KSTAT_DATA_UINT64 },
	[DSL_WORM_REFUSED_ROLLBACK] =	{ "rollback",	KSTAT_DATA_UINT64 },
	[DSL_WORM_REFUSED_RECEIVE] =	{ "receive",	KSTAT_DATA_UINT64 },
};

static kstat_t *dsl_worm_refused_ksp;
static zfs_ratelimit_t dsl_worm_refused_rl;

void
dsl_worm_init(void)
{
	zfs_ratelimit_init(&dsl_worm_refused_rl,
	    &zfs_worm_refused_events_per_second, 1);

	dsl_worm_refused_ksp = kstat_create("zfs", 0, "worm_refused", "misc",
	    KSTAT_TYPE_NAMED, DSL_WORM_REFUSED_TYPES, KSTAT_FLAG_VIRTUAL);
	if (dsl_worm_refused_ksp != NULL) {
		dsl_worm_refused_ksp->ks_data = dsl_worm_refused_stats;
		kstat_install(dsl_worm_refused_ksp);
	}
}

void
dsl_worm_fini(void)
{
	if (dsl_worm_refused_ksp != NULL) {
		kstat_delete(dsl_worm_refused_ksp);
		dsl_worm_refused_ksp = NULL;
	}
	zfs_ratelimit_fini(&dsl_worm_refused_rl);
}

/*
 * Something was refused because of WORM.  The object is zero if it was not
 * about a file.
 */
void
dsl_worm_refused(dsl_dataset_t *ds, uint64_t object, dsl_worm_refusal_t what)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];
	nvlist_t *nvl;

	atomic_inc_64(&dsl_worm_refused_stats[what].value.ui64);
	if (!zfs_ratelimit(&dsl_worm_refused_rl))
		return;

	dsl_dataset_name(ds, name);
	nvl = dsl_worm_log_begin(dsl_worm_refused_stats[what].name);
	fnvlist_add_string(nvl, ZFS_WORM_LOG_DATASET, name);
	if (object != 0)
		fnvlist_add_uint64(nvl, ZFS_WORM_LOG_OBJECT, object);
	spa_event_notify(dsl_dataset_get_spa(ds), NULL, nvl,
	    ESC_ZFS_WORM_REFUSED);
	fnvlist_free(nvl);
}

ZFS_MODULE_PARAM(zfs, zfs_, worm_refused_events_per_second, UINT, ZMOD_RW,
	"How many events there can be in a second about what WORM refused");

ZFS_MODULE_PARAM(zfs, zfs_, worm_log_max_bytes, U64, ZMOD_RW,
	"Size at which the WORM log of a pool is full");
