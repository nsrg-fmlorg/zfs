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
 * Copyright (c) 2018 by Delphix. All rights reserved.
 * Copyright (c) 2018 Datto Inc.
 */

#include <sys/abd.h>
#include <sys/dataset_kstats.h>
#include <sys/dmu_objset.h>
#include <sys/dsl_dataset.h>
#include <sys/sa.h>
#include <sys/spa.h>

static dataset_kstat_values_t empty_dataset_kstats = {
	{ "dataset_name",	KSTAT_DATA_STRING },
	{ "writes",	KSTAT_DATA_UINT64 },
	{ "nwritten",	KSTAT_DATA_UINT64 },
	{ "reads",	KSTAT_DATA_UINT64 },
	{ "nread",	KSTAT_DATA_UINT64 },
	{ "nunlinks",	KSTAT_DATA_UINT64 },
	{ "nunlinked",	KSTAT_DATA_UINT64 },
	{ "blk_written",	KSTAT_DATA_UINT64 },
	{ "blk_random",	KSTAT_DATA_UINT64 },
	{ "blk_overwritten",	KSTAT_DATA_UINT64 },
	{ "blk_ow_random",	KSTAT_DATA_UINT64 },
	{ "blk_ow_random_comp",	KSTAT_DATA_UINT64 },
	{ "blk_freed",	KSTAT_DATA_UINT64 },
	{ "blk_freed_comp",	KSTAT_DATA_UINT64 },
	{ "renames",	KSTAT_DATA_UINT64 },
	{ "renames_ext",	KSTAT_DATA_UINT64 },
	{ "renames_ext_bytes",	KSTAT_DATA_UINT64 },
	{ "removes",	KSTAT_DATA_UINT64 },
	{
	{ "zil_commit_count",			KSTAT_DATA_UINT64 },
	{ "zil_commit_writer_count",		KSTAT_DATA_UINT64 },
	{ "zil_commit_error_count",		KSTAT_DATA_UINT64 },
	{ "zil_commit_stall_count",		KSTAT_DATA_UINT64 },
	{ "zil_commit_suspend_count",		KSTAT_DATA_UINT64 },
	{ "zil_commit_crash_count",		KSTAT_DATA_UINT64 },
	{ "zil_itx_count",			KSTAT_DATA_UINT64 },
	{ "zil_itx_indirect_count",		KSTAT_DATA_UINT64 },
	{ "zil_itx_indirect_bytes",		KSTAT_DATA_UINT64 },
	{ "zil_itx_copied_count",		KSTAT_DATA_UINT64 },
	{ "zil_itx_copied_bytes",		KSTAT_DATA_UINT64 },
	{ "zil_itx_needcopy_count",		KSTAT_DATA_UINT64 },
	{ "zil_itx_needcopy_bytes",		KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_normal_count",	KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_normal_bytes",	KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_normal_write",	KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_normal_alloc",	KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_slog_count",	KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_slog_bytes",	KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_slog_write",	KSTAT_DATA_UINT64 },
	{ "zil_itx_metaslab_slog_alloc",	KSTAT_DATA_UINT64 },
	{ "zil_replay_split_merged",		KSTAT_DATA_UINT64 },
	{ "zil_replay_split_dropped",		KSTAT_DATA_UINT64 }
	}
};

/*
 * Look at the data of blocks that did not compress, to tell random data from
 * data that merely has no repetition, and to know anything at all about
 * datasets with compression=off.  When off, such blocks count as random
 * unless compression is off.
 */
static int zfs_dataset_sample_random = 1;

/*
 * At most this much of a block is looked at, in pieces spread over it.
 */
#define	DBS_SAMPLE_SIZE		4096
#define	DBS_SAMPLE_PIECES	8
#define	DBS_SAMPLE_MIN		1024

/*
 * The chi-squared statistic of the byte values has a mean of 254 and a
 * standard deviation of 22.5 for random data, whatever the sample size.  This
 * limit is 6.5 standard deviations up.
 */
#define	DBS_CHI2_MAX		400

static int
dataset_kstats_update(kstat_t *ksp, int rw)
{
	dataset_kstats_t *dk = ksp->ks_private;
	dataset_kstat_values_t *dkv = ksp->ks_data;
	ASSERT3P(dk->dk_kstats->ks_data, ==, dkv);

	if (rw == KSTAT_WRITE)
		return (EACCES);

	dkv->dkv_writes.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_writes);
	dkv->dkv_nwritten.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_nwritten);
	dkv->dkv_reads.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_reads);
	dkv->dkv_nread.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_nread);
	dkv->dkv_nunlinks.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_nunlinks);
	dkv->dkv_nunlinked.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_nunlinked);

	dataset_block_stats_t *dbs = dk->dk_block_stats;
	dkv->dkv_blk_written.value.ui64 = wmsum_value(&dbs->dbs_written);
	dkv->dkv_blk_random.value.ui64 = wmsum_value(&dbs->dbs_random);
	dkv->dkv_blk_overwritten.value.ui64 =
	    wmsum_value(&dbs->dbs_overwritten);
	dkv->dkv_blk_ow_random.value.ui64 = wmsum_value(&dbs->dbs_ow_random);
	dkv->dkv_blk_ow_random_comp.value.ui64 =
	    wmsum_value(&dbs->dbs_ow_random_comp);
	dkv->dkv_blk_freed.value.ui64 = wmsum_value(&dbs->dbs_freed);
	dkv->dkv_blk_freed_comp.value.ui64 = wmsum_value(&dbs->dbs_freed_comp);
	dkv->dkv_renames.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_renames);
	dkv->dkv_renames_ext.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_renames_ext);
	dkv->dkv_renames_ext_bytes.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_renames_ext_bytes);
	dkv->dkv_removes.value.ui64 =
	    wmsum_value(&dk->dk_sums.dss_removes);

	zil_kstat_values_update(&dkv->dkv_zil_stats, &dk->dk_zil_sums);

	return (0);
}

static dataset_block_stats_t *
dataset_block_stats_create(const void *tag)
{
	dataset_block_stats_t *dbs = kmem_alloc(sizeof (*dbs), KM_SLEEP);

	zfs_refcount_create(&dbs->dbs_refcount);
	(void) zfs_refcount_add(&dbs->dbs_refcount, tag);
	wmsum_init(&dbs->dbs_written, 0);
	wmsum_init(&dbs->dbs_random, 0);
	wmsum_init(&dbs->dbs_overwritten, 0);
	wmsum_init(&dbs->dbs_ow_random, 0);
	wmsum_init(&dbs->dbs_ow_random_comp, 0);
	wmsum_init(&dbs->dbs_freed, 0);
	wmsum_init(&dbs->dbs_freed_comp, 0);
	return (dbs);
}

void
dataset_block_stats_rele(dataset_block_stats_t *dbs, const void *tag)
{
	if (zfs_refcount_remove(&dbs->dbs_refcount, tag) != 0)
		return;

	wmsum_fini(&dbs->dbs_written);
	wmsum_fini(&dbs->dbs_random);
	wmsum_fini(&dbs->dbs_overwritten);
	wmsum_fini(&dbs->dbs_ow_random);
	wmsum_fini(&dbs->dbs_ow_random_comp);
	wmsum_fini(&dbs->dbs_freed);
	wmsum_fini(&dbs->dbs_freed_comp);
	zfs_refcount_destroy(&dbs->dbs_refcount);
	kmem_free(dbs, sizeof (*dbs));
}

/*
 * Have the blocks of this objset counted in these kstats.  This is called by
 * the owner of the objset, when it gets it and again whenever it may have been
 * replaced, as by rollback or receive.  An objset can stay cached from one
 * owner to the next and be syncing all the while, so once it has counters it
 * keeps them.
 */
void
dataset_kstats_attach(dataset_kstats_t *dk, objset_t *os)
{
	dataset_block_stats_t *dbs = dk->dk_block_stats;

	if (dk->dk_kstats == NULL || os->os_block_stats != NULL)
		return;

	(void) zfs_refcount_add(&dbs->dbs_refcount, os);
	membar_producer();
	os->os_block_stats = dbs;
}

typedef struct dbs_sample {
	uint16_t dbss_count[256];
} dbs_sample_t;

static int
dbs_sample_cb(void *buf, size_t len, void *arg)
{
	dbs_sample_t *dbss = arg;
	const uint8_t *p = buf;

	for (size_t i = 0; i < len; i++)
		dbss->dbss_count[p[i]]++;
	return (0);
}

/*
 * Are the byte values of this block as evenly spread as those of random data?
 * This is also true of most data that was compressed well.  Zeros are left
 * out, as the last block of a file is padded with them.
 */
static boolean_t
dbs_abd_is_random(abd_t *abd, size_t size)
{
	dbs_sample_t dbss = { { 0 } };
	uint64_t n = 0, sumsq = 0;

	if (size < DBS_SAMPLE_MIN)
		return (B_FALSE);

	if (size <= DBS_SAMPLE_SIZE) {
		(void) abd_iterate_func(abd, 0, size, dbs_sample_cb, &dbss);
	} else {
		size_t stride = size / DBS_SAMPLE_PIECES;

		for (int i = 0; i < DBS_SAMPLE_PIECES; i++) {
			(void) abd_iterate_func(abd, i * stride,
			    DBS_SAMPLE_SIZE / DBS_SAMPLE_PIECES,
			    dbs_sample_cb, &dbss);
		}
	}

	for (int i = 1; i < 256; i++) {
		uint64_t c = dbss.dbss_count[i];

		n += c;
		sumsq += c * c;
	}
	if (n < DBS_SAMPLE_MIN / 2)
		return (B_FALSE);

	return (sumsq * 255 / n < n + DBS_CHI2_MAX);
}

static boolean_t
dbs_bp_is_counted(const blkptr_t *bp)
{
	return (BP_GET_LEVEL(bp) == 0 &&
	    (BP_GET_TYPE(bp) == DMU_OT_PLAIN_FILE_CONTENTS ||
	    BP_GET_TYPE(bp) == DMU_OT_ZVOL));
}

static boolean_t
dbs_bp_is_compressed(const blkptr_t *bp)
{
	return (!BP_IS_HOLE(bp) && (BP_IS_EMBEDDED(bp) ||
	    BP_GET_COMPRESS(bp) != ZIO_COMPRESS_OFF));
}

/*
 * A block was written.  The abd has the data as it was before compression and
 * encryption, or is NULL when that is not at hand, as with direct I/O.
 */
void
dataset_block_stats_born(objset_t *os, const blkptr_t *bp,
    const blkptr_t *bp_orig, abd_t *abd)
{
	dataset_block_stats_t *dbs = os->os_block_stats;
	boolean_t is_random;

	if (dbs == NULL || BP_IS_HOLE(bp) || !dbs_bp_is_counted(bp))
		return;

	uint64_t lsize = BP_GET_LSIZE(bp);

	if (dbs_bp_is_compressed(bp))
		is_random = B_FALSE;
	else if (abd != NULL && zfs_dataset_sample_random)
		is_random = dbs_abd_is_random(abd,
		    MIN(lsize, abd_get_size(abd)));
	else
		is_random = (os->os_compress != ZIO_COMPRESS_OFF);

	wmsum_add(&dbs->dbs_written, lsize);
	if (is_random)
		wmsum_add(&dbs->dbs_random, lsize);
	if (BP_IS_HOLE(bp_orig))
		return;

	wmsum_add(&dbs->dbs_overwritten, lsize);
	if (is_random) {
		wmsum_add(&dbs->dbs_ow_random, lsize);
		if (dbs_bp_is_compressed(bp_orig))
			wmsum_add(&dbs->dbs_ow_random_comp, lsize);
	}
}

/*
 * A block was freed because its file was removed or truncated.
 */
void
dataset_block_stats_freed(objset_t *os, const blkptr_t *bp)
{
	dataset_block_stats_t *dbs = os->os_block_stats;

	if (dbs == NULL || !dbs_bp_is_counted(bp))
		return;

	wmsum_add(&dbs->dbs_freed, BP_GET_LSIZE(bp));
	if (dbs_bp_is_compressed(bp))
		wmsum_add(&dbs->dbs_freed_comp, BP_GET_LSIZE(bp));
}

int
dataset_kstats_create(dataset_kstats_t *dk, objset_t *objset)
{
	/*
	 * There should not be anything wrong with having kstats for
	 * snapshots. Since we are not sure how useful they would be
	 * though nor how much their memory overhead would matter in
	 * a filesystem with many snapshots, we skip them for now.
	 */
	if (dmu_objset_is_snapshot(objset))
		return (0);

	/*
	 * At the time of this writing, KSTAT_STRLEN is 255 in Linux,
	 * and the spa_name can theoretically be up to 256 characters.
	 * In reality though the spa_name can be 240 characters max
	 * [see origin directory name check in pool_namecheck()]. Thus,
	 * the naming scheme for the module name below should not cause
	 * any truncations. In the event that a truncation does happen
	 * though, due to some future change, we silently skip creating
	 * the kstat and log the event.
	 */
	char kstat_module_name[KSTAT_STRLEN];
	int n = snprintf(kstat_module_name, sizeof (kstat_module_name),
	    "zfs/%s", spa_name(dmu_objset_spa(objset)));
	if (n < 0) {
		zfs_dbgmsg("failed to create dataset kstat for objset %lld: "
		    " snprintf() for kstat module name returned %d",
		    (unsigned long long)dmu_objset_id(objset), n);
		return (SET_ERROR(EINVAL));
	} else if (n >= KSTAT_STRLEN) {
		zfs_dbgmsg("failed to create dataset kstat for objset %lld: "
		    "kstat module name length (%d) exceeds limit (%d)",
		    (unsigned long long)dmu_objset_id(objset),
		    n, KSTAT_STRLEN);
		return (SET_ERROR(ENAMETOOLONG));
	}

	char kstat_name[KSTAT_STRLEN];
	n = snprintf(kstat_name, sizeof (kstat_name), "objset-0x%llx",
	    (unsigned long long)dmu_objset_id(objset));
	if (n < 0) {
		zfs_dbgmsg("failed to create dataset kstat for objset %lld: "
		    " snprintf() for kstat name returned %d",
		    (unsigned long long)dmu_objset_id(objset), n);
		return (SET_ERROR(EINVAL));
	} else if (n >= KSTAT_STRLEN) {
		zfs_dbgmsg("failed to create dataset kstat for objset %lld: "
		    "kstat name length (%d) exceeds limit (%d)",
		    (unsigned long long)dmu_objset_id(objset),
		    n, KSTAT_STRLEN);
		return (SET_ERROR(ENAMETOOLONG));
	}

	kstat_t *kstat = kstat_create(kstat_module_name, 0, kstat_name,
	    "dataset", KSTAT_TYPE_NAMED,
	    sizeof (empty_dataset_kstats) / sizeof (kstat_named_t), 0);
	if (kstat == NULL)
		return (SET_ERROR(ENOMEM));

	dataset_kstat_values_t *dk_kstats = kstat->ks_data;
	memcpy(kstat->ks_data, &empty_dataset_kstats,
	    sizeof (empty_dataset_kstats));

	char *ds_name = kmem_zalloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	dsl_dataset_name(objset->os_dsl_dataset, ds_name);
	KSTAT_NAMED_STR_PTR(&dk_kstats->dkv_ds_name) = ds_name;
	KSTAT_NAMED_STR_BUFLEN(&dk_kstats->dkv_ds_name) =
	    ZFS_MAX_DATASET_NAME_LEN;

	kstat->ks_update = dataset_kstats_update;
	kstat->ks_private = dk;

	wmsum_init(&dk->dk_sums.dss_writes, 0);
	wmsum_init(&dk->dk_sums.dss_nwritten, 0);
	wmsum_init(&dk->dk_sums.dss_reads, 0);
	wmsum_init(&dk->dk_sums.dss_nread, 0);
	wmsum_init(&dk->dk_sums.dss_nunlinks, 0);
	wmsum_init(&dk->dk_sums.dss_nunlinked, 0);
	wmsum_init(&dk->dk_sums.dss_renames, 0);
	wmsum_init(&dk->dk_sums.dss_renames_ext, 0);
	wmsum_init(&dk->dk_sums.dss_renames_ext_bytes, 0);
	wmsum_init(&dk->dk_sums.dss_removes, 0);
	zil_sums_init(&dk->dk_zil_sums);

	/* An objset that is still cached has counters, and they go on. */
	if (objset->os_block_stats != NULL) {
		dk->dk_block_stats = objset->os_block_stats;
		(void) zfs_refcount_add(&dk->dk_block_stats->dbs_refcount, dk);
	} else {
		dk->dk_block_stats = dataset_block_stats_create(dk);
	}

	dk->dk_kstats = kstat;
	dataset_kstats_attach(dk, objset);
	kstat_install(kstat);
	return (0);
}

void
dataset_kstats_destroy(dataset_kstats_t *dk)
{
	if (dk->dk_kstats == NULL)
		return;

	/*
	 * The kstat owns ks_data, but we allocated the name within it. Take
	 * the pointer and length so we can free it after the kstat has been
	 * destroyed.
	 */
	dataset_kstat_values_t *dkv = dk->dk_kstats->ks_data;
	void *buf = KSTAT_NAMED_STR_PTR(&dkv->dkv_ds_name);
	size_t len = KSTAT_NAMED_STR_BUFLEN(&dkv->dkv_ds_name);

	kstat_delete(dk->dk_kstats);
	dk->dk_kstats = NULL;

	kmem_free(buf, len);

	wmsum_fini(&dk->dk_sums.dss_writes);
	wmsum_fini(&dk->dk_sums.dss_nwritten);
	wmsum_fini(&dk->dk_sums.dss_reads);
	wmsum_fini(&dk->dk_sums.dss_nread);
	wmsum_fini(&dk->dk_sums.dss_nunlinks);
	wmsum_fini(&dk->dk_sums.dss_nunlinked);
	wmsum_fini(&dk->dk_sums.dss_renames);
	wmsum_fini(&dk->dk_sums.dss_renames_ext);
	wmsum_fini(&dk->dk_sums.dss_renames_ext_bytes);
	wmsum_fini(&dk->dk_sums.dss_removes);
	zil_sums_fini(&dk->dk_zil_sums);
	dataset_block_stats_rele(dk->dk_block_stats, dk);
	dk->dk_block_stats = NULL;
}

void
dataset_kstats_rename(dataset_kstats_t *dk, const char *name)
{
	if (dk->dk_kstats == NULL)
		return;

	dataset_kstat_values_t *dkv = dk->dk_kstats->ks_data;
	char *ds_name;

	ds_name = KSTAT_NAMED_STR_PTR(&dkv->dkv_ds_name);
	ASSERT3P(ds_name, !=, NULL);
	(void) strlcpy(ds_name, name,
	    KSTAT_NAMED_STR_BUFLEN(&dkv->dkv_ds_name));
}

void
dataset_kstats_update_write_kstats(dataset_kstats_t *dk, int64_t nwritten)
{
	ASSERT3S(nwritten, >=, 0);

	if (dk->dk_kstats == NULL)
		return;

	wmsum_add(&dk->dk_sums.dss_writes, 1);
	wmsum_add(&dk->dk_sums.dss_nwritten, nwritten);
}

void
dataset_kstats_update_read_kstats(dataset_kstats_t *dk, int64_t nread)
{
	ASSERT3S(nread, >=, 0);

	if (dk->dk_kstats == NULL)
		return;

	wmsum_add(&dk->dk_sums.dss_reads, 1);
	wmsum_add(&dk->dk_sums.dss_nread, nread);
}

void
dataset_kstats_update_nunlinks_kstat(dataset_kstats_t *dk, int64_t delta)
{
	if (dk->dk_kstats == NULL)
		return;

	wmsum_add(&dk->dk_sums.dss_nunlinks, delta);
}

void
dataset_kstats_update_nunlinked_kstat(dataset_kstats_t *dk, int64_t delta)
{
	if (dk->dk_kstats == NULL)
		return;

	wmsum_add(&dk->dk_sums.dss_nunlinked, delta);
}

/*
 * Does this rename give a file another extension?  Dropping a suffix or the
 * other additions that make a temporary name does not count, and neither does
 * naming a file that had no extension, unless the new name is the old one with
 * an extension added: that is how downloads, compilers and rsync finish files.
 */
static boolean_t
dataset_rename_changes_ext(const char *snm, const char *tnm)
{
	const char *sext = strrchr(snm, '.');
	const char *text = strrchr(tnm, '.');

	if (text == NULL || text == tnm || text[1] == '\0')
		return (B_FALSE);
	if (strstr(snm, tnm) != NULL)
		return (B_FALSE);
	if (sext == NULL || sext == snm)
		return (strncmp(snm, tnm, strlen(snm)) == 0);
	return (strcmp(sext, text) != 0);
}

/*
 * Does this file take up clearly less space than it has data?  Then it did
 * compress, or has holes, or was not written out yet.
 */
static boolean_t
dataset_file_is_small_on_disk(sa_handle_t *hdl, uint64_t size)
{
	uint32_t blksize;
	u_longlong_t nblocks;

	sa_object_size(hdl, &blksize, &nblocks);
	return (nblocks < (size >> SPA_MINBLOCKSHIFT) / 4 * 3);
}

/*
 * A regular file was renamed.  Replacing another file is how programs save a
 * file safely, so then only the rename itself is counted.  A file that is
 * known to compress has not been encrypted; if it is being written over right
 * now, the block counters will tell.
 */
void
dataset_kstats_update_rename_kstats(dataset_kstats_t *dk, const char *snm,
    const char *tnm, boolean_t replaced, sa_handle_t *hdl, uint64_t size)
{
	if (dk->dk_kstats == NULL)
		return;

	wmsum_add(&dk->dk_sums.dss_renames, 1);
	if (!replaced && dataset_rename_changes_ext(snm, tnm) &&
	    !dataset_file_is_small_on_disk(hdl, size)) {
		wmsum_add(&dk->dk_sums.dss_renames_ext, 1);
		wmsum_add(&dk->dk_sums.dss_renames_ext_bytes, size);
	}
}

void
dataset_kstats_update_removes_kstat(dataset_kstats_t *dk)
{
	if (dk->dk_kstats == NULL)
		return;

	wmsum_add(&dk->dk_sums.dss_removes, 1);
}

ZFS_MODULE_PARAM(zfs, zfs_, dataset_sample_random, INT, ZMOD_RW,
	"Sample blocks that do not compress to count random data in kstats");
