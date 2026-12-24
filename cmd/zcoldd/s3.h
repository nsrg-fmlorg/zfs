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

#ifndef	_ZCOLDD_S3_H
#define	_ZCOLDD_S3_H

#include <stddef.h>
#include <stdint.h>

/* Where the store is and how to sign for it; the same for all threads. */
typedef struct s3_conf {
	const char	*sc_url;	/* endpoint, without trailing slash */
	const char	*sc_bucket;
	const char	*sc_region;
	const char	*sc_cacert;	/* CA file, or NULL for the default */
	char		*sc_userpwd;	/* "key:secret" */
} s3_conf_t;

typedef struct s3 s3_t;

/* Calls return 0, or one of these. */
#define	S3_ENOENT	(-1)	/* the store says there is no such object */
#define	S3_EFAIL	(-2)	/* anything else; worth another try later */

int s3_global_init(void);
s3_t *s3_open(const s3_conf_t *);
void s3_close(s3_t *);
int s3_put(s3_t *, const char *key, const void *buf, size_t len);
int s3_get(s3_t *, const char *key, uint64_t off, void *buf, size_t len);
int s3_delete(s3_t *, const char *key);
int s3_list(s3_t *, const char *prefix, int (*cb)(void *, const char *),
    void *arg);
const char *s3_error(const s3_t *);

#endif	/* _ZCOLDD_S3_H */
