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

#ifndef	_SYS_ZFS_WORM_H
#define	_SYS_ZFS_WORM_H

#include <sys/fs/zfs.h>
#include <sys/zfs_vfsops.h>
#include <sys/zfs_znode.h>

#ifdef	__cplusplus
extern "C" {
#endif

void zfs_worm_init(void);
void zfs_worm_fini(void);

/*
 * Whether the file is committed, and cannot be changed any more.  Everything
 * that is in the ZIL was checked before it was logged, so let it be replayed.
 */
static inline boolean_t
zfs_worm_frozen(const znode_t *zp)
{
	return ((zp->z_pflags & ZFS_WORM) != 0 && !ZTOZSB(zp)->z_replay);
}

boolean_t zfs_worm_retained(znode_t *zp);
int zfs_worm_check_rename(znode_t *szp, znode_t *tzp, boolean_t exchange);
int zfs_worm_commit(znode_t *zp, uint64_t period);
int zfs_worm_check_args(const zfs_worm_args_t *zwa);
int zfs_worm_status(znode_t *zp, zfs_worm_args_t *zwa);

void zfs_worm_forget_hold(znode_t *zp, dmu_tx_t *tx);
void zfs_worm_forget(znode_t *zp, dmu_tx_t *tx);

int zfs_worm_set_prop(zfsvfs_t *zfsvfs, zfs_prop_t prop, uint64_t val);

#ifdef	__cplusplus
}
#endif

#endif /* _SYS_ZFS_WORM_H */
