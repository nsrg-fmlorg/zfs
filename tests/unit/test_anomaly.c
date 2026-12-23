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

/* Does zfs_anomalyd(8) tell encryption from other work? */

#include <stdlib.h>
#include <string.h>

#include "anomaly_score.h"
#include "unit.h"

#define	MB	(1ULL << 20)

static const anomaly_tuning_t armed = {
	.at_min_bytes = ANOMALY_MIN_BYTES,
	.at_min_files = ANOMALY_MIN_FILES,
	.at_compressed = B_TRUE,
};

static uint_t
score_with(const anomaly_counters_t *ac, const anomaly_tuning_t *at,
    const anomaly_peaks_t *ap)
{
	anomaly_evidence_t ae;

	anomaly_weigh(ac, at, &ae);
	return (anomaly_score(&ae, AW_FAST, ap, at));
}

static uint_t
score(const anomaly_counters_t *ac)
{
	const anomaly_peaks_t none = { 0 };

	return (score_with(ac, &armed, &none));
}

static MunitResult
test_attacks(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	/* over the file */
	anomaly_counters_t inplace = { .ac = {
		[AC_WRITTEN] = 20 * MB, [AC_RANDOM] = 20 * MB,
		[AC_OW_RANDOM] = 20 * MB, [AC_OW_RANDOM_COMP] = 20 * MB } };
	munit_assert_uint(score(&inplace), >=, ANOMALY_SCORE_ALARM);

	/* the same while much else is written */
	inplace.ac[AC_WRITTEN] = 2000 * MB;
	munit_assert_uint(score(&inplace), >=, ANOMALY_SCORE_ALARM);

	/* a new file, and the old one is removed */
	anomaly_counters_t copy = { .ac = {
		[AC_WRITTEN] = 20 * MB, [AC_RANDOM] = 20 * MB,
		[AC_FREED] = 19 * MB, [AC_FREED_COMP] = 19 * MB,
		[AC_REMOVES] = 40 } };
	munit_assert_uint(score(&copy), >=, ANOMALY_SCORE_ALARM);

	/* the same, when a part of the files did not compress before */
	copy.ac[AC_FREED_COMP] = 13 * MB;
	munit_assert_uint(score(&copy), >=, ANOMALY_SCORE_ALARM);

	/* files that did not compress, with a new extension */
	anomaly_counters_t ext = { .ac = {
		[AC_WRITTEN] = 1 * MB, [AC_RANDOM] = 1 * MB,
		[AC_OW_RANDOM] = 1 * MB, [AC_RENAMES_EXT] = 40,
		[AC_RENAMES_EXT_BYTES] = 1 * MB } };
	munit_assert_uint(score(&ext), >=, ANOMALY_SCORE_ALARM);
	return (MUNIT_OK);
}

static MunitResult
test_normal(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	/* video or backups come in */
	const anomaly_counters_t media = { .ac = {
		[AC_WRITTEN] = 9000 * MB, [AC_RANDOM] = 9000 * MB } };
	munit_assert_uint(score(&media), ==, 0);

	/* and replace older ones */
	const anomaly_counters_t rotate = { .ac = {
		[AC_WRITTEN] = 900 * MB, [AC_RANDOM] = 900 * MB,
		[AC_FREED] = 900 * MB, [AC_REMOVES] = 1 } };
	munit_assert_uint(score(&rotate), ==, 0);

	/* text and compressed files are replaced by newer ones */
	const anomaly_counters_t again = { .ac = {
		[AC_WRITTEN] = 600 * MB, [AC_RANDOM] = 200 * MB,
		[AC_FREED] = 300 * MB, [AC_FREED_COMP] = 200 * MB } };
	munit_assert_uint(score(&again), ==, 0);

	/* logs are compressed */
	const anomaly_counters_t gzip = { .ac = {
		[AC_WRITTEN] = 20 * MB, [AC_RANDOM] = 20 * MB,
		[AC_FREED] = 100 * MB, [AC_FREED_COMP] = 100 * MB } };
	munit_assert_uint(score(&gzip), ==, 0);

	/* files are renamed and nothing random is written */
	const anomaly_counters_t renames = { .ac = {
		[AC_WRITTEN] = 100 * MB, [AC_RENAMES_EXT] = 5000 } };
	munit_assert_uint(score(&renames), ==, 0);

	/* small files are renamed while a video is written over */
	const anomaly_counters_t both = { .ac = {
		[AC_WRITTEN] = 200 * MB, [AC_RANDOM] = 200 * MB,
		[AC_OVERWRITTEN] = 200 * MB, [AC_OW_RANDOM] = 200 * MB,
		[AC_RENAMES_EXT] = 200, [AC_RENAMES_EXT_BYTES] = 1 * MB } };
	munit_assert_uint(score(&both), ==, 0);
	return (MUNIT_OK);
}

static MunitResult
test_uncompressed(const MunitParameter params[], void *data)
{
	(void) params, (void) data;
	const anomaly_peaks_t none = { 0 };
	anomaly_tuning_t at = armed;
	anomaly_counters_t ac = { .ac = {
		[AC_WRITTEN] = 20 * MB, [AC_RANDOM] = 20 * MB,
		[AC_OW_RANDOM] = 20 * MB } };

	/* It is not known what was there before, so it takes more. */
	at.at_compressed = B_FALSE;
	munit_assert_uint(score_with(&ac, &at, &none), <, ANOMALY_SCORE_ALARM);
	ac.ac[AC_WRITTEN] = ac.ac[AC_RANDOM] = ac.ac[AC_OW_RANDOM] = 40 * MB;
	munit_assert_uint(score_with(&ac, &at, &none), >=,
	    ANOMALY_SCORE_ALARM);
	return (MUNIT_OK);
}

static MunitResult
test_history(const MunitParameter params[], void *data)
{
	(void) params, (void) data;
	const anomaly_counters_t one = { .ac = { [AC_WRITTEN] = 1 } };
	const anomaly_counters_t none = { 0 };
	anomaly_history_t *ah = anomaly_history_create(5);

	munit_assert_ptr_not_null(ah);
	for (int i = 0; i < 1000; i++)
		anomaly_history_add(ah, &one);
	munit_assert_uint64(anomaly_history_sum(ah, AW_FAST)->ac[AC_WRITTEN],
	    ==, 12);
	munit_assert_uint64(anomaly_history_sum(ah, AW_SLOW)->ac[AC_WRITTEN],
	    ==, 720);
	for (int i = 0; i < 12; i++)
		anomaly_history_add(ah, &none);
	munit_assert_uint64(anomaly_history_sum(ah, AW_FAST)->ac[AC_WRITTEN],
	    ==, 0);
	munit_assert_uint64(anomaly_history_sum(ah, AW_SLOW)->ac[AC_WRITTEN],
	    ==, 708);
	anomaly_history_clear(ah);
	munit_assert_uint64(anomaly_history_sum(ah, AW_SLOW)->ac[AC_WRITTEN],
	    ==, 0);
	anomaly_history_destroy(ah);
	return (MUNIT_OK);
}

static MunitResult
test_learning(const MunitParameter params[], void *data)
{
	(void) params, (void) data;
	anomaly_learner_t al = { 0 };
	const uint_t period = ANOMALY_LEARN_PERIOD;
	anomaly_evidence_t ae[AW_COUNT] = { { .ae_bytes = 7 * MB } };
	anomaly_tuning_t learning = armed;

	/* Limits are higher at first. */
	learning.at_learning = B_TRUE;
	ae[AW_FAST].ae_bytes = 9 * MB;
	munit_assert_uint(anomaly_score(&ae[AW_FAST], AW_FAST, &al.al_peaks,
	    &learning), <, ANOMALY_SCORE_ALARM);
	munit_assert_uint(anomaly_score(&ae[AW_FAST], AW_FAST, &al.al_peaks,
	    &armed), >=, ANOMALY_SCORE_ALARM);

	/* What is going on now must not raise them. */
	anomaly_learn(&al, ae, period - 1);
	munit_assert_uint64(al.al_peaks.ap_peak[AW_FAST].ae_bytes, ==, 0);
	anomaly_learn(&al, ae, 1);
	munit_assert_uint64(al.al_peaks.ap_peak[AW_FAST].ae_bytes, ==, 0);

	/* It does if a whole period follows without an alarm, */
	anomaly_learner_t quiet = al;
	anomaly_learn(&quiet, ae, period);
	munit_assert_uint64(quiet.al_peaks.ap_peak[AW_FAST].ae_bytes, ==,
	    9 * MB);
	munit_assert_uint(anomaly_score(&ae[AW_FAST], AW_FAST,
	    &quiet.al_peaks, &armed), <, ANOMALY_SCORE_ALARM);

	/* and not after one. */
	anomaly_unlearn(&al);
	memset(ae, 0, sizeof (ae));
	anomaly_learn(&al, ae, period);
	anomaly_learn(&al, ae, period);
	munit_assert_uint64(al.al_peaks.ap_peak[AW_FAST].ae_bytes, ==, 0);

	/* No amount of it, or a damaged state file, raises them for good. */
	al.al_peaks.ap_peak[AW_FAST].ae_bytes = UINT64_MAX;
	ae[AW_FAST].ae_bytes = 17 * ANOMALY_MIN_BYTES;
	munit_assert_uint(anomaly_score(&ae[AW_FAST], AW_FAST, &al.al_peaks,
	    &armed), >=, ANOMALY_SCORE_ALARM);
	return (MUNIT_OK);
}

static MunitTest anomaly_tests[] = {
	UNIT_TEST("attacks",		test_attacks),
	UNIT_TEST("normal",		test_normal),
	UNIT_TEST("uncompressed",	test_uncompressed),
	UNIT_TEST("history",		test_history),
	UNIT_TEST("learning",		test_learning),
	{ 0 },
};

static const MunitSuite anomaly_test_suite = {
	"anomaly.",
	anomaly_tests,
	NULL,
	1,
	MUNIT_SUITE_OPTION_NONE,
};

int
main(int argc, char **argv)
{
	return (munit_suite_main(&anomaly_test_suite, NULL, argc, argv));
}
