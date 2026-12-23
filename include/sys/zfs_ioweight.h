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

#ifndef _SYS_ZFS_IOWEIGHT_H
#define	_SYS_ZFS_IOWEIGHT_H

#include <sys/zfs_context.h>
#include <sys/avl.h>

#ifdef	__cplusplus
extern "C" {
#endif

#define	ZFS_IOWEIGHT_MIN	1
#define	ZFS_IOWEIGHT_MAX	1000
#define	ZFS_IOWEIGHT_DEFAULT	100

/*
 * One group per dataset that ioweight is set on. Group 0 is for everything
 * else. A set of groups has to fit in a uint64_t.
 */
#define	ZFS_IOWEIGHT_GROUPS	64

typedef struct zfs_ioweight_group {
	char		*ig_name;	/* the dataset, NULL if unused */
	uint64_t	ig_refs;	/* members in ziw_members */
	uint64_t	ig_weight;
} zfs_ioweight_group_t;

/* The groups of a pool and the datasets in them. */
typedef struct zfs_ioweight {
	krwlock_t		ziw_lock;
	uint64_t		ziw_active;	/* number of ziw_members */
	avl_tree_t		ziw_members;
	zfs_ioweight_group_t	ziw_groups[ZFS_IOWEIGHT_GROUPS];
} zfs_ioweight_t;

void zfs_ioweight_init(zfs_ioweight_t *ziw);
void zfs_ioweight_fini(zfs_ioweight_t *ziw);

void zfs_ioweight_join(zfs_ioweight_t *ziw, uint64_t objset, const void *owner,
    const char *name, uint64_t weight);
void zfs_ioweight_leave(zfs_ioweight_t *ziw, uint64_t objset,
    const void *owner);

uint8_t zfs_ioweight_lookup(zfs_ioweight_t *ziw, uint64_t objset);
uint64_t zfs_ioweight_get(zfs_ioweight_t *ziw, uint8_t group);

/*
 * Weights cost nothing until there is one. This may be out of date by the time
 * it is used, and that is fine: it only decides about sharing.
 */
static inline boolean_t
zfs_ioweight_active(zfs_ioweight_t *ziw)
{
	return (atomic_load_64(&ziw->ziw_active) != 0);
}

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_ZFS_IOWEIGHT_H */
