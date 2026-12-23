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

#ifndef	_SYS_DSL_WORM_H
#define	_SYS_DSL_WORM_H

#include <sys/dmu.h>
#include <sys/fs/zfs.h>
#include <sys/list.h>

#ifdef	__cplusplus
extern "C" {
#endif

struct dsl_dataset;
struct dsl_dir;
struct spa;
struct dmu_tx;

#define	DD_FIELD_WORM_CLOCK_DELTA	"org.openzfs:worm_clock_delta"

/*
 * What the master node of a filesystem says about WORM.
 */
typedef struct dsl_worm_state {
	uint64_t	dws_mode;		/* zfs_worm_mode_t */
	uint64_t	dws_retention;		/* default, in seconds */
	uint64_t	dws_retention_min;	/* in seconds */
	uint64_t	dws_retention_max;	/* in seconds, 0 is no limit */
	uint64_t	dws_autocommit;		/* in seconds, 0 is off */
	/*
	 * When the last file expires, on the clock of the dataset in
	 * nanoseconds.  The second one only covers what was committed while
	 * the mode was compliance.
	 */
	uint64_t	dws_until;
	uint64_t	dws_cuntil;
	uint64_t	dws_seq;		/* counts the commits */
	uint64_t	dws_required;		/* DSL_WORM_REQUIRED_* */
	uint64_t	dws_hold;		/* object of WORM_HOLD */
	uint64_t	dws_nholds;
	uint64_t	dws_event;		/* object of WORM_EVENT */
	uint64_t	dws_nevents;
	uint64_t	dws_append;		/* object of WORM_APPEND */
	uint64_t	dws_nappends;
} dsl_worm_state_t;

/*
 * What an implementation has to know about in order to protect the files of a
 * filesystem.  Whatever adds a kind of protection that would be missed by an
 * implementation without it gets a bit here, and sets it in WORM_REQUIRED when
 * it is used.  Where there is an unknown bit, nothing is ever removed.
 */
#define	DSL_WORM_REQUIRED_HOLD	(1ULL << 0)	/* WORM_HOLD */
#define	DSL_WORM_REQUIRED_EVENT	(1ULL << 1)	/* WORM_EVENT */

#define	DSL_WORM_REQUIRED_KNOWN	\
	(DSL_WORM_REQUIRED_HOLD | DSL_WORM_REQUIRED_EVENT)

static inline boolean_t
dsl_worm_state_unknown(const dsl_worm_state_t *dws)
{
	return ((dws->dws_required & ~DSL_WORM_REQUIRED_KNOWN) != 0);
}

/*
 * The WORM clock of a pool.
 */
uint64_t spa_worm_clock(struct spa *spa);
void spa_worm_clock_start(struct spa *spa);
void spa_worm_clock_load(struct spa *spa);
void spa_worm_clock_flush(struct spa *spa, uint64_t txg, boolean_t force);

/*
 * The WORM clock of a dataset, in nanoseconds.
 */
uint64_t dsl_worm_clock(struct dsl_dataset *ds);

int dsl_worm_enable(const char *dsname);
void dsl_worm_enable_sync(struct dsl_dataset *ds, struct dmu_tx *tx);
void dsl_worm_clone_sync(struct dsl_dir *dd, struct dsl_dataset *origin,
    struct dmu_tx *tx);

boolean_t dsl_worm_prop_valid(zfs_prop_t prop, uint64_t val);
int dsl_worm_state_get(objset_t *os, dsl_worm_state_t *dws);

int dsl_worm_destroy_check(struct dsl_dataset *ds);
int dsl_worm_rollback_check(struct dsl_dataset *ds);
void dsl_worm_compliance_until(struct dsl_dataset *ds, uint64_t expiry,
    struct dmu_tx *tx);
int dsl_worm_checkpoint_rewind_check(struct spa *spa);
int dsl_worm_files_obj(objset_t *os, uint64_t *files);
boolean_t dsl_worm_state_retained(struct dsl_dataset *ds,
    const dsl_worm_state_t *dws);

/*
 * The files of the snapshot that an incremental stream is received on top of.
 * It is all zeroes when there is nothing to protect.
 */
typedef struct dsl_worm_recv {
	objset_t	*dwr_os;
	uint64_t	dwr_files;	/* its WORM_FILES */
	uint64_t	dwr_event;	/* its WORM_EVENT */
	uint64_t	dwr_min;	/* the minimum retention, in seconds */
	uint64_t	dwr_clock;
	uint64_t	dwr_last_obj;	/* the last answer, or zero */
	boolean_t	dwr_last_retained;
	/*
	 * The files that can be appended to, and what the stream has written
	 * to in them.
	 */
	uint64_t	dwr_append;	/* its WORM_APPEND */
	boolean_t	dwr_raw;
	boolean_t	dwr_resumed;
	list_t		dwr_touched;	/* dsl_worm_touched_t */
} dsl_worm_recv_t;

int dsl_worm_send_info(struct dsl_dataset *ds, uint64_t *clock,
    uint64_t *required);
int dsl_worm_recv_info(nvlist_t *nvl, uint64_t *clock);
int dsl_worm_replace_check(struct dsl_dataset *ds);
int dsl_worm_recv_open(struct dsl_dataset *ds, dsl_worm_recv_t *dwr);
void dsl_worm_recv_close(dsl_worm_recv_t *dwr);
boolean_t dsl_worm_recv_retained(dsl_worm_recv_t *dwr, uint64_t object);
int dsl_worm_recv_write_check(dsl_worm_recv_t *dwr, uint64_t object,
    uint64_t offset);
int dsl_worm_recv_verify(dsl_worm_recv_t *dwr, objset_t *os);
int dsl_worm_recv_end_check(struct dsl_dataset *head,
    struct dsl_dataset *newds);
void dsl_worm_recv_end_sync(struct dsl_dataset *ds, struct dsl_dataset *newds,
    uint64_t clock, struct dmu_tx *tx);

int dsl_worm_lock(nvlist_t *snaps, uint64_t period, nvlist_t *errlist);
int dsl_worm_lock_get(struct dsl_dataset *ds, uint64_t *expiry);
int dsl_worm_lock_remaining(struct dsl_dataset *ds, uint64_t *secs);
int dsl_worm_lock_destroy_check(struct dsl_dataset *ds);
void dsl_worm_lock_destroy_sync(struct dsl_dataset *ds, const nvlist_t *nvl,
    struct dmu_tx *tx);

typedef enum dsl_worm_refusal {
	DSL_WORM_REFUSED_WRITE,
	DSL_WORM_REFUSED_CHANGE,
	DSL_WORM_REFUSED_REMOVE,
	DSL_WORM_REFUSED_RENAME,
	DSL_WORM_REFUSED_DESTROY,
	DSL_WORM_REFUSED_ROLLBACK,
	DSL_WORM_REFUSED_RECEIVE,
	DSL_WORM_REFUSED_TYPES
} dsl_worm_refusal_t;

void dsl_worm_init(void);
void dsl_worm_fini(void);
void dsl_worm_refused(struct dsl_dataset *ds, uint64_t object,
    dsl_worm_refusal_t what);

int dsl_worm_log_check(struct spa *spa);
int dsl_worm_log_ds_check(struct dsl_dataset *ds);
nvlist_t *dsl_worm_log_begin(const char *op);
void dsl_worm_log_end(struct dsl_dataset *ds, nvlist_t *nvl, int result,
    struct dmu_tx *tx);
void dsl_worm_log_ds(struct dsl_dataset *ds, const char *op,
    const nvlist_t *nvl, struct dmu_tx *tx);
int dsl_worm_log_read(struct spa *spa, uint64_t offset, uint64_t *size,
    void *buf, uint64_t *end);

#ifdef	__cplusplus
}
#endif

#endif /* _SYS_DSL_WORM_H */
