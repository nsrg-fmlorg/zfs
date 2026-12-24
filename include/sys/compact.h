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

#ifndef _SYS_COMPACT_H
#define	_SYS_COMPACT_H

#include <sys/spa.h>
#include <sys/zio.h>
#include <sys/range_tree.h>

#ifdef	__cplusplus
extern "C" {
#endif

/*
 * On disk, a region of a top-level vdev is described by one of these, in
 * the array that VDEV_TOP_ZAP_COMPACTION_MAP points at.  The space map has
 * units of SPA_MINBLOCKSIZE.  All sizes are in bytes of data, that is
 * without the parity of a RAID-Z vdev.
 */
typedef struct compact_region_phys {
	uint64_t	crp_sm_object;	/* space map of the live blocks */
	uint64_t	crp_sectors;	/* shared sectors held */
	uint64_t	crp_live;	/* of which in use by blocks */
	uint64_t	crp_freed;	/* freed since the map was condensed */
} compact_region_phys_t;

/* The value of VDEV_TOP_ZAP_COMPACTION_MAP. */
typedef struct compact_map_phys {
	uint64_t	cmp_object;	/* array of compact_region_phys_t */
	uint64_t	cmp_region_shift;
} compact_map_phys_t;

typedef void (compact_object_func_t)(void *arg, uint64_t object,
    boolean_t is_space_map);
typedef void (compact_region_func_t)(void *arg, vdev_t *vd,
    const compact_region_phys_t *crp, zfs_range_tree_t *live,
    zfs_range_tree_t *dead);

extern void compact_init(spa_t *spa);
extern void compact_fini(spa_t *spa);
extern void compact_create(spa_t *spa);
extern int compact_load(spa_t *spa);
extern void compact_unload(spa_t *spa);
extern void compact_sync(spa_t *spa, dmu_tx_t *tx);
extern uint64_t compact_get_dead_dspace(spa_t *spa);

extern boolean_t compact_dva_is_packed(vdev_t *vd, const dva_t *dva);
extern boolean_t compact_dva_is_valid(vdev_t *vd, const dva_t *dva,
    uint64_t psize);
extern boolean_t compact_bp_is_packed(spa_t *spa, const blkptr_t *bp);
extern uint64_t compact_dva_data_size(vdev_t *vd, const dva_t *dva);
extern void compact_free_dva(vdev_t *vd, const dva_t *dva);

extern uint64_t compact_max_psize(spa_t *spa);
extern boolean_t compact_zio_is_packed(zio_t *zio);
extern zio_t *compact_zio_write(zio_t *zio);
extern boolean_t compact_repair_start(zio_t *zio);
extern void compact_repair_done(zio_t *zio);

extern void compact_walk_objects(spa_t *spa, compact_object_func_t *func,
    void *arg);
extern int compact_walk_regions(spa_t *spa, compact_region_func_t *func,
    void *arg);

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_COMPACT_H */
