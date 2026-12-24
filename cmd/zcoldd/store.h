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
 * Copyright (c) 2026, Showta Ishizaki
 */

#ifndef	_ZCOLDD_STORE_H
#define	_ZCOLDD_STORE_H

#include <stdint.h>
#include <sys/types.h>

#include "s3.h"

#define	SECT_SHIFT	12
#define	SECT_SIZE	(1 << SECT_SHIFT)
#define	CHUNK_SHIFT	22
#define	CHUNK_SIZE	(1 << CHUNK_SHIFT)
#define	CHUNK_SECTS	(1 << (CHUNK_SHIFT - SECT_SHIFT))

#define	STORE_MIN_SIZE	(64ULL << 20)
#define	STORE_MAX_SIZE	(1ULL << 50)

typedef enum {
	STORE_OPEN,		/* what is in the state directory */
	STORE_CREATE,		/* a new, empty device */
	STORE_RECOVER		/* state directory lost: ask the store */
} store_mode_t;

typedef struct store_conf {
	s3_conf_t	stc_s3;
	const char	*stc_dir;	/* state directory */
	const char	*stc_prefix;	/* of all keys: "", or ends in '/' */
	uint64_t	stc_size;	/* STORE_CREATE only */
	uint64_t	stc_limit;	/* bytes of data waiting for upload */
	unsigned	stc_delay;	/* seconds before an upload */
	unsigned	stc_timeout;	/* seconds of retries before an error */
	unsigned	stc_uploads;	/* threads */
	int		stc_force;	/* accept a state directory on ZFS */
} store_conf_t;

int store_open(const store_conf_t *, store_mode_t);
void store_close(void);
uint64_t store_size(void);
void store_upload_all(void);

/* These return 0 or an errno.  Offset and length are whole sectors. */
int store_read(s3_t *, void *, uint64_t, size_t);
int store_write(const void *, uint64_t, size_t);
int store_trim(uint64_t, uint64_t);
int store_flush(void);

void warnlog(const char *, ...) __attribute__((format(printf, 1, 2)));

#endif	/* _ZCOLDD_STORE_H */
