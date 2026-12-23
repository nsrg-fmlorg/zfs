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

#ifndef	_SYS_ED25519_H
#define	_SYS_ED25519_H

#ifdef _KERNEL
#include <sys/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define	ED25519_PUBLIC_KEY_LEN	32	/* RFC 8032, 5.1.5 */
#define	ED25519_SIGNATURE_LEN	64	/* RFC 8032, 5.1.6 */

/*
 * Returns 0 if the signature of the message is good.  There is nothing here
 * that signs: a private key has no business on the machine that checks.
 */
extern int ed25519_verify(const uint8_t signature[ED25519_SIGNATURE_LEN],
    const uint8_t public_key[ED25519_PUBLIC_KEY_LEN],
    const void *msg, size_t len);

#ifdef __cplusplus
}
#endif

#endif	/* _SYS_ED25519_H */
