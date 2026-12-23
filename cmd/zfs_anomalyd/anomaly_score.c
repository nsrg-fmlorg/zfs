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

/*
 * Tell from the kstats of a dataset whether its files are being encrypted.
 *
 * Encryption for ransom has to turn data that has structure into data that
 * looks random, and to take the original away.  It does so in one of two ways:
 * it writes over the file, or it writes another file and removes or truncates
 * the first.  Either way about as many bytes appear as go away, which is not
 * so when files are compressed.  Writing random looking data alone means
 * nothing: video, archives and backups all look that way.
 *
 * This only does arithmetic, so that it can be tested by itself.
 */

#include <sys/param.h>
#include <stdlib.h>
#include <string.h>

#include "anomaly_score.h"

const char *const anomaly_counter_names[AC_COUNT] = {
	[AC_WRITTEN] = "blk_written",
	[AC_RANDOM] = "blk_random",
	[AC_OVERWRITTEN] = "blk_overwritten",
	[AC_OW_RANDOM] = "blk_ow_random",
	[AC_OW_RANDOM_COMP] = "blk_ow_random_comp",
	[AC_FREED] = "blk_freed",
	[AC_FREED_COMP] = "blk_freed_comp",
	[AC_RENAMES_EXT] = "renames_ext",
	[AC_RENAMES_EXT_BYTES] = "renames_ext_bytes",
	[AC_REMOVES] = "removes",
};

/* The smaller of new and freed data must be this part of the larger one. */
#define	BALANCE_PERCENT		70

/* The slow window has a higher limit. */
#define	SLOW_FACTOR		8

/* Limits are this many times what is normal, */
#define	PEAK_FACTOR		3

/* but what was learned can raise them to no more than this many times. */
#define	PEAK_LIMIT_FACTOR	16

/* Until enough was learned, limits are this many times higher. */
#define	LEARNING_FACTOR		4

/*
 * Without compression it is not known what the data was before, so there has
 * to be this many times more of it.
 */
#define	UNKNOWN_FACTOR		4

/*
 * More random data than this many times the size of the files that got another
 * extension was not written to them.
 */
#define	RENAME_FACTOR		4

/* What was learned is halved in this time. */
#define	PEAK_HALF_LIFE_SECS	(14 * 24 * 3600)

struct anomaly_history {
	uint_t ah_len[AW_COUNT];
	uint_t ah_next;
	anomaly_counters_t ah_sum[AW_COUNT];
	anomaly_counters_t *ah_ring;	/* ah_len[AW_SLOW] entries */
};

anomaly_history_t *
anomaly_history_create(uint_t interval)
{
	anomaly_history_t *ah = calloc(1, sizeof (*ah));

	if (ah == NULL)
		return (NULL);

	ah->ah_len[AW_FAST] = MAX(ANOMALY_FAST_SECS / interval, 1);
	ah->ah_len[AW_SLOW] = MAX(ANOMALY_SLOW_SECS / interval, 1);
	ah->ah_ring = calloc(ah->ah_len[AW_SLOW], sizeof (*ah->ah_ring));
	if (ah->ah_ring == NULL) {
		free(ah);
		return (NULL);
	}
	return (ah);
}

void
anomaly_history_destroy(anomaly_history_t *ah)
{
	if (ah == NULL)
		return;
	free(ah->ah_ring);
	free(ah);
}

void
anomaly_history_clear(anomaly_history_t *ah)
{
	memset(ah->ah_ring, 0, ah->ah_len[AW_SLOW] * sizeof (*ah->ah_ring));
	memset(ah->ah_sum, 0, sizeof (ah->ah_sum));
}

void
anomaly_history_add(anomaly_history_t *ah, const anomaly_counters_t *delta)
{
	uint_t len = ah->ah_len[AW_SLOW];

	for (int w = 0; w < AW_COUNT; w++) {
		uint_t old = (ah->ah_next + len - ah->ah_len[w]) % len;

		for (int c = 0; c < AC_COUNT; c++) {
			ah->ah_sum[w].ac[c] -= ah->ah_ring[old].ac[c];
			ah->ah_sum[w].ac[c] += delta->ac[c];
		}
	}
	ah->ah_ring[ah->ah_next] = *delta;
	ah->ah_next = (ah->ah_next + 1) % len;
}

const anomaly_counters_t *
anomaly_history_sum(const anomaly_history_t *ah, anomaly_window_t w)
{
	return (&ah->ah_sum[w]);
}

/* The counters are not read all at once, so they can be a little off. */
static uint64_t
less(uint64_t a, uint64_t b)
{
	return (a > b ? a - b : 0);
}

/* What was written in place of what was freed, if that is what happened. */
static uint64_t
balanced(uint64_t written, uint64_t freed)
{
	uint64_t lo = MIN(written, freed);
	uint64_t hi = MAX(written, freed);

	return (lo >= hi / 100 * BALANCE_PERCENT ? lo : 0);
}

void
anomaly_weigh(const anomaly_counters_t *sum, const anomaly_tuning_t *at,
    anomaly_evidence_t *ae)
{
	const uint64_t *ac = sum->ac;
	uint64_t r = ac[AC_RANDOM];

	/*
	 * Besides what is written over other data, look at how much more
	 * random data and how much less other data there is than before.
	 * Files of both kinds that are replaced by their like, as when they
	 * are copied again, change neither.
	 */
	uint64_t gain = less(r, ac[AC_OW_RANDOM]);
	uint64_t other = less(less(ac[AC_WRITTEN], r),
	    less(ac[AC_OVERWRITTEN], ac[AC_OW_RANDOM]));

	if (at->at_compressed) {
		gain = less(gain, less(ac[AC_FREED], ac[AC_FREED_COMP]));
		ae->ae_bytes = ac[AC_OW_RANDOM_COMP] +
		    balanced(gain, less(ac[AC_FREED_COMP], other));
	} else {
		ae->ae_bytes = (ac[AC_OW_RANDOM] +
		    balanced(gain, less(ac[AC_FREED], other))) /
		    UNKNOWN_FACTOR;
	}

	/*
	 * Files that get another extension matter only while most of what is
	 * written is random and old data goes away with it, and only if they
	 * can be the files that were written.
	 */
	ae->ae_files = 0;
	if (r > 0 && r >= ac[AC_WRITTEN] / 2 &&
	    ac[AC_OW_RANDOM] + ac[AC_FREED] >= r / 2 &&
	    r / RENAME_FACTOR <= ac[AC_RENAMES_EXT_BYTES])
		ae->ae_files = ac[AC_RENAMES_EXT];
}

static uint_t
score_one(uint64_t value, uint64_t min, uint64_t peak, anomaly_window_t w,
    boolean_t learning)
{
	uint64_t limit;

	min = MAX(min, 1);
	if (w == AW_SLOW)
		min *= SLOW_FACTOR;
	peak = MIN(peak, min * PEAK_LIMIT_FACTOR / PEAK_FACTOR);
	limit = MAX(min, peak * PEAK_FACTOR);
	if (learning)
		limit = MAX(limit, min * LEARNING_FACTOR);

	if (value / limit >= ANOMALY_SCORE_MAX / 100)
		return (ANOMALY_SCORE_MAX);
	return ((uint_t)((double)value * 100 / (double)limit));
}

uint_t
anomaly_score(const anomaly_evidence_t *ae, anomaly_window_t w,
    const anomaly_peaks_t *ap, const anomaly_tuning_t *at)
{
	const anomaly_evidence_t *peak = &ap->ap_peak[w];
	uint_t bytes = score_one(ae->ae_bytes, at->at_min_bytes,
	    peak->ae_bytes, w, at->at_learning);
	uint_t files = score_one(ae->ae_files, at->at_min_files,
	    peak->ae_files, w, at->at_learning);

	return (MAX(bytes, files));
}

static void
raise_peaks(anomaly_peaks_t *ap, const anomaly_evidence_t *ae)
{
	for (int w = 0; w < AW_COUNT; w++) {
		anomaly_evidence_t *peak = &ap->ap_peak[w];

		peak->ae_bytes = MAX(peak->ae_bytes, ae[w].ae_bytes);
		peak->ae_files = MAX(peak->ae_files, ae[w].ae_files);
	}
}

static void
decay_peaks(anomaly_peaks_t *ap)
{
	/* ln 2 is 0.693; for such small steps this is close enough */
	double keep = 1.0 - 0.693 * ANOMALY_LEARN_PERIOD / PEAK_HALF_LIFE_SECS;

	for (int w = 0; w < AW_COUNT; w++) {
		anomaly_evidence_t *peak = &ap->ap_peak[w];

		peak->ae_bytes = (uint64_t)((double)peak->ae_bytes * keep);
		peak->ae_files = (uint64_t)((double)peak->ae_files * keep);
	}
}

void
anomaly_learn(anomaly_learner_t *al, const anomaly_evidence_t ae[AW_COUNT],
    uint_t interval)
{
	raise_peaks(&al->al_current, ae);
	al->al_elapsed += interval;
	if (al->al_elapsed < ANOMALY_LEARN_PERIOD)
		return;

	decay_peaks(&al->al_peaks);
	raise_peaks(&al->al_peaks, al->al_waiting.ap_peak);
	al->al_waiting = al->al_current;
	memset(&al->al_current, 0, sizeof (al->al_current));
	al->al_elapsed = 0;
}

/* There was an alarm, so what came just before it was not normal. */
void
anomaly_unlearn(anomaly_learner_t *al)
{
	memset(&al->al_waiting, 0, sizeof (al->al_waiting));
	memset(&al->al_current, 0, sizeof (al->al_current));
	al->al_elapsed = 0;
}
