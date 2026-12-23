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

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <openssl/evp.h>
#include <sys/byteorder.h>
#include <sys/fs/zfs.h>
#include <sys/param.h>
#include <sys/sysmacros.h>

#include <libnvpair.h>
#include <libzfs_core.h>

#include "zfs_wormutil.h"

/*
 * No record comes close to this.  It only keeps a damaged length from being
 * taken for real.
 */
#define	WORM_LOG_REC_MAX	(1024 * 1024)

typedef enum worm_log_format {
	WORM_LOG_HUMAN,
	WORM_LOG_JSON,
	WORM_LOG_CHECK
} worm_log_format_t;

typedef struct worm_log {
	worm_log_format_t	wl_format;
	uint64_t		wl_count;
	uint64_t		wl_hash[4];	/* of the last record */
} worm_log_t;

/*
 * Replace what could mess up a terminal, or is not valid in JSON.
 */
static void
worm_escape(const char *str, char *buf, size_t size)
{
	size_t len = 0;

	for (const unsigned char *c = (const unsigned char *)str;
	    *c != '\0' && len + 5 <= size; c++) {
		if (*c < ' ' || *c >= 0x7f || *c == '\\') {
			len += snprintf(buf + len, size - len, "\\%03o", *c);
		} else {
			buf[len++] = *c;
		}
	}
	buf[len] = '\0';
}

/*
 * Print the names and values that not every record has, in the order in which
 * they were stored.
 */
static void
worm_log_print_rest(nvlist_t *rec)
{
	static const char *const common[] = {
		ZFS_WORM_LOG_SEQ, ZFS_WORM_LOG_TXG, ZFS_WORM_LOG_TIME,
		ZFS_WORM_LOG_CLOCK, ZFS_WORM_LOG_OP, ZFS_WORM_LOG_RESULT,
		ZFS_WORM_LOG_UID, ZFS_WORM_LOG_DATASET, ZFS_WORM_LOG_GUID,
	};
	static char buf[4 * MAXPATHLEN];

	for (nvpair_t *nvp = nvlist_next_nvpair(rec, NULL); nvp != NULL;
	    nvp = nvlist_next_nvpair(rec, nvp)) {
		const char *name = nvpair_name(nvp);
		boolean_t skip = B_FALSE;

		for (size_t i = 0; i < ARRAY_SIZE(common); i++) {
			if (strcmp(name, common[i]) == 0)
				skip = B_TRUE;
		}
		if (skip)
			continue;

		(void) printf(" %s", name);
		if (nvpair_type(nvp) == DATA_TYPE_UINT64) {
			(void) printf("=%" PRIu64, fnvpair_value_uint64(nvp));
		} else if (nvpair_type(nvp) == DATA_TYPE_STRING) {
			worm_escape(fnvpair_value_string(nvp), buf,
			    sizeof (buf));
			(void) printf("=%s", buf);
		}
	}
	(void) putchar('\n');
}

static void
worm_log_print_human(nvlist_t *rec)
{
	uint64_t seq = 0, uid, secs = 0, result = 0;
	const char *op = "-", *dataset = "-";
	char date[32] = "-", user[64] = "-";
	struct tm tm;
	time_t t;

	(void) nvlist_lookup_uint64(rec, ZFS_WORM_LOG_SEQ, &seq);
	(void) nvlist_lookup_uint64(rec, ZFS_WORM_LOG_TIME, &secs);
	(void) nvlist_lookup_uint64(rec, ZFS_WORM_LOG_RESULT, &result);
	(void) nvlist_lookup_string(rec, ZFS_WORM_LOG_OP, &op);
	(void) nvlist_lookup_string(rec, ZFS_WORM_LOG_DATASET, &dataset);

	t = (time_t)secs;
	if (localtime_r(&t, &tm) != NULL)
		(void) strftime(date, sizeof (date), "%F.%T", &tm);
	if (nvlist_lookup_uint64(rec, ZFS_WORM_LOG_UID, &uid) == 0) {
		struct passwd *pw = getpwuid((uid_t)uid);

		if (pw != NULL)
			(void) snprintf(user, sizeof (user), "%s",
			    pw->pw_name);
		else
			(void) snprintf(user, sizeof (user), "%" PRIu64, uid);
	}

	(void) printf("%" PRIu64 " %s %s %s ", seq, date, user, op);
	if (result == 0)
		(void) printf("ok");
	else
		(void) printf("error-%" PRIu64, result);
	(void) printf(" %s", dataset);
	worm_log_print_rest(rec);
}

static void
worm_log_print_json(const worm_log_t *wl, nvlist_t *rec)
{
	nvlist_t *out = fnvlist_alloc();
	static char buf[4 * MAXPATHLEN];

	for (nvpair_t *nvp = nvlist_next_nvpair(rec, NULL); nvp != NULL;
	    nvp = nvlist_next_nvpair(rec, nvp)) {
		if (nvpair_type(nvp) == DATA_TYPE_STRING) {
			worm_escape(fnvpair_value_string(nvp), buf,
			    sizeof (buf));
			fnvlist_add_string(out, nvpair_name(nvp), buf);
		} else if (nvpair_type(nvp) == DATA_TYPE_BOOLEAN) {
			fnvlist_add_boolean_value(out, nvpair_name(nvp),
			    B_TRUE);
		} else {
			fnvlist_add_nvpair(out, nvp);
		}
	}
	if (wl->wl_count != 0)
		(void) putchar(',');
	(void) nvlist_print_json(stdout, out);
	fnvlist_free(out);
}

/*
 * Check a record against the one before.  Its size includes the padding.
 */
static int
worm_log_verify(worm_log_t *wl, dsl_worm_log_rec_t *rec, size_t size)
{
	uint64_t hash[4];
	unsigned int len = sizeof (hash);

	memcpy(hash, rec->wlr_hash, sizeof (hash));
	memcpy(rec->wlr_hash, wl->wl_hash, sizeof (hash));
	if (EVP_Digest(rec, size, (unsigned char *)wl->wl_hash, &len,
	    EVP_sha256(), NULL) != 1)
		return (-1);

	return (memcmp(hash, wl->wl_hash, sizeof (hash)) == 0 ? 0 : -1);
}

/*
 * Go through the records in buf.  Returns how much of it was used, or -1 if
 * there is something that is not a valid record.
 */
static ssize_t
worm_log_records(worm_log_t *wl, uint8_t *buf, size_t size)
{
	size_t off = 0;

	while (size - off >= sizeof (dsl_worm_log_rec_t)) {
		dsl_worm_log_rec_t *rec = (void *)(buf + off);
		uint64_t len = BE_64(rec->wlr_len);
		size_t recsize;
		nvlist_t *nvl;
		uint64_t seq;

		if (len > WORM_LOG_REC_MAX)
			return (-1);
		recsize = sizeof (*rec) + P2ROUNDUP(len, sizeof (uint64_t));
		if (recsize > size - off)
			break;

		if (worm_log_verify(wl, rec, recsize) != 0 ||
		    nvlist_unpack((char *)(rec + 1), len, &nvl, 0) != 0)
			return (-1);
		if (nvlist_lookup_uint64(nvl, ZFS_WORM_LOG_SEQ, &seq) != 0 ||
		    seq != wl->wl_count) {
			fnvlist_free(nvl);
			return (-1);
		}
		if (wl->wl_format == WORM_LOG_HUMAN)
			worm_log_print_human(nvl);
		else if (wl->wl_format == WORM_LOG_JSON)
			worm_log_print_json(wl, nvl);
		fnvlist_free(nvl);

		wl->wl_count++;
		off += recsize;
	}

	return ((ssize_t)off);
}

static int
worm_log_read(const char *pool, worm_log_t *wl)
{
	uint8_t *buf = NULL;
	size_t have = 0;
	uint64_t offset = 0, end;
	int error;

	for (;;) {
		nvlist_t *result = NULL;
		uint8_t *data;
		uint_t size;
		ssize_t used;

		error = lzc_worm_log(pool, offset, &result);
		if (error != 0) {
			(void) fprintf(stderr, "cannot read the WORM log of "
			    "'%s': %s\n", pool, strerror(error));
			break;
		}
		end = fnvlist_lookup_uint64(result, ZFS_WORM_LOG_END);
		if (nvlist_lookup_uint8_array(result, ZFS_WORM_LOG_DATA,
		    &data, &size) != 0) {
			fnvlist_free(result);
			break;
		}

		buf = realloc(buf, have + size);
		if (buf == NULL) {
			(void) fprintf(stderr, "out of memory\n");
			exit(1);
		}
		memcpy(buf + have, data, size);
		have += size;
		offset += size;
		fnvlist_free(result);

		used = worm_log_records(wl, buf, have);
		if (used < 0) {
			error = EINVAL;
			break;
		}
		have -= used;
		memmove(buf, buf + used, have);
		if (offset >= end)
			break;
	}
	free(buf);

	/* It always ends with a complete record. */
	if (error == 0 && have != 0)
		error = EINVAL;
	if (error == EINVAL) {
		(void) fprintf(stderr, "the WORM log of '%s' is damaged after "
		    "%" PRIu64 " records\n", pool, wl->wl_count);
	}

	return (error == 0 ? 0 : 1);
}

int
zfs_worm_do_log(int argc, char **argv)
{
	worm_log_t wl = { .wl_format = WORM_LOG_HUMAN };
	char pool[ZFS_MAX_DATASET_NAME_LEN];
	int c, ret;

	while ((c = getopt(argc, argv, "cj")) != -1) {
		switch (c) {
		case 'c':
			wl.wl_format = WORM_LOG_CHECK;
			break;
		case 'j':
			wl.wl_format = WORM_LOG_JSON;
			break;
		default:
			(void) fprintf(stderr, "invalid option '%c'\n",
			    optopt);
			return (ZFS_WORM_USAGE);
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 1) {
		(void) fprintf(stderr, "%s pool argument\n",
		    argc == 0 ? "missing" : "more than one");
		return (ZFS_WORM_USAGE);
	}

	if ((ret = libzfs_core_init()) != 0) {
		(void) fprintf(stderr, "cannot open ZFS: %s\n", strerror(ret));
		return (1);
	}

	if (wl.wl_format == WORM_LOG_JSON) {
		worm_escape(argv[0], pool, sizeof (pool));
		(void) printf("{\"pool\":\"%s\",\"records\":[", pool);
	}
	ret = worm_log_read(argv[0], &wl);
	if (wl.wl_format == WORM_LOG_JSON)
		(void) printf("],\"complete\":%s}\n",
		    ret == 0 ? "true" : "false");
	if (wl.wl_format == WORM_LOG_CHECK && ret == 0) {
		(void) printf("%" PRIu64 "\t", wl.wl_count);
		for (size_t i = 0; i < ARRAY_SIZE(wl.wl_hash); i++) {
			(void) printf("%016" PRIx64,
			    (uint64_t)BE_64(wl.wl_hash[i]));
		}
		(void) putchar('\n');
	}
	libzfs_core_fini();

	return (ret);
}
