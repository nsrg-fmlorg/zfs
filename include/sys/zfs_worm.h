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

#include <sys/dsl_worm.h>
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

/*
 * Whether that does not apply to writing to the end of the file.
 */
static inline boolean_t
zfs_worm_append_only(const znode_t *zp)
{
	return ((zp->z_pflags & (ZFS_WORM | ZFS_WORM_APPEND)) ==
	    (ZFS_WORM | ZFS_WORM_APPEND));
}

int zfs_worm_refuse(znode_t *zp, dsl_worm_refusal_t what);
int zfs_worm_check_open(znode_t *zp, boolean_t append);
int zfs_worm_check_remove(znode_t *dzp, znode_t *zp);
nvlist_t *zfs_worm_remove_begin(znode_t *zp);
void zfs_worm_remove_end(znode_t *zp, nvlist_t *nvl, int result, dmu_tx_t *tx);
int zfs_worm_check_rename(znode_t *szp, znode_t *tzp, boolean_t exchange);
int zfs_worm_commit(znode_t *zp, uint64_t period, boolean_t append);
int zfs_worm_admin(znode_t *zp, uint32_t cmd, uint64_t period, cred_t *cr);
int zfs_worm_check_args(const zfs_worm_args_t *zwa);
int zfs_worm_status(znode_t *zp, zfs_worm_args_t *zwa);

void zfs_worm_forget_hold(znode_t *zp, dmu_tx_t *tx);
void zfs_worm_forget(znode_t *zp, dmu_tx_t *tx);

int zfs_worm_set_prop(zfsvfs_t *zfsvfs, zfs_prop_t prop, uint64_t val);

/*
 * What a file looked like, and since when that is so on the WORM clock of the
 * dataset, in nanoseconds.  This is what is stored in WORM_PENDING.
 */
typedef struct zfs_worm_note {
	uint64_t	zwn_clock;
	uint64_t	zwn_ctime[2];
	uint64_t	zwn_size;
} zfs_worm_note_t;

static inline boolean_t
zfs_worm_note_same(const zfs_worm_note_t *a, const zfs_worm_note_t *b)
{
	return (a->zwn_ctime[0] == b->zwn_ctime[0] &&
	    a->zwn_ctime[1] == b->zwn_ctime[1] && a->zwn_size == b->zwn_size);
}

void zfs_worm_auto_start(zfsvfs_t *zfsvfs);
void zfs_worm_auto_stop(zfsvfs_t *zfsvfs);
int zfs_worm_autocommit(znode_t *zp, const zfs_worm_note_t *zwn);
int zfs_worm_autocommit_file(znode_t *zp, const zfs_worm_note_t *zwn);

#ifdef	__cplusplus
}
#endif

#endif /* _SYS_ZFS_WORM_H */
