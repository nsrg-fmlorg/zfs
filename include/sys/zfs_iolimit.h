// SPDX-License-Identifier: CDDL-1.0
/*
 * CDDL HEADER START
 *
 * The contents of this file are subject to the terms of the
 * Common Development and Distribution License (the "License").
 * You may not use this file except in compliance with the License.
 *
 * You can obtain a copy of the license at usr/src/OPENSOLARIS.LICENSE
 * or http://www.opensolaris.org/os/licensing.
 * See the License for the specific language governing permissions
 * and limitations under the License.
 *
 * When distributing Covered Code, include this CDDL HEADER in each
 * file and include the License file at usr/src/OPENSOLARIS.LICENSE.
 * If applicable, add the following below this CDDL HEADER, with the
 * fields enclosed by brackets "[]" replaced with your own identifying
 * information: Portions Copyright [yyyy] [name of copyright owner]
 *
 * CDDL HEADER END
 */

/*
 * Copyright (c) 2024 The FreeBSD Foundation
 *
 * This software was developed by Pawel Dawidek <pawel@dawidek.net>
 * under sponsorship from the FreeBSD Foundation.
 */

#ifndef _SYS_ZFS_IOLIMIT_H
#define	_SYS_ZFS_IOLIMIT_H

#include <sys/dmu_objset.h>

#ifdef	__cplusplus
extern "C" {
#endif

struct zfs_iolimit;

#define	ZFS_IOLIMIT_BW_READ	0
#define	ZFS_IOLIMIT_BW_WRITE	1
#define	ZFS_IOLIMIT_BW_TOTAL	2
#define	ZFS_IOLIMIT_OP_READ	3
#define	ZFS_IOLIMIT_OP_WRITE	4
#define	ZFS_IOLIMIT_OP_TOTAL	5
#define	ZFS_IOLIMIT_FIRST	ZFS_IOLIMIT_BW_READ
#define	ZFS_IOLIMIT_LAST	ZFS_IOLIMIT_OP_TOTAL
#define	ZFS_IOLIMIT_NTYPES	(ZFS_IOLIMIT_LAST + 1)

/*
 * The time a charged request has to wait for, valid as long as the limits it
 * was computed from.
 */
typedef struct zfs_iolimit_wait {
	spa_t		*iw_spa;
	hrtime_t	iw_until;	/* 0 if there is no need to wait */
	uint64_t	iw_gen;		/* spa_iolimit_gen when charged */
} zfs_iolimit_wait_t;

/*
 * Collects what a thread owes for the blocks it had to read, so that it waits
 * for those and nobody waits for reading what is cached.
 */
typedef struct zfs_iolimit_miss {
	zfs_iolimit_wait_t	im_iw;
	boolean_t		im_active;
	struct zfs_iolimit_miss	*im_prev;
} zfs_iolimit_miss_t;

void zfs_iolimit_init(void);
void zfs_iolimit_fini(void);

boolean_t zfs_prop_is_iolimit(zfs_prop_t prop);
zfs_prop_t zfs_iolimit_type_to_prop(int type);

struct zfs_iolimit *zfs_iolimit_update(struct zfs_iolimit *iol,
    const uint64_t *limits, boolean_t physical, boolean_t sendrecv);
void zfs_iolimit_free(struct zfs_iolimit *iol);

int zfs_iolimit_data_read(objset_t *os, size_t blocksize, size_t bytes);
int zfs_iolimit_data_write(objset_t *os, size_t blocksize, size_t bytes);
int zfs_iolimit_data_copy(objset_t *srcos, objset_t *dstos, size_t blocksize,
    size_t bytes);
int zfs_iolimit_send(objset_t *os, size_t bytes);
int zfs_iolimit_receive(objset_t *os, size_t bytes);
int zfs_iolimit_metadata_read(objset_t *os);
int zfs_iolimit_metadata_write(objset_t *os);

#if defined(__FreeBSD__) && defined(_KERNEL)
size_t zfs_iolimit_take_paid(objset_t *os, boolean_t write);
void zfs_iolimit_keep_paid(objset_t *os, boolean_t write, size_t bytes);
#else
/* Whoever faults is not going to be back. */
#define	zfs_iolimit_take_paid(os, write)	((size_t)0)
#define	zfs_iolimit_keep_paid(os, write, bytes)	((void) (bytes))
#endif

void zfs_iolimit_data_read_nofail(objset_t *os, size_t blocksize,
    size_t bytes);
void zfs_iolimit_data_write_nofail(objset_t *os, size_t blocksize,
    size_t bytes);
void zfs_iolimit_metadata_write_nofail(objset_t *os);

void zfs_iolimit_charge(objset_t *os, boolean_t write, size_t blocksize,
    size_t bytes, zfs_iolimit_wait_t *iw);
hrtime_t zfs_iolimit_remaining(const zfs_iolimit_wait_t *iw);
void zfs_iolimit_wait(const zfs_iolimit_wait_t *iw);

void zfs_iolimit_miss_enter(objset_t *os, zfs_iolimit_miss_t *im);
int zfs_iolimit_miss_settle(zfs_iolimit_miss_t *im);
void zfs_iolimit_miss_exit(zfs_iolimit_miss_t *im);
void zfs_iolimit_miss(objset_t *os, const blkptr_t *bp);
void zfs_iolimit_send_miss(objset_t *os, const blkptr_t *bp);

void zfs_iolimit_written(objset_t *os, uint64_t bytes);
void zfs_iolimit_synced(objset_t *os);

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_ZFS_IOLIMIT_H */
