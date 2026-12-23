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

#ifndef	_ZFS_WORMUTIL_H
#define	_ZFS_WORMUTIL_H

/* returned by zfs_worm_command() if it was not used properly */
#define	ZFS_WORM_USAGE	2

int zfs_worm_command(int argc, char **argv);
int zfs_worm_do_log(int argc, char **argv);
int zfs_worm_do_fingerprint(int argc, char **argv);
int zfs_worm_do_verify(int argc, char **argv);

#endif	/* _ZFS_WORMUTIL_H */
