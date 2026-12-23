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

/*
 * zpool approval: ask for, look at and hand in the approvals of operations that
 * cannot be undone.  Nothing here is trusted by the kernel; the keys and the
 * signatures are only brought from the formats of ssh-keygen into plain bytes.
 */

#include <sys/types.h>
#include <sys/fs/zfs.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libzfs.h>
#include <libzfs_core.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "zpool_util.h"

#define	KEY_LEN		32
#define	SIG_LEN		64
#define	MAX_KEYS	16
#define	MAX_FILE	4096

#define	DEFAULT_TTL	(24 * 60 * 60)
#define	DEFAULT_MAX_TTL	(7 * 24 * 60 * 60)

#define	KEY_TYPE	"ssh-ed25519"

typedef struct request_args {
	nvlist_t	*ra_items;
	const char	*ra_op;
	const char	*ra_arg;	/* tag of a hold, or NULL */
	const char	*ra_snapname;	/* only this snapshot, or NULL */
	uint64_t	ra_newer;	/* only snapshots created after this */
	boolean_t	ra_recurse;
} request_args_t;

/*
 * A buffer that is read from front to back.
 */
typedef struct reader {
	const uint8_t	*r_buf;
	size_t		r_len;
} reader_t;

static const char *
approval_strerror(int error)
{
	switch (error) {
	case ENOTSUP:
		return ("the approval feature is not enabled on this pool");
	case ERANGE:
		return ("the time to live is too short, or longer than the "
		    "policy allows");
	case ESRCH:
		return ("the pool has no approval policy");
	case EMFILE:
		return ("too many open requests");
	case E2BIG:
		return ("too many operations in one request");
	case EACCES:
		return ("the key is not one of the approvers");
	case EBADMSG:
		return ("the signature is not good for this request");
	case EALREADY:
		return ("this key has approved the request already");
	case ETIMEDOUT:
		return ("the request has expired");
	case ENOENT:
		return ("no such request or dataset");
	case ZFS_ERR_IOC_CMD_UNAVAIL:
		return ("the loaded zfs module does not support approvals");
	default:
		return (zfs_strerror(error));
	}
}

static int
approval_error(const char *what, const char *pool, int error)
{
	(void) fprintf(stderr, "cannot %s for '%s': %s\n", what, pool,
	    approval_strerror(error));
	return (1);
}

/*
 * A number of seconds, or of minutes, hours or days with a suffix.
 */
static int
parse_time(const char *str, uint64_t *valp)
{
	static const struct {
		char		suffix;
		uint64_t	secs;
	} units[] = {
		{ '\0', 1 }, { 's', 1 }, { 'm', 60 }, { 'h', 3600 },
		{ 'd', 86400 },
	};
	unsigned long long val;
	char *end;

	errno = 0;
	val = strtoull(str, &end, 10);
	if (errno != 0 || end == str || str[0] == '-' ||
	    val > 100ULL * 365 * 86400 ||
	    (end[0] != '\0' && end[1] != '\0'))
		goto invalid;
	for (size_t i = 0; i < ARRAY_SIZE(units); i++) {
		if (*end == units[i].suffix) {
			*valp = val * units[i].secs;
			return (0);
		}
	}
invalid:
	(void) fprintf(stderr, "invalid time '%s'\n", str);
	return (2);
}

static int
parse_id(const char *str, uint64_t *idp)
{
	char *end;

	errno = 0;
	*idp = strtoull(str, &end, 10);
	if (errno != 0 || end == str || *end != '\0' || str[0] == '-' ||
	    *idp == 0) {
		(void) fprintf(stderr, "invalid request number '%s'\n", str);
		return (2);
	}
	return (0);
}

/*
 * Read a small text file as a whole.  "-" is the standard input.
 */
static int
read_file(const char *path, char *buf, size_t size)
{
	boolean_t is_stdin = (strcmp(path, "-") == 0);
	FILE *fp = is_stdin ? stdin : fopen(path, "re");
	boolean_t failed;
	size_t len;

	if (fp == NULL) {
		(void) fprintf(stderr, "cannot open '%s': %s\n", path,
		    strerror(errno));
		return (1);
	}
	len = fread(buf, 1, size - 1, fp);
	failed = ferror(fp) || !feof(fp);
	buf[len] = '\0';
	if (!is_stdin)
		(void) fclose(fp);
	if (failed || strlen(buf) != len) {
		(void) fprintf(stderr, "cannot read '%s': not a key or "
		    "signature file\n", path);
		return (1);
	}
	return (0);
}

/*
 * Decode base64 up to the first character that is not part of it, going over
 * line ends.  Returns the number of bytes, or -1 if they do not fit.
 */
static ssize_t
base64_decode(const char *str, uint8_t *buf, size_t size)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789+/";
	uint32_t acc = 0;
	int bits = 0;
	size_t len = 0;

	for (; *str != '\0'; str++) {
		const char *p;

		if (*str == '\n' || *str == '\r')
			continue;
		p = strchr(digits, *str);
		if (p == NULL)
			break;
		acc = acc << 6 | (uint32_t)(p - digits);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (len == size)
				return (-1);
			buf[len++] = (uint8_t)(acc >> bits);
			acc &= (1U << bits) - 1;
		}
	}
	return ((ssize_t)len);
}

static int
get_uint32(reader_t *r, uint32_t *valp)
{
	if (r->r_len < 4)
		return (-1);
	*valp = (uint32_t)r->r_buf[0] << 24 | (uint32_t)r->r_buf[1] << 16 |
	    (uint32_t)r->r_buf[2] << 8 | (uint32_t)r->r_buf[3];
	r->r_buf += 4;
	r->r_len -= 4;
	return (0);
}

/*
 * A string of the SSH protocol: its length as 32 bits, and the bytes.
 */
static int
get_string(reader_t *r, reader_t *str)
{
	uint32_t len;

	if (get_uint32(r, &len) != 0 || len > r->r_len)
		return (-1);
	str->r_buf = r->r_buf;
	str->r_len = len;
	r->r_buf += len;
	r->r_len -= len;
	return (0);
}

static boolean_t
string_is(const reader_t *str, const char *want)
{
	return (str->r_len == strlen(want) &&
	    memcmp(str->r_buf, want, str->r_len) == 0);
}

/*
 * The type "ssh-ed25519" and so many bytes, which is what both a public key
 * and a signature look like.
 */
static int
get_ed25519(reader_t r, uint8_t *buf, size_t len)
{
	reader_t type, data;

	if (get_string(&r, &type) != 0 || !string_is(&type, KEY_TYPE) ||
	    get_string(&r, &data) != 0 || data.r_len != len || r.r_len != 0)
		return (-1);
	(void) memcpy(buf, data.r_buf, len);
	return (0);
}

/*
 * The first line of a .pub file.
 */
static int
read_public_key(const char *path, uint8_t *key)
{
	char text[MAX_FILE];
	uint8_t blob[256];
	reader_t r = { blob, 0 };
	ssize_t len;
	int error;

	error = read_file(path, text, sizeof (text));
	if (error != 0)
		return (error);
	if (strncmp(text, KEY_TYPE " ", strlen(KEY_TYPE) + 1) != 0)
		goto invalid;
	text[strcspn(text, "\r\n")] = '\0';
	len = base64_decode(text + strlen(KEY_TYPE) + 1, blob, sizeof (blob));
	if (len < 0)
		goto invalid;
	r.r_len = (size_t)len;
	if (get_ed25519(r, key, KEY_LEN) != 0)
		goto invalid;
	return (0);

invalid:
	(void) fprintf(stderr, "'%s' is not an ssh-ed25519 public key\n",
	    path);
	return (1);
}

/*
 * A signature of ssh-keygen -Y sign, see PROTOCOL.sshsig of OpenSSH.
 */
static int
read_signature(const char *path, uint8_t *key, uint8_t *sig)
{
	static const char begin[] = "-----BEGIN SSH SIGNATURE-----";
	char text[MAX_FILE];
	uint8_t blob[MAX_FILE];
	reader_t r = { blob, 0 }, pub, ns, reserved, hash, signature;
	uint32_t version;
	char *start;
	ssize_t len;
	int error;

	error = read_file(path, text, sizeof (text));
	if (error != 0)
		return (error);
	start = strstr(text, begin);
	if (start == NULL)
		goto invalid;
	len = base64_decode(start + strlen(begin), blob, sizeof (blob));
	if (len < 6 || memcmp(blob, "SSHSIG", 6) != 0)
		goto invalid;
	r.r_buf += 6;
	r.r_len = (size_t)len - 6;
	if (get_uint32(&r, &version) != 0 || version != 1 ||
	    get_string(&r, &pub) != 0 || get_string(&r, &ns) != 0 ||
	    get_string(&r, &reserved) != 0 || get_string(&r, &hash) != 0 ||
	    get_string(&r, &signature) != 0)
		goto invalid;
	if (!string_is(&ns, ZFS_APPROVAL_SIG_NAMESPACE)) {
		(void) fprintf(stderr, "'%s' was not made with the namespace "
		    "%s\n", path, ZFS_APPROVAL_SIG_NAMESPACE);
		return (1);
	}
	if (!string_is(&hash, "sha512")) {
		(void) fprintf(stderr, "'%s' was not made with sha512\n",
		    path);
		return (1);
	}
	if (get_ed25519(pub, key, KEY_LEN) != 0 ||
	    get_ed25519(signature, sig, SIG_LEN) != 0) {
		(void) fprintf(stderr, "'%s' was not made with an ssh-ed25519 "
		    "key\n", path);
		return (1);
	}
	return (0);

invalid:
	(void) fprintf(stderr, "'%s' is not a signature of ssh-keygen -Y "
	    "sign\n", path);
	return (1);
}

static void
print_next_step(const char *pool, uint64_t id)
{
	(void) printf("request %llu\n", (u_longlong_t)id);
	(void) printf("To approve it, an approver signs its text:\n"
	    "\tzpool approval show %s %llu > request.txt\n"
	    "\tssh-keygen -Y sign -n " ZFS_APPROVAL_SIG_NAMESPACE
	    " -f <key> request.txt\n"
	    "\tzpool approval approve %s %llu request.txt.sig\n",
	    pool, (u_longlong_t)id, pool, (u_longlong_t)id);
}

static int
approval_policy(int argc, char **argv)
{
	uint64_t ttl = DEFAULT_TTL, max_ttl = DEFAULT_MAX_TTL;
	uint64_t threshold = 0, id;
	uint8_t keys[MAX_KEYS * KEY_LEN];
	boolean_t none = B_FALSE;
	nvlist_t *policy;
	const char *pool;
	char *end;
	int c, nkeys, error;

	while ((c = getopt(argc, argv, "dm:n:t:")) != -1) {
		switch (c) {
		case 'd':
			none = B_TRUE;
			break;
		case 'm':
			if (parse_time(optarg, &max_ttl) != 0)
				return (2);
			break;
		case 'n':
			threshold = strtoull(optarg, &end, 10);
			if (*end != '\0' || threshold == 0 ||
			    threshold > MAX_KEYS) {
				(void) fprintf(stderr, "invalid number of "
				    "approvers '%s'\n", optarg);
				return (2);
			}
			break;
		case 't':
			if (parse_time(optarg, &ttl) != 0)
				return (2);
			break;
		default:
			return (2);
		}
	}
	argc -= optind;
	argv += optind;
	nkeys = argc - 1;
	if (argc < 1 || (none ? nkeys != 0 || threshold != 0 :
	    nkeys < 1 || threshold == 0)) {
		(void) fprintf(stderr, "either -d, or -n and the public keys "
		    "have to be given\n");
		return (2);
	}
	if (nkeys > MAX_KEYS) {
		(void) fprintf(stderr, "no more than %d keys are possible\n",
		    MAX_KEYS);
		return (1);
	}
	if (threshold > (uint64_t)nkeys) {
		(void) fprintf(stderr, "%llu approvers cannot be had from %d "
		    "keys\n", (u_longlong_t)threshold, nkeys);
		return (1);
	}
	pool = argv[0];
	for (int i = 0; i < nkeys; i++) {
		if (read_public_key(argv[i + 1], keys + i * KEY_LEN) != 0)
			return (1);
	}

	policy = fnvlist_alloc();
	if (!none) {
		fnvlist_add_uint64(policy, ZFS_APPROVAL_THRESHOLD, threshold);
		fnvlist_add_uint64(policy, ZFS_APPROVAL_MAX_TTL, max_ttl);
		fnvlist_add_uint8_array(policy, ZFS_APPROVAL_KEYS, keys,
		    (uint_t)nkeys * KEY_LEN);
	}
	error = lzc_approval_request(pool, NULL, policy, ttl, &id);
	fnvlist_free(policy);
	if (error == EINVAL) {
		(void) fprintf(stderr, "cannot request the policy for '%s': a "
		    "key is given twice or unsafe, or the longest time to "
		    "live is not from 60s to 30d\n", pool);
		return (1);
	}
	if (error != 0)
		return (approval_error("request the policy", pool, error));

	print_next_step(pool, id);
	if (!none && threshold == (uint64_t)nkeys) {
		(void) fprintf(stderr, "warning: all %d keys will be needed "
		    "for an approval.  If one of them is lost, nothing can\n"
		    "be approved any more, and that cannot be undone.  "
		    "Consider more keys than are needed.\n", nkeys);
	}
	return (0);
}

static void
add_item(request_args_t *ra, const char *op, const char *name)
{
	nvlist_t *item = fnvlist_alloc();
	char idx[16];

	(void) snprintf(idx, sizeof (idx), "%llu",
	    (u_longlong_t)fnvlist_num_pairs(ra->ra_items));
	fnvlist_add_string(item, ZFS_APPROVAL_OP, op);
	fnvlist_add_string(item, ZFS_APPROVAL_NAME, name);
	if (ra->ra_arg != NULL)
		fnvlist_add_string(item, ZFS_APPROVAL_ARG, ra->ra_arg);
	fnvlist_add_nvlist(ra->ra_items, idx, item);
	fnvlist_free(item);
}

static int
add_snapshot_cb(zfs_handle_t *zhp, void *data)
{
	request_args_t *ra = data;

	if (zfs_prop_get_int(zhp, ZFS_PROP_CREATETXG) > ra->ra_newer)
		add_item(ra, "destroy", zfs_get_name(zhp));
	zfs_close(zhp);
	return (0);
}

/*
 * The dataset with all that is below it, or only the snapshots of this name.
 */
static int
add_tree_cb(zfs_handle_t *zhp, void *data)
{
	request_args_t *ra = data;
	char name[ZFS_MAX_DATASET_NAME_LEN];
	int error = 0;

	if (ra->ra_snapname != NULL) {
		(void) snprintf(name, sizeof (name), "%s@%s",
		    zfs_get_name(zhp), ra->ra_snapname);
		if (zfs_dataset_exists(g_zfs, name, ZFS_TYPE_SNAPSHOT))
			add_item(ra, ra->ra_op, name);
	} else {
		add_item(ra, ra->ra_op, zfs_get_name(zhp));
		if (strcmp(ra->ra_op, "destroy") == 0)
			error = zfs_iter_snapshots_v2(zhp, 0, add_snapshot_cb,
			    ra, 0, 0);
	}
	if (error == 0)
		error = zfs_iter_filesystems_v2(zhp, 0, add_tree_cb, ra);
	zfs_close(zhp);
	return (error);
}

/*
 * What "zfs destroy -r", "zfs rollback -r" and so on would do.
 */
static int
add_recursive(request_args_t *ra, char *name)
{
	zfs_handle_t *zhp, *snap;
	char *at = strchr(name, '@');
	int error;

	if (at != NULL && strcmp(ra->ra_op, "rollback") == 0) {
		snap = zfs_open(g_zfs, name, ZFS_TYPE_SNAPSHOT);
		if (snap == NULL)
			return (1);
		ra->ra_newer = zfs_prop_get_int(snap, ZFS_PROP_CREATETXG);
		zfs_close(snap);
		add_item(ra, ra->ra_op, name);
	}
	if (at != NULL)
		*at = '\0';
	zhp = zfs_open(g_zfs, name, ZFS_TYPE_FILESYSTEM | ZFS_TYPE_VOLUME);
	if (at != NULL)
		*at = '@';
	if (zhp == NULL)
		return (1);
	if (ra->ra_newer != 0) {
		error = zfs_iter_snapshots_v2(zhp, 0, add_snapshot_cb, ra, 0,
		    0);
		zfs_close(zhp);
		ra->ra_newer = 0;
		return (error);
	}
	ra->ra_snapname = at != NULL ? at + 1 : NULL;
	return (add_tree_cb(zhp, ra));
}

static int
approval_request(int argc, char **argv)
{
	request_args_t ra = { 0 };
	uint64_t ttl = DEFAULT_TTL, id;
	const char *pool;
	int c, error = 0;

	while ((c = getopt(argc, argv, "+rt:")) != -1) {
		switch (c) {
		case 'r':
			ra.ra_recurse = B_TRUE;
			break;
		case 't':
			if (parse_time(optarg, &ttl) != 0)
				return (2);
			break;
		default:
			return (2);
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 2) {
		(void) fprintf(stderr, "missing pool or operation\n");
		return (2);
	}
	pool = argv[0];
	ra.ra_op = argv[1];
	argc -= 2;
	argv += 2;

	ra.ra_items = fnvlist_alloc();
	if (strcmp(ra.ra_op, "destroy-pool") == 0 ||
	    strcmp(ra.ra_op, "rewind-checkpoint") == 0 ||
	    strcmp(ra.ra_op, "discard-checkpoint") == 0) {
		if (argc != 0)
			goto usage;
		add_item(&ra, ra.ra_op, pool);
	} else {
		if (strcmp(ra.ra_op, "release") == 0 && argc > 0) {
			ra.ra_arg = argv[0];
			argc--;
			argv++;
		}
		if (argc == 0)
			goto usage;
	}
	for (int i = 0; i < argc && error == 0; i++) {
		if (ra.ra_recurse)
			error = add_recursive(&ra, argv[i]);
		else
			add_item(&ra, ra.ra_op, argv[i]);
	}
	if (error != 0) {
		fnvlist_free(ra.ra_items);
		return (1);
	}

	error = lzc_approval_request(pool, ra.ra_items, NULL, ttl, &id);
	fnvlist_free(ra.ra_items);
	if (error == EINVAL) {
		(void) fprintf(stderr, "cannot request an approval for '%s': "
		    "the operation does not exist or is not for something "
		    "like this\n", pool);
		return (1);
	}
	if (error != 0)
		return (approval_error("request an approval", pool, error));
	print_next_step(pool, id);
	return (0);

usage:
	(void) fprintf(stderr, "wrong number of names for '%s'\n", ra.ra_op);
	fnvlist_free(ra.ra_items);
	return (2);
}

static void
print_key(const uint8_t *key)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789+/";
	static const char head[] = "\0\0\0\013" KEY_TYPE "\0\0\0\040";
	uint8_t blob[sizeof (head) - 1 + KEY_LEN];

	(void) memcpy(blob, head, sizeof (head) - 1);
	(void) memcpy(blob + sizeof (head) - 1, key, KEY_LEN);
	(void) printf("\t" KEY_TYPE " ");
	/* The length is a multiple of three, there is no padding. */
	for (size_t i = 0; i < sizeof (blob); i += 3) {
		uint32_t v = (uint32_t)blob[i] << 16 |
		    (uint32_t)blob[i + 1] << 8 | blob[i + 2];

		(void) printf("%c%c%c%c", digits[v >> 18],
		    digits[(v >> 12) & 63], digits[(v >> 6) & 63],
		    digits[v & 63]);
	}
	(void) printf("\n");
}

static void
print_policy(nvlist_t *policy)
{
	uint8_t *keys;
	uint_t len;

	keys = fnvlist_lookup_uint8_array(policy, ZFS_APPROVAL_KEYS, &len);
	(void) printf("policy: %llu of %u keys have to approve, within at most "
	    "%llu seconds\n",
	    (u_longlong_t)fnvlist_lookup_uint64(policy,
	    ZFS_APPROVAL_THRESHOLD), len / KEY_LEN,
	    (u_longlong_t)fnvlist_lookup_uint64(policy, ZFS_APPROVAL_MAX_TTL));
	for (uint_t i = 0; i + KEY_LEN <= len; i += KEY_LEN)
		print_key(keys + i);
}

static void
print_request(const char *id, nvlist_t *req)
{
	time_t expires = (time_t)fnvlist_lookup_uint64(req,
	    ZFS_APPROVAL_EXPIRES);
	uint64_t missing;
	const char *state;
	char when[64];
	struct tm tm;

	if (time(NULL) >= expires)
		state = "expired";
	else if (fnvlist_lookup_boolean_value(req, ZFS_APPROVAL_READY))
		state = "approved";
	else
		state = "waiting";
	(void) strftime(when, sizeof (when), "%Y-%m-%d %H:%M:%S",
	    localtime_r(&expires, &tm));
	(void) printf("request %s: %s, %llu of %llu approvals", id, state,
	    (u_longlong_t)fnvlist_lookup_uint64(req, ZFS_APPROVAL_APPROVALS),
	    (u_longlong_t)fnvlist_lookup_uint64(req, ZFS_APPROVAL_THRESHOLD));
	if (nvlist_lookup_uint64(req, ZFS_APPROVAL_NEWKEYS_MISSING,
	    &missing) == 0)
		(void) printf(", new policy, %llu new keys to sign",
		    (u_longlong_t)missing);
	else
		(void) printf(", %llu operations",
		    (u_longlong_t)fnvlist_lookup_uint64(req,
		    ZFS_APPROVAL_NITEMS));
	(void) printf(", expires %s\n", when);
}

static int
approval_status(int argc, char **argv)
{
	nvlist_t *result = NULL, *nvl;
	int error;

	if (argc != 2)
		return (2);
	error = lzc_approval_get(argv[1], 0, &result);
	if (error != 0)
		return (approval_error("get the approvals", argv[1], error));
	if (nvlist_lookup_nvlist(result, ZFS_APPROVAL_POLICY, &nvl) == 0)
		print_policy(nvl);
	else
		(void) printf("policy: none\n");
	if (nvlist_lookup_nvlist(result, ZFS_APPROVAL_REQUESTS, &nvl) == 0) {
		for (nvpair_t *pair = nvlist_next_nvpair(nvl, NULL);
		    pair != NULL; pair = nvlist_next_nvpair(nvl, pair))
			print_request(nvpair_name(pair),
			    fnvpair_value_nvlist(pair));
	}
	fnvlist_free(result);
	return (0);
}

/*
 * Print the text of a request as it is, it is going to be signed.
 */
static int
approval_show(int argc, char **argv)
{
	nvlist_t *result = NULL, *requests;
	uint64_t id;
	int error;

	if (argc != 3 || parse_id(argv[2], &id) != 0)
		return (2);
	error = lzc_approval_get(argv[1], id, &result);
	if (error == 0 && nvlist_lookup_nvlist(result, ZFS_APPROVAL_REQUESTS,
	    &requests) != 0)
		error = ENOENT;
	if (error != 0) {
		nvlist_free(result);
		return (approval_error("show the request", argv[1], error));
	}
	for (nvpair_t *pair = nvlist_next_nvpair(requests, NULL);
	    pair != NULL; pair = nvlist_next_nvpair(requests, pair))
		(void) fputs(fnvlist_lookup_string(fnvpair_value_nvlist(pair),
		    ZFS_APPROVAL_MESSAGE), stdout);
	fnvlist_free(result);
	return (fflush(stdout) == 0 ? 0 : 1);
}

static int
approval_approve(int argc, char **argv)
{
	uint8_t key[KEY_LEN], sig[SIG_LEN];
	boolean_t ready;
	uint64_t id;
	int error;

	if (argc != 4 || parse_id(argv[2], &id) != 0)
		return (2);
	error = read_signature(argv[3], key, sig);
	if (error != 0)
		return (error);
	error = lzc_approval_approve(argv[1], id, key, sig, &ready);
	if (error != 0)
		return (approval_error("approve the request", argv[1], error));
	(void) printf("request %llu: %s\n", (u_longlong_t)id,
	    ready ? "approved" : "more approvals are needed");
	return (0);
}

static int
approval_cancel(int argc, char **argv)
{
	uint64_t id;
	int error;

	if (argc != 3 || parse_id(argv[2], &id) != 0)
		return (2);
	error = lzc_approval_cancel(argv[1], id);
	if (error != 0)
		return (approval_error("cancel the request", argv[1], error));
	return (0);
}

/*
 * Returns 2 if the usage is to be shown.
 */
int
zpool_approval(int argc, char **argv)
{
	static const struct {
		const char	*name;
		int		(*func)(int, char **);
	} commands[] = {
		{ "status",	approval_status },
		{ "policy",	approval_policy },
		{ "request",	approval_request },
		{ "show",	approval_show },
		{ "approve",	approval_approve },
		{ "cancel",	approval_cancel },
	};

	if (argc < 2) {
		(void) fprintf(stderr, "missing subcommand\n");
		return (2);
	}
	for (size_t i = 0; i < ARRAY_SIZE(commands); i++) {
		if (strcmp(argv[1], commands[i].name) == 0)
			return (commands[i].func(argc - 1, argv + 1));
	}
	(void) fprintf(stderr, "invalid subcommand '%s'\n", argv[1]);
	return (2);
}
