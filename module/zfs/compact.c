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
 * Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
 */

#include <sys/zfs_context.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zio.h>
#include <sys/zio_impl.h>
#include <sys/zio_checksum.h>
#include <sys/zio_compress.h>
#include <sys/compact.h>
#include <sys/abd.h>
#include <sys/avl.h>
#include <sys/dmu.h>
#include <sys/dmu_tx.h>
#include <sys/dsl_pool.h>
#include <sys/metaslab.h>
#include <sys/range_tree.h>
#include <sys/space_map.h>
#include <sys/vdev_impl.h>
#include <sys/zap.h>
#include <sys/zfeature.h>

/*
 * Compaction: several small blocks in one sector
 * ==============================================
 *
 * The allocator hands out whole sectors (1 << ashift).  A block that
 * compresses to less than that is padded with zeros, which is where the
 * savings of a small recordsize, of small files, and of most everything on
 * a device with 16K sectors go.  With the compaction property set, blocks
 * that leave at least SPA_MINBLOCKSIZE of a sector unused are gathered and
 * written together, as one shared sector.
 *
 * Block pointers
 * --------------
 *
 * The offset and the size in a DVA are in units of SPA_MINBLOCKSIZE already,
 * so the block pointer of a packed block needs nothing new.  Its offset is
 * that of the sector plus the place in the sector, and its asize is the
 * share of the sector that it pays for.  An asize smaller than that of one
 * sector is what tells a packed block; no other block has one.  The shares
 * always add up to the whole sector: the last block is charged for what is
 * left over.  On RAID-Z the asize of a sector includes its parity, and so
 * does each share.
 *
 * Each block keeps its own checksum, MAC and compression.  The sector as
 * such has none, so nothing may be concluded about the other blocks in it
 * when one has been verified (see "Repair").
 *
 * Writing
 * -------
 *
 * zio_write_compress() sends a write that is small enough through
 * ZIO_STAGE_COMPACT.  There it joins one of the open sectors of its
 * allocator.  When a sector is issued, one zio writes it, as a child of all
 * the writes that share it.  That zio allocates an ordinary sector; the
 * metaslabs do not know what is in it.
 *
 * A write is never held back for company that might not come.  While no
 * shared sector is being written, the next one is issued at once, whatever
 * is in it.  Writes that arrive in the meantime fill the open sectors, which
 * are issued when they are full, or when the last one being written
 * completes.  Under load, sectors fill up; without load, a block gets a
 * sector for itself, as it would without compaction.  The latter is then
 * not a packed block at all.
 *
 * Only blocks allocated in syncing context are packed.  What dmu_sync() and
 * Direct I/O write is allocated earlier, and may be claimed after a crash.
 *
 * Freeing
 * -------
 *
 * A sector can be freed once all the blocks in it are.  Which are left is
 * kept in space maps with units of SPA_MINBLOCKSIZE, one per region of a
 * top-level vdev; a region has the size of a metaslab.  Allocating and
 * freeing packed blocks only appends to the space map of the region.  When
 * enough has been freed in a region, its map is read, the sectors in which
 * nothing is left are given back to the metaslab, and the map is written
 * anew without them (compact_region_reclaim()).  This is how a removed
 * vdev keeps track of its obsolete segments, for the same reason: a free
 * does not have to read anything.
 *
 * Until its sector is freed, the space of a freed packed block is of no use
 * to anyone.  The DSL doesn't know, so the space is taken out of the pool's
 * dspace (compact_get_dead_dspace()).  In the worst case one block is left
 * in each sector, which is what it would take without compaction.
 *
 * Nothing is given back while the pool has a checkpoint, because it may
 * still refer to blocks that are free by now.
 *
 * Repair
 * ------
 *
 * To rewrite a packed block on a leaf vdev, the sector is read from that
 * same leaf, the verified block is copied into it, and the sector is
 * written back.  The sector in hand can not be used as it is: the other
 * blocks in it came along unverified, and may be damaged in the copy that
 * they were read from while good in the one about to be overwritten.  As
 * different blocks of a sector can be repaired at the same time, these
 * updates are serialized per leaf and sector.
 */

/* Give back sectors once this percentage of a region has been freed. */
static uint_t zfs_compaction_reclaim_pct = 10;

/* Reclaim at most this many regions per txg. */
static uint_t zfs_compaction_reclaim_regions = 8;

/* Block size of the space maps. */
static const int compact_sm_blksz = 1 << 14;

/* Open sectors per queue.  More of them leave less space unused. */
#define	COMPACT_OPEN_MAX	4

#define	COMPACT_REGION_WORDS	\
	(sizeof (compact_region_phys_t) / sizeof (uint64_t))
#define	COMPACT_MAP_WORDS	\
	(sizeof (compact_map_phys_t) / sizeof (uint64_t))

/* The writes that will share a sector. */
typedef struct compact_sector {
	list_node_t	cs_node;
	struct compact_queue *cs_queue;
	uint64_t	cs_size;	/* size of the sector */
	uint64_t	cs_used;
	uint_t		cs_count;
	blkptr_t	cs_bp;
	zio_t		*cs_zio[];
} compact_sector_t;

/* There is one queue for each allocator and number of copies. */
typedef struct compact_queue {
	kmutex_t	cq_lock;
	list_t		cq_open;	/* sectors with room left */
	uint_t		cq_nopen;
	uint_t		cq_active;	/* sectors being written */
} ____cacheline_aligned compact_queue_t;

typedef struct compact_region {
	avl_node_t	cr_node;
	list_node_t	cr_dirty_node;
	list_node_t	cr_freed_node;
	kmutex_t	cr_lock;
	uint64_t	cr_id;
	uint64_t	cr_start;
	uint64_t	cr_size;
	zfs_range_tree_t *cr_allocating;
	zfs_range_tree_t *cr_freeing;
	boolean_t	cr_damaged;	/* leave it alone */
	compact_region_phys_t cr_phys;
} compact_region_t;

typedef struct compact_vdev {
	avl_node_t	cv_node;
	uint64_t	cv_vdev_id;
	kmutex_t	cv_lock;
	compact_map_phys_t cv_map;
	avl_tree_t	cv_regions;
	list_t		cv_dirty;	/* regions with changes to sync */
	list_t		cv_freed;	/* regions with crp_freed != 0 */
	uint64_t	cv_dead;	/* sum of crp_sectors - crp_live */
} compact_vdev_t;

/* A sector of a leaf vdev that is being repaired. */
typedef struct compact_repair {
	avl_node_t	crr_node;
	vdev_t		*crr_vd;
	uint64_t	crr_offset;
	list_t		crr_waiters;
} compact_repair_t;

typedef struct compact_waiter {
	list_node_t	cw_node;
	zio_t		*cw_zio;
} compact_waiter_t;

struct spa_compact {
	boolean_t	sc_used;	/* there may be packed blocks */
	compact_queue_t	*sc_queues;
	uint_t		sc_nqueues;

	krwlock_t	sc_vdevs_lock;
	avl_tree_t	sc_vdevs;
	uint64_t	sc_dead_dspace;

	kmutex_t	sc_repair_lock;
	avl_tree_t	sc_repairs;
};

static int
compact_vdev_compare(const void *x1, const void *x2)
{
	const compact_vdev_t *l = x1, *r = x2;

	return (TREE_CMP(l->cv_vdev_id, r->cv_vdev_id));
}

static int
compact_region_compare(const void *x1, const void *x2)
{
	const compact_region_t *l = x1, *r = x2;

	return (TREE_CMP(l->cr_id, r->cr_id));
}

static int
compact_repair_compare(const void *x1, const void *x2)
{
	const compact_repair_t *l = x1, *r = x2;
	int cmp = TREE_PCMP(l->crr_vd, r->crr_vd);

	if (cmp != 0)
		return (cmp);
	return (TREE_CMP(l->crr_offset, r->crr_offset));
}

/*
 * ==========================================================================
 * Packed block pointers
 * ==========================================================================
 */

static boolean_t
compact_in_use(spa_t *spa)
{
	return (spa->spa_compact->sc_used ||
	    spa_feature_is_active(spa, SPA_FEATURE_COMPACTION));
}

static inline uint64_t
compact_sector_size(vdev_t *vd)
{
	return (1ULL << vd->vdev_ashift);
}

static inline uint64_t
compact_sector_asize(vdev_t *vd)
{
	return (vdev_psize_to_asize(vd, compact_sector_size(vd)));
}

/*
 * Tell whether a DVA is that of a packed block.  This is the only place
 * that decides it.
 */
boolean_t
compact_dva_is_packed(vdev_t *vd, const dva_t *dva)
{
	if (!compact_in_use(vd->vdev_spa) || DVA_GET_GANG(dva) ||
	    vd->vdev_ops->vdev_op_psize_to_asize == NULL ||
	    vd->vdev_ashift <= SPA_MINBLOCKSHIFT)
		return (B_FALSE);

	return (DVA_GET_ASIZE(dva) < compact_sector_asize(vd));
}

/*
 * The size of the data that a packed block has reserved in its sector,
 * from the share of the sector's asize that it was charged.  Zero if that
 * is not a valid share.
 */
uint64_t
compact_dva_data_size(vdev_t *vd, const dva_t *dva)
{
	uint64_t ratio = compact_sector_asize(vd) >> vd->vdev_ashift;
	uint64_t asize = DVA_GET_ASIZE(dva);

	if (asize % (ratio << SPA_MINBLOCKSHIFT) != 0)
		return (0);
	return (asize / ratio);
}

/*
 * Check the DVA of a packed block, which comes from disk or from a stream.
 * Everything else in this file relies on it.
 */
boolean_t
compact_dva_is_valid(vdev_t *vd, const dva_t *dva, uint64_t psize)
{
	uint64_t sector = compact_sector_size(vd);
	uint64_t size = compact_dva_data_size(vd, dva);

	return (size != 0 && psize <= size &&
	    P2PHASE(DVA_GET_OFFSET(dva), sector) + size <= sector);
}

boolean_t
compact_bp_is_packed(spa_t *spa, const blkptr_t *bp)
{
	if (!compact_in_use(spa) || BP_GET_NDVAS(bp) == 0)
		return (B_FALSE);

	/* The copies of a block are packed together or not at all. */
	const dva_t *dva = &bp->blk_dva[0];
	vdev_t *vd = vdev_lookup_top(spa, DVA_GET_VDEV(dva));

	return (vd != NULL && compact_dva_is_packed(vd, dva));
}

/*
 * ==========================================================================
 * Regions
 * ==========================================================================
 */

static zfs_range_tree_t *
compact_range_tree_create(const compact_vdev_t *cv, uint64_t start)
{
	if (cv->cv_map.cmp_region_shift - SPA_MINBLOCKSHIFT < 32) {
		return (zfs_range_tree_create(NULL, ZFS_RANGE_SEG32, NULL,
		    start, SPA_MINBLOCKSHIFT));
	}
	return (zfs_range_tree_create(NULL, ZFS_RANGE_SEG64, NULL, 0, 0));
}

static compact_region_t *
compact_region_create(compact_vdev_t *cv, uint64_t id)
{
	compact_region_t *cr = kmem_zalloc(sizeof (*cr), KM_SLEEP);

	ASSERT(MUTEX_HELD(&cv->cv_lock));

	mutex_init(&cr->cr_lock, NULL, MUTEX_DEFAULT, NULL);
	list_link_init(&cr->cr_dirty_node);
	list_link_init(&cr->cr_freed_node);
	cr->cr_id = id;
	cr->cr_start = id << cv->cv_map.cmp_region_shift;
	cr->cr_size = 1ULL << cv->cv_map.cmp_region_shift;
	cr->cr_allocating = compact_range_tree_create(cv, cr->cr_start);
	cr->cr_freeing = compact_range_tree_create(cv, cr->cr_start);
	avl_add(&cv->cv_regions, cr);
	return (cr);
}

static void
compact_region_destroy(compact_vdev_t *cv, compact_region_t *cr)
{
	ASSERT(MUTEX_HELD(&cv->cv_lock));

	if (list_link_active(&cr->cr_dirty_node))
		list_remove(&cv->cv_dirty, cr);
	if (list_link_active(&cr->cr_freed_node))
		list_remove(&cv->cv_freed, cr);
	avl_remove(&cv->cv_regions, cr);
	zfs_range_tree_vacate(cr->cr_allocating, NULL, NULL);
	zfs_range_tree_destroy(cr->cr_allocating);
	zfs_range_tree_vacate(cr->cr_freeing, NULL, NULL);
	zfs_range_tree_destroy(cr->cr_freeing);
	mutex_destroy(&cr->cr_lock);
	kmem_free(cr, sizeof (*cr));
}

/*
 * Find the region of an offset, and put it on the list of those to sync.
 */
static compact_region_t *
compact_region_dirty(compact_vdev_t *cv, uint64_t offset, boolean_t create)
{
	compact_region_t search, *cr;

	search.cr_id = offset >> cv->cv_map.cmp_region_shift;

	mutex_enter(&cv->cv_lock);
	cr = avl_find(&cv->cv_regions, &search, NULL);
	if (cr == NULL && create)
		cr = compact_region_create(cv, search.cr_id);
	if (cr != NULL && !list_link_active(&cr->cr_dirty_node))
		list_insert_tail(&cv->cv_dirty, cr);
	mutex_exit(&cv->cv_lock);
	return (cr);
}

static compact_vdev_t *
compact_vdev_create(spa_t *spa, uint64_t vdev_id, uint64_t region_shift)
{
	struct spa_compact *sc = spa->spa_compact;
	compact_vdev_t *cv = kmem_zalloc(sizeof (*cv), KM_SLEEP);

	ASSERT(RW_WRITE_HELD(&sc->sc_vdevs_lock));

	mutex_init(&cv->cv_lock, NULL, MUTEX_DEFAULT, NULL);
	avl_create(&cv->cv_regions, compact_region_compare,
	    sizeof (compact_region_t), offsetof(compact_region_t, cr_node));
	list_create(&cv->cv_dirty, sizeof (compact_region_t),
	    offsetof(compact_region_t, cr_dirty_node));
	list_create(&cv->cv_freed, sizeof (compact_region_t),
	    offsetof(compact_region_t, cr_freed_node));
	cv->cv_vdev_id = vdev_id;
	cv->cv_map.cmp_region_shift = region_shift;
	avl_add(&sc->sc_vdevs, cv);
	return (cv);
}

static void
compact_vdev_destroy(compact_vdev_t *cv)
{
	compact_region_t *cr;

	mutex_enter(&cv->cv_lock);
	while ((cr = avl_first(&cv->cv_regions)) != NULL)
		compact_region_destroy(cv, cr);
	mutex_exit(&cv->cv_lock);

	list_destroy(&cv->cv_freed);
	list_destroy(&cv->cv_dirty);
	avl_destroy(&cv->cv_regions);
	mutex_destroy(&cv->cv_lock);
	kmem_free(cv, sizeof (*cv));
}

static compact_vdev_t *
compact_vdev_find(spa_t *spa, uint64_t vdev_id)
{
	struct spa_compact *sc = spa->spa_compact;
	compact_vdev_t search, *cv;

	search.cv_vdev_id = vdev_id;
	rw_enter(&sc->sc_vdevs_lock, RW_READER);
	cv = avl_find(&sc->sc_vdevs, &search, NULL);
	rw_exit(&sc->sc_vdevs_lock);
	return (cv);
}

static compact_vdev_t *
compact_vdev_get(vdev_t *vd)
{
	spa_t *spa = vd->vdev_spa;
	struct spa_compact *sc = spa->spa_compact;
	compact_vdev_t search, *cv = compact_vdev_find(spa, vd->vdev_id);

	if (cv != NULL)
		return (cv);

	search.cv_vdev_id = vd->vdev_id;
	rw_enter(&sc->sc_vdevs_lock, RW_WRITER);
	cv = avl_find(&sc->sc_vdevs, &search, NULL);
	if (cv == NULL)
		cv = compact_vdev_create(spa, vd->vdev_id, vd->vdev_ms_shift);
	rw_exit(&sc->sc_vdevs_lock);
	return (cv);
}

/*
 * Record the allocation of a shared sector.
 */
static void
compact_alloc_dva(spa_t *spa, const dva_t *dva, uint64_t sector)
{
	vdev_t *vd = vdev_lookup_top(spa, DVA_GET_VDEV(dva));
	compact_vdev_t *cv = compact_vdev_get(vd);
	uint64_t offset = DVA_GET_OFFSET(dva);
	compact_region_t *cr = compact_region_dirty(cv, offset, B_TRUE);

	mutex_enter(&cr->cr_lock);
	zfs_range_tree_add(cr->cr_allocating, offset, sector);
	mutex_exit(&cr->cr_lock);
}

/*
 * Free one copy of a packed block.
 */
void
compact_free_dva(vdev_t *vd, const dva_t *dva)
{
	spa_t *spa = vd->vdev_spa;
	compact_vdev_t *cv = compact_vdev_find(spa, vd->vdev_id);
	compact_region_t *cr = NULL;
	uint64_t offset = DVA_GET_OFFSET(dva);

	ASSERT(compact_dva_is_packed(vd, dva));

	if (spa_syncing_txg(spa) > spa_freeze_txg(spa))
		return;

	if (cv != NULL && compact_dva_is_valid(vd, dva, 0))
		cr = compact_region_dirty(cv, offset, B_FALSE);
	if (cr == NULL) {
		zfs_panic_recover("compact_free_dva(): bad DVA %llu:%llu:%llu",
		    (u_longlong_t)vd->vdev_id, (u_longlong_t)offset,
		    (u_longlong_t)DVA_GET_ASIZE(dva));
		return;
	}

	mutex_enter(&cr->cr_lock);
	zfs_range_tree_add(cr->cr_freeing, offset,
	    compact_dva_data_size(vd, dva));
	mutex_exit(&cr->cr_lock);
}

uint64_t
compact_get_dead_dspace(spa_t *spa)
{
	return (spa->spa_compact->sc_dead_dspace);
}

/*
 * Convert the dead space from bytes of data on each vdev to dspace.
 */
static void
compact_update_dead_dspace(spa_t *spa)
{
	struct spa_compact *sc = spa->spa_compact;
	vdev_t *rvd = spa->spa_root_vdev;
	uint64_t dspace = 0;

	for (compact_vdev_t *cv = avl_first(&sc->sc_vdevs); cv != NULL;
	    cv = AVL_NEXT(&sc->sc_vdevs, cv)) {
		vdev_t *vd = rvd->vdev_child[cv->cv_vdev_id];

		if (cv->cv_dead == 0)
			continue;
		dspace += vdev_deflated_space(vd, cv->cv_dead *
		    (compact_sector_asize(vd) >> vd->vdev_ashift));
	}
	sc->sc_dead_dspace = dspace;
}

/*
 * ==========================================================================
 * Syncing
 * ==========================================================================
 */

static void
compact_vdev_write_map(spa_t *spa, compact_vdev_t *cv, dmu_tx_t *tx)
{
	objset_t *mos = spa->spa_meta_objset;
	vdev_t *vd = vdev_lookup_top(spa, cv->cv_vdev_id);

	ASSERT3U(vd->vdev_top_zap, !=, 0);
	cv->cv_map.cmp_object = dmu_object_alloc(mos, DMU_OTN_UINT64_METADATA,
	    SPA_MINBLOCKSIZE << 3, DMU_OT_NONE, 0, tx);
	VERIFY0(zap_add(mos, vd->vdev_top_zap, VDEV_TOP_ZAP_COMPACTION_MAP,
	    sizeof (uint64_t), COMPACT_MAP_WORDS, &cv->cv_map, tx));
}

static void
compact_region_write_phys(spa_t *spa, compact_vdev_t *cv,
    compact_region_t *cr, dmu_tx_t *tx)
{
	dmu_write(spa->spa_meta_objset, cv->cv_map.cmp_object,
	    cr->cr_id * sizeof (cr->cr_phys), sizeof (cr->cr_phys),
	    &cr->cr_phys, tx, DMU_READ_NO_PREFETCH);
}

static void
compact_region_set_damaged(spa_t *spa, compact_vdev_t *cv,
    compact_region_t *cr, const char *why, int error)
{
	cr->cr_damaged = B_TRUE;
	zfs_dbgmsg("%s: compaction map of vdev %llu, region %llu is damaged: "
	    "%s [error %d]; its shared sectors will not be freed",
	    spa_name(spa), (u_longlong_t)cv->cv_vdev_id,
	    (u_longlong_t)cr->cr_id, why, error);
}

/*
 * Open the space map of a region to append to it.  That reads the block that
 * the map ends in, and would suspend the pool if it can't be read.  Find out
 * before.
 */
static int
compact_region_open_tail(spa_t *spa, const compact_region_t *cr,
    space_map_t **smp)
{
	objset_t *mos = spa->spa_meta_objset;
	uint64_t object = cr->cr_phys.crp_sm_object;
	dmu_buf_t *db;
	int error = space_map_open(smp, mos, object, cr->cr_start, cr->cr_size,
	    SPA_MINBLOCKSHIFT);

	if (error != 0)
		return (error);

	error = dmu_buf_hold(mos, object, space_map_length(*smp), FTAG, &db,
	    DMU_READ_NO_PREFETCH);
	if (error == 0)
		dmu_buf_rele(db, FTAG);
	return (error);
}

/*
 * Append what was allocated and freed since the last pass.
 */
static void
compact_region_sync(spa_t *spa, compact_vdev_t *cv, compact_region_t *cr,
    dmu_tx_t *tx)
{
	objset_t *mos = spa->spa_meta_objset;
	compact_region_phys_t *crp = &cr->cr_phys;
	uint64_t allocated = zfs_range_tree_space(cr->cr_allocating);
	uint64_t freed = zfs_range_tree_space(cr->cr_freeing);
	space_map_t *sm = NULL;

	if (crp->crp_sm_object == 0 && !cr->cr_damaged) {
		crp->crp_sm_object = space_map_alloc(mos, compact_sm_blksz,
		    tx);
		spa_feature_incr(spa, SPA_FEATURE_COMPACTION, tx);
	}

	if (!cr->cr_damaged) {
		int error = compact_region_open_tail(spa, cr, &sm);

		if (error == 0 && freed > crp->crp_live + allocated)
			error = SET_ERROR(ERANGE);
		if (error != 0) {
			compact_region_set_damaged(spa, cv, cr,
			    "can't append", error);
		}
	}

	if (!cr->cr_damaged) {
		/* A block can be freed in the txg that allocated it. */
		space_map_write(sm, cr->cr_allocating, SM_ALLOC, SM_NO_VDEVID,
		    tx);
		space_map_write(sm, cr->cr_freeing, SM_FREE, SM_NO_VDEVID, tx);
		crp->crp_sectors += allocated;
		crp->crp_live += allocated - freed;
		crp->crp_freed += freed;
		cv->cv_dead += freed;
		compact_region_write_phys(spa, cv, cr, tx);
	}

	if (sm != NULL)
		space_map_close(sm);
	zfs_range_tree_vacate(cr->cr_allocating, NULL, NULL);
	zfs_range_tree_vacate(cr->cr_freeing, NULL, NULL);
}

typedef struct compact_load_arg {
	uint64_t		cla_start;
	uint64_t		cla_end;
	uint64_t		cla_sector;
	zfs_range_tree_t	*cla_live;
	zfs_range_tree_t	*cla_dead;
} compact_load_arg_t;

static void
compact_cover(zfs_range_tree_t *rt, uint64_t start, uint64_t size,
    uint64_t sector, zfs_range_tree_func_t *func)
{
	uint64_t first = P2ALIGN_TYPED(start, sector, uint64_t);
	uint64_t end = P2ROUNDUP_TYPED(start + size, sector, uint64_t);

	zfs_range_tree_clear(rt, first, end - first);
	if (func != NULL)
		func(rt, first, end - first);
}

/*
 * A sector is only given back to the metaslab when its region's map is
 * condensed, so a map never holds two allocations of the same space.
 */
static int
compact_load_cb(space_map_entry_t *sme, void *arg)
{
	compact_load_arg_t *cla = arg;
	uint64_t start = sme->sme_offset;
	uint64_t size = sme->sme_run;

	if (start < cla->cla_start || start >= cla->cla_end ||
	    size > cla->cla_end - start)
		return (SET_ERROR(ERANGE));

	if (sme->sme_type == SM_ALLOC) {
		uint64_t ostart, osize;

		if (zfs_range_tree_find_in(cla->cla_live, start, size,
		    &ostart, &osize))
			return (SET_ERROR(EEXIST));
		zfs_range_tree_add(cla->cla_live, start, size);
		return (0);
	}

	if (!zfs_range_tree_contains(cla->cla_live, start, size))
		return (SET_ERROR(ENOENT));
	zfs_range_tree_remove(cla->cla_live, start, size);
	compact_cover(cla->cla_dead, start, size, cla->cla_sector,
	    zfs_range_tree_add);
	return (0);
}

static void
compact_not_dead(void *arg, uint64_t start, uint64_t size)
{
	compact_load_arg_t *cla = arg;

	compact_cover(cla->cla_dead, start, size, cla->cla_sector, NULL);
}

/*
 * Read the map of a region: the space that is in use by blocks, and the
 * sectors in which nothing is left.
 */
static int
compact_region_load(compact_region_t *cr, uint64_t sector, space_map_t *sm,
    zfs_range_tree_t *live, zfs_range_tree_t *dead)
{
	compact_load_arg_t cla = {
		.cla_start = cr->cr_start,
		.cla_end = cr->cr_start + cr->cr_size,
		.cla_sector = sector,
		.cla_live = live,
		.cla_dead = dead
	};
	int error = space_map_iterate(sm, space_map_length(sm),
	    compact_load_cb, &cla);

	if (error != 0)
		return (error);

	if (zfs_range_tree_space(live) != cr->cr_phys.crp_live)
		return (SET_ERROR(EINVAL));

	zfs_range_tree_walk(live, compact_not_dead, &cla);

	if (zfs_range_tree_space(dead) >
	    cr->cr_phys.crp_sectors - cr->cr_phys.crp_live)
		return (SET_ERROR(EINVAL));
	return (0);
}

/*
 * Give sectors back to the metaslabs.  On RAID-Z they are not contiguous,
 * even when their data is next to each other in terms of the vdev's sectors.
 */
static void
compact_free_sectors(void *arg, uint64_t start, uint64_t size)
{
	vdev_t *vd = arg;
	uint64_t sector = compact_sector_size(vd);

	for (uint64_t offset = start; offset < start + size;
	    offset += sector) {
		dva_t dva = {{ 0 }};

		DVA_SET_VDEV(&dva, vd->vdev_id);
		DVA_SET_OFFSET(&dva, offset);
		DVA_SET_ASIZE(&dva, compact_sector_asize(vd));
		metaslab_free_dva(vd->vdev_spa, &dva, B_FALSE);
	}
}

static void
compact_region_condense(spa_t *spa, compact_vdev_t *cv, compact_region_t *cr,
    space_map_t *sm, zfs_range_tree_t *live, dmu_tx_t *tx)
{
	compact_region_phys_t *crp = &cr->cr_phys;

	if (zfs_range_tree_is_empty(live)) {
		space_map_free_obj(spa->spa_meta_objset, crp->crp_sm_object,
		    tx);
		memset(crp, 0, sizeof (*crp));
		spa_feature_decr(spa, SPA_FEATURE_COMPACTION, tx);
	} else {
		space_map_truncate(sm, compact_sm_blksz, tx);
		space_map_write(sm, live, SM_ALLOC, SM_NO_VDEVID, tx);
		crp->crp_sm_object = space_map_object(sm);
		crp->crp_freed = 0;
	}
	compact_region_write_phys(spa, cv, cr, tx);
}

static void
compact_region_reclaim(spa_t *spa, compact_vdev_t *cv, compact_region_t *cr,
    dmu_tx_t *tx)
{
	vdev_t *vd = vdev_lookup_top(spa, cv->cv_vdev_id);
	zfs_range_tree_t *live = compact_range_tree_create(cv, cr->cr_start);
	zfs_range_tree_t *dead = compact_range_tree_create(cv, cr->cr_start);
	space_map_t *sm = NULL;
	int error;

	error = space_map_open(&sm, spa->spa_meta_objset,
	    cr->cr_phys.crp_sm_object, cr->cr_start, cr->cr_size,
	    SPA_MINBLOCKSHIFT);
	if (error == 0) {
		error = compact_region_load(cr, compact_sector_size(vd), sm,
		    live, dead);
	}

	if (error != 0) {
		compact_region_set_damaged(spa, cv, cr, "can't load", error);
	} else {
		uint64_t space = zfs_range_tree_space(dead);

		spa_config_enter(spa, SCL_FREE, FTAG, RW_READER);
		zfs_range_tree_walk(dead, compact_free_sectors, vd);
		spa_config_exit(spa, SCL_FREE, FTAG);

		cr->cr_phys.crp_sectors -= space;
		cv->cv_dead -= space;
		compact_region_condense(spa, cv, cr, sm, live, tx);
	}

	if (sm != NULL)
		space_map_close(sm);
	zfs_range_tree_vacate(live, NULL, NULL);
	zfs_range_tree_destroy(live);
	zfs_range_tree_vacate(dead, NULL, NULL);
	zfs_range_tree_destroy(dead);
}

/*
 * When the pool is about to run out of space, take what there is.
 */
static boolean_t
compact_space_is_low(spa_t *spa)
{
	metaslab_class_t *mc = spa_normal_class(spa);
	uint64_t space = metaslab_class_get_space(mc);

	return (metaslab_class_get_alloc(mc) > space - (space >> 3));
}

static boolean_t
compact_region_should_reclaim(const compact_region_t *cr, boolean_t low)
{
	const compact_region_phys_t *crp = &cr->cr_phys;

	if (low || crp->crp_live == 0)
		return (B_TRUE);
	return (crp->crp_freed >=
	    crp->crp_sectors / 100 * zfs_compaction_reclaim_pct);
}

static void
compact_vdev_reclaim(spa_t *spa, compact_vdev_t *cv, uint_t *budget,
    dmu_tx_t *tx)
{
	boolean_t low = compact_space_is_low(spa);
	compact_region_t *cr, *next;

	for (cr = list_head(&cv->cv_freed); cr != NULL && *budget > 0;
	    cr = next) {
		next = list_next(&cv->cv_freed, cr);

		if (cr->cr_damaged) {
			list_remove(&cv->cv_freed, cr);
			continue;
		}
		if (!compact_region_should_reclaim(cr, low))
			continue;

		compact_region_reclaim(spa, cv, cr, tx);
		(*budget)--;
		if (cr->cr_phys.crp_sm_object == 0)
			compact_region_destroy(cv, cr);
		else
			list_remove(&cv->cv_freed, cr);
	}
}

static void
compact_vdev_sync(spa_t *spa, compact_vdev_t *cv, dmu_tx_t *tx)
{
	compact_region_t *cr;

	while ((cr = list_remove_head(&cv->cv_dirty)) != NULL) {
		if (cv->cv_map.cmp_object == 0)
			compact_vdev_write_map(spa, cv, tx);

		compact_region_sync(spa, cv, cr, tx);
		if (cr->cr_phys.crp_freed != 0 &&
		    !list_link_active(&cr->cr_freed_node))
			list_insert_tail(&cv->cv_freed, cr);
	}
}

/*
 * Called in each pass of spa_sync(), after the frees of that pass and before
 * the metaslabs are synced.  No packed block is written or freed at the same
 * time.
 */
void
compact_sync(spa_t *spa, dmu_tx_t *tx)
{
	struct spa_compact *sc = spa->spa_compact;
	uint_t budget = zfs_compaction_reclaim_regions;
	boolean_t reclaim = spa_sync_pass(spa) == 1 &&
	    !spa_has_checkpoint(spa) &&
	    dmu_tx_get_txg(tx) <= spa_freeze_txg(spa);

	if (avl_is_empty(&sc->sc_vdevs))
		return;

	rw_enter(&sc->sc_vdevs_lock, RW_READER);
	for (compact_vdev_t *cv = avl_first(&sc->sc_vdevs); cv != NULL;
	    cv = AVL_NEXT(&sc->sc_vdevs, cv)) {
		mutex_enter(&cv->cv_lock);
		compact_vdev_sync(spa, cv, tx);
		if (reclaim)
			compact_vdev_reclaim(spa, cv, &budget, tx);
		mutex_exit(&cv->cv_lock);
	}
	compact_update_dead_dspace(spa);
	rw_exit(&sc->sc_vdevs_lock);
}

/*
 * ==========================================================================
 * Loading
 * ==========================================================================
 */

static boolean_t
compact_region_phys_is_valid(spa_t *spa, vdev_t *vd,
    const compact_region_t *cr)
{
	const compact_region_phys_t *crp = &cr->cr_phys;
	dmu_object_info_t doi;

	if (crp->crp_sectors > cr->cr_size ||
	    P2PHASE(crp->crp_sectors, compact_sector_size(vd)) != 0 ||
	    crp->crp_live > crp->crp_sectors ||
	    P2PHASE(crp->crp_live, SPA_MINBLOCKSIZE) != 0)
		return (B_FALSE);

	return (dmu_object_info(spa->spa_meta_objset, crp->crp_sm_object,
	    &doi) == 0 && doi.doi_type == DMU_OT_SPACE_MAP);
}

static void
compact_region_attach(spa_t *spa, vdev_t *vd, compact_vdev_t *cv,
    uint64_t id, const compact_region_phys_t *crp)
{
	compact_region_t *cr = compact_region_create(cv, id);

	cr->cr_phys = *crp;
	if (!compact_region_phys_is_valid(spa, vd, cr)) {
		compact_region_set_damaged(spa, cv, cr, "bad entry", EINVAL);
		return;
	}
	cv->cv_dead += crp->crp_sectors - crp->crp_live;
	if (crp->crp_freed != 0)
		list_insert_tail(&cv->cv_freed, cr);
}

static int
compact_vdev_load_regions(spa_t *spa, vdev_t *vd, compact_vdev_t *cv)
{
	objset_t *mos = spa->spa_meta_objset;
	uint64_t object = cv->cv_map.cmp_object;
	uint64_t count, limit;
	dmu_object_info_t doi;
	int error = dmu_object_info(mos, object, &doi);

	if (error != 0)
		return (error);

	limit = (vd->vdev_asize >> cv->cv_map.cmp_region_shift) + 1;
	count = MIN(doi.doi_max_offset / sizeof (compact_region_phys_t),
	    limit);

	for (uint64_t id = 0; id < count && error == 0; id++) {
		compact_region_phys_t crp;

		error = dmu_read(mos, object, id * sizeof (crp),
		    sizeof (crp), &crp, DMU_READ_PREFETCH);
		if (error == 0 && crp.crp_sm_object != 0)
			compact_region_attach(spa, vd, cv, id, &crp);
	}
	return (error);
}

static int
compact_vdev_load(spa_t *spa, vdev_t *vd)
{
	compact_map_phys_t map;
	compact_vdev_t *cv;
	int error;

	if (vd->vdev_top_zap == 0)
		return (0);

	error = zap_lookup(spa->spa_meta_objset, vd->vdev_top_zap,
	    VDEV_TOP_ZAP_COMPACTION_MAP, sizeof (uint64_t),
	    COMPACT_MAP_WORDS, &map);
	if (error == ENOENT)
		return (0);
	if (error != 0)
		return (error);

	if (map.cmp_object == 0 || map.cmp_region_shift >= 63 ||
	    map.cmp_region_shift < vd->vdev_ashift)
		return (SET_ERROR(EINVAL));

	cv = compact_vdev_create(spa, vd->vdev_id, map.cmp_region_shift);
	cv->cv_map = map;
	mutex_enter(&cv->cv_lock);
	error = compact_vdev_load_regions(spa, vd, cv);
	mutex_exit(&cv->cv_lock);
	return (error);
}

static void
compact_queues_create(spa_t *spa)
{
	struct spa_compact *sc = spa->spa_compact;

	ASSERT0P(sc->sc_queues);
	sc->sc_nqueues = spa->spa_alloc_count * SPA_DVAS_PER_BP;
	sc->sc_queues = vmem_zalloc(sc->sc_nqueues * sizeof (compact_queue_t),
	    KM_SLEEP);
	for (uint_t i = 0; i < sc->sc_nqueues; i++) {
		compact_queue_t *cq = &sc->sc_queues[i];

		mutex_init(&cq->cq_lock, NULL, MUTEX_DEFAULT, NULL);
		list_create(&cq->cq_open, sizeof (compact_sector_t),
		    offsetof(compact_sector_t, cs_node));
	}
}

static void
compact_queues_destroy(spa_t *spa)
{
	struct spa_compact *sc = spa->spa_compact;

	if (sc->sc_queues == NULL)
		return;
	for (uint_t i = 0; i < sc->sc_nqueues; i++) {
		compact_queue_t *cq = &sc->sc_queues[i];

		ASSERT0(cq->cq_active);
		list_destroy(&cq->cq_open);
		mutex_destroy(&cq->cq_lock);
	}
	vmem_free(sc->sc_queues, sc->sc_nqueues * sizeof (compact_queue_t));
	sc->sc_queues = NULL;
	sc->sc_nqueues = 0;
}

void
compact_init(spa_t *spa)
{
	struct spa_compact *sc = kmem_zalloc(sizeof (*sc), KM_SLEEP);

	rw_init(&sc->sc_vdevs_lock, NULL, RW_DEFAULT, NULL);
	avl_create(&sc->sc_vdevs, compact_vdev_compare,
	    sizeof (compact_vdev_t), offsetof(compact_vdev_t, cv_node));
	mutex_init(&sc->sc_repair_lock, NULL, MUTEX_DEFAULT, NULL);
	avl_create(&sc->sc_repairs, compact_repair_compare,
	    sizeof (compact_repair_t), offsetof(compact_repair_t, crr_node));
	spa->spa_compact = sc;
}

void
compact_fini(spa_t *spa)
{
	struct spa_compact *sc = spa->spa_compact;

	compact_unload(spa);
	avl_destroy(&sc->sc_repairs);
	mutex_destroy(&sc->sc_repair_lock);
	avl_destroy(&sc->sc_vdevs);
	rw_destroy(&sc->sc_vdevs_lock);
	kmem_free(sc, sizeof (*sc));
	spa->spa_compact = NULL;
}

void
compact_create(spa_t *spa)
{
	compact_queues_create(spa);
}

int
compact_load(spa_t *spa)
{
	struct spa_compact *sc = spa->spa_compact;
	vdev_t *rvd = spa->spa_root_vdev;
	int error = 0;

	compact_queues_create(spa);

	rw_enter(&sc->sc_vdevs_lock, RW_WRITER);
	for (uint64_t c = 0; c < rvd->vdev_children && error == 0; c++)
		error = compact_vdev_load(spa, rvd->vdev_child[c]);
	if (error == 0)
		compact_update_dead_dspace(spa);
	rw_exit(&sc->sc_vdevs_lock);
	return (error);
}

void
compact_unload(spa_t *spa)
{
	struct spa_compact *sc = spa->spa_compact;
	compact_vdev_t *cv;

	while ((cv = avl_first(&sc->sc_vdevs)) != NULL) {
		avl_remove(&sc->sc_vdevs, cv);
		compact_vdev_destroy(cv);
	}
	compact_queues_destroy(spa);
	sc->sc_dead_dspace = 0;
	sc->sc_used = B_FALSE;
}

/*
 * Call func with each object of the MOS that compaction uses, for zdb.
 */
void
compact_walk_objects(spa_t *spa, compact_object_func_t *func, void *arg)
{
	struct spa_compact *sc = spa->spa_compact;

	for (compact_vdev_t *cv = avl_first(&sc->sc_vdevs); cv != NULL;
	    cv = AVL_NEXT(&sc->sc_vdevs, cv)) {
		func(arg, cv->cv_map.cmp_object, B_FALSE);
		for (compact_region_t *cr = avl_first(&cv->cv_regions);
		    cr != NULL; cr = AVL_NEXT(&cv->cv_regions, cr))
			func(arg, cr->cr_phys.crp_sm_object, B_TRUE);
	}
}

/*
 * Call func with the contents of each region, for zdb.
 */
int
compact_walk_regions(spa_t *spa, compact_region_func_t *func, void *arg)
{
	struct spa_compact *sc = spa->spa_compact;
	int worst = 0;

	for (compact_vdev_t *cv = avl_first(&sc->sc_vdevs); cv != NULL;
	    cv = AVL_NEXT(&sc->sc_vdevs, cv)) {
		vdev_t *vd = spa->spa_root_vdev->vdev_child[cv->cv_vdev_id];

		for (compact_region_t *cr = avl_first(&cv->cv_regions);
		    cr != NULL; cr = AVL_NEXT(&cv->cv_regions, cr)) {
			zfs_range_tree_t *live, *dead;
			space_map_t *sm = NULL;
			int error;

			live = compact_range_tree_create(cv, cr->cr_start);
			dead = compact_range_tree_create(cv, cr->cr_start);
			error = space_map_open(&sm, spa->spa_meta_objset,
			    cr->cr_phys.crp_sm_object, cr->cr_start,
			    cr->cr_size, SPA_MINBLOCKSHIFT);
			if (error == 0) {
				error = compact_region_load(cr,
				    compact_sector_size(vd), sm, live, dead);
			}
			if (error == 0) {
				func(arg, vd, &cr->cr_phys, live, dead);
			} else {
				worst = error;
			}
			if (sm != NULL)
				space_map_close(sm);
			zfs_range_tree_vacate(live, NULL, NULL);
			zfs_range_tree_destroy(live);
			zfs_range_tree_vacate(dead, NULL, NULL);
			zfs_range_tree_destroy(dead);
		}
	}
	return (worst);
}

/*
 * ==========================================================================
 * Writing
 * ==========================================================================
 */

/*
 * The largest block that can share a sector in this pool, or 0 if none can.
 * The normal class must have a single sector size, and must be able to
 * allocate just one sector; dRAID can not.
 */
uint64_t
compact_max_psize(spa_t *spa)
{
	uint64_t sector = 1ULL << spa->spa_max_ashift;

	if (spa->spa_compact->sc_queues == NULL ||
	    !spa_feature_is_enabled(spa, SPA_FEATURE_COMPACTION) ||
	    spa->spa_min_ashift != spa->spa_max_ashift ||
	    spa->spa_min_alloc != sector ||
	    sector <= SPA_MINBLOCKSIZE)
		return (0);

	return (sector - SPA_MINBLOCKSIZE);
}

static inline uint64_t
compact_zio_size(const zio_t *zio)
{
	return (P2ROUNDUP_TYPED(zio->io_size, SPA_MINBLOCKSIZE, uint64_t));
}

static compact_sector_t *
compact_sector_create(compact_queue_t *cq, uint64_t size)
{
	compact_sector_t *cs = kmem_zalloc(offsetof(compact_sector_t,
	    cs_zio[size >> SPA_MINBLOCKSHIFT]), KM_SLEEP);

	cs->cs_queue = cq;
	cs->cs_size = size;
	return (cs);
}

static void
compact_sector_destroy(compact_sector_t *cs)
{
	kmem_free(cs, offsetof(compact_sector_t,
	    cs_zio[cs->cs_size >> SPA_MINBLOCKSHIFT]));
}

/*
 * Set the block pointer of a write from that of its sector.
 */
static void
compact_bp_fill(zio_t *zio, const blkptr_t *sbp, uint64_t offset,
    uint64_t size, uint64_t sector)
{
	blkptr_t *bp = zio->io_bp;
	uint64_t txg = zio->io_txg;

	for (int d = 0; d < BP_GET_NDVAS(sbp); d++) {
		const dva_t *sdva = &sbp->blk_dva[d];
		dva_t *dva = &bp->blk_dva[d];

		ASSERT(!DVA_GET_GANG(sdva));
		ASSERT0(DVA_GET_ASIZE(sdva) % sector);
		DVA_SET_VDEV(dva, DVA_GET_VDEV(sdva));
		DVA_SET_OFFSET(dva, DVA_GET_OFFSET(sdva) + offset);
		DVA_SET_ASIZE(dva, DVA_GET_ASIZE(sdva) / sector * size);
		DVA_SET_GANG(dva, 0);
	}

	/* As in zio_dva_allocate(). */
	if (zio->io_prop.zp_rewrite) {
		BP_SET_BIRTH(bp, BP_GET_LOGICAL_BIRTH(&zio->io_bp_orig), txg);
		BP_SET_REWRITE(bp, 1);
	} else {
		BP_SET_BIRTH(bp, txg, 0);
	}
}

static void
compact_sector_ready(zio_t *sio)
{
	compact_sector_t *cs = sio->io_private;
	uint64_t offset = 0;

	if (sio->io_error != 0)
		return;

	if (cs->cs_count > 1)
		sio->io_spa->spa_compact->sc_used = B_TRUE;

	for (uint_t i = 0; i < cs->cs_count; i++) {
		zio_t *zio = cs->cs_zio[i];
		uint64_t size = compact_zio_size(zio);

		if (i == cs->cs_count - 1)
			size = cs->cs_size - offset;
		compact_bp_fill(zio, sio->io_bp, offset, size, cs->cs_size);
		offset += size;
	}
}

static void compact_sector_issue(compact_sector_t *cs);

static void
compact_issue_list(list_t *list)
{
	compact_sector_t *cs;

	while ((cs = list_remove_head(list)) != NULL)
		compact_sector_issue(cs);
	list_destroy(list);
}

static void
compact_list_create(list_t *list)
{
	list_create(list, sizeof (compact_sector_t),
	    offsetof(compact_sector_t, cs_node));
}

/*
 * The writes that share the sector get its error, if there was one, as that
 * of a child, and are reexecuted from the start.  Otherwise they own what
 * has been allocated for them, and zio_done() has to free it should one be
 * reexecuted for another reason.
 */
static void
compact_sector_done(zio_t *sio)
{
	compact_sector_t *cs = sio->io_private;
	compact_queue_t *cq = cs->cs_queue;
	list_t issue;

	if (sio->io_error == 0 && cs->cs_count > 1) {
		for (int d = 0; d < BP_GET_NDVAS(sio->io_bp); d++) {
			compact_alloc_dva(sio->io_spa,
			    &sio->io_bp->blk_dva[d], cs->cs_size);
		}
	}
	for (uint_t i = 0; sio->io_error == 0 && i < cs->cs_count; i++)
		cs->cs_zio[i]->io_gang_leader = cs->cs_zio[i];
	compact_sector_destroy(cs);
	abd_free(sio->io_abd);

	compact_list_create(&issue);
	mutex_enter(&cq->cq_lock);
	ASSERT3U(cq->cq_active, >, 0);
	if (--cq->cq_active == 0) {
		list_move_tail(&issue, &cq->cq_open);
		cq->cq_active = cq->cq_nopen;
		cq->cq_nopen = 0;
	}
	mutex_exit(&cq->cq_lock);
	compact_issue_list(&issue);
}

static abd_t *
compact_sector_fill(const compact_sector_t *cs)
{
	abd_t *abd = abd_alloc_for_io(cs->cs_size, B_FALSE);
	uint64_t offset = 0;

	for (uint_t i = 0; i < cs->cs_count; i++) {
		zio_t *zio = cs->cs_zio[i];

		abd_copy_off(abd, zio->io_abd, offset, 0, zio->io_size);
		offset += zio->io_size;
		uint64_t pad = compact_zio_size(zio) - zio->io_size;
		abd_zero_off(abd, offset, pad);
		offset += pad;
	}
	abd_zero_off(abd, offset, cs->cs_size - offset);
	return (abd);
}

/*
 * Write a sector.  Like a DDT child, this zio does a part of the work of
 * several logical writes, that all wait for it to become ready and done.
 */
static void
compact_sector_issue(compact_sector_t *cs)
{
	zio_t *first = cs->cs_zio[0];
	spa_t *spa = first->io_spa;
	blkptr_t *bp = &cs->cs_bp;
	zio_prop_t zp = { 0 };

	zp.zp_checksum = ZIO_CHECKSUM_OFF;
	zp.zp_compress = ZIO_COMPRESS_OFF;
	zp.zp_type = DMU_OT_PLAIN_FILE_CONTENTS;
	zp.zp_storage_type = DMU_OT_NONE;
	zp.zp_copies = first->io_prop.zp_copies;
	zp.zp_gang_copies = first->io_prop.zp_copies;
	zp.zp_byteorder = ZFS_HOST_BYTEORDER;

	BP_ZERO(bp);
	BP_SET_LSIZE(bp, cs->cs_size);
	BP_SET_PSIZE(bp, cs->cs_size);
	BP_SET_TYPE(bp, zp.zp_type);
	BP_SET_LEVEL(bp, 0);
	BP_SET_COMPRESS(bp, zp.zp_compress);
	BP_SET_CHECKSUM(bp, zp.zp_checksum);
	BP_SET_BYTEORDER(bp, ZFS_HOST_BYTEORDER);

	zio_t *sio = zio_write(first, spa, first->io_txg, bp,
	    compact_sector_fill(cs), cs->cs_size, cs->cs_size, &zp,
	    compact_sector_ready, NULL, compact_sector_done, cs,
	    first->io_priority, ZIO_DDT_CHILD_FLAGS(first),
	    &first->io_bookmark);
	sio->io_allocator = first->io_allocator;
	sio->io_metaslab_class = spa_normal_class(spa);
	for (uint_t i = 1; i < cs->cs_count; i++)
		zio_add_child(cs->cs_zio[i], sio);

	/*
	 * They only go as far as ZIO_STAGE_READY now.  None can complete, and
	 * cs can't go away, before the sector has been written.
	 */
	for (uint_t i = 0; i < cs->cs_count; i++)
		zio_execute(cs->cs_zio[i]);
	zio_nowait(sio);
}

/*
 * The open sector that this fits best, if any.
 */
static compact_sector_t *
compact_queue_find(compact_queue_t *cq, uint64_t size)
{
	compact_sector_t *best = NULL;

	for (compact_sector_t *cs = list_head(&cq->cq_open); cs != NULL;
	    cs = list_next(&cq->cq_open, cs)) {
		if (cs->cs_size - cs->cs_used >= size &&
		    (best == NULL || cs->cs_used > best->cs_used))
			best = cs;
	}
	return (best);
}

static void
compact_queue_close(compact_queue_t *cq, compact_sector_t *cs, list_t *issue)
{
	list_remove(&cq->cq_open, cs);
	cq->cq_nopen--;
	cq->cq_active++;
	list_insert_tail(issue, cs);
}

static compact_sector_t *
compact_queue_fullest(compact_queue_t *cq)
{
	return (compact_queue_find(cq, 0));
}

/*
 * ZIO_STAGE_COMPACT.  Hand the zio over to a shared sector, after which it
 * is not ours any more.
 */
zio_t *
compact_zio_write(zio_t *zio)
{
	spa_t *spa = zio->io_spa;
	struct spa_compact *sc = spa->spa_compact;
	uint64_t size = compact_zio_size(zio);
	uint64_t max = compact_max_psize(spa);
	compact_sector_t *cs;
	compact_queue_t *cq;
	list_t issue;

	ASSERT3U(zio->io_child_type, ==, ZIO_CHILD_LOGICAL);

	/*
	 * The special class may have a sector size of its own, and the normal
	 * class may have got a second one since the size was chosen.
	 */
	if (size > max ||
	    spa_preferred_class(spa, zio) != spa_normal_class(spa))
		return (zio);

	ASSERT(ZIO_HAS_ALLOCATOR(zio));
	cq = &sc->sc_queues[(zio->io_allocator * SPA_DVAS_PER_BP +
	    zio->io_prop.zp_copies - 1) % sc->sc_nqueues];
	zio->io_pipeline = ZIO_INTERLOCK_PIPELINE;

	compact_list_create(&issue);
	mutex_enter(&cq->cq_lock);
	cs = compact_queue_find(cq, size);
	if (cs == NULL) {
		cs = compact_sector_create(cq, max + SPA_MINBLOCKSIZE);
		list_insert_tail(&cq->cq_open, cs);
		cq->cq_nopen++;
	}
	cs->cs_zio[cs->cs_count++] = zio;
	cs->cs_used += size;

	if (cs->cs_used == cs->cs_size || cq->cq_active == 0)
		compact_queue_close(cq, cs, &issue);
	else if (cq->cq_nopen > COMPACT_OPEN_MAX)
		compact_queue_close(cq, compact_queue_fullest(cq), &issue);
	mutex_exit(&cq->cq_lock);

	compact_issue_list(&issue);
	return (NULL);
}

/*
 * ==========================================================================
 * Reading and repair
 * ==========================================================================
 */

/*
 * Tell whether an I/O to a top-level vdev, for less than a sector, is for a
 * packed block.
 */
boolean_t
compact_zio_is_packed(zio_t *zio)
{
	vdev_t *vd = zio->io_vd;
	const blkptr_t *bp = zio->io_bp;
	uint64_t offset = zio->io_offset;
	uint64_t sector = compact_sector_size(vd);

	if (bp == NULL || !compact_in_use(zio->io_spa) ||
	    P2PHASE(offset, sector) + zio->io_size > sector)
		return (B_FALSE);

	if (vd->vdev_ops->vdev_op_leaf)
		offset -= VDEV_LABEL_START_SIZE;

	for (int d = 0; d < BP_GET_NDVAS(bp); d++) {
		const dva_t *dva = &bp->blk_dva[d];

		if (DVA_GET_VDEV(dva) == vd->vdev_id &&
		    DVA_GET_OFFSET(dva) == offset)
			return (compact_dva_is_packed(vd, dva));
	}
	return (B_FALSE);
}

/*
 * The rest of the sector is in: put the block into it, and go on to write
 * all of it.  If it could not be read, the other blocks are lost on this
 * leaf anyway, and what we have of them is better than nothing.
 */
static void
compact_repair_read_done(zio_t *rio)
{
	zio_t *zio = rio->io_private;

	if (rio->io_error == 0) {
		abd_copy_off(rio->io_abd, zio->io_abd, zio->io_packed_off,
		    zio->io_packed_off, zio->io_packed_size);
		zio_push_transform(zio, rio->io_abd, zio->io_size,
		    zio->io_size, NULL);
	} else {
		abd_free(rio->io_abd);
	}
	zio->io_packed_size = 0;
	zio_vdev_io_reissue(zio);
	zio_interrupt(zio);
}

static boolean_t
compact_repair_enter(zio_t *zio)
{
	struct spa_compact *sc = zio->io_spa->spa_compact;
	compact_repair_t *crr = kmem_zalloc(sizeof (*crr), KM_SLEEP);
	compact_waiter_t *cw = kmem_zalloc(sizeof (*cw), KM_SLEEP);
	compact_repair_t *busy;
	avl_index_t where;

	crr->crr_vd = zio->io_vd;
	crr->crr_offset = zio->io_offset;
	list_create(&crr->crr_waiters, sizeof (compact_waiter_t),
	    offsetof(compact_waiter_t, cw_node));

	mutex_enter(&sc->sc_repair_lock);
	busy = avl_find(&sc->sc_repairs, crr, &where);
	if (busy != NULL) {
		cw->cw_zio = zio;
		list_insert_tail(&busy->crr_waiters, cw);
	} else {
		avl_insert(&sc->sc_repairs, crr, where);
		zio->io_packed_repair = crr;
	}
	mutex_exit(&sc->sc_repair_lock);

	if (busy == NULL) {
		kmem_free(cw, sizeof (*cw));
		return (B_TRUE);
	}
	list_destroy(&crr->crr_waiters);
	kmem_free(crr, sizeof (*crr));
	return (B_FALSE);
}

/*
 * Called for the repair of a packed block on a leaf vdev, before the write
 * is issued.  Returns B_TRUE if the zio will be reissued later.
 */
boolean_t
compact_repair_start(zio_t *zio)
{
	vdev_t *vd = zio->io_vd;

	ASSERT(vd->vdev_ops->vdev_op_leaf);
	ASSERT3U(zio->io_type, ==, ZIO_TYPE_WRITE);
	ASSERT3U(zio->io_size, ==, compact_sector_size(vd->vdev_top));

	if (!compact_repair_enter(zio))
		return (B_TRUE);

	if (!vdev_readable(vd)) {
		zio->io_packed_size = 0;
		return (B_FALSE);
	}

	zio_nowait(zio_vdev_delegated_io(vd, zio->io_offset,
	    abd_alloc_for_io(zio->io_size, B_FALSE), zio->io_size,
	    ZIO_TYPE_READ, ZIO_PRIORITY_ASYNC_READ, 0,
	    compact_repair_read_done, zio));
	return (B_TRUE);
}

void
compact_repair_done(zio_t *zio)
{
	struct spa_compact *sc = zio->io_spa->spa_compact;
	compact_repair_t *crr = zio->io_packed_repair;
	compact_waiter_t *cw;

	zio->io_packed_repair = NULL;

	mutex_enter(&sc->sc_repair_lock);
	avl_remove(&sc->sc_repairs, crr);
	mutex_exit(&sc->sc_repair_lock);

	/* Nobody can find it any more.  Let those waiting try again. */
	while ((cw = list_remove_head(&crr->crr_waiters)) != NULL) {
		zio_vdev_io_reissue(cw->cw_zio);
		zio_interrupt(cw->cw_zio);
		kmem_free(cw, sizeof (*cw));
	}
	list_destroy(&crr->crr_waiters);
	kmem_free(crr, sizeof (*crr));
}

ZFS_MODULE_PARAM(zfs, zfs_, compaction_reclaim_pct, UINT, ZMOD_RW,
	"Percentage of a region to be freed before its sectors are reclaimed");

ZFS_MODULE_PARAM(zfs, zfs_, compaction_reclaim_regions, UINT, ZMOD_RW,
	"Compaction regions to reclaim per txg");
