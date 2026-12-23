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

#include <sys/zfs_context.h>
#include <sys/dmu_objset.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/spa_impl.h>
#include <sys/zfs_delay.h>
#include <sys/zfs_iolimit.h>
#include <sys/zil_impl.h>

/*
 * The following comment describes rate limiting bandwidth and operations for
 * datasets that have the iolimit property configured.
 *
 * The goal was to provide practically useful rate limiting for ZFS
 * without introducing any performance degradation when the limits are
 * configured, but not exceeded.
 *
 * The rate limiting is applied at the VFS level for file systems, before going
 * to DMU. The limits are not applied at the disk level. This means that even if
 * no disk access is required to perform the given operation, the dataset is
 * still charged for it.
 * The reasons for this design choice are the following:
 * - It would be impossible or at least very complicated to enforce such limits
 *   at the VDEV level, especially for writes. At that point the writes are
 *   already assigned to the specific txg and waiting here would mean the whole
 *   pool has to wait.
 * - It would be hard to predict what limits should be configured as there are a
 *   lot of factors that dictate how much disk bandwidth is really required
 *   (due to RAIDZ inflation, compression, gang blocks, deduplication,
 *    block cloning, NOP writes, I/O aggregation, metadata traffic, etc.).
 * By enforcing the limits at the VFS level for file system operations it should
 * be easy to find out what limits applications require and verify that the
 * limits are correctly enforced by monitoring system calls issued by the
 * applications.
 *
 * Bandwidth and operation limits are divided into three types: read, write and
 * total, where total is a combined limit for reads and writes.
 *
 * Each dataset can have its own limits configured. The configured limits are
 * enforced on the dataset and all its children - limits are hierarchical,
 * like quota. Even if a child dataset has a higher limit configured than its
 * parent, it cannot go beyond its parent limit.
 *
 * Dataset can have only selected limits configured (eg. read bandwidth and
 * write operations, but not the rest).
 *
 * The limits are stored in the zfs_iolimit structure and attached to the
 * dsl_dir of the dataset we have configured the iolimit properties on.
 * We walk down the dataset tree and set dd_iolimit_root field to point to
 * this dsl_dir until we find dsl_dir that also has the zfs_iolimit structure
 * already attached to it (which means it has its own limits configured).
 * During the accounting it allows us to quickly access the iolimit
 * structure we need by just going to ds_dir->dd_iolimit_root;
 * If iolimits are not configured on this dataset and all of its ancestors,
 * the ds_dir->dd_iolimit_root will be set to NULL, so we know we don't
 * have to do any accounting.
 *
 * How does the accounting work?
 *
 * When a request comes, we may need to consider multiple limits.
 * For example a data read request of eg. 192kB (with 128kB recordsize) is
 * accounted as 192kB bandwidth read, 192kB bandwidth total, two read operations
 * and two total operations. Not all of those limits have to be configured or
 * some might be configured on a dataset and others on a parent dataset(s).
 *
 * For each limit we keep a single number, iol_busy: the point in time up to
 * which the limit is used up by the requests charged so far. A request moves
 * it forward by the time the limit needs for it (count / limit seconds,
 * computed in nanoseconds), starting from now if the limit was idle, and then
 * waits until iol_busy is no more than IOLIMIT_BURST ahead. There is no
 * allocation per request, no history, and no rounding of the limit: it costs
 * the same to enforce 7 ops/s and 10GB/s.
 *
 * For example with a read bandwidth limit of 64MB/s and IOLIMIT_BURST of 1/16
 * second, a process reading 11MB moves iol_busy to now + 11/64s and sleeps for
 * 7/64s. When immediately another process reads 1MB, iol_busy moves to
 * now + 12/64s and that process sleeps for 8/64s.
 *
 * Waiting is done with no more than the locks the caller already holds, in
 * steps of IOLIMIT_SLICE, so that a process being killed and a change of the
 * limits are both noticed soon, however low the limit is.
 */

/*
 * How far ahead of the limit requests may run before they have to wait. This
 * is what one second is divided into to avoid a process making progress in
 * jumps, and what saves small requests a sleep each.
 */
#define	IOLIMIT_BURST	(NANOSEC / 16)

/* The longest sleep between looking for signals and changed limits. */
#define	IOLIMIT_SLICE	(NANOSEC / 10)

/* The most a limit can be used up in advance; keeps hrtime_t from wrapping. */
#define	IOLIMIT_MAXBUSY	(INT64_MAX / 4)

struct zfs_iolimit {
	kmutex_t	iol_lock;
	uint64_t	iol_limits[ZFS_IOLIMIT_NTYPES];
	hrtime_t	iol_busy[ZFS_IOLIMIT_NTYPES];
};

boolean_t
zfs_prop_is_iolimit(zfs_prop_t prop)
{

	switch (prop) {
	case ZFS_PROP_IOLIMIT_BW_READ:
	case ZFS_PROP_IOLIMIT_BW_WRITE:
	case ZFS_PROP_IOLIMIT_BW_TOTAL:
	case ZFS_PROP_IOLIMIT_OP_READ:
	case ZFS_PROP_IOLIMIT_OP_WRITE:
	case ZFS_PROP_IOLIMIT_OP_TOTAL:
		return (B_TRUE);
	default:
		return (B_FALSE);
	}
}

zfs_prop_t
zfs_iolimit_type_to_prop(int type)
{

	switch (type) {
	case ZFS_IOLIMIT_BW_READ:
		return (ZFS_PROP_IOLIMIT_BW_READ);
	case ZFS_IOLIMIT_BW_WRITE:
		return (ZFS_PROP_IOLIMIT_BW_WRITE);
	case ZFS_IOLIMIT_BW_TOTAL:
		return (ZFS_PROP_IOLIMIT_BW_TOTAL);
	case ZFS_IOLIMIT_OP_READ:
		return (ZFS_PROP_IOLIMIT_OP_READ);
	case ZFS_IOLIMIT_OP_WRITE:
		return (ZFS_PROP_IOLIMIT_OP_WRITE);
	case ZFS_IOLIMIT_OP_TOTAL:
		return (ZFS_PROP_IOLIMIT_OP_TOTAL);
	default:
		panic("Invalid type %d", type);
	}
}

static boolean_t
iolimit_is_none(const uint64_t *limits)
{

	for (int i = ZFS_IOLIMIT_FIRST; i <= ZFS_IOLIMIT_LAST; i++) {
		if (limits[i] != 0) {
			return (B_FALSE);
		}
	}

	return (B_TRUE);
}

void
zfs_iolimit_free(struct zfs_iolimit *iol)
{

	if (iol == NULL) {
		return;
	}

	mutex_destroy(&iol->iol_lock);

	kmem_free(iol, sizeof (*iol));
}

/*
 * Make iol, which may be NULL, enforce the given limits, and return what to use
 * from now on: NULL if there is nothing to limit. The caller must keep others
 * from using iol. A limit that changes starts afresh, so that nobody has to
 * wait for requests charged at the old rate.
 */
struct zfs_iolimit *
zfs_iolimit_update(struct zfs_iolimit *iol, const uint64_t *limits)
{

	if (iolimit_is_none(limits)) {
		zfs_iolimit_free(iol);
		return (NULL);
	}

	if (iol == NULL) {
		iol = kmem_zalloc(sizeof (*iol), KM_SLEEP);
		mutex_init(&iol->iol_lock, NULL, MUTEX_DEFAULT, NULL);
	}

	for (int i = ZFS_IOLIMIT_FIRST; i <= ZFS_IOLIMIT_LAST; i++) {
		if (iol->iol_limits[i] != limits[i]) {
			iol->iol_limits[i] = limits[i];
			iol->iol_busy[i] = 0;
		}
	}

	return (iol);
}

/*
 * Return how long it takes to use up count at limit per second. Rounded up, so
 * that many small requests cannot add up to more than the limit.
 */
static hrtime_t
iolimit_cost(uint64_t count, uint64_t limit)
{
	uint64_t secs = count / limit;
	uint64_t rest = count % limit;

	if (secs >= IOLIMIT_MAXBUSY / NANOSEC) {
		return (IOLIMIT_MAXBUSY);
	}

	/* Give up on precision nobody can notice rather than overflow. */
	while (rest > UINT64_MAX / NANOSEC) {
		rest >>= 1;
		limit >>= 1;
	}

	rest *= NANOSEC;

	return (secs * NANOSEC + rest / limit + (rest % limit != 0));
}

/*
 * Returns bit mask of the types configured for the given iolimit structure.
 */
static int
iolimit_types(const uint64_t *counts)
{
	int types, type;

	types = 0;
	for (type = ZFS_IOLIMIT_FIRST; type <= ZFS_IOLIMIT_LAST; type++) {
		if (counts[type] > 0) {
			types |= (1 << type);
		}
	}

	return (types);
}

/*
 * Is there anything to charge? This is all that datasets without limits pay
 * for, so keep it short. Replay of the intent log is not charged: that is what
 * has been charged before the crash, and it holds up the mount.
 */
static inline boolean_t
iolimit_exists(objset_t *os)
{
	ASSERT3P(os->os_dsl_dataset, !=, NULL);

	return (os->os_dsl_dataset->ds_dir->dd_iolimit_root != NULL &&
	    (os->os_zil == NULL || !os->os_zil->zl_replay));
}

/*
 * Returns the iolimit structure that includes one of the requested types
 * configured on the given dataset (os). If the given dataset doesn't have
 * iolimit structure for one of the types, we walk up dataset tree trying
 * to find a dataset that has limits configured for one of the types we are
 * interested in.
 */
static dsl_dir_t *
iolimit_first(objset_t *os, int types)
{
	dsl_dir_t *dd;

	ASSERT(RRM_READ_HELD(&os->os_spa->spa_iolimit_lock));

	dd = os->os_dsl_dataset->ds_dir->dd_iolimit_root;
	for (;;) {
		if (dd == NULL) {
			return (NULL);
		}
		if (dd->dd_iolimit != NULL) {
			int mytypes;

			mytypes = iolimit_types(dd->dd_iolimit->iol_limits);
			if ((mytypes & types) != 0) {
				/*
				 * This dataset has at least one limit we are
				 * interested in.
				 */
				return (dd);
			}
		}
		if (dd->dd_parent == NULL) {
			return (NULL);
		}
		dd = dd->dd_parent->dd_iolimit_root;
	}
}

/*
 * Returns the iolimit structure of the parent dataset. If the parent dataset
 * has no iolimit structure configured or the iolimit structure doesn't
 * include any of the types we are interested in, we walk up and continue our
 * search.
 */
static dsl_dir_t *
iolimit_parent(dsl_dir_t *dd, int types)
{
	ASSERT(RRM_READ_HELD(&dd->dd_pool->dp_spa->spa_iolimit_lock));

	for (;;) {
		if (dd->dd_parent == NULL) {
			return (NULL);
		}
		dd = dd->dd_parent->dd_iolimit_root;
		if (dd == NULL) {
			return (NULL);
		}
		if (dd->dd_iolimit != NULL) {
			int mytypes;

			mytypes = iolimit_types(dd->dd_iolimit->iol_limits);
			if ((mytypes & types) != 0) {
				/*
				 * This dataset has at least one limit we are
				 * interested in.
				 */
				return (dd);
			}
		}
	}
}

/*
 * Charge for our request across all the types configured in this iolimit
 * structure.
 * Return the time until which the most used up of them is used up.
 */
static hrtime_t
iolimit_charge(struct zfs_iolimit *iol, hrtime_t now, const uint64_t *counts)
{
	hrtime_t busy = now;

	mutex_enter(&iol->iol_lock);

	for (int i = ZFS_IOLIMIT_FIRST; i <= ZFS_IOLIMIT_LAST; i++) {
		if (iol->iol_limits[i] == 0 || counts[i] == 0) {
			continue;
		}

		iol->iol_busy[i] = MIN(MAX(iol->iol_busy[i], now) +
		    iolimit_cost(counts[i], iol->iol_limits[i]),
		    now + IOLIMIT_MAXBUSY);
		busy = MAX(busy, iol->iol_busy[i]);
	}

	mutex_exit(&iol->iol_lock);

	return (busy);
}

/*
 * Give back what a request that will not be executed was charged.
 */
static void
iolimit_refund(struct zfs_iolimit *iol, const uint64_t *counts)
{

	mutex_enter(&iol->iol_lock);

	for (int i = ZFS_IOLIMIT_FIRST; i <= ZFS_IOLIMIT_LAST; i++) {
		if (iol->iol_limits[i] == 0 || counts[i] == 0) {
			continue;
		}

		/* What is left in the past counts as idle, see above. */
		iol->iol_busy[i] -= MIN(iol->iol_busy[i],
		    iolimit_cost(counts[i], iol->iol_limits[i]));
	}

	mutex_exit(&iol->iol_lock);
}

/*
 * Charge the dataset and its ancestors, and extend the wait to cover it.
 */
static void
iolimit_charge_all(objset_t *os, const uint64_t *counts, zfs_iolimit_wait_t *iw)
{
	spa_t *spa = os->os_spa;
	int types = iolimit_types(counts);
	hrtime_t now = gethrtime();

	/*
	 * Prevents the limits from being changed under us.
	 */
	rrm_enter_read(&spa->spa_iolimit_lock, FTAG);

	iw->iw_spa = spa;
	iw->iw_gen = spa->spa_iolimit_gen;
	for (dsl_dir_t *dd = iolimit_first(os, types); dd != NULL;
	    dd = iolimit_parent(dd, types)) {
		hrtime_t busy = iolimit_charge(dd->dd_iolimit, now, counts);

		/* MAX() evaluates its arguments twice. */
		iw->iw_until = MAX(iw->iw_until, busy - IOLIMIT_BURST);
	}

	rrm_exit(&spa->spa_iolimit_lock, FTAG);
}

static void
iolimit_refund_all(objset_t *os, const uint64_t *counts,
    const zfs_iolimit_wait_t *iw)
{
	spa_t *spa = os->os_spa;
	int types = iolimit_types(counts);

	rrm_enter_read(&spa->spa_iolimit_lock, FTAG);

	/* If the limits have changed, they may not know about our charge. */
	if (iw->iw_gen == spa->spa_iolimit_gen) {
		for (dsl_dir_t *dd = iolimit_first(os, types); dd != NULL;
		    dd = iolimit_parent(dd, types)) {
			iolimit_refund(dd->dd_iolimit, counts);
		}
	}

	rrm_exit(&spa->spa_iolimit_lock, FTAG);
}

/*
 * Return for how long the charged request still has to wait. A change of any
 * limit in the pool lets everybody go: the wait was computed from limits that
 * may be gone, and raising a limit must not leave requests stuck at the old
 * one.
 */
hrtime_t
zfs_iolimit_remaining(const zfs_iolimit_wait_t *iw)
{
	hrtime_t now;

	if (iw->iw_until == 0 ||
	    atomic_load_64(&iw->iw_spa->spa_iolimit_gen) != iw->iw_gen) {
		return (0);
	}
	now = gethrtime();

	return (iw->iw_until > now ? MIN(iw->iw_until - now, IOLIMIT_SLICE) :
	    0);
}

/*
 * Wait for our turn, whatever happens to the process.
 */
void
zfs_iolimit_wait(const zfs_iolimit_wait_t *iw)
{
	hrtime_t left;

	while ((left = zfs_iolimit_remaining(iw)) > 0) {
		zfs_sleep_until(gethrtime() + left);
	}
}

/*
 * Wait for our turn. Returns EINTR as soon as the process is being killed.
 */
static int
iolimit_wait(const zfs_iolimit_wait_t *iw)
{
	hrtime_t left;

	while ((left = zfs_iolimit_remaining(iw)) > 0) {
		if (issig_fatal()) {
			return (SET_ERROR(EINTR));
		}
		zfs_sleep_until(gethrtime() + left);
	}

	return (0);
}

static void
iolimit_counts(uint64_t *counts, boolean_t write, size_t bytes,
    uint64_t operations)
{

	memset(counts, 0, sizeof (uint64_t) * ZFS_IOLIMIT_NTYPES);
	counts[write ? ZFS_IOLIMIT_BW_WRITE : ZFS_IOLIMIT_BW_READ] = bytes;
	counts[ZFS_IOLIMIT_BW_TOTAL] = bytes;
	counts[write ? ZFS_IOLIMIT_OP_WRITE : ZFS_IOLIMIT_OP_READ] = operations;
	counts[ZFS_IOLIMIT_OP_TOTAL] = operations;
}

static uint64_t
iolimit_operations(size_t blocksize, size_t bytes)
{

	return (blocksize == 0 ? 1 : DIV_ROUND_UP((uint64_t)bytes, blocksize));
}

static int
iolimit_charge_wait(objset_t *os, boolean_t write, size_t bytes,
    uint64_t operations)
{
	uint64_t counts[ZFS_IOLIMIT_NTYPES];
	zfs_iolimit_wait_t iw = {0};
	int error;

	iolimit_counts(counts, write, bytes, operations);
	iolimit_charge_all(os, counts, &iw);
	error = iolimit_wait(&iw);
	if (error != 0) {
		iolimit_refund_all(os, counts, &iw);
	}

	return (error);
}

/*
 * For every data read or write we charge:
 * - bytes of read (write) bandwidth
 * - bytes of total bandwidth
 * - bytes / blocksize, rounded up, of read (write) operations
 * - bytes / blocksize, rounded up, of total operations
 * A blocksize of 0 stands for a single block, whatever its size.
 *
 * These return EINTR if the process is being killed, and then the caller must
 * not go on with the request.
 */
int
zfs_iolimit_data_read(objset_t *os, size_t blocksize, size_t bytes)
{

	if (bytes == 0 || !iolimit_exists(os)) {
		return (0);
	}

	return (iolimit_charge_wait(os, B_FALSE, bytes,
	    iolimit_operations(blocksize, bytes)));
}

int
zfs_iolimit_data_write(objset_t *os, size_t blocksize, size_t bytes)
{

	if (bytes == 0 || !iolimit_exists(os)) {
		return (0);
	}

	return (iolimit_charge_wait(os, B_TRUE, bytes,
	    iolimit_operations(blocksize, bytes)));
}

/*
 * The same for requests that we have no way to fail: a page that the process
 * already modified, a page it faulted on, or a request to a block device. A
 * process being killed stops waiting, but stays charged, so whatever comes next
 * pays for it.
 *
 * Memory reclaim never waits: the whole system would.
 */
static void
iolimit_charge_wait_nofail(objset_t *os, boolean_t write, size_t bytes,
    uint64_t operations)
{
	uint64_t counts[ZFS_IOLIMIT_NTYPES];
	zfs_iolimit_wait_t iw = {0};

	iolimit_counts(counts, write, bytes, operations);
	iolimit_charge_all(os, counts, &iw);
	if (!current_is_reclaim_thread()) {
		(void) iolimit_wait(&iw);
	}
}

void
zfs_iolimit_data_read_nofail(objset_t *os, size_t blocksize, size_t bytes)
{

	if (bytes != 0 && iolimit_exists(os)) {
		iolimit_charge_wait_nofail(os, B_FALSE, bytes,
		    iolimit_operations(blocksize, bytes));
	}
}

void
zfs_iolimit_data_write_nofail(objset_t *os, size_t blocksize, size_t bytes)
{

	if (bytes != 0 && iolimit_exists(os)) {
		iolimit_charge_wait_nofail(os, B_TRUE, bytes,
		    iolimit_operations(blocksize, bytes));
	}
}

/*
 * Charge now and leave the waiting to the caller, who must not go on with the
 * request before zfs_iolimit_remaining() returns 0. For those who have better
 * things to do with the thread. Bytes of 0 is a metadata operation.
 */
void
zfs_iolimit_charge(objset_t *os, boolean_t write, size_t blocksize,
    size_t bytes, zfs_iolimit_wait_t *iw)
{
	uint64_t counts[ZFS_IOLIMIT_NTYPES];

	memset(iw, 0, sizeof (*iw));
	if (!iolimit_exists(os)) {
		return;
	}

	iolimit_counts(counts, write, bytes, bytes == 0 ? 1 :
	    iolimit_operations(blocksize, bytes));
	iolimit_charge_all(os, counts, iw);
}

/*
 * A copy is a read from one dataset and a write to the other.
 */
int
zfs_iolimit_data_copy(objset_t *srcos, objset_t *dstos, size_t blocksize,
    size_t bytes)
{
	uint64_t rcounts[ZFS_IOLIMIT_NTYPES], wcounts[ZFS_IOLIMIT_NTYPES];
	zfs_iolimit_wait_t iw = {0};
	uint64_t operations;
	int error;

	if (bytes == 0 || (!iolimit_exists(srcos) && !iolimit_exists(dstos))) {
		return (0);
	}
	ASSERT3P(srcos->os_spa, ==, dstos->os_spa);

	operations = iolimit_operations(blocksize, bytes);
	iolimit_counts(rcounts, B_FALSE, bytes, operations);
	iolimit_counts(wcounts, B_TRUE, bytes, operations);

	iolimit_charge_all(srcos, rcounts, &iw);
	iolimit_charge_all(dstos, wcounts, &iw);
	error = iolimit_wait(&iw);
	if (error != 0) {
		iolimit_refund_all(srcos, rcounts, &iw);
		iolimit_refund_all(dstos, wcounts, &iw);
	}

	return (error);
}

/*
 * For every metadata read or write we charge:
 * - one read (write) operation
 * - one total operation
 */
int
zfs_iolimit_metadata_read(objset_t *os)
{

	return (iolimit_exists(os) ?
	    iolimit_charge_wait(os, B_FALSE, 0, 1) : 0);
}

int
zfs_iolimit_metadata_write(objset_t *os)
{

	return (iolimit_exists(os) ?
	    iolimit_charge_wait(os, B_TRUE, 0, 1) : 0);
}

void
zfs_iolimit_metadata_write_nofail(objset_t *os)
{

	if (iolimit_exists(os)) {
		iolimit_charge_wait_nofail(os, B_TRUE, 0, 1);
	}
}
