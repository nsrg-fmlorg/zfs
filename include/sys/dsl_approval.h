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
 * Copyright (c) 2026, Showta Ishizaki. All rights reserved.
 */

#ifndef	_SYS_DSL_APPROVAL_H
#define	_SYS_DSL_APPROVAL_H

#include <sys/types.h>
#include <sys/fs/zfs.h>
#include <sys/nvpair.h>

#ifdef	__cplusplus
extern "C" {
#endif

struct dmu_tx;
struct dsl_dataset;
struct dsl_dir;
struct objset;
struct spa;

/*
 * What can be asked for.  The numbers are on disk.
 */
typedef enum approval_op {
	APPROVAL_OP_DESTROY = 1,	/* a snapshot, filesystem or volume */
	APPROVAL_OP_ROLLBACK = 2,	/* a head, to one given snapshot */
	APPROVAL_OP_RELEASE = 3,	/* one hold of a snapshot */
	APPROVAL_OP_UNPROTECT = 4,	/* take approval=on away */
	APPROVAL_OP_CHANGE_KEY = 5,	/* the wrapping key of a dataset */
	APPROVAL_OP_DESTROY_POOL = 6,
	APPROVAL_OP_REWIND_CHECKPOINT = 7,
	APPROVAL_OP_DISCARD_CHECKPOINT = 8,
} approval_op_t;

/*
 * The check functions return 0 when the operation may go on: because nothing
 * protects the target, or because an approved request names it.  They are to
 * be called from the check function of the sync task that does the operation,
 * so that every way to it is covered.  The consume functions belong at the
 * start of the sync function of the same task and use the approval up.
 */
int dsl_approval_check(struct dsl_dataset *, approval_op_t, const char *,
    struct dmu_tx *);
void dsl_approval_consume(struct dsl_dataset *, approval_op_t, const char *,
    struct dmu_tx *);

int dsl_approval_check_rollback(struct dsl_dataset *, struct dsl_dataset *,
    struct dmu_tx *);
void dsl_approval_consume_rollback(struct dsl_dataset *, struct dsl_dataset *,
    struct dmu_tx *);

int dsl_approval_check_props(struct dsl_dataset *, zprop_source_t, nvlist_t *,
    struct dmu_tx *);
void dsl_approval_consume_props(struct dsl_dataset *, zprop_source_t,
    nvlist_t *, struct dmu_tx *);

int dsl_approval_check_rename(struct dsl_dir *, struct dsl_dir *,
    struct dmu_tx *);
void dsl_approval_consume_rename(struct dsl_dir *, struct dsl_dir *,
    struct dmu_tx *);

int dsl_approval_check_rekey(struct dsl_dir *, struct dmu_tx *);
void dsl_approval_consume_rekey(struct dsl_dataset *, struct dmu_tx *);

int dsl_approval_check_promote(struct dsl_dataset *, struct dsl_dataset *);

int dsl_approval_check_pool(struct spa *, struct objset *, approval_op_t);
void dsl_approval_consume_pool(struct spa *, approval_op_t, struct dmu_tx *);
int dsl_approval_pool_destroy_check(struct spa *);
int dsl_approval_pool_destroy_consume(struct spa *);

/*
 * The ioctls.
 */
int dsl_approval_request(const char *, nvlist_t *, nvlist_t *);
int dsl_approval_approve(const char *, uint64_t, const uint8_t *,
    const uint8_t *, nvlist_t *);
int dsl_approval_cancel(const char *, uint64_t);
int dsl_approval_get(const char *, nvlist_t *, nvlist_t *);

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_DSL_APPROVAL_H */
