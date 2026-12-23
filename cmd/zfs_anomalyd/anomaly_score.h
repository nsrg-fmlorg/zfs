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
 * Copyright (c) 2026 Showta Ishizaki. All rights reserved.
 */

#ifndef	_ANOMALY_SCORE_H
#define	_ANOMALY_SCORE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef	__cplusplus
extern "C" {
#endif

/* The kstats that are looked at; see anomaly_counter_names[]. */
typedef enum {
	AC_WRITTEN,
	AC_RANDOM,
	AC_OVERWRITTEN,
	AC_OW_RANDOM,
	AC_OW_RANDOM_COMP,
	AC_FREED,
	AC_FREED_COMP,
	AC_RENAMES_EXT,
	AC_RENAMES_EXT_BYTES,
	AC_REMOVES,
	AC_COUNT
} anomaly_counter_t;

extern const char *const anomaly_counter_names[AC_COUNT];

typedef struct anomaly_counters {
	uint64_t ac[AC_COUNT];
} anomaly_counters_t;

/* The windows that activity is summed over. */
typedef enum {
	AW_FAST,
	AW_SLOW,
	AW_COUNT
} anomaly_window_t;

#define	ANOMALY_FAST_SECS	60
#define	ANOMALY_SLOW_SECS	3600

/* How much was replaced by random data, as far as can be told. */
typedef struct anomaly_evidence {
	uint64_t ae_bytes;
	uint64_t ae_files;
} anomaly_evidence_t;

/* The most evidence seen in normal use.  This is what is learned. */
typedef struct anomaly_peaks {
	anomaly_evidence_t ap_peak[AW_COUNT];
} anomaly_peaks_t;

/*
 * What was seen only counts as normal once enough time went by without an
 * alarm.  Otherwise the start of an attack would raise the limits for the
 * rest of it.
 */
typedef struct anomaly_learner {
	anomaly_peaks_t al_peaks;
	anomaly_peaks_t al_waiting;	/* the previous period */
	anomaly_peaks_t al_current;	/* this period */
	uint_t al_elapsed;		/* seconds into this period */
} anomaly_learner_t;

#define	ANOMALY_LEARN_PERIOD	ANOMALY_SLOW_SECS

typedef struct anomaly_tuning {
	uint64_t at_min_bytes;
	uint64_t at_min_files;
	boolean_t at_compressed;	/* the dataset has compression on */
	boolean_t at_learning;
} anomaly_tuning_t;

#define	ANOMALY_MIN_BYTES	(8ULL << 20)
#define	ANOMALY_MIN_FILES	32

/* Scores are percentages of the limit. */
#define	ANOMALY_SCORE_SUSPECT	25
#define	ANOMALY_SCORE_ALARM	100
#define	ANOMALY_SCORE_MAX	100000

typedef struct anomaly_history anomaly_history_t;

anomaly_history_t *anomaly_history_create(uint_t interval);
void anomaly_history_destroy(anomaly_history_t *);
void anomaly_history_clear(anomaly_history_t *);
void anomaly_history_add(anomaly_history_t *, const anomaly_counters_t *);
const anomaly_counters_t *anomaly_history_sum(const anomaly_history_t *,
    anomaly_window_t);

void anomaly_weigh(const anomaly_counters_t *, const anomaly_tuning_t *,
    anomaly_evidence_t *);
uint_t anomaly_score(const anomaly_evidence_t *, anomaly_window_t,
    const anomaly_peaks_t *, const anomaly_tuning_t *);
void anomaly_learn(anomaly_learner_t *, const anomaly_evidence_t [AW_COUNT],
    uint_t interval);
void anomaly_unlearn(anomaly_learner_t *);

#ifdef	__cplusplus
}
#endif

#endif	/* _ANOMALY_SCORE_H */
