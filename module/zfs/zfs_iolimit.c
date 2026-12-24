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
#ifdef _KERNEL
#include <sys/tsd.h>
#endif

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
 * By default the limits of a dataset charge what applications ask for. With
 * iolimit_charge=physical they charge what is read from the disks because it
 * was not in the ARC, and what is written after compression, instead. Reads are
 * then charged as they happen and waited for afterwards, and writes are charged
 * in advance at the ratio between the two seen in the recent transaction
 * groups. The property belongs to the limits set on the same dataset; the ones
 * of its ancestors charge in their own way.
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
	boolean_t	iol_physical;	/* iolimit_charge=physical */
	boolean_t	iol_sendrecv;	/* iolimit_sendrecv=on */
	uint64_t	iol_limits[ZFS_IOLIMIT_NTYPES];
	hrtime_t	iol_busy[ZFS_IOLIMIT_NTYPES];
};

/*
 * What a request costs, for limits that charge what applications ask for and
 * for those that charge what goes to the disks.
 */
typedef struct iolimit_request {
	uint64_t	ir_logical[ZFS_IOLIMIT_NTYPES];
	uint64_t	ir_physical[ZFS_IOLIMIT_NTYPES];
	boolean_t	ir_sendrecv;	/* it is part of a send or receive */
} iolimit_request_t;

/* os_iolimit_ratio is in units of 1/IOLIMIT_RATIO_ONE. */
#define	IOLIMIT_RATIO_SHIFT	10
#define	IOLIMIT_RATIO_ONE	(1ULL << IOLIMIT_RATIO_SHIFT)
#define	IOLIMIT_RATIO_MIN	(IOLIMIT_RATIO_ONE / 64)
#define	IOLIMIT_RATIO_MAX	(IOLIMIT_RATIO_ONE * 8)

/* The least amount of writes to learn the ratio from. */
#define	IOLIMIT_RATIO_SAMPLE	(1ULL << 20)

static uint_t iolimit_miss_key;
#if defined(__FreeBSD__) && defined(_KERNEL)
static uint_t iolimit_paid_key;
static void iolimit_paid_free(void *);
#endif

void
zfs_iolimit_init(void)
{

	tsd_create(&iolimit_miss_key, NULL);
#if defined(__FreeBSD__) && defined(_KERNEL)
	tsd_create(&iolimit_paid_key, iolimit_paid_free);
#endif
}

void
zfs_iolimit_fini(void)
{

#if defined(__FreeBSD__) && defined(_KERNEL)
	tsd_destroy(&iolimit_paid_key);
#endif
	tsd_destroy(&iolimit_miss_key);
}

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
	case ZFS_PROP_IOLIMIT_CHARGE:
	case ZFS_PROP_IOLIMIT_SENDRECV:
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
zfs_iolimit_update(struct zfs_iolimit *iol, const uint64_t *limits,
    boolean_t physical, boolean_t sendrecv)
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
		if (iol->iol_limits[i] != limits[i] ||
		    iol->iol_physical != physical) {
			iol->iol_limits[i] = limits[i];
			iol->iol_busy[i] = 0;
		}
	}
	iol->iol_physical = physical;
	iol->iol_sendrecv = sendrecv;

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
 *
 * What a read costs in physical terms is not known in advance. If there are
 * others already waiting for the limit, it has to queue behind them, unless the
 * thread is going to wait for its own misses (see zfs_iolimit_miss_enter()).
 */
static hrtime_t
iolimit_charge(struct zfs_iolimit *iol, hrtime_t now,
    const iolimit_request_t *ir, boolean_t queue)
{
	const uint64_t *counts = iol->iol_physical ? ir->ir_physical :
	    ir->ir_logical;
	hrtime_t busy = now;

	mutex_enter(&iol->iol_lock);

	for (int i = ZFS_IOLIMIT_FIRST; i <= ZFS_IOLIMIT_LAST; i++) {
		if (iol->iol_limits[i] == 0) {
			continue;
		}
		if (counts[i] == 0) {
			if (iol->iol_physical && queue &&
			    ir->ir_logical[i] != 0) {
				busy = MAX(busy, iol->iol_busy[i]);
			}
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
iolimit_refund(struct zfs_iolimit *iol, const iolimit_request_t *ir)
{
	const uint64_t *counts = iol->iol_physical ? ir->ir_physical :
	    ir->ir_logical;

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
iolimit_charge_locked(objset_t *os, const iolimit_request_t *ir,
    boolean_t queue, zfs_iolimit_wait_t *iw)
{
	spa_t *spa = os->os_spa;
	int types = iolimit_types(ir->ir_logical) |
	    iolimit_types(ir->ir_physical);
	hrtime_t now = gethrtime();

	ASSERT(RRM_READ_HELD(&spa->spa_iolimit_lock));

	iw->iw_spa = spa;
	iw->iw_gen = spa->spa_iolimit_gen;
	for (dsl_dir_t *dd = iolimit_first(os, types); dd != NULL;
	    dd = iolimit_parent(dd, types)) {
		hrtime_t busy;

		if (ir->ir_sendrecv && !dd->dd_iolimit->iol_sendrecv) {
			continue;
		}
		busy = iolimit_charge(dd->dd_iolimit, now, ir, queue);

		/* MAX() evaluates its arguments twice. */
		iw->iw_until = MAX(iw->iw_until, busy - IOLIMIT_BURST);
	}
}

static void
iolimit_charge_all(objset_t *os, const iolimit_request_t *ir,
    zfs_iolimit_wait_t *iw)
{
	spa_t *spa = os->os_spa;
	boolean_t queue = (tsd_get(iolimit_miss_key) == NULL);

	/*
	 * Prevents the limits from being changed under us.
	 */
	rrm_enter_read(&spa->spa_iolimit_lock, FTAG);
	iolimit_charge_locked(os, ir, queue, iw);
	rrm_exit(&spa->spa_iolimit_lock, FTAG);
}

static void
iolimit_refund_all(objset_t *os, const iolimit_request_t *ir,
    const zfs_iolimit_wait_t *iw)
{
	spa_t *spa = os->os_spa;
	int types = iolimit_types(ir->ir_logical) |
	    iolimit_types(ir->ir_physical);

	rrm_enter_read(&spa->spa_iolimit_lock, FTAG);

	/* If the limits have changed, they may not know about our charge. */
	if (iw->iw_gen == spa->spa_iolimit_gen) {
		for (dsl_dir_t *dd = iolimit_first(os, types); dd != NULL;
		    dd = iolimit_parent(dd, types)) {
			if (!ir->ir_sendrecv || dd->dd_iolimit->iol_sendrecv) {
				iolimit_refund(dd->dd_iolimit, ir);
			}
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

/*
 * Work out what a request costs in either way of charging. Reads are charged
 * for in physical terms as they miss the ARC, see zfs_iolimit_miss(). Writes
 * have to wait before anybody knows what compression makes of them, so they are
 * charged what the recent ones turned out to take.
 */
static void
iolimit_request(objset_t *os, iolimit_request_t *ir, boolean_t write,
    size_t bytes, uint64_t operations)
{
	uint64_t ratio;

	ir->ir_sendrecv = B_FALSE;
	iolimit_counts(ir->ir_logical, write, bytes, operations);
	if (!write) {
		memset(ir->ir_physical, 0, sizeof (ir->ir_physical));
		return;
	}

	atomic_add_64(&os->os_iolimit_logical, bytes);
	ratio = atomic_load_64(&os->os_iolimit_ratio);
	if (ratio == 0) {
		ratio = IOLIMIT_RATIO_ONE;
	}
	iolimit_counts(ir->ir_physical, write,
	    MAX(1, ((uint64_t)bytes >> IOLIMIT_RATIO_SHIFT) * ratio +
	    ((((uint64_t)bytes & (IOLIMIT_RATIO_ONE - 1)) * ratio) >>
	    IOLIMIT_RATIO_SHIFT)), operations);
}

static uint64_t
iolimit_operations(size_t blocksize, size_t bytes)
{

	return (blocksize == 0 ? 1 : DIV_ROUND_UP((uint64_t)bytes, blocksize));
}

static int
iolimit_charge_wait_impl(objset_t *os, boolean_t write, size_t bytes,
    uint64_t operations, boolean_t sendrecv)
{
	iolimit_request_t ir;
	zfs_iolimit_wait_t iw = {0};
	int error;

	iolimit_request(os, &ir, write, bytes, operations);
	ir.ir_sendrecv = sendrecv;
	iolimit_charge_all(os, &ir, &iw);
	error = iolimit_wait(&iw);
	if (error != 0) {
		iolimit_refund_all(os, &ir, &iw);
	}

	return (error);
}

static int
iolimit_charge_wait(objset_t *os, boolean_t write, size_t bytes,
    uint64_t operations)
{

	return (iolimit_charge_wait_impl(os, write, bytes, operations,
	    B_FALSE));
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
 * The same for a block of a stream being sent or received, which the limits of
 * datasets with iolimit_sendrecv=off don't charge for.
 */
int
zfs_iolimit_send(objset_t *os, size_t bytes)
{

	if (bytes == 0 || !iolimit_exists(os)) {
		return (0);
	}

	return (iolimit_charge_wait_impl(os, B_FALSE, bytes, 1, B_TRUE));
}

int
zfs_iolimit_receive(objset_t *os, size_t bytes)
{

	if (bytes == 0 || !iolimit_exists(os)) {
		return (0);
	}

	return (iolimit_charge_wait_impl(os, B_TRUE, bytes, 1, B_TRUE));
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
	iolimit_request_t ir;
	zfs_iolimit_wait_t iw = {0};

	iolimit_request(os, &ir, write, bytes, operations);
	iolimit_charge_all(os, &ir, &iw);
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

#if defined(__FreeBSD__) && defined(_KERNEL)
/*
 * On FreeBSD, file systems can't touch user memory that isn't there. They
 * return EFAULT, and the VFS brings the memory in and repeats what is left of
 * the request in smaller pieces, see vn_io_fault1(). That happens to every read
 * into fresh memory, so remember what the thread has paid for and not got.
 */
typedef struct iolimit_paid {
	const objset_t	*ip_os;		/* only compared, may be gone */
	boolean_t	ip_write;
	size_t		ip_bytes;
} iolimit_paid_t;

static void
iolimit_paid_free(void *arg)
{

	kmem_free(arg, sizeof (iolimit_paid_t));
}

size_t
zfs_iolimit_take_paid(objset_t *os, boolean_t write)
{
	iolimit_paid_t *ip = tsd_get(iolimit_paid_key);
	size_t bytes;

	if (ip == NULL) {
		return (0);
	}
	bytes = (ip->ip_os == os && ip->ip_write == write) ? ip->ip_bytes : 0;
	ip->ip_bytes = 0;

	return (bytes);
}

void
zfs_iolimit_keep_paid(objset_t *os, boolean_t write, size_t bytes)
{
	iolimit_paid_t *ip;

	if (bytes == 0 || !iolimit_exists(os)) {
		return;
	}

	ip = tsd_get(iolimit_paid_key);
	if (ip == NULL) {
		ip = kmem_alloc(sizeof (*ip), KM_SLEEP);
		if (tsd_set(iolimit_paid_key, ip) != 0) {
			iolimit_paid_free(ip);
			return;
		}
	}
	ip->ip_os = os;
	ip->ip_write = write;
	ip->ip_bytes = bytes;
}
#endif

/*
 * Charge now and leave the waiting to the caller, who must not go on with the
 * request before zfs_iolimit_remaining() returns 0. For those who have better
 * things to do with the thread. Bytes of 0 is a metadata operation.
 */
void
zfs_iolimit_charge(objset_t *os, boolean_t write, size_t blocksize,
    size_t bytes, zfs_iolimit_wait_t *iw)
{
	iolimit_request_t ir;

	memset(iw, 0, sizeof (*iw));
	if (!iolimit_exists(os)) {
		return;
	}

	iolimit_request(os, &ir, write, bytes, bytes == 0 ? 1 :
	    iolimit_operations(blocksize, bytes));
	iolimit_charge_all(os, &ir, iw);
}

/*
 * A copy is a read from one dataset and a write to the other. The blocks are
 * shared, so in physical terms there is only metadata to write.
 */
int
zfs_iolimit_data_copy(objset_t *srcos, objset_t *dstos, size_t blocksize,
    size_t bytes)
{
	iolimit_request_t rir = {0}, wir = {0};
	zfs_iolimit_wait_t iw = {0};
	uint64_t operations;
	int error;

	if (bytes == 0 || (!iolimit_exists(srcos) && !iolimit_exists(dstos))) {
		return (0);
	}
	ASSERT3P(srcos->os_spa, ==, dstos->os_spa);

	operations = iolimit_operations(blocksize, bytes);
	iolimit_counts(rir.ir_logical, B_FALSE, bytes, operations);
	iolimit_counts(wir.ir_logical, B_TRUE, bytes, operations);
	iolimit_counts(wir.ir_physical, B_TRUE, 0, 1);

	iolimit_charge_all(srcos, &rir, &iw);
	iolimit_charge_all(dstos, &wir, &iw);
	error = iolimit_wait(&iw);
	if (error != 0) {
		iolimit_refund_all(srcos, &rir, &iw);
		iolimit_refund_all(dstos, &wir, &iw);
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

/*
 * From here to zfs_iolimit_miss_exit(), the thread reads without waiting in
 * advance for limits that charge physical reads. zfs_iolimit_miss_settle()
 * makes it wait for what it has missed since the last time, so reading what is
 * cached never waits. There is no way back from having read, so there is
 * nothing to refund when it returns EINTR.
 */
void
zfs_iolimit_miss_enter(objset_t *os, zfs_iolimit_miss_t *im)
{

	im->im_active = iolimit_exists(os);
	if (im->im_active) {
		memset(&im->im_iw, 0, sizeof (im->im_iw));
		im->im_prev = tsd_get(iolimit_miss_key);
		/* Out of memory; go without waiting for the misses. */
		if (tsd_set(iolimit_miss_key, im) != 0)
			im->im_active = B_FALSE;
	}
}

int
zfs_iolimit_miss_settle(zfs_iolimit_miss_t *im)
{
	int error;

	if (!im->im_active || im->im_iw.iw_until == 0) {
		return (0);
	}

	error = iolimit_wait(&im->im_iw);
	memset(&im->im_iw, 0, sizeof (im->im_iw));

	return (error);
}

void
zfs_iolimit_miss_exit(zfs_iolimit_miss_t *im)
{

	if (im->im_active) {
		VERIFY0(tsd_set(iolimit_miss_key, im->im_prev));
		im->im_active = B_FALSE;
	}
}

/*
 * Charge for a block that had to be read because it was not in the ARC. This
 * includes metadata and speculative prefetch, and the L2ARC counts as a disk.
 *
 * It is called from the middle of the DMU, so it doesn't wait, not even for the
 * limits being changed: whoever changes them may need a read to complete.
 */
static void
iolimit_miss(objset_t *os, const blkptr_t *bp, boolean_t sendrecv)
{
	iolimit_request_t ir;
	zfs_iolimit_wait_t iw = {0};
	zfs_iolimit_miss_t *im;
	spa_t *spa = os->os_spa;

	if (os->os_dsl_dataset == NULL || !iolimit_exists(os) ||
	    BP_IS_EMBEDDED(bp) || BP_IS_HOLE(bp)) {
		return;
	}

	ir.ir_sendrecv = sendrecv;
	memset(ir.ir_logical, 0, sizeof (ir.ir_logical));
	iolimit_counts(ir.ir_physical, B_FALSE, BP_GET_PSIZE(bp), 1);

	if (!rrm_tryenter_read(&spa->spa_iolimit_lock, FTAG)) {
		return;
	}
	im = tsd_get(iolimit_miss_key);
	iolimit_charge_locked(os, &ir, B_FALSE, im != NULL ? &im->im_iw : &iw);
	rrm_exit(&spa->spa_iolimit_lock, FTAG);
}

void
zfs_iolimit_miss(objset_t *os, const blkptr_t *bp)
{

	iolimit_miss(os, bp, B_FALSE);
}

void
zfs_iolimit_send_miss(objset_t *os, const blkptr_t *bp)
{

	iolimit_miss(os, bp, B_TRUE);
}

/*
 * Account for a block written on behalf of the dataset, be it data, metadata or
 * the intent log. The size is the one after compression and before redundancy.
 */
void
zfs_iolimit_written(objset_t *os, uint64_t bytes)
{

	if (os->os_dsl_dataset != NULL && iolimit_exists(os)) {
		atomic_add_64(&os->os_iolimit_written, bytes);
	}
}

/*
 * A transaction group of the dataset is on disk: see how much was written for
 * what was asked for. Requests are charged before they get into a transaction
 * group, so the two don't match exactly in any single one of them, and hence
 * the average. The bounds are there for the dataset not to get away with, or be
 * stuck because of, a sample that has little to do with what comes next.
 */
void
zfs_iolimit_synced(objset_t *os)
{
	uint64_t logical, written, ratio, sample;

	if (atomic_load_64(&os->os_iolimit_logical) < IOLIMIT_RATIO_SAMPLE) {
		return;
	}

	logical = atomic_swap_64(&os->os_iolimit_logical, 0);
	written = atomic_swap_64(&os->os_iolimit_written, 0);

	sample = MIN(written, logical * 8) / (logical >> IOLIMIT_RATIO_SHIFT);
	sample = MIN(MAX(sample, IOLIMIT_RATIO_MIN), IOLIMIT_RATIO_MAX);
	ratio = os->os_iolimit_ratio;
	atomic_store_64(&os->os_iolimit_ratio, ratio == 0 ? sample :
	    (ratio + sample) / 2);
}
