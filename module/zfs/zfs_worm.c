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
#include <sys/dsl_worm.h>
#include <sys/zap.h>
#include <sys/zfs_vfsops.h>
#include <sys/zfs_worm.h>
#include <sys/zfs_znode.h>
#include <zfs_prop.h>

/*
 * Serializes changes of the WORM state in the master node.  The teardown lock
 * is not enough for that, as an unmounted filesystem can have more than one
 * zfsvfs.
 */
static kmutex_t zfs_worm_state_lock;

/*
 * On a compliance filesystem, a property can only be changed to something that
 * is at least as strict.
 */
static boolean_t
zfs_worm_prop_allowed(const dsl_worm_state_t *dws, zfs_prop_t prop,
    uint64_t val)
{
	if (dws->dws_mode != ZFS_WORM_COMPLIANCE)
		return (B_TRUE);

	switch (prop) {
	case ZFS_PROP_WORM:
		return (val == ZFS_WORM_COMPLIANCE);
	case ZFS_PROP_WORMRETENTION:
		return (val >= dws->dws_retention);
	case ZFS_PROP_WORMRETENTIONMIN:
		return (val >= dws->dws_retention_min);
	case ZFS_PROP_WORMRETENTIONMAX:
		return (val == 0 || (dws->dws_retention_max != 0 &&
		    val >= dws->dws_retention_max));
	default:
		return (B_FALSE);
	}
}

int
zfs_worm_set_prop(zfsvfs_t *zfsvfs, zfs_prop_t prop, uint64_t val)
{
	objset_t *os = zfsvfs->z_os;
	const char *propname = zfs_prop_to_name(prop);
	dsl_worm_state_t dws;
	dmu_tx_t *tx;
	int error;

	if (!dsl_worm_prop_valid(prop, val))
		return (SET_ERROR(EINVAL));

	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, MASTER_NODE_OBJ, B_TRUE, propname);
	error = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (error != 0) {
		dmu_tx_abort(tx);
		return (error);
	}

	mutex_enter(&zfs_worm_state_lock);
	error = dsl_worm_state_get(os, &dws);
	if (error == 0 && !zfs_worm_prop_allowed(&dws, prop, val))
		error = SET_ERROR(ZFS_ERR_WORM_RETAINED);
	if (error == 0) {
		error = zap_update(os, MASTER_NODE_OBJ, propname,
		    sizeof (val), 1, &val, tx);
	}
	mutex_exit(&zfs_worm_state_lock);

	dmu_tx_commit(tx);
	return (error);
}

void
zfs_worm_init(void)
{
	mutex_init(&zfs_worm_state_lock, NULL, MUTEX_DEFAULT, NULL);
}

void
zfs_worm_fini(void)
{
	mutex_destroy(&zfs_worm_state_lock);
}
