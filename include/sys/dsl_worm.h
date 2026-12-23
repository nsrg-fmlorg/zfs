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

#include <sys/types.h>

#ifdef	__cplusplus
extern "C" {
#endif

struct spa;
struct dmu_tx;

/*
 * The WORM clock of a pool.
 */
void spa_worm_clock_start(struct spa *spa);
void spa_worm_clock_load(struct spa *spa);
void spa_worm_clock_flush(struct spa *spa, uint64_t txg, boolean_t force);

#ifdef	__cplusplus
}
#endif

#endif /* _SYS_DSL_WORM_H */
