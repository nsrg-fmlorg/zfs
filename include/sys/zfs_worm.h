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

#ifdef	__cplusplus
extern "C" {
#endif

void zfs_worm_init(void);
void zfs_worm_fini(void);

int zfs_worm_set_prop(zfsvfs_t *zfsvfs, zfs_prop_t prop, uint64_t val);

#ifdef	__cplusplus
}
#endif

#endif /* _SYS_ZFS_WORM_H */
