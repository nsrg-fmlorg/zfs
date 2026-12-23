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

#ifndef	_SYS_ZFS_SYNCREPL_H
#define	_SYS_ZFS_SYNCREPL_H

#include <sys/types.h>

#ifdef	__cplusplus
extern "C" {
#endif

/*
 * Synchronous replication of a volume to a volume on another host.
 *
 * What is stored with the dataset, and what the two hosts tell each other
 * when they connect.  All fields are 64 bits wide: the structure is stored
 * as one ZAP entry of the dataset's DSL directory, and sent as an nvlist
 * array.
 */
#define	SYNCREPL_VERSION	1
#define	SYNCREPL_HISTORY	7

typedef enum syncrepl_role {
	SYNCREPL_ROLE_NONE = 0,
	SYNCREPL_ROLE_PRIMARY,		/* writable, sends its writes */
	SYNCREPL_ROLE_SECONDARY,	/* read-only, applies them */
	SYNCREPL_NUM_ROLES
} syncrepl_role_t;

/* What the primary does with a sync write that the secondary can't get. */
typedef enum syncrepl_policy {
	SYNCREPL_POLICY_NONE = 0,
	SYNCREPL_POLICY_WAIT,		/* block it until the peer is back */
	SYNCREPL_POLICY_CONTINUE,	/* complete it without the peer */
	SYNCREPL_NUM_POLICIES
} syncrepl_policy_t;

/*
 * Primary: no sync write completes without the secondary, even after a
 * reboot.  This is set before the secondary is told that it is PROMOTABLE,
 * and cleared only after it was told that it is not (or by force), so that
 * a PROMOTABLE secondary has every completed sync write.
 */
#define	SYNCREPL_FLAG_ARMED		(1ULL << 0)
/* Secondary: may be promoted without force. */
#define	SYNCREPL_FLAG_PROMOTABLE	(1ULL << 1)
/* Secondary: was a primary, its own changes may be thrown away. */
#define	SYNCREPL_FLAG_DISCARD		(1ULL << 2)
/* Secondary: has not caught up since it was last connected. */
#define	SYNCREPL_FLAG_STALE		(1ULL << 3)
#define	SYNCREPL_FLAG_ALL		((1ULL << 4) - 1)

typedef struct syncrepl_phys {
	uint64_t	srp_version;
	uint64_t	srp_role;
	uint64_t	srp_policy;
	uint64_t	srp_flags;
	uint64_t	srp_gen;	/* changes each time one is promoted */
	uint64_t	srp_history[SYNCREPL_HISTORY];	/* newest first */
} syncrepl_phys_t;

#define	SYNCREPL_PHYS_WORDS	(sizeof (syncrepl_phys_t) / sizeof (uint64_t))

/*
 * The stream from the primary, and the acknowledgements that come back.
 * Every field is little-endian.  A write frame is followed by its data.
 */
#define	SYNCREPL_FRAME_MAGIC	0x5a53594e4352504cULL	/* ZSYNCRPL */
#define	SYNCREPL_MAX_DATA	(128 * 1024)

typedef enum syncrepl_frame_type {
	SYNCREPL_FRAME_READY = 1,	/* writes are being queued */
	SYNCREPL_FRAME_WRITE,
	SYNCREPL_FRAME_FREE,
	SYNCREPL_FRAME_FLUSH,		/* make it durable, and acknowledge */
	SYNCREPL_FRAME_MARK,		/* flush, then change state (arg) */
	SYNCREPL_FRAME_ACK,
	SYNCREPL_NUM_FRAMES
} syncrepl_frame_type_t;

typedef enum syncrepl_mark {
	SYNCREPL_MARK_NONE = 0,
	SYNCREPL_MARK_INSYNC,		/* caught up */
	SYNCREPL_MARK_PROMOTABLE,	/* caught up, and primary is ARMED */
	SYNCREPL_MARK_UNPROMOTABLE,	/* primary is about to go alone */
	SYNCREPL_NUM_MARKS
} syncrepl_mark_t;

typedef struct syncrepl_frame {
	uint64_t	srf_magic;
	uint32_t	srf_type;
	uint32_t	srf_arg;
	uint64_t	srf_seq;
	uint64_t	srf_offset;
	uint64_t	srf_length;
	uint64_t	srf_cksum[4];	/* fletcher4 of the frame and data */
} syncrepl_frame_t;

/* innvl and outnvl of ZFS_IOC_SYNCREPL. */
#define	SYNCREPL_CMD		"cmd"
#define	SYNCREPL_CMD_GET	"get"
#define	SYNCREPL_CMD_ENABLE	"enable"
#define	SYNCREPL_CMD_DISABLE	"disable"
#define	SYNCREPL_CMD_JOIN	"join"
#define	SYNCREPL_CMD_PROMOTE	"promote"
#define	SYNCREPL_CMD_DEMOTE	"demote"
#define	SYNCREPL_CMD_ALONE	"alone"
#define	SYNCREPL_CMD_SOURCE	"source"
#define	SYNCREPL_CMD_START	"start"
#define	SYNCREPL_CMD_ACKS	"acks"
#define	SYNCREPL_CMD_TARGET	"target"

#define	SYNCREPL_ARG_FORCE	"force"
#define	SYNCREPL_ARG_POLICY	"policy"
#define	SYNCREPL_ARG_PEER	"peer"
#define	SYNCREPL_ARG_FD		"fd"
#define	SYNCREPL_ARG_ACKFD	"ackfd"
#define	SYNCREPL_ARG_SNAP	"snapshot"

#define	SYNCREPL_OUT_CONFIG	"config"
#define	SYNCREPL_OUT_ATTACHED	"attached"
#define	SYNCREPL_OUT_INSYNC	"insync"
#define	SYNCREPL_OUT_WAITING	"waiting"
#define	SYNCREPL_OUT_SEQ	"seq"
#define	SYNCREPL_OUT_ACKED	"acked"
#define	SYNCREPL_OUT_QUEUED	"queued"
#define	SYNCREPL_OUT_ACK_AGE	"ack_age_ms"

#if defined(_KERNEL) || defined(LIB_ZPOOL_BUILD)
#include <sys/zil.h>
#include <sys/dsl_dir.h>
#include <sys/dmu_objset.h>

/* The queue of a primary; zil_repl_t is in sys/zil_impl.h. */
extern void zil_repl_init(zilog_t *zilog);
extern void zil_repl_fini(zilog_t *zilog);
extern void zil_repl_assign(zilog_t *zilog, itx_t *itx, uint64_t txg);
extern uint64_t zil_repl_commit_start(zilog_t *zilog);
extern int zil_repl_commit_wait(zilog_t *zilog, uint64_t seq);
extern void zil_repl_close(zilog_t *zilog);

/* The stored state. */
extern int dsl_syncrepl_get(dsl_dir_t *dd, syncrepl_phys_t *srp);
extern int dsl_syncrepl_check_receive(dsl_dir_t *dd);
extern int dsl_syncrepl_check_modify(dsl_dir_t *dd);

/* Called when a volume is opened or resized. */
extern int zfs_syncrepl_open(objset_t *os, boolean_t *readonly);
extern int zfs_syncrepl_check_resize(objset_t *os);

extern int zfs_ioc_syncrepl(const char *name, nvlist_t *innvl,
    nvlist_t *outnvl);
#endif

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_ZFS_SYNCREPL_H */
