// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
 */

/*
 * Synchronous replication of volumes.
 *
 * A sync write to a primary volume completes only once it is also durable in
 * another pool, normally on another host.
 *
 * What is sent
 *
 *	The log records (itxs) that every write already creates for the ZIL.
 *	It is not enough to send what the ZIL writes out.  An itx is dropped
 *	from the ZIL as soon as its txg syncs, because the local pool has the
 *	data by then, and zil_commit() has nothing left to write for it.  The
 *	peer would never see that write, although the fsync() that covers it
 *	succeeds.  Nor does the ZIL see anything while it is suspended, or
 *	when zil_commit() falls back to txg_wait_synced().  So a copy of
 *	every itx is queued here at the time it is assigned, and zil_commit()
 *	waits for the acknowledgement of all that were assigned before it.
 *	That wait is in one place and does not depend on how the local pool
 *	made the data durable.
 *
 *	Records without data are read back when they are sent.  That may
 *	return a later write, which is fine: the later write has its own
 *	record, and nobody was told that it is durable yet.
 *
 * How the two sides get in step
 *
 *	"source" starts to queue.  Then a snapshot is taken and sent with an
 *	ordinary, usually incremental, zfs send.  "start" names that snapshot,
 *	drops the records whose txg is in it, and sends the rest.  The same
 *	is done after every disconnect, so a queue never has to outlive a
 *	connection, and may be dropped when it grows too large.
 *
 * Who may write
 *
 *	See SYNCREPL_FLAG_* in sys/zfs_syncrepl.h.  At any time at most one
 *	side is either a primary that completes sync writes on its own, or a
 *	secondary that can be promoted without force.  All changes to the
 *	stored state go through syncrepl_transition().
 */

#include <sys/zfs_context.h>
#include <sys/zfs_syncrepl.h>
#include <sys/dmu.h>
#include <sys/dmu_impl.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_tx.h>
#include <sys/dnode.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_synctask.h>
#include <sys/byteorder.h>
#include <sys/random.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/zfs_file.h>
#include <sys/zil.h>
#include <sys/zil_impl.h>
#include <sys/zvol.h>
#include <zfs_fletcher.h>

/*
 * Memory that queued records may use.  Beyond it the connection is given up,
 * and the volumes are brought back in step with an incremental send.
 */
static uint64_t zfs_syncrepl_queue_max = 256ULL << 20;

/* A record in the queue that changes state instead of data. */
#define	SYNCREPL_TX_MARK	(TX_MAX_TYPE + 1)

/*
 * ==========================================================================
 * The queue of a primary
 * ==========================================================================
 */

void
zil_repl_init(zilog_t *zilog)
{
	zil_repl_t *zr = &zilog->zl_repl;

	mutex_init(&zr->zr_lock, NULL, MUTEX_DEFAULT, NULL);
	mutex_init(&zr->zr_data_lock, NULL, MUTEX_DEFAULT, NULL);
	cv_init(&zr->zr_cv, NULL, CV_DEFAULT, NULL);
	cv_init(&zr->zr_ack_cv, NULL, CV_DEFAULT, NULL);
	list_create(&zr->zr_queue, sizeof (itx_t), offsetof(itx_t, itx_node));
}

void
zil_repl_fini(zilog_t *zilog)
{
	zil_repl_t *zr = &zilog->zl_repl;

	ASSERT(!zr->zr_attached);
	ASSERT(list_is_empty(&zr->zr_queue));
	list_destroy(&zr->zr_queue);
	cv_destroy(&zr->zr_ack_cv);
	cv_destroy(&zr->zr_cv);
	mutex_destroy(&zr->zr_data_lock);
	mutex_destroy(&zr->zr_lock);
}

/*
 * Give up on the current connection.  The volumes must be brought back in
 * step before anything more is acknowledged.
 */
static void
zil_repl_fail(zil_repl_t *zr, int error)
{
	ASSERT(MUTEX_HELD(&zr->zr_lock));
	if (zr->zr_error == 0)
		zr->zr_error = error;
	cv_broadcast(&zr->zr_cv);
	cv_broadcast(&zr->zr_ack_cv);
}

/*
 * Queue a copy of an itx.  This is called with the tx of the itx open, and
 * with the range that it covers locked, so that records which overlap are
 * queued in the order in which the changes were made.
 */
void
zil_repl_assign(zilog_t *zilog, itx_t *itx, uint64_t txg)
{
	zil_repl_t *zr = &zilog->zl_repl;

	if (!zr->zr_active || itx->itx_lr.lrc_txtype == TX_COMMIT)
		return;

	itx_t *copy = zil_itx_clone(itx);
	copy->itx_lr.lrc_txg = txg;

	mutex_enter(&zr->zr_lock);
	copy->itx_lr.lrc_seq = ++zr->zr_seq;
	/* Only a write has it set; zil_itx_create() doesn't clear it. */
	if (itx->itx_lr.lrc_txtype == TX_WRITE)
		zr->zr_private = itx->itx_private;
	if (!zr->zr_attached || zr->zr_error != 0) {
		mutex_exit(&zr->zr_lock);
		zil_itx_destroy(copy, 0);
		return;
	}
	list_insert_tail(&zr->zr_queue, copy);
	zr->zr_bytes += copy->itx_size;
	if (zr->zr_bytes > zfs_syncrepl_queue_max)
		zil_repl_fail(zr, SET_ERROR(EOVERFLOW));
	else
		cv_signal(&zr->zr_cv);
	mutex_exit(&zr->zr_lock);
}

/*
 * Return what the peer has to acknowledge before a zil_commit() that starts
 * now may return, or 0.
 */
uint64_t
zil_repl_commit_start(zilog_t *zilog)
{
	zil_repl_t *zr = &zilog->zl_repl;
	uint64_t seq = 0;

	if (!zr->zr_active || zilog->zl_sync == ZFS_SYNC_DISABLED)
		return (0);

	mutex_enter(&zr->zr_lock);
	if (zr->zr_wait)
		seq = zr->zr_seq;
	mutex_exit(&zr->zr_lock);
	return (seq);
}

/*
 * Wait until the peer has everything up to "seq".  Fails only if the volume is
 * being demoted by force: what it has that the peer lacks is going to be
 * thrown away, so nobody may be told that it is durable.
 */
int
zil_repl_commit_wait(zilog_t *zilog, uint64_t seq)
{
	zil_repl_t *zr = &zilog->zl_repl;
	int error = 0;

	mutex_enter(&zr->zr_lock);
	while (zr->zr_wait && zr->zr_acked < seq && !zr->zr_giving_up)
		cv_wait_idle(&zr->zr_ack_cv, &zr->zr_lock);
	if (zr->zr_giving_up)
		error = SET_ERROR(EIO);
	mutex_exit(&zr->zr_lock);
	return (error);
}

/*
 * The volume is being closed, so zl_get_data and what it is called with are
 * about to go away.  Queued records are read with dmu_read() from now on.
 */
void
zil_repl_close(zilog_t *zilog)
{
	zil_repl_t *zr = &zilog->zl_repl;

	mutex_enter(&zr->zr_data_lock);
	mutex_enter(&zr->zr_lock);
	zr->zr_private = NULL;
	mutex_exit(&zr->zr_lock);
	zilog->zl_get_data = NULL;
	mutex_exit(&zr->zr_data_lock);
}

/*
 * ==========================================================================
 * The stored state
 * ==========================================================================
 */

/*
 * Every state that comes from the disk or from the peer is checked here, and
 * nowhere else.
 */
static boolean_t
syncrepl_phys_valid(const syncrepl_phys_t *srp)
{
	uint64_t role_flags;

	switch (srp->srp_role) {
	case SYNCREPL_ROLE_PRIMARY:
		role_flags = SYNCREPL_FLAG_ARMED;
		break;
	case SYNCREPL_ROLE_SECONDARY:
		role_flags = SYNCREPL_FLAG_ALL & ~SYNCREPL_FLAG_ARMED;
		break;
	default:
		return (B_FALSE);
	}

	return (srp->srp_version == SYNCREPL_VERSION &&
	    (srp->srp_policy == SYNCREPL_POLICY_WAIT ||
	    srp->srp_policy == SYNCREPL_POLICY_CONTINUE) &&
	    (srp->srp_flags & ~role_flags) == 0 && srp->srp_gen != 0);
}

/*
 * Returns ENOENT if the dataset is not replicated.
 */
int
dsl_syncrepl_get(dsl_dir_t *dd, syncrepl_phys_t *srp)
{
	spa_t *spa = dd->dd_pool->dp_spa;
	int error;

	if (!spa_feature_is_active(spa, SPA_FEATURE_SYNCREPL) ||
	    !dsl_dir_is_zapified(dd))
		return (SET_ERROR(ENOENT));

	error = zap_lookup(dd->dd_pool->dp_meta_objset, dd->dd_object,
	    DD_FIELD_SYNCREPL, sizeof (uint64_t), SYNCREPL_PHYS_WORDS, srp);
	if (error != 0)
		return (error);
	if (!syncrepl_phys_valid(srp))
		return (SET_ERROR(EINVAL));
	return (0);
}

/*
 * Only a secondary, or a volume that is not replicated, can be received into.
 */
int
dsl_syncrepl_check_receive(dsl_dir_t *dd)
{
	syncrepl_phys_t srp;
	int error = dsl_syncrepl_get(dd, &srp);

	if (error == ENOENT)
		return (0);
	if (error == 0 && srp.srp_role != SYNCREPL_ROLE_SECONDARY)
		error = SET_ERROR(EBUSY);
	return (error);
}

/*
 * A rollback changes a volume without telling the peer, and with a destroy it
 * can lose what the other side was told is safe here.
 */
int
dsl_syncrepl_check_modify(dsl_dir_t *dd)
{
	syncrepl_phys_t srp;

	return (dsl_syncrepl_get(dd, &srp) == ENOENT ? 0 : SET_ERROR(EBUSY));
}

#ifdef _KERNEL

typedef enum syncrepl_op {
	SYNCREPL_OP_ENABLE,
	SYNCREPL_OP_DISABLE,
	SYNCREPL_OP_JOIN,
	SYNCREPL_OP_ARM,
	SYNCREPL_OP_DISARM,
	SYNCREPL_OP_INSYNC,
	SYNCREPL_OP_PROMOTABLE,
	SYNCREPL_OP_UNPROMOTABLE,
	SYNCREPL_OP_PROMOTE,
	SYNCREPL_OP_DEMOTE
} syncrepl_op_t;

static const char *const syncrepl_op_names[] = {
	"enable", "disable", "join", "arm", "disarm", "insync", "promotable",
	"unpromotable", "promote", "demote"
};

/*
 * Can the changes made to this secondary since it was last in step be dropped
 * for those of the primary?  Yes if the primary descends from the generation
 * that the secondary is of.  Otherwise the secondary was written to in a
 * generation the primary knows nothing of, and only the administrator can say
 * that those writes are to be thrown away.
 */
static boolean_t
syncrepl_descends(const syncrepl_phys_t *primary,
    const syncrepl_phys_t *secondary)
{
	if (secondary->srp_flags & SYNCREPL_FLAG_DISCARD)
		return (B_TRUE);
	if (secondary->srp_gen == primary->srp_gen)
		return (B_TRUE);
	for (int i = 0; i < SYNCREPL_HISTORY; i++) {
		if (primary->srp_history[i] == secondary->srp_gen)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * Compute the state that follows "old" (NULL if the volume is not replicated)
 * after "op".  "arg" is the new state for ENABLE, that of the peer for JOIN,
 * and has the new generation for PROMOTE.  A new role of NONE means that the
 * state is removed.  EPERM means that the operation needs to be forced.
 */
static int
syncrepl_transition(syncrepl_op_t op, boolean_t force,
    const syncrepl_phys_t *arg, const syncrepl_phys_t *old,
    syncrepl_phys_t *new)
{
	boolean_t primary = old != NULL &&
	    old->srp_role == SYNCREPL_ROLE_PRIMARY;
	boolean_t secondary = old != NULL &&
	    old->srp_role == SYNCREPL_ROLE_SECONDARY;

	if (old != NULL)
		*new = *old;

	switch (op) {
	case SYNCREPL_OP_ENABLE:
		if (secondary)
			return (SET_ERROR(EEXIST));
		if (!primary) {
			*new = *arg;
			return (0);
		}
		/* The peer relies on ARMED, so the policy can't change now. */
		if (old->srp_flags & SYNCREPL_FLAG_ARMED)
			return (SET_ERROR(EBUSY));
		new->srp_policy = arg->srp_policy;
		return (0);

	case SYNCREPL_OP_JOIN:
		if (primary || arg->srp_role != SYNCREPL_ROLE_PRIMARY)
			return (SET_ERROR(EEXIST));
		if (secondary && !syncrepl_descends(arg, old))
			return (SET_ERROR(ESTALE));
		*new = *arg;
		new->srp_role = SYNCREPL_ROLE_SECONDARY;
		/*
		 * Until the primary says otherwise it completes no sync write
		 * without this volume, so nothing was missed.
		 */
		if (secondary && old->srp_gen == arg->srp_gen &&
		    old->srp_flags == SYNCREPL_FLAG_PROMOTABLE &&
		    (arg->srp_flags & SYNCREPL_FLAG_ARMED))
			new->srp_flags = SYNCREPL_FLAG_PROMOTABLE;
		else
			new->srp_flags = SYNCREPL_FLAG_STALE;
		return (0);

	case SYNCREPL_OP_ARM:
		if (!primary)
			return (SET_ERROR(EROFS));
		new->srp_flags |= SYNCREPL_FLAG_ARMED;
		return (0);

	case SYNCREPL_OP_DISARM:
		if (!primary)
			return (SET_ERROR(EROFS));
		if ((old->srp_flags & SYNCREPL_FLAG_ARMED) && !force)
			return (SET_ERROR(EPERM));
		new->srp_flags &= ~SYNCREPL_FLAG_ARMED;
		return (0);

	case SYNCREPL_OP_INSYNC:
	case SYNCREPL_OP_PROMOTABLE:
	case SYNCREPL_OP_UNPROMOTABLE:
		if (!secondary)
			return (SET_ERROR(EEXIST));
		new->srp_flags = (op == SYNCREPL_OP_PROMOTABLE) ?
		    SYNCREPL_FLAG_PROMOTABLE : 0;
		return (0);

	case SYNCREPL_OP_PROMOTE:
		if (!secondary)
			return (SET_ERROR(EEXIST));
		if (old->srp_flags != SYNCREPL_FLAG_PROMOTABLE && !force)
			return (SET_ERROR(EPERM));
		new->srp_role = SYNCREPL_ROLE_PRIMARY;
		new->srp_flags = 0;
		new->srp_gen = arg->srp_gen;
		for (int i = SYNCREPL_HISTORY - 1; i > 0; i--)
			new->srp_history[i] = old->srp_history[i - 1];
		new->srp_history[0] = old->srp_gen;
		return (0);

	case SYNCREPL_OP_DEMOTE:
		if (!primary)
			return (SET_ERROR(EROFS));
		new->srp_role = SYNCREPL_ROLE_SECONDARY;
		/* Without force the peer was handed everything already. */
		new->srp_flags = force ? SYNCREPL_FLAG_DISCARD : 0;
		return (0);

	case SYNCREPL_OP_DISABLE:
		if (((primary && (old->srp_flags & SYNCREPL_FLAG_ARMED)) ||
		    secondary) && !force)
			return (SET_ERROR(EPERM));
		new->srp_role = SYNCREPL_ROLE_NONE;
		return (0);
	}
	return (SET_ERROR(EINVAL));
}

typedef struct syncrepl_task_arg {
	const char	*sta_name;
	syncrepl_op_t	sta_op;
	boolean_t	sta_force;
	syncrepl_phys_t	sta_arg;
} syncrepl_task_arg_t;

static int
syncrepl_task_next(syncrepl_task_arg_t *sta, dsl_dataset_t *ds,
    syncrepl_phys_t *old, boolean_t *existed, syncrepl_phys_t *new)
{
	int error = dsl_syncrepl_get(ds->ds_dir, old);

	*existed = (error == 0);
	if (error != 0 && error != ENOENT)
		return (error);
	if (!*existed && sta->sta_op != SYNCREPL_OP_ENABLE &&
	    sta->sta_op != SYNCREPL_OP_JOIN)
		return (SET_ERROR(ENOENT));
	return (syncrepl_transition(sta->sta_op, sta->sta_force,
	    &sta->sta_arg, *existed ? old : NULL, new));
}

static int
syncrepl_task_check(void *arg, dmu_tx_t *tx)
{
	syncrepl_task_arg_t *sta = arg;
	dsl_pool_t *dp = dmu_tx_pool(tx);
	syncrepl_phys_t old, new;
	boolean_t existed;
	dsl_dataset_t *ds;
	int error;

	if (!spa_feature_is_enabled(dp->dp_spa, SPA_FEATURE_SYNCREPL))
		return (SET_ERROR(ENOTSUP));

	error = dsl_dataset_hold(dp, sta->sta_name, FTAG, &ds);
	if (error != 0)
		return (error);

	/* The receiving side could not keep the data encrypted. */
	if (ds->ds_is_snapshot || ds->ds_dir->dd_crypto_obj != 0)
		error = SET_ERROR(ENOTSUP);
	else
		error = syncrepl_task_next(sta, ds, &old, &existed, &new);

	dsl_dataset_rele(ds, FTAG);
	return (error);
}

static void
syncrepl_task_sync(void *arg, dmu_tx_t *tx)
{
	syncrepl_task_arg_t *sta = arg;
	dsl_pool_t *dp = dmu_tx_pool(tx);
	objset_t *mos = dp->dp_meta_objset;
	syncrepl_phys_t old, new;
	boolean_t existed;
	dsl_dataset_t *ds;

	VERIFY0(dsl_dataset_hold(dp, sta->sta_name, FTAG, &ds));
	VERIFY0(syncrepl_task_next(sta, ds, &old, &existed, &new));

	if (new.srp_role == SYNCREPL_ROLE_NONE) {
		VERIFY0(zap_remove(mos, ds->ds_dir->dd_object,
		    DD_FIELD_SYNCREPL, tx));
		spa_feature_decr(dp->dp_spa, SPA_FEATURE_SYNCREPL, tx);
	} else {
		if (!existed) {
			dsl_dir_zapify(ds->ds_dir, tx);
			spa_feature_incr(dp->dp_spa, SPA_FEATURE_SYNCREPL, tx);
		}
		VERIFY0(zap_update(mos, ds->ds_dir->dd_object,
		    DD_FIELD_SYNCREPL, sizeof (uint64_t), SYNCREPL_PHYS_WORDS,
		    &new, tx));
	}

	spa_history_log_internal_ds(ds, "syncrepl", tx,
	    "%s%s role=%llu flags=%llx gen=%llx",
	    syncrepl_op_names[sta->sta_op], sta->sta_force ? " (forced)" : "",
	    (u_longlong_t)new.srp_role, (u_longlong_t)new.srp_flags,
	    (u_longlong_t)new.srp_gen);
	dsl_dataset_rele(ds, FTAG);
}

static int
syncrepl_change(const char *name, syncrepl_op_t op, boolean_t force,
    const syncrepl_phys_t *arg)
{
	syncrepl_task_arg_t sta = {
		.sta_name = name,
		.sta_op = op,
		.sta_force = force,
	};

	if (arg != NULL)
		sta.sta_arg = *arg;
	return (dsl_sync_task(name, syncrepl_task_check, syncrepl_task_sync,
	    &sta, 1, ZFS_SPACE_CHECK_RESERVED));
}

static int
syncrepl_get_os(objset_t *os, syncrepl_phys_t *srp)
{
	dsl_pool_t *dp = dmu_objset_pool(os);
	int error;

	dsl_pool_config_enter(dp, FTAG);
	error = dsl_syncrepl_get(dmu_objset_ds(os)->ds_dir, srp);
	dsl_pool_config_exit(dp, FTAG);
	return (error);
}

static void
zil_repl_update_active(zil_repl_t *zr)
{
	ASSERT(MUTEX_HELD(&zr->zr_lock));
	zr->zr_active = zr->zr_attached || zr->zr_wait;
}

/*
 * Make the queue follow a change of the stored state.  A primary that is
 * armed waits from its first sync write on: what the peer has is not known
 * until they connect.
 */
static void
zil_repl_set_armed(zilog_t *zilog, boolean_t armed)
{
	zil_repl_t *zr = &zilog->zl_repl;

	mutex_enter(&zr->zr_lock);
	if (armed && !zr->zr_armed && zr->zr_seq == zr->zr_acked)
		zr->zr_seq++;
	zr->zr_armed = armed;
	zr->zr_giving_up = B_FALSE;
	zr->zr_wait = armed || (zr->zr_wait && zr->zr_attached);
	zil_repl_update_active(zr);
	cv_broadcast(&zr->zr_ack_cv);
	mutex_exit(&zr->zr_lock);
}

/*
 * Called when a volume is opened, before anything is written to it.
 */
int
zfs_syncrepl_open(objset_t *os, boolean_t *readonly)
{
	dsl_pool_t *dp = dmu_objset_pool(os);
	syncrepl_phys_t srp;
	int error;

	*readonly = B_FALSE;
	if (dmu_objset_is_snapshot(os))
		return (0);

	/*
	 * Whoever disarms the primary changes the stored state first, so with
	 * the lock held across both steps we can't arm the queue after that.
	 */
	dsl_pool_config_enter(dp, FTAG);
	error = dsl_syncrepl_get(dmu_objset_ds(os)->ds_dir, &srp);
	if (error == 0) {
		*readonly = (srp.srp_role == SYNCREPL_ROLE_SECONDARY);
		if (srp.srp_flags & SYNCREPL_FLAG_ARMED)
			zil_repl_set_armed(dmu_objset_zil(os), B_TRUE);
	}
	dsl_pool_config_exit(dp, FTAG);
	return (error == ENOENT ? 0 : error);
}

/*
 * The size is not in the stream of writes.  It is changed on a primary that
 * is not connected, and reaches the peer with the next incremental send.
 */
int
zfs_syncrepl_check_resize(objset_t *os)
{
	syncrepl_phys_t srp;
	int error = syncrepl_get_os(os, &srp);

	if (error == ENOENT)
		return (0);
	if (error != 0)
		return (error);
	if (srp.srp_role == SYNCREPL_ROLE_SECONDARY)
		return (SET_ERROR(EROFS));
	if (dmu_objset_zil(os)->zl_repl.zr_attached)
		return (SET_ERROR(EBUSY));
	return (0);
}

/*
 * ==========================================================================
 * Frames
 * ==========================================================================
 */

typedef struct syncrepl_buf {
	syncrepl_frame_t	sb_frame;
	uint8_t			sb_data[SYNCREPL_MAX_DATA];
} syncrepl_buf_t;

static void
syncrepl_cksum(syncrepl_buf_t *sb, uint64_t size, zio_cksum_t *zc)
{
#ifdef _ZFS_LITTLE_ENDIAN
	fletcher_4_native(sb, size, NULL, zc);
#else
	fletcher_4_byteswap(sb, size, NULL, zc);
#endif
}

static int
syncrepl_write_frame(zfs_file_t *fp, syncrepl_buf_t *sb,
    syncrepl_frame_type_t type, uint32_t arg, uint64_t seq, uint64_t offset,
    uint64_t length)
{
	syncrepl_frame_t *srf = &sb->sb_frame;
	uint64_t size = sizeof (*srf);
	zio_cksum_t zc;

	if (type == SYNCREPL_FRAME_WRITE)
		size += length;
	srf->srf_magic = LE_64(SYNCREPL_FRAME_MAGIC);
	srf->srf_type = LE_32(type);
	srf->srf_arg = LE_32(arg);
	srf->srf_seq = LE_64(seq);
	srf->srf_offset = LE_64(offset);
	srf->srf_length = LE_64(length);
	memset(srf->srf_cksum, 0, sizeof (srf->srf_cksum));
	syncrepl_cksum(sb, size, &zc);
	for (int i = 0; i < 4; i++)
		srf->srf_cksum[i] = LE_64(zc.zc_word[i]);

	return (zfs_file_write(fp, sb, size, NULL));
}

/*
 * Returns ENOTCONN if the other side closed the stream between two frames.
 */
static int
syncrepl_read_all(zfs_file_t *fp, void *buf, size_t size, boolean_t start)
{
	size_t done = 0;

	while (done < size) {
		ssize_t resid;
		int error = zfs_file_read(fp, (char *)buf + done, size - done,
		    &resid);

		if (error != 0)
			return (error);
		if (resid == size - done) {
			return (SET_ERROR(done == 0 && start ?
			    ENOTCONN : EPIPE));
		}
		done = size - resid;
	}
	return (0);
}

/*
 * Read a frame, and turn it into host byte order.  This is where everything
 * that the peer sends is checked.  "volsize" is 0 when only acknowledgements
 * are expected.
 */
static int
syncrepl_read_frame(zfs_file_t *fp, syncrepl_buf_t *sb, uint64_t volsize)
{
	syncrepl_frame_t *srf = &sb->sb_frame;
	uint64_t cksum[4], size = sizeof (*srf);
	zio_cksum_t zc;
	int error;

	error = syncrepl_read_all(fp, srf, sizeof (*srf), B_TRUE);
	if (error != 0)
		return (error);

	uint32_t type = LE_32(srf->srf_type);
	uint32_t arg = LE_32(srf->srf_arg);
	uint64_t offset = LE_64(srf->srf_offset);
	uint64_t length = LE_64(srf->srf_length);

	if (LE_64(srf->srf_magic) != SYNCREPL_FRAME_MAGIC)
		return (SET_ERROR(EPROTO));

	switch (type) {
	case SYNCREPL_FRAME_WRITE:
		if (length > SYNCREPL_MAX_DATA)
			return (SET_ERROR(EPROTO));
		size += length;
		zfs_fallthrough;
	case SYNCREPL_FRAME_FREE:
		if (length == 0 || arg != 0 || offset > volsize ||
		    length > volsize - offset ||
		    !IS_P2ALIGNED(offset | length, SPA_MINBLOCKSIZE))
			return (SET_ERROR(EPROTO));
		break;
	case SYNCREPL_FRAME_MARK:
	case SYNCREPL_FRAME_FLUSH:
		if ((type == SYNCREPL_FRAME_FLUSH) !=
		    (arg == SYNCREPL_MARK_NONE) || arg >= SYNCREPL_NUM_MARKS)
			return (SET_ERROR(EPROTO));
		if (volsize == 0 || offset != 0 || length != 0)
			return (SET_ERROR(EPROTO));
		break;
	case SYNCREPL_FRAME_ACK:
		if (volsize != 0 || offset != 0 || length != 0 || arg != 0)
			return (SET_ERROR(EPROTO));
		break;
	default:
		return (SET_ERROR(EPROTO));
	}

	if (size > sizeof (*srf)) {
		error = syncrepl_read_all(fp, sb->sb_data, length, B_FALSE);
		if (error != 0)
			return (error);
	}

	for (int i = 0; i < 4; i++)
		cksum[i] = LE_64(srf->srf_cksum[i]);
	memset(srf->srf_cksum, 0, sizeof (srf->srf_cksum));
	syncrepl_cksum(sb, size, &zc);
	if (memcmp(cksum, zc.zc_word, sizeof (cksum)) != 0)
		return (SET_ERROR(ECKSUM));

	srf->srf_type = type;
	srf->srf_arg = arg;
	srf->srf_seq = LE_64(srf->srf_seq);
	srf->srf_offset = offset;
	srf->srf_length = length;
	return (0);
}

/*
 * ==========================================================================
 * The primary's side of a connection
 * ==========================================================================
 */

/*
 * Hold a volume that may be in use, without the pool config lock.
 */
static int
syncrepl_hold(const char *name, const void *tag, objset_t **osp)
{
	objset_t *os;
	int error = dmu_objset_hold(name, tag, &os);

	if (error != 0)
		return (error);
	if (dmu_objset_type(os) != DMU_OST_ZVOL ||
	    dmu_objset_is_snapshot(os)) {
		dmu_objset_rele(os, tag);
		return (SET_ERROR(ENOTSUP));
	}
	dsl_dataset_long_hold(dmu_objset_ds(os), tag);
	dsl_pool_rele(dmu_objset_pool(os), tag);
	*osp = os;
	return (0);
}

static void
syncrepl_rele(objset_t *os, const void *tag)
{
	dsl_dataset_long_rele(dmu_objset_ds(os), tag);
	dsl_dataset_rele(dmu_objset_ds(os), tag);
}

/*
 * Read what the volume has now.  An open volume is read through its
 * zl_get_data, which locks the range against writes.
 */
static int
syncrepl_read_data(objset_t *os, uint64_t gen, uint64_t offset,
    uint64_t length, void *buf)
{
	zilog_t *zilog = dmu_objset_zil(os);
	zil_repl_t *zr = &zilog->zl_repl;
	int error;

	mutex_enter(&zr->zr_data_lock);
	if (zilog->zl_get_data != NULL && zr->zr_private != NULL) {
		lr_write_t lr = { { 0 } };

		lr.lr_foid = ZVOL_OBJ;
		lr.lr_offset = offset;
		lr.lr_length = length;
		error = zilog->zl_get_data(zr->zr_private, gen, &lr, buf, NULL,
		    NULL);
	} else {
		error = dmu_read(os, ZVOL_OBJ, offset, length, buf,
		    DMU_READ_NO_PREFETCH);
	}
	mutex_exit(&zr->zr_data_lock);
	return (error);
}

typedef struct syncrepl_source {
	objset_t	*ss_os;
	zfs_file_t	*ss_fp;
	syncrepl_buf_t	*ss_buf;
	uint64_t	ss_unflushed;	/* bytes sent since the last flush */
	boolean_t	ss_dirty;	/* a flush is due */
} syncrepl_source_t;

static int
syncrepl_send(syncrepl_source_t *ss, syncrepl_frame_type_t type, uint32_t arg,
    uint64_t seq, uint64_t offset, uint64_t length)
{
	if (type == SYNCREPL_FRAME_FLUSH || type == SYNCREPL_FRAME_MARK) {
		ss->ss_unflushed = 0;
		ss->ss_dirty = B_FALSE;
	} else {
		ss->ss_unflushed += length;
	}
	return (syncrepl_write_frame(ss->ss_fp, ss->ss_buf, type, arg, seq,
	    offset, length));
}

/*
 * Send the current contents of a range.
 */
static int
syncrepl_send_range(syncrepl_source_t *ss, const lr_t *lr, uint64_t gen,
    uint64_t offset, uint64_t length)
{
	int error = 0;

	while (length > 0 && error == 0) {
		uint64_t len = MIN(length, SYNCREPL_MAX_DATA);

		error = syncrepl_read_data(ss->ss_os, gen, offset, len,
		    ss->ss_buf->sb_data);
		if (error != 0)
			break;
		error = syncrepl_send(ss, SYNCREPL_FRAME_WRITE, 0,
		    lr->lrc_seq, offset, len);
		offset += len;
		length -= len;
	}
	return (error);
}

static int
syncrepl_send_itx(syncrepl_source_t *ss, itx_t *itx, uint64_t snap_txg)
{
	lr_t *lr = &itx->itx_lr;
	boolean_t in_snapshot = lr->lrc_txg <= snap_txg;

	switch (lr->lrc_txtype & ~TX_CI) {
	case SYNCREPL_TX_MARK:
		return (syncrepl_send(ss, SYNCREPL_FRAME_MARK, itx->itx_oid,
		    lr->lrc_seq, 0, 0));

	case TX_WRITE: {
		lr_write_t *lrw = (lr_write_t *)lr;

		if (in_snapshot)
			return (0);
		if (itx->itx_wr_state != WR_COPIED) {
			return (syncrepl_send_range(ss, lr, itx->itx_gen,
			    lrw->lr_offset, lrw->lr_length));
		}
		for (uint64_t off = 0; off < lrw->lr_length; ) {
			uint64_t len = MIN(lrw->lr_length - off,
			    SYNCREPL_MAX_DATA);
			int error;

			memcpy(ss->ss_buf->sb_data, (char *)(lrw + 1) + off,
			    len);
			error = syncrepl_send(ss, SYNCREPL_FRAME_WRITE, 0,
			    lr->lrc_seq, lrw->lr_offset + off, len);
			if (error != 0)
				return (error);
			off += len;
		}
		return (0);
	}

	case TX_CLONE_RANGE: {
		lr_clone_range_t *lrc = (lr_clone_range_t *)lr;

		if (in_snapshot)
			return (0);
		/* The block pointers mean nothing in another pool. */
		return (syncrepl_send_range(ss, lr, itx->itx_gen,
		    lrc->lr_offset, lrc->lr_length));
	}

	case TX_TRUNCATE: {
		lr_truncate_t *lrt = (lr_truncate_t *)lr;

		/*
		 * The range is freed after its record is logged, in later
		 * txgs, so the snapshot may have the record's txg but not
		 * the free.  Freeing it at the peer could undo a write that
		 * is in the snapshot, so send what is there now.
		 */
		if (in_snapshot) {
			return (syncrepl_send_range(ss, lr, itx->itx_gen,
			    lrt->lr_offset, lrt->lr_length));
		}
		return (syncrepl_send(ss, SYNCREPL_FRAME_FREE, 0, lr->lrc_seq,
		    lrt->lr_offset, lrt->lr_length));
	}

	default:
		return (SET_ERROR(ENOTSUP));
	}
}

/*
 * Only one flush is on its way at a time.  What is sent meanwhile is covered
 * by the next one, so that the peer commits writes in groups, like the local
 * ZIL does.  With a flush for every write, each of them would wait for the
 * commits of all that came before it.
 */
#define	SYNCREPL_FLUSH_BYTES	(1ULL << 20)	/* more need not wait */
#define	SYNCREPL_WINDOW_BYTES	(4ULL << 20)	/* sent after a flush */

typedef enum syncrepl_step {
	SYNCREPL_STEP_WAIT,
	SYNCREPL_STEP_SEND,
	SYNCREPL_STEP_FLUSH
} syncrepl_step_t;

static syncrepl_step_t
syncrepl_next_step(zil_repl_t *zr, const syncrepl_source_t *ss)
{
	boolean_t answered = (zr->zr_answers >= zr->zr_flushes);
	boolean_t empty = list_is_empty(&zr->zr_queue);

	ASSERT(MUTEX_HELD(&zr->zr_lock));
	if (!zr->zr_started)
		return (SYNCREPL_STEP_WAIT);
	if (answered && ss->ss_dirty &&
	    (empty || ss->ss_unflushed >= SYNCREPL_FLUSH_BYTES))
		return (SYNCREPL_STEP_FLUSH);
	if (empty || (!answered && ss->ss_unflushed >= SYNCREPL_WINDOW_BYTES))
		return (SYNCREPL_STEP_WAIT);
	return (SYNCREPL_STEP_SEND);
}

/*
 * Get the next record, or none if it is time for a flush.  There is one every
 * second when nothing is written, to see whether the peer is still there.
 */
static int
syncrepl_next_itx(zil_repl_t *zr, syncrepl_source_t *ss, itx_t **itxp)
{
	syncrepl_step_t step = SYNCREPL_STEP_WAIT;
	int error = 0;

	*itxp = NULL;
	mutex_enter(&zr->zr_lock);
	while (zr->zr_error == 0 &&
	    (step = syncrepl_next_step(zr, ss)) == SYNCREPL_STEP_WAIT) {
		int rc = cv_timedwait_sig(&zr->zr_cv, &zr->zr_lock,
		    ddi_get_lbolt() + hz);

		if (rc == 0) {
			error = SET_ERROR(EINTR);
			break;
		}
		if (rc == -1)
			ss->ss_dirty = B_TRUE;
	}
	if (error == 0)
		error = zr->zr_error;
	if (error == 0 && step == SYNCREPL_STEP_SEND) {
		*itxp = list_remove_head(&zr->zr_queue);
		zr->zr_bytes -= (*itxp)->itx_size;
	}
	if (error == 0 && (*itxp == NULL ||
	    (*itxp)->itx_lr.lrc_txtype == SYNCREPL_TX_MARK))
		zr->zr_flushes++;
	mutex_exit(&zr->zr_lock);
	return (error);
}

static int
syncrepl_source_loop(syncrepl_source_t *ss)
{
	zil_repl_t *zr = &dmu_objset_zil(ss->ss_os)->zl_repl;
	uint64_t seq = 0;
	int error;

	/* Tell our caller that the snapshot can be taken now. */
	error = syncrepl_write_frame(ss->ss_fp, ss->ss_buf,
	    SYNCREPL_FRAME_READY, 0, 0, 0, 0);

	while (error == 0) {
		itx_t *itx;

		error = syncrepl_next_itx(zr, ss, &itx);
		if (error != 0)
			break;
		if (itx == NULL) {
			error = syncrepl_send(ss, SYNCREPL_FRAME_FLUSH, 0,
			    seq, 0, 0);
			continue;
		}
		seq = itx->itx_lr.lrc_seq;
		ss->ss_dirty = B_TRUE;
		error = syncrepl_send_itx(ss, itx, zr->zr_snap_txg);
		zil_itx_destroy(itx, 0);
	}
	return (error);
}

static int
zil_repl_attach(zilog_t *zilog)
{
	zil_repl_t *zr = &zilog->zl_repl;

	mutex_enter(&zr->zr_lock);
	if (zr->zr_attached) {
		mutex_exit(&zr->zr_lock);
		return (SET_ERROR(EBUSY));
	}
	ASSERT(list_is_empty(&zr->zr_queue));
	zr->zr_attached = B_TRUE;
	zr->zr_started = B_FALSE;
	zr->zr_insync = B_FALSE;
	zr->zr_giving_up = B_FALSE;
	zr->zr_error = 0;
	zr->zr_mark = 0;
	zr->zr_snap_txg = 0;
	zr->zr_flushes = 0;
	zr->zr_answers = 0;
	zr->zr_ack_time = gethrtime();
	zil_repl_update_active(zr);
	mutex_exit(&zr->zr_lock);
	return (0);
}

static void
zil_repl_detach(zilog_t *zilog)
{
	zil_repl_t *zr = &zilog->zl_repl;
	list_t dropped;
	itx_t *itx;

	list_create(&dropped, sizeof (itx_t), offsetof(itx_t, itx_node));
	mutex_enter(&zr->zr_lock);
	list_move_tail(&dropped, &zr->zr_queue);
	zr->zr_bytes = 0;
	zr->zr_attached = B_FALSE;
	zr->zr_started = B_FALSE;
	zr->zr_insync = B_FALSE;
	/*
	 * This is where the policy takes effect: only an armed primary keeps
	 * waiting for a peer that is gone.
	 */
	zr->zr_wait = zr->zr_armed;
	zil_repl_update_active(zr);
	cv_broadcast(&zr->zr_ack_cv);
	mutex_exit(&zr->zr_lock);

	while ((itx = list_remove_head(&dropped)) != NULL)
		zil_itx_destroy(itx, 0);
	list_destroy(&dropped);
}

/*
 * Queue the writes of a primary, and send them to "fd" once "start" was
 * called.  Runs until the connection is lost or the primary is demoted.
 */
static int
syncrepl_source(const char *name, int fd)
{
	syncrepl_source_t ss = { 0 };
	syncrepl_phys_t srp;
	zilog_t *zilog;
	int error;

	if ((ss.ss_fp = zfs_file_get(fd)) == NULL)
		return (SET_ERROR(EBADF));
	error = syncrepl_hold(name, FTAG, &ss.ss_os);
	if (error != 0)
		goto out;
	zilog = dmu_objset_zil(ss.ss_os);

	error = syncrepl_get_os(ss.ss_os, &srp);
	if (error == 0 && srp.srp_role != SYNCREPL_ROLE_PRIMARY)
		error = SET_ERROR(EROFS);
	/* A replay would change the volume without a record. */
	if (error == 0 && (zilog->zl_header->zh_flags & ZIL_REPLAY_NEEDED))
		error = SET_ERROR(EAGAIN);
	if (error == 0)
		error = zil_repl_attach(zilog);
	if (error == 0) {
		/*
		 * A free that was logged before the queue existed may still
		 * be going on, and end up in neither the snapshot nor the
		 * stream.
		 */
		zvol_wait_ranges(name);

		ss.ss_buf = vmem_alloc(sizeof (*ss.ss_buf), KM_SLEEP);
		error = syncrepl_source_loop(&ss);
		vmem_free(ss.ss_buf, sizeof (*ss.ss_buf));
		zil_repl_detach(zilog);
	}
	syncrepl_rele(ss.ss_os, FTAG);
out:
	zfs_file_put(ss.ss_fp);
	return (error);
}

/*
 * Queue a mark, and return its sequence number.
 */
static uint64_t
zil_repl_mark(zil_repl_t *zr, syncrepl_mark_t mark)
{
	itx_t *itx = zil_itx_create(SYNCREPL_TX_MARK, sizeof (lr_t));

	ASSERT(MUTEX_HELD(&zr->zr_lock));
	itx->itx_oid = mark;
	itx->itx_lr.lrc_txg = 0;
	itx->itx_lr.lrc_seq = ++zr->zr_seq;
	list_insert_tail(&zr->zr_queue, itx);
	zr->zr_bytes += itx->itx_size;
	cv_signal(&zr->zr_cv);
	return (itx->itx_lr.lrc_seq);
}

/*
 * The peer has received "snapname".  Start to send what was written since,
 * and have sync writes wait for it.
 */
static int
syncrepl_start(const char *name, const char *snapname)
{
	syncrepl_phys_t srp;
	dsl_dataset_t *snap;
	uint64_t snap_txg = 0;
	objset_t *os;
	int error;

	error = syncrepl_hold(name, FTAG, &os);
	if (error != 0)
		return (error);

	dsl_pool_t *dp = dmu_objset_pool(os);
	zil_repl_t *zr = &dmu_objset_zil(os)->zl_repl;

	dsl_pool_config_enter(dp, FTAG);
	error = dsl_dataset_hold(dp, snapname, FTAG, &snap);
	if (error == 0) {
		if (!snap->ds_is_snapshot ||
		    snap->ds_dir != dmu_objset_ds(os)->ds_dir)
			error = SET_ERROR(EINVAL);
		snap_txg = dsl_dataset_phys(snap)->ds_creation_txg;
		dsl_dataset_rele(snap, FTAG);
	}
	if (error == 0)
		error = dsl_syncrepl_get(dmu_objset_ds(os)->ds_dir, &srp);
	dsl_pool_config_exit(dp, FTAG);

	/* This has to be on disk before the peer can be promoted. */
	if (error == 0 && srp.srp_policy == SYNCREPL_POLICY_WAIT) {
		error = syncrepl_change(name, SYNCREPL_OP_ARM, B_FALSE, NULL);
		if (error == 0)
			zil_repl_set_armed(dmu_objset_zil(os), B_TRUE);
	}

	if (error == 0) {
		mutex_enter(&zr->zr_lock);
		if (!zr->zr_attached || zr->zr_started) {
			error = SET_ERROR(ENOTCONN);
		} else {
			zr->zr_wait = B_TRUE;
			zr->zr_snap_txg = snap_txg;
			zr->zr_mark = zil_repl_mark(zr, zr->zr_armed ?
			    SYNCREPL_MARK_PROMOTABLE : SYNCREPL_MARK_INSYNC);
			zr->zr_started = B_TRUE;
			zr->zr_ack_time = gethrtime();
		}
		mutex_exit(&zr->zr_lock);
	}
	syncrepl_rele(os, FTAG);
	return (error);
}

/*
 * Take the acknowledgements of the peer.  Nothing that it says before the
 * first mark counts: until then it may lack writes that were queued for an
 * earlier connection.
 */
static int
syncrepl_acks(const char *name, int fd)
{
	syncrepl_buf_t *sb;
	zfs_file_t *fp;
	objset_t *os;
	int error;

	if ((fp = zfs_file_get(fd)) == NULL)
		return (SET_ERROR(EBADF));
	error = syncrepl_hold(name, FTAG, &os);
	if (error != 0) {
		zfs_file_put(fp);
		return (error);
	}

	zil_repl_t *zr = &dmu_objset_zil(os)->zl_repl;
	sb = vmem_alloc(sizeof (*sb), KM_SLEEP);

	while ((error = syncrepl_read_frame(fp, sb, 0)) == 0) {
		uint64_t seq = sb->sb_frame.srf_seq;

		mutex_enter(&zr->zr_lock);
		if (!zr->zr_attached || !zr->zr_started || seq > zr->zr_seq) {
			error = SET_ERROR(EPROTO);
			mutex_exit(&zr->zr_lock);
			break;
		}
		zr->zr_ack_time = gethrtime();
		zr->zr_answers++;
		cv_signal(&zr->zr_cv);
		if (seq >= zr->zr_mark && zr->zr_error == 0) {
			zr->zr_insync = B_TRUE;
			if (seq > zr->zr_acked) {
				zr->zr_acked = seq;
				cv_broadcast(&zr->zr_ack_cv);
			}
		}
		mutex_exit(&zr->zr_lock);
	}

	mutex_enter(&zr->zr_lock);
	if (zr->zr_attached)
		zil_repl_fail(zr, error);
	mutex_exit(&zr->zr_lock);

	vmem_free(sb, sizeof (*sb));
	syncrepl_rele(os, FTAG);
	zfs_file_put(fp);
	return (error == ENOTCONN ? 0 : error);
}

/*
 * Send a mark to a peer that is in step, and wait until it is there.
 */
static int
syncrepl_mark_wait(objset_t *os, syncrepl_mark_t mark)
{
	zil_repl_t *zr = &dmu_objset_zil(os)->zl_repl;
	int error = 0;

	mutex_enter(&zr->zr_lock);
	if (!zr->zr_attached || !zr->zr_insync || zr->zr_error != 0) {
		mutex_exit(&zr->zr_lock);
		return (SET_ERROR(ENOTCONN));
	}
	uint64_t seq = zil_repl_mark(zr, mark);
	while (error == 0 && zr->zr_acked < seq) {
		if (!zr->zr_attached || zr->zr_error != 0)
			error = SET_ERROR(ENOTCONN);
		else if (cv_wait_sig(&zr->zr_ack_cv, &zr->zr_lock) == 0)
			error = SET_ERROR(EINTR);
	}
	mutex_exit(&zr->zr_lock);
	return (error);
}

/*
 * ==========================================================================
 * The secondary's side of a connection
 * ==========================================================================
 */

typedef struct syncrepl_target {
	objset_t	*st_os;
	zilog_t		*st_zilog;
	dnode_t		*st_dn;
	uint64_t	st_volsize;
	uint64_t	st_max_data;	/* data that fits in a log record */
} syncrepl_target_t;

static int
syncrepl_target_get_data(void *arg, uint64_t arg2, lr_write_t *lr, char *buf,
    struct lwb *lwb, zio_t *zio)
{
	(void) arg, (void) arg2, (void) lr, (void) buf, (void) lwb, (void) zio;
	/* Every record that is logged below has its data with it. */
	return (SET_ERROR(EIO));
}

static int
syncrepl_apply_write(syncrepl_target_t *st, uint64_t offset, uint64_t length,
    const uint8_t *data)
{
	while (length > 0) {
		uint64_t len = MIN(length, st->st_max_data);
		dmu_tx_t *tx = dmu_tx_create(st->st_os);
		int error;

		dmu_tx_hold_write_by_dnode(tx, st->st_dn, offset, len);
		error = dmu_tx_assign(tx, DMU_TX_WAIT);
		if (error != 0) {
			dmu_tx_abort(tx);
			return (error);
		}
		error = dmu_write_by_dnode(st->st_dn, offset, len, data, tx,
		    DMU_READ_NO_PREFETCH);
		if (error == 0 && !zil_replaying(st->st_zilog, tx)) {
			itx_t *itx = zil_itx_create(TX_WRITE,
			    sizeof (lr_write_t) + len);
			lr_write_t *lr = (lr_write_t *)&itx->itx_lr;

			lr->lr_foid = ZVOL_OBJ;
			lr->lr_offset = offset;
			lr->lr_length = len;
			lr->lr_flags = 0;
			BP_ZERO(&lr->lr_blkptr);
			memcpy(lr + 1, data, len);
			itx->itx_wr_state = WR_COPIED;
			itx->itx_private = NULL;
			zil_itx_assign(st->st_zilog, itx, tx);
		}
		dmu_tx_commit(tx);
		if (error != 0)
			return (error);
		offset += len;
		length -= len;
		data += len;
	}
	return (0);
}

static int
syncrepl_apply_free(syncrepl_target_t *st, uint64_t offset, uint64_t length)
{
	dmu_tx_t *tx = dmu_tx_create(st->st_os);
	int error;

	dmu_tx_mark_netfree(tx);
	error = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (error != 0) {
		dmu_tx_abort(tx);
		return (error);
	}
	if (!zil_replaying(st->st_zilog, tx)) {
		itx_t *itx = zil_itx_create(TX_TRUNCATE,
		    sizeof (lr_truncate_t));
		lr_truncate_t *lr = (lr_truncate_t *)&itx->itx_lr;

		lr->lr_foid = ZVOL_OBJ;
		lr->lr_offset = offset;
		lr->lr_length = length;
		zil_itx_assign(st->st_zilog, itx, tx);
	}
	dmu_tx_commit(tx);
	return (dmu_free_long_range(st->st_os, ZVOL_OBJ, offset, length));
}

static int
syncrepl_apply_flush(syncrepl_target_t *st)
{
	/* An acknowledgement means durable, whatever sync is set to here. */
	if (st->st_zilog->zl_sync == ZFS_SYNC_DISABLED) {
		txg_wait_synced(dmu_objset_pool(st->st_os), 0);
		return (0);
	}
	return (zil_commit(st->st_zilog, ZVOL_OBJ));
}

static int
syncrepl_apply_mark(const char *name, uint32_t mark)
{
	switch (mark) {
	case SYNCREPL_MARK_INSYNC:
		return (syncrepl_change(name, SYNCREPL_OP_INSYNC, B_FALSE,
		    NULL));
	case SYNCREPL_MARK_PROMOTABLE:
		return (syncrepl_change(name, SYNCREPL_OP_PROMOTABLE, B_FALSE,
		    NULL));
	case SYNCREPL_MARK_UNPROMOTABLE:
		return (syncrepl_change(name, SYNCREPL_OP_UNPROMOTABLE,
		    B_FALSE, NULL));
	}
	return (SET_ERROR(EPROTO));
}

static int
syncrepl_target_loop(syncrepl_target_t *st, const char *name, zfs_file_t *fp,
    zfs_file_t *ackfp)
{
	syncrepl_buf_t *sb = vmem_alloc(sizeof (*sb), KM_SLEEP);
	syncrepl_frame_t *srf = &sb->sb_frame;
	int error;

	while ((error = syncrepl_read_frame(fp, sb, st->st_volsize)) == 0) {
		switch (srf->srf_type) {
		case SYNCREPL_FRAME_WRITE:
			error = syncrepl_apply_write(st, srf->srf_offset,
			    srf->srf_length, sb->sb_data);
			break;
		case SYNCREPL_FRAME_FREE:
			error = syncrepl_apply_free(st, srf->srf_offset,
			    srf->srf_length);
			break;
		case SYNCREPL_FRAME_FLUSH:
		case SYNCREPL_FRAME_MARK:
			error = syncrepl_apply_flush(st);
			if (error == 0 && srf->srf_type == SYNCREPL_FRAME_MARK)
				error = syncrepl_apply_mark(name, srf->srf_arg);
			if (error == 0) {
				error = syncrepl_write_frame(ackfp, sb,
				    SYNCREPL_FRAME_ACK, 0, srf->srf_seq, 0, 0);
			}
			break;
		default:
			error = SET_ERROR(EPROTO);
		}
		if (error != 0)
			break;
	}
	vmem_free(sb, sizeof (*sb));
	return (error == ENOTCONN ? 0 : error);
}

/*
 * Apply the stream in "fd" to a secondary.  The volume is owned meanwhile, so
 * nobody else can open it.
 */
static int
syncrepl_target(const char *name, int fd, int ackfd)
{
	syncrepl_target_t st = { 0 };
	zfs_file_t *fp, *ackfp = NULL;
	syncrepl_phys_t srp;
	int error;

	if ((fp = zfs_file_get(fd)) == NULL)
		return (SET_ERROR(EBADF));
	if ((ackfp = zfs_file_get(ackfd)) == NULL) {
		error = SET_ERROR(EBADF);
		goto out_file;
	}
	error = dmu_objset_own(name, DMU_OST_ZVOL, B_FALSE, B_TRUE, FTAG,
	    &st.st_os);
	if (error != 0)
		goto out_file;

	error = syncrepl_get_os(st.st_os, &srp);
	if (error == 0 && srp.srp_role != SYNCREPL_ROLE_SECONDARY)
		error = SET_ERROR(EEXIST);
	if (error == 0 && (dmu_objset_zil(st.st_os)->zl_header->zh_flags &
	    ZIL_REPLAY_NEEDED))
		error = SET_ERROR(EAGAIN);
	if (error == 0)
		error = zap_lookup(st.st_os, ZVOL_ZAP_OBJ, "size", 8, 1,
		    &st.st_volsize);
	if (error == 0)
		error = dnode_hold(st.st_os, ZVOL_OBJ, FTAG, &st.st_dn);
	if (error != 0)
		goto out_disown;

	st.st_zilog = zil_open(st.st_os, syncrepl_target_get_data, NULL);
	st.st_max_data = P2ALIGN_TYPED(zil_max_log_data(st.st_zilog,
	    sizeof (lr_write_t)), SPA_MINBLOCKSIZE, uint64_t);

	error = syncrepl_target_loop(&st, name, fp, ackfp);

	zil_close(st.st_zilog);
	dnode_rele(st.st_dn, FTAG);
	txg_wait_synced(dmu_objset_pool(st.st_os), 0);
	dmu_objset_evict_dbufs(st.st_os);
out_disown:
	dmu_objset_disown(st.st_os, B_TRUE, FTAG);
out_file:
	if (ackfp != NULL)
		zfs_file_put(ackfp);
	zfs_file_put(fp);
	return (error);
}

/*
 * ==========================================================================
 * Administration
 * ==========================================================================
 */

static uint64_t
syncrepl_new_gen(void)
{
	uint64_t gen;

	do {
		(void) random_get_bytes((void *)&gen, sizeof (gen));
	} while (gen == 0);
	return (gen);
}

static int
syncrepl_get(const char *name, nvlist_t *outnvl)
{
	syncrepl_phys_t srp;
	objset_t *os;
	int error = syncrepl_hold(name, FTAG, &os);

	if (error != 0)
		return (error);
	error = syncrepl_get_os(os, &srp);
	if (error == 0) {
		zil_repl_t *zr = &dmu_objset_zil(os)->zl_repl;

		fnvlist_add_uint64_array(outnvl, SYNCREPL_OUT_CONFIG,
		    (uint64_t *)&srp, SYNCREPL_PHYS_WORDS);
		mutex_enter(&zr->zr_lock);
		fnvlist_add_boolean_value(outnvl, SYNCREPL_OUT_ATTACHED,
		    zr->zr_attached);
		fnvlist_add_boolean_value(outnvl, SYNCREPL_OUT_INSYNC,
		    zr->zr_insync && zr->zr_error == 0);
		fnvlist_add_boolean_value(outnvl, SYNCREPL_OUT_WAITING,
		    zr->zr_wait);
		fnvlist_add_uint64(outnvl, SYNCREPL_OUT_SEQ, zr->zr_seq);
		fnvlist_add_uint64(outnvl, SYNCREPL_OUT_ACKED, zr->zr_acked);
		fnvlist_add_uint64(outnvl, SYNCREPL_OUT_QUEUED, zr->zr_bytes);
		fnvlist_add_uint64(outnvl, SYNCREPL_OUT_ACK_AGE,
		    zr->zr_started ?
		    NSEC2MSEC(gethrtime() - zr->zr_ack_time) : 0);
		mutex_exit(&zr->zr_lock);
	}
	syncrepl_rele(os, FTAG);
	return (error);
}

/*
 * Sync writes that wait for a peer keep the volume open, and it can't be
 * demoted before it is closed.  Fail them.
 */
static int
syncrepl_give_up(const char *name)
{
	syncrepl_phys_t srp;
	objset_t *os;
	int error = syncrepl_hold(name, FTAG, &os);

	if (error != 0)
		return (error);
	error = syncrepl_get_os(os, &srp);
	if (error == 0 && srp.srp_role != SYNCREPL_ROLE_PRIMARY)
		error = SET_ERROR(EROFS);
	if (error == 0) {
		zil_repl_t *zr = &dmu_objset_zil(os)->zl_repl;

		mutex_enter(&zr->zr_lock);
		if (zr->zr_attached) {
			error = SET_ERROR(EBUSY);
		} else if (zr->zr_wait) {
			zr->zr_giving_up = B_TRUE;
			cv_broadcast(&zr->zr_ack_cv);
		}
		mutex_exit(&zr->zr_lock);
	}
	syncrepl_rele(os, FTAG);
	return (error);
}

/*
 * Change the role of a volume that nobody uses.
 */
static int
syncrepl_change_role(const char *name, syncrepl_op_t op, boolean_t force,
    const syncrepl_phys_t *arg)
{
	objset_t *os;
	zil_repl_t *zr;
	int error;

	if (op == SYNCREPL_OP_DEMOTE && force) {
		error = syncrepl_give_up(name);
		if (error != 0)
			return (error);
	}

	error = dmu_objset_own(name, DMU_OST_ZVOL, B_TRUE, B_FALSE, FTAG, &os);
	if (error != 0)
		return (error);
	zr = &dmu_objset_zil(os)->zl_repl;

	if (op == SYNCREPL_OP_DEMOTE && !force) {
		/*
		 * Hand over: from here on we complete no sync write alone,
		 * so the peer may be promoted.  If this fails half way we
		 * stay an armed primary.
		 */
		mutex_enter(&zr->zr_lock);
		error = (zr->zr_attached && zr->zr_insync &&
		    zr->zr_error == 0) ? 0 : SET_ERROR(ENOTCONN);
		mutex_exit(&zr->zr_lock);
		if (error == 0)
			error = syncrepl_change(name, SYNCREPL_OP_ARM, B_FALSE,
			    NULL);
		if (error == 0) {
			zil_repl_set_armed(dmu_objset_zil(os), B_TRUE);
			error = syncrepl_mark_wait(os,
			    SYNCREPL_MARK_PROMOTABLE);
		}
	} else if (zr->zr_attached) {
		error = SET_ERROR(EBUSY);
	}

	if (error == 0)
		error = syncrepl_change(name, op, force, arg);
	if (error == 0) {
		zil_repl_set_armed(dmu_objset_zil(os), B_FALSE);
		mutex_enter(&zr->zr_lock);
		if (zr->zr_attached)
			zil_repl_fail(zr, SET_ERROR(ESHUTDOWN));
		mutex_exit(&zr->zr_lock);
	}
	dmu_objset_disown(os, B_FALSE, FTAG);
	return (error);
}

/*
 * Stop waiting for the peer.
 */
static int
syncrepl_alone(const char *name, syncrepl_op_t op, boolean_t force)
{
	zil_repl_t *zr;
	objset_t *os;
	int error = syncrepl_hold(name, FTAG, &os);

	if (error != 0)
		return (error);
	zr = &dmu_objset_zil(os)->zl_repl;

	if (zr->zr_attached) {
		/* A peer that knows can't be promoted by accident. */
		error = syncrepl_mark_wait(os, SYNCREPL_MARK_UNPROMOTABLE);
		if (error == 0)
			force = B_TRUE;
		mutex_enter(&zr->zr_lock);
		if (error == 0 && zr->zr_attached)
			zil_repl_fail(zr, SET_ERROR(ESHUTDOWN));
		mutex_exit(&zr->zr_lock);
	}
	if (error == 0)
		error = syncrepl_change(name, op, force, NULL);
	if (error == 0)
		zil_repl_set_armed(dmu_objset_zil(os), B_FALSE);
	syncrepl_rele(os, FTAG);
	return (error);
}

static int
syncrepl_enable(const char *name, uint64_t policy)
{
	syncrepl_phys_t srp = {
		.srp_version = SYNCREPL_VERSION,
		.srp_role = SYNCREPL_ROLE_PRIMARY,
		.srp_policy = policy,
		.srp_gen = syncrepl_new_gen(),
	};
	objset_t *os;
	int error;

	if (!syncrepl_phys_valid(&srp))
		return (SET_ERROR(EINVAL));
	error = syncrepl_hold(name, FTAG, &os);
	if (error != 0)
		return (error);
	if (dmu_objset_zil(os)->zl_repl.zr_attached)
		error = SET_ERROR(EBUSY);
	else
		error = syncrepl_change(name, SYNCREPL_OP_ENABLE, B_FALSE,
		    &srp);
	syncrepl_rele(os, FTAG);
	return (error);
}

static int
syncrepl_disable(const char *name, boolean_t force)
{
	syncrepl_phys_t srp;
	objset_t *os;
	int error = syncrepl_hold(name, FTAG, &os);

	if (error != 0)
		return (error);
	error = syncrepl_get_os(os, &srp);
	syncrepl_rele(os, FTAG);
	if (error != 0)
		return (error);
	if (srp.srp_role == SYNCREPL_ROLE_PRIMARY)
		return (syncrepl_alone(name, SYNCREPL_OP_DISABLE, force));
	return (syncrepl_change_role(name, SYNCREPL_OP_DISABLE, force, NULL));
}

static int
syncrepl_join(const char *name, nvlist_t *innvl)
{
	syncrepl_phys_t peer;
	uint64_t *words;
	uint_t n;

	if (nvlist_lookup_uint64_array(innvl, SYNCREPL_ARG_PEER, &words,
	    &n) != 0 || n != SYNCREPL_PHYS_WORDS)
		return (SET_ERROR(EINVAL));
	memcpy(&peer, words, sizeof (peer));
	if (!syncrepl_phys_valid(&peer))
		return (SET_ERROR(EINVAL));
	return (syncrepl_change_role(name, SYNCREPL_OP_JOIN, B_FALSE, &peer));
}

static int
syncrepl_promote(const char *name, boolean_t force)
{
	syncrepl_phys_t arg = { .srp_gen = syncrepl_new_gen() };

	return (syncrepl_change_role(name, SYNCREPL_OP_PROMOTE, force, &arg));
}

int
zfs_ioc_syncrepl(const char *name, nvlist_t *innvl, nvlist_t *outnvl)
{
	const char *cmd = fnvlist_lookup_string(innvl, SYNCREPL_CMD);
	boolean_t force = nvlist_exists(innvl, SYNCREPL_ARG_FORCE);
	const char *snap = NULL;
	uint64_t policy = SYNCREPL_POLICY_NONE;
	int32_t fd = -1, ackfd = -1;

	(void) nvlist_lookup_uint64(innvl, SYNCREPL_ARG_POLICY, &policy);
	(void) nvlist_lookup_string(innvl, SYNCREPL_ARG_SNAP, &snap);
	(void) nvlist_lookup_int32(innvl, SYNCREPL_ARG_FD, &fd);
	(void) nvlist_lookup_int32(innvl, SYNCREPL_ARG_ACKFD, &ackfd);

	if (strcmp(cmd, SYNCREPL_CMD_GET) == 0)
		return (syncrepl_get(name, outnvl));
	if (strcmp(cmd, SYNCREPL_CMD_ENABLE) == 0)
		return (syncrepl_enable(name, policy));
	if (strcmp(cmd, SYNCREPL_CMD_DISABLE) == 0)
		return (syncrepl_disable(name, force));
	if (strcmp(cmd, SYNCREPL_CMD_ALONE) == 0)
		return (syncrepl_alone(name, SYNCREPL_OP_DISARM, force));
	if (strcmp(cmd, SYNCREPL_CMD_JOIN) == 0)
		return (syncrepl_join(name, innvl));
	if (strcmp(cmd, SYNCREPL_CMD_PROMOTE) == 0)
		return (syncrepl_promote(name, force));
	if (strcmp(cmd, SYNCREPL_CMD_DEMOTE) == 0)
		return (syncrepl_change_role(name, SYNCREPL_OP_DEMOTE, force,
		    NULL));
	if (strcmp(cmd, SYNCREPL_CMD_SOURCE) == 0)
		return (syncrepl_source(name, fd));
	if (strcmp(cmd, SYNCREPL_CMD_START) == 0 && snap != NULL)
		return (syncrepl_start(name, snap));
	if (strcmp(cmd, SYNCREPL_CMD_ACKS) == 0)
		return (syncrepl_acks(name, fd));
	if (strcmp(cmd, SYNCREPL_CMD_TARGET) == 0)
		return (syncrepl_target(name, fd, ackfd));
	return (SET_ERROR(EINVAL));
}

#endif /* _KERNEL */

ZFS_MODULE_PARAM(zfs, zfs_, syncrepl_queue_max, U64, ZMOD_RW,
	"Max bytes of log records queued for a synchronous replica");
