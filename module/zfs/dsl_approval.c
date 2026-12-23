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
 * Approval of destructive operations by other people.
 *
 * A pool can hold the public keys of a number of people, its approvers, and
 * how many of them it takes to approve something.  From then on a dataset
 * with approval=on, and the pool itself, can only be destroyed, rolled back
 * and so on once enough of the approvers have signed a request that names
 * exactly that operation on exactly that object.
 *
 * An approver is a key and not a user, because root can become any user.  The
 * private keys never come near this machine: the request is turned into a
 * text, the approver signs the text wherever the key lives, and only the
 * signature comes back.  The kernel checks it, so that root cannot approve
 * anything by running a different zpool command.
 *
 * What is approved is remembered in the pool, and the operation itself is then
 * done with the ordinary command.  It looks for an approved request in the
 * check function of its sync task, and uses it up in the sync function.  All
 * ways to an operation, be it an ioctl, a channel program or a receive, meet
 * there, and because the use and the operation are in the same txg an approval
 * is good for one time only, crash or not.
 *
 * An object is identified by its object number, guid and creation txg.  The
 * name can be changed after the approval, and the guid alone is not enough: a
 * received snapshot has the guid of the one that was sent, so within one pool
 * two snapshots can share it.
 *
 * This guards the operations of ZFS.  It does not guard against somebody who
 * writes to the disks directly or who loads a different kernel module.
 *
 * On disk there is one ZAP object, DMU_POOL_APPROVAL in the pool directory.
 * It exists as long as there is a policy or a request, and so long the
 * feature is active.  <id> is the number of the request in hexadecimal, and
 * 0 for what is in force.
 *
 *	p/<id>	uint64[]	threshold, number of keys, longest ttl
 *	k/<id>	uint8[]		the public keys, one after the other
 *	r/<id>	uint64[]	the request, see approval_req_t
 *	i/<id>/<op>/<guid>/<object>/<creation txg>/<SHA-256 of the argument>
 *		uint8[]		the line of the text for this item
 *	pending	uint64[]	the next number, then those of all requests
 */

#include <sys/zfs_context.h>
#include <sys/dmu.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_tx.h>
#include <sys/dsl_approval.h>
#include <sys/dsl_crypt.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_prop.h>
#include <sys/dsl_synctask.h>
#include <sys/ed25519.h>
#include <sys/sha2.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zap.h>
#include <sys/zfeature.h>

#include "zfs_prop.h"

#define	APPROVAL_MAX_KEYS	16
#define	APPROVAL_MAX_REQUESTS	32
#define	APPROVAL_MAX_ITEMS	256
#define	APPROVAL_MIN_TTL	60ULL			/* seconds */
#define	APPROVAL_MAX_TTL	(30ULL * 24 * 60 * 60)

#define	APPROVAL_KEYNAME_LEN	160
/* Two names, each byte of which may be written as \xNN, and the numbers. */
#define	APPROVAL_LINE_LEN	(2 * 4 * ZAP_MAXNAMELEN + 256)

/* What the lines of a request may add up to. */
#define	APPROVAL_MAX_TEXT	(256 * 1024)

#define	APPROVAL_PENDING	"pending"

typedef struct approval_policy {
	uint64_t	ap_threshold;	/* how many have to sign, 0 for none */
	uint64_t	ap_nkeys;
	uint64_t	ap_max_ttl;
	uint8_t		ap_keys[APPROVAL_MAX_KEYS][ED25519_PUBLIC_KEY_LEN];
} approval_policy_t;

#define	APPROVAL_POLICY_NUMS	3	/* the fields before ap_keys */

typedef enum approval_kind {
	APPROVAL_KIND_ITEMS = 1,	/* use up the items one by one */
	APPROVAL_KIND_POLICY = 2,	/* put p/<id> and k/<id> in force */
} approval_kind_t;

/* On disk as an array of uint64_t. */
typedef struct approval_req {
	uint64_t	ar_kind;
	uint64_t	ar_nonce[2];
	uint64_t	ar_created;
	uint64_t	ar_expires;
	uint64_t	ar_nitems;
	uint64_t	ar_signed;	/* bit n: key n in force */
	uint64_t	ar_newsigned;	/* bit n: new key n */
} approval_req_t;

#define	APPROVAL_REQ_NUMS	(sizeof (approval_req_t) / sizeof (uint64_t))

typedef struct approval_pending {
	uint64_t	apd_next;
	uint64_t	apd_ids[APPROVAL_MAX_REQUESTS];
	uint64_t	apd_count;	/* not on disk */
} approval_pending_t;

typedef struct approval_item {
	approval_op_t	ai_op;
	char		ai_key[APPROVAL_KEYNAME_LEN];	/* from <op> on */
	char		ai_line[APPROVAL_LINE_LEN];
} approval_item_t;

static const char *const approval_op_names[] = {
	[APPROVAL_OP_DESTROY] = "destroy",
	[APPROVAL_OP_ROLLBACK] = "rollback",
	[APPROVAL_OP_RELEASE] = "release",
	[APPROVAL_OP_UNPROTECT] = "unprotect",
	[APPROVAL_OP_CHANGE_KEY] = "change-key",
	[APPROVAL_OP_DESTROY_POOL] = "destroy-pool",
	[APPROVAL_OP_REWIND_CHECKPOINT] = "rewind-checkpoint",
	[APPROVAL_OP_DISCARD_CHECKPOINT] = "discard-checkpoint",
};

static boolean_t
approval_op_is_pool(approval_op_t op)
{
	return (op == APPROVAL_OP_DESTROY_POOL ||
	    op == APPROVAL_OP_REWIND_CHECKPOINT ||
	    op == APPROVAL_OP_DISCARD_CHECKPOINT);
}

static int
approval_op_lookup(const char *name, approval_op_t *opp)
{
	for (int op = 1; op < ARRAY_SIZE(approval_op_names); op++) {
		if (strcmp(name, approval_op_names[op]) == 0) {
			*opp = op;
			return (0);
		}
	}
	return (SET_ERROR(EINVAL));
}

/*
 * The clock that expiry goes by, in one place so that it can be replaced by
 * one that does not go back.
 */
static uint64_t
approval_now(void)
{
	return ((uint64_t)gethrestime_sec());
}

/*
 * A time before the creation means that the clock was set back.  Take that as
 * expired as well, or an old approval could be brought back to life.
 */
static boolean_t
approval_expired_at(const approval_req_t *ar, uint64_t now)
{
	return (now < ar->ar_created || now >= ar->ar_expires);
}

static boolean_t
approval_expired(const approval_req_t *ar)
{
	return (approval_expired_at(ar, approval_now()));
}

/*
 * Reading what is on disk.  All of it is checked here, and anything that is
 * not as it was written is an error.  The callers take every error as "not
 * approved".
 */

static int
approval_obj(objset_t *mos, uint64_t *objp)
{
	return (zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT, DMU_POOL_APPROVAL,
	    sizeof (uint64_t), 1, objp));
}

static void
approval_name(char *buf, char type, uint64_t id)
{
	(void) snprintf(buf, APPROVAL_KEYNAME_LEN, "%c/%016llx", type,
	    (u_longlong_t)id);
}

/*
 * What is wrong with a policy, whether it is from a disk or a user.
 */
static int
approval_policy_verify(const approval_policy_t *ap)
{
	/* No keys: this is the request to do without a policy. */
	if (ap->ap_nkeys == 0)
		return (ap->ap_threshold == 0 ? 0 : SET_ERROR(EINVAL));

	if (ap->ap_nkeys > APPROVAL_MAX_KEYS || ap->ap_threshold == 0 ||
	    ap->ap_threshold > ap->ap_nkeys ||
	    ap->ap_max_ttl < APPROVAL_MIN_TTL ||
	    ap->ap_max_ttl > APPROVAL_MAX_TTL)
		return (SET_ERROR(EINVAL));

	/* A key that is there twice would count as two people. */
	for (uint64_t i = 1; i < ap->ap_nkeys; i++) {
		for (uint64_t j = 0; j < i; j++) {
			if (memcmp(ap->ap_keys[i], ap->ap_keys[j],
			    ED25519_PUBLIC_KEY_LEN) == 0)
				return (SET_ERROR(EINVAL));
		}
	}
	return (0);
}

/*
 * Read an entry that has to be exactly this long.  zap_lookup() is also content
 * with a shorter one, and would leave the rest of the buffer as it was.
 */
static int
approval_read(objset_t *mos, uint64_t obj, const char *name, uint64_t intsz,
    uint64_t num, void *buf)
{
	uint64_t has_intsz, has_num;
	int error;

	error = zap_length(mos, obj, name, &has_intsz, &has_num);
	if (error != 0)
		return (error);
	if (has_intsz != intsz || has_num != num)
		return (SET_ERROR(EIO));
	return (zap_lookup(mos, obj, name, intsz, num, buf));
}

static int
approval_policy_load(objset_t *mos, uint64_t obj, uint64_t id,
    approval_policy_t *ap)
{
	char name[APPROVAL_KEYNAME_LEN];
	int error;

	memset(ap, 0, sizeof (*ap));
	approval_name(name, 'p', id);
	error = approval_read(mos, obj, name, sizeof (uint64_t),
	    APPROVAL_POLICY_NUMS, ap);
	if (error != 0)
		return (error);
	if (ap->ap_nkeys > APPROVAL_MAX_KEYS)
		return (SET_ERROR(EIO));
	if (ap->ap_nkeys != 0) {
		approval_name(name, 'k', id);
		error = approval_read(mos, obj, name, 1,
		    ap->ap_nkeys * ED25519_PUBLIC_KEY_LEN, ap->ap_keys);
		if (error != 0)
			return (SET_ERROR(EIO));
	}
	if (approval_policy_verify(ap) != 0)
		return (SET_ERROR(EIO));
	return (0);
}

/*
 * The policy in force.  ENOENT if there is none.
 */
static int
approval_policy_current(objset_t *mos, uint64_t *objp, approval_policy_t *ap)
{
	int error;

	error = approval_obj(mos, objp);
	if (error != 0)
		return (error);
	error = approval_policy_load(mos, *objp, 0, ap);
	if (error == 0 && ap->ap_nkeys == 0)
		error = SET_ERROR(EIO);
	return (error);
}

static int
approval_req_load(objset_t *mos, uint64_t obj, uint64_t id,
    approval_req_t *ar)
{
	char name[APPROVAL_KEYNAME_LEN];
	int error;

	approval_name(name, 'r', id);
	error = approval_read(mos, obj, name, sizeof (uint64_t),
	    APPROVAL_REQ_NUMS, ar);
	if (error != 0)
		return (error);
	if ((ar->ar_kind != APPROVAL_KIND_ITEMS &&
	    ar->ar_kind != APPROVAL_KIND_POLICY) ||
	    ar->ar_nitems > APPROVAL_MAX_ITEMS ||
	    ar->ar_expires < ar->ar_created ||
	    ar->ar_expires - ar->ar_created > APPROVAL_MAX_TTL)
		return (SET_ERROR(EIO));
	return (0);
}

static int
approval_pending_load(objset_t *mos, uint64_t obj, approval_pending_t *apd)
{
	uint64_t intsz, num;
	int error;

	memset(apd, 0, sizeof (*apd));
	apd->apd_next = 1;
	error = zap_length(mos, obj, APPROVAL_PENDING, &intsz, &num);
	if (error == ENOENT)
		return (0);
	if (error != 0)
		return (error);
	if (intsz != sizeof (uint64_t) || num < 1 ||
	    num > 1 + APPROVAL_MAX_REQUESTS)
		return (SET_ERROR(EIO));
	error = zap_lookup(mos, obj, APPROVAL_PENDING, sizeof (uint64_t), num,
	    apd);
	if (error != 0)
		return (error);
	apd->apd_count = num - 1;
	return (0);
}

static boolean_t
approval_no_policy(objset_t *mos)
{
	uint64_t obj;

	return (approval_obj(mos, &obj) == ENOENT);
}

/*
 * Has the request been signed by enough people?
 */
static uint64_t
approval_count(uint64_t mask, uint64_t nkeys)
{
	uint64_t n = 0;

	for (uint64_t i = 0; i < nkeys; i++)
		n += (mask >> i) & 1;
	return (n);
}

static int
approval_key_index(const approval_policy_t *ap, const uint8_t *key)
{
	for (uint64_t i = 0; i < ap->ap_nkeys; i++) {
		if (memcmp(ap->ap_keys[i], key, ED25519_PUBLIC_KEY_LEN) == 0)
			return ((int)i);
	}
	return (-1);
}

/*
 * The keys a new policy brings in have to sign for it as well.  It shows that
 * somebody has the private key; with a wrong one in the policy nobody might
 * ever be able to approve anything again.
 */
static uint64_t
approval_newkeys_missing(const approval_req_t *ar, const approval_policy_t *cur,
    const approval_policy_t *new)
{
	uint64_t n = 0;

	for (uint64_t i = 0; i < new->ap_nkeys; i++) {
		if (((ar->ar_newsigned >> i) & 1) == 0 &&
		    approval_key_index(cur, new->ap_keys[i]) == -1)
			n++;
	}
	return (n);
}

/*
 * cur is all zero if there is no policy yet; new is NULL if the request is not
 * for a policy.
 */
static boolean_t
approval_req_ready(const approval_req_t *ar, const approval_policy_t *cur,
    const approval_policy_t *new)
{
	if (approval_count(ar->ar_signed, cur->ap_nkeys) < cur->ap_threshold)
		return (B_FALSE);
	return (new == NULL || approval_newkeys_missing(ar, cur, new) == 0);
}

/*
 * The text that is signed.
 */

typedef struct approval_buf {
	char	*ab_buf;
	size_t	ab_size;
	size_t	ab_len;
} approval_buf_t;

static __printflike(2, 3) void
approval_printf(approval_buf_t *ab, const char *fmt, ...)
{
	size_t left = ab->ab_size - ab->ab_len;
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(ab->ab_buf + ab->ab_len, left, fmt, ap);
	va_end(ap);
	ab->ab_len += MIN((size_t)MAX(n, 0), left - 1);
}

/*
 * A tag can hold any byte.  Write it so that it cannot be taken for another
 * line of the text or upset the terminal of the approver.
 */
static void
approval_print_quoted(approval_buf_t *ab, const char *s)
{
	approval_printf(ab, "\"");
	for (; *s != '\0'; s++) {
		uint8_t c = (uint8_t)*s;

		if (c < ' ' || c > '~' || c == '"' || c == '\\')
			approval_printf(ab, "\\x%02x", c);
		else
			approval_printf(ab, "%c", c);
	}
	approval_printf(ab, "\"");
}

static void
approval_print_time(approval_buf_t *ab, const char *what, uint64_t t)
{
	uint64_t days = t / 86400, secs = t % 86400;
	uint64_t year = 1970, month = 0;
	static const uint8_t mdays[] =
	    { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	/* Also keeps the loop short if the time is nonsense. */
	if (days > 366 * 1000) {
		approval_printf(ab, "%s: %llu\n", what, (u_longlong_t)t);
		return;
	}
	for (;;) {
		boolean_t leap = (year % 4 == 0 && year % 100 != 0) ||
		    year % 400 == 0;
		uint64_t len = mdays[month] + (month == 1 && leap ? 1 : 0);

		if (days < len)
			break;
		days -= len;
		if (++month == 12) {
			month = 0;
			year++;
		}
	}
	approval_printf(ab, "%s: %04llu-%02llu-%02lluT%02llu:%02llu:%02lluZ\n",
	    what, (u_longlong_t)year, (u_longlong_t)month + 1,
	    (u_longlong_t)days + 1, (u_longlong_t)secs / 3600,
	    (u_longlong_t)secs / 60 % 60, (u_longlong_t)secs % 60);
}

/*
 * Print a key as it is in the .pub file of its owner: base64 of the string
 * "ssh-ed25519" and the key, each with its length in front (RFC 8709, 4).
 */
static void
approval_print_key(approval_buf_t *ab, const uint8_t *key)
{
	static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789+/";
	static const char head[] = "\0\0\0\013ssh-ed25519\0\0\0\040";
	uint8_t blob[sizeof (head) - 1 + ED25519_PUBLIC_KEY_LEN];

	/* No padding to take care of. */
	_Static_assert(sizeof (blob) % 3 == 0, "length of the key blob");

	memcpy(blob, head, sizeof (head) - 1);
	memcpy(blob + sizeof (head) - 1, key, ED25519_PUBLIC_KEY_LEN);
	approval_printf(ab, "ssh-ed25519 ");
	for (size_t i = 0; i < sizeof (blob); i += 3) {
		uint32_t v = blob[i] << 16 | blob[i + 1] << 8 | blob[i + 2];

		approval_printf(ab, "%c%c%c%c", b64[v >> 18],
		    b64[(v >> 12) & 63], b64[(v >> 6) & 63], b64[v & 63]);
	}
	approval_printf(ab, "\n");
}

/*
 * Read the lines of the items of a request into an array ordered as in the
 * request.  The caller frees them with approval_lines_free(), also after an
 * error.
 */
static int
approval_lines_load(objset_t *mos, uint64_t obj, uint64_t id,
    const approval_req_t *ar, char **lines, size_t *sizep)
{
	char prefix[APPROVAL_KEYNAME_LEN];
	zap_attribute_t *za = zap_attribute_alloc();
	zap_cursor_t zc;
	uint64_t found = 0;
	size_t len, size = 0;
	int error;

	approval_name(prefix, 'i', id);
	len = strlcat(prefix, "/", sizeof (prefix));

	for (zap_cursor_init(&zc, mos, obj);
	    (error = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		uint64_t num = za->za_num_integers;
		uint64_t idx;
		char *line;

		if (strncmp(za->za_name, prefix, len) != 0)
			continue;
		if (za->za_integer_length != 1 || num < 6 ||
		    num > APPROVAL_LINE_LEN ||
		    size + num > APPROVAL_MAX_TEXT) {
			error = SET_ERROR(EIO);
			break;
		}
		line = kmem_zalloc(APPROVAL_LINE_LEN, KM_SLEEP);
		error = zap_lookup(mos, obj, za->za_name, 1, num, line);
		if (error == 0 && line[num - 1] != '\0')
			error = SET_ERROR(EIO);
		if (error == 0) {
			/* "0003 destroy ..." */
			line[4] = '\0';
			idx = zfs_strtonum(line, NULL);
			line[4] = ' ';
			if (idx >= APPROVAL_MAX_ITEMS || lines[idx] != NULL)
				error = SET_ERROR(EIO);
			else
				lines[idx] = line;
		}
		if (error != 0) {
			kmem_free(line, APPROVAL_LINE_LEN);
			break;
		}
		size += num;
		found++;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);

	if (error == ENOENT)
		error = (found == ar->ar_nitems ? 0 : SET_ERROR(EIO));
	*sizep = size;
	return (error);
}

static void
approval_lines_free(char **lines)
{
	for (int i = 0; i < APPROVAL_MAX_ITEMS; i++) {
		if (lines[i] != NULL)
			kmem_free(lines[i], APPROVAL_LINE_LEN);
	}
	kmem_free(lines, APPROVAL_MAX_ITEMS * sizeof (char *));
}

/*
 * Write the text of a request.  On success ab_buf is to be freed with
 * vmem_free().
 */
static int
approval_text(spa_t *spa, uint64_t obj, uint64_t id, const approval_req_t *ar,
    const approval_policy_t *new, approval_buf_t *ab)
{
	objset_t *mos = spa_meta_objset(spa);
	char **lines;
	size_t size;
	int error;

	lines = kmem_zalloc(APPROVAL_MAX_ITEMS * sizeof (char *), KM_SLEEP);
	error = approval_lines_load(mos, obj, id, ar, lines, &size);
	if (error != 0) {
		approval_lines_free(lines);
		return (error);
	}

	ab->ab_size = size + 1024 + APPROVAL_MAX_KEYS * 128 +
	    APPROVAL_MAX_ITEMS * 16;
	ab->ab_buf = vmem_zalloc(ab->ab_size, KM_SLEEP);
	ab->ab_len = 0;

	approval_printf(ab, "OpenZFS approval request, version 1\n"
	    "pool: %llu\nrequest: %llu\nnonce: %016llx%016llx\n",
	    (u_longlong_t)spa_guid(spa), (u_longlong_t)id,
	    (u_longlong_t)ar->ar_nonce[0], (u_longlong_t)ar->ar_nonce[1]);
	approval_print_time(ab, "created", ar->ar_created);
	approval_print_time(ab, "expires", ar->ar_expires);
	for (int i = 0; i < APPROVAL_MAX_ITEMS; i++) {
		if (lines[i] != NULL)
			approval_printf(ab, "item %d: %s\n", i, lines[i] + 5);
	}
	if (new != NULL && new->ap_nkeys == 0) {
		approval_printf(ab, "policy: none, nothing will need an "
		    "approval any more\n");
	} else if (new != NULL) {
		approval_printf(ab, "policy: %llu of these %llu keys have to "
		    "approve, within at most %llu seconds\n",
		    (u_longlong_t)new->ap_threshold,
		    (u_longlong_t)new->ap_nkeys,
		    (u_longlong_t)new->ap_max_ttl);
		for (uint64_t i = 0; i < new->ap_nkeys; i++) {
			approval_printf(ab, "key %llu: ", (u_longlong_t)i);
			approval_print_key(ab, new->ap_keys[i]);
		}
	}
	approval_lines_free(lines);

	/* Cut short, it would not say what is being approved. */
	if (ab->ab_len >= ab->ab_size - 1) {
		vmem_free(ab->ab_buf, ab->ab_size);
		return (SET_ERROR(EIO));
	}
	return (0);
}

/*
 * Check a signature made with "ssh-keygen -Y sign -n zfs-approval".  What is
 * signed there is not the text itself but this (PROTOCOL.sshsig of OpenSSH):
 *
 *	byte[6]	"SSHSIG"
 *	string	namespace
 *	string	reserved, empty
 *	string	hash algorithm, "sha512" is what ssh-keygen uses
 *	string	the hash of the text
 *
 * where a string has its length in front of it, as 32 bits big endian.  The
 * namespace keeps signatures that were made for something else out.
 */
static int
approval_verify_signature(const char *text, size_t len, const uint8_t *key,
    const uint8_t *sig)
{
	static const char head[] = "SSHSIG"
	    "\0\0\0\014" ZFS_APPROVAL_SIG_NAMESPACE
	    "\0\0\0\0"
	    "\0\0\0\006" "sha512"
	    "\0\0\0\100";
	uint8_t blob[sizeof (head) - 1 + SHA512_DIGEST_LENGTH];
	SHA2_CTX ctx;

	_Static_assert(sizeof (ZFS_APPROVAL_SIG_NAMESPACE) - 1 == 014,
	    "length of the namespace");

	memcpy(blob, head, sizeof (head) - 1);
	SHA2Init(SHA512, &ctx);
	SHA2Update(&ctx, text, len);
	SHA2Final(blob + sizeof (head) - 1, &ctx);

	if (ed25519_verify(sig, key, blob, sizeof (blob)) != 0)
		return (SET_ERROR(EBADMSG));
	return (0);
}

/*
 * With a public key of low order, a signature of "R is the neutral element
 * and S is zero" is good for any text, so anybody could sign with it.
 */
static boolean_t
approval_key_is_weak(const uint8_t *key)
{
	static const uint8_t sig[ED25519_SIGNATURE_LEN] = { 1 };

	return (ed25519_verify(sig, key, "", 0) == 0);
}

/*
 * Naming the target of an item.
 */

static void
approval_item_key(approval_op_t op, uint64_t guid, uint64_t dsobj,
    uint64_t txg, const char *arg, char *buf)
{
	uint8_t hash[SHA256_DIGEST_LENGTH];
	SHA2_CTX ctx;
	int n;

	SHA2Init(SHA256, &ctx);
	SHA2Update(&ctx, arg, strlen(arg));
	SHA2Final(hash, &ctx);

	n = snprintf(buf, APPROVAL_KEYNAME_LEN, "%x/%llx/%llx/%llx/", op,
	    (u_longlong_t)guid, (u_longlong_t)dsobj, (u_longlong_t)txg);
	for (int i = 0; i < sizeof (hash); i++)
		n += snprintf(buf + n, APPROVAL_KEYNAME_LEN - n, "%02x",
		    hash[i]);
}

static void
approval_ds_key(dsl_dataset_t *ds, approval_op_t op, const char *arg,
    char *buf)
{
	approval_item_key(op, dsl_dataset_phys(ds)->ds_guid, ds->ds_object,
	    dsl_dataset_phys(ds)->ds_creation_txg, arg != NULL ? arg : "",
	    buf);
}

/*
 * A rollback is approved for one snapshot, which is identified in the same way
 * as the target.
 */
static void
approval_rollback_key(dsl_dataset_t *head, dsl_dataset_t *snap, char *buf)
{
	char arg[64];

	(void) snprintf(arg, sizeof (arg), "%llx/%llx/%llx",
	    (u_longlong_t)dsl_dataset_phys(snap)->ds_guid,
	    (u_longlong_t)snap->ds_object,
	    (u_longlong_t)dsl_dataset_phys(snap)->ds_creation_txg);
	approval_ds_key(head, APPROVAL_OP_ROLLBACK, arg, buf);
}

/*
 * Find an approved request with this item.  One that is expired is not
 * approved any more, and only of use to approval_consume_key().
 */
static int
approval_find(objset_t *mos, uint64_t obj, const approval_policy_t *ap,
    const char *key, boolean_t expired_ok, uint64_t *idp, approval_req_t *ar)
{
	approval_pending_t *apd = kmem_alloc(sizeof (*apd), KM_SLEEP);
	char name[APPROVAL_KEYNAME_LEN + 20];
	int error;

	error = approval_pending_load(mos, obj, apd);
	if (error != 0)
		goto out;

	error = SET_ERROR(ZFS_ERR_APPROVAL_REQUIRED);
	for (uint64_t i = 0; i < apd->apd_count; i++) {
		(void) snprintf(name, sizeof (name), "i/%016llx/%s",
		    (u_longlong_t)apd->apd_ids[i], key);
		if (zap_contains(mos, obj, name) != 0 ||
		    approval_req_load(mos, obj, apd->apd_ids[i], ar) != 0)
			continue;
		if (ar->ar_kind == APPROVAL_KIND_ITEMS &&
		    approval_req_ready(ar, ap, NULL) &&
		    (expired_ok || !approval_expired(ar))) {
			*idp = apd->apd_ids[i];
			error = 0;
			break;
		}
	}
out:
	kmem_free(apd, sizeof (*apd));
	return (error);
}

/*
 * Every operation comes through here, with the policy that is in force.
 */
static int
approval_check_key(objset_t *mos, const char *key)
{
	approval_policy_t *ap = kmem_alloc(sizeof (*ap), KM_SLEEP);
	approval_req_t ar;
	uint64_t obj, id;
	int error;

	error = approval_policy_current(mos, &obj, ap);
	if (error == 0)
		error = approval_find(mos, obj, ap, key, B_FALSE, &id, &ar);
	else if (error == ENOENT)
		error = 0;
	kmem_free(ap, sizeof (*ap));
	return (error);
}

/*
 * Is the dataset one that the policy looks after?
 */
static int
approval_ds_protected(dsl_dataset_t *ds, boolean_t *protp)
{
	approval_policy_t *ap;
	uint64_t obj, value;
	int error;

	*protp = B_FALSE;
	ap = kmem_alloc(sizeof (*ap), KM_SLEEP);
	error = approval_policy_current(ds->ds_dir->dd_pool->dp_meta_objset,
	    &obj, ap);
	kmem_free(ap, sizeof (*ap));
	if (error == ENOENT)
		return (0);
	if (error != 0)
		return (error);

	error = dsl_prop_get_int_ds(ds, zfs_prop_to_name(ZFS_PROP_APPROVAL),
	    &value);
	if (error != 0)
		return (error);
	*protp = (value != 0);
	return (0);
}

/*
 * Whether the value of the property comes from the dataset itself, and not
 * from above.
 */
static int
approval_ds_own_value(dsl_dataset_t *ds, boolean_t *ownp)
{
	char *setpoint = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	char *name = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	uint64_t value;
	int error;

	error = dsl_prop_get_ds(ds, zfs_prop_to_name(ZFS_PROP_APPROVAL),
	    sizeof (value), 1, &value, setpoint);
	dsl_dataset_name(ds, name);
	*ownp = (error == 0 && (strcmp(setpoint, name) == 0 ||
	    strcmp(setpoint, ZPROP_SOURCE_VAL_RECVD) == 0));
	kmem_free(name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(setpoint, ZFS_MAX_DATASET_NAME_LEN);
	return (error);
}

static int
approval_check_ds_key(dsl_dataset_t *ds, const char *key)
{
	boolean_t prot;
	int error;

	error = approval_ds_protected(ds, &prot);
	if (error != 0 || !prot)
		return (error);
	return (approval_check_key(ds->ds_dir->dd_pool->dp_meta_objset, key));
}

/*
 * What was left by a receive that did not finish, or by a destroy that did not,
 * was never there for anybody to use.
 */
static boolean_t
approval_is_leftover(dsl_dataset_t *ds, approval_op_t op)
{
	return (op == APPROVAL_OP_DESTROY && !ds->ds_is_snapshot &&
	    DS_IS_INCONSISTENT(ds));
}

int
dsl_approval_check(dsl_dataset_t *ds, approval_op_t op, const char *arg,
    dmu_tx_t *tx)
{
	char key[APPROVAL_KEYNAME_LEN];

	(void) tx;
	if (approval_is_leftover(ds, op))
		return (0);
	approval_ds_key(ds, op, arg, key);
	return (approval_check_ds_key(ds, key));
}

int
dsl_approval_check_rollback(dsl_dataset_t *head, dsl_dataset_t *snap,
    dmu_tx_t *tx)
{
	char key[APPROVAL_KEYNAME_LEN];

	/*
	 * A forced receive of a full stream replaces the dataset with one that
	 * it has nothing in common with.
	 */
	if (snap == NULL || snap == head->ds_dir->dd_pool->dp_origin_snap)
		return (dsl_approval_check(head, APPROVAL_OP_DESTROY, NULL,
		    tx));

	/* Nothing is lost if nothing was written. */
	if (!dsl_dataset_modified_since_snap(head, snap))
		return (0);
	approval_rollback_key(head, snap, key);
	return (approval_check_ds_key(head, key));
}

int
dsl_approval_check_pool(spa_t *spa, objset_t *mos, approval_op_t op)
{
	char key[APPROVAL_KEYNAME_LEN];

	approval_item_key(op, spa_guid(spa), 0, 0, "", key);
	return (approval_check_key(mos, key));
}

/*
 * Would these properties turn the protection of a dataset off?  Turning it on
 * needs nobody's approval.
 */
static boolean_t
approval_props_weaken(zprop_source_t source, nvlist_t *props)
{
	const char *prop = zfs_prop_to_name(ZFS_PROP_APPROVAL);
	size_t len = strlen(prop);
	nvpair_t *elem = NULL;

	while ((elem = nvlist_next_nvpair(props, elem)) != NULL) {
		const char *name = nvpair_name(elem);
		nvpair_t *pair = elem;
		nvlist_t *attrs;
		uint64_t value;

		/* approval$recvd and the like are where the value is kept */
		if (strncmp(name, prop, len) != 0 ||
		    (name[len] != '\0' && name[len] != '$'))
			continue;
		if (nvpair_value_nvlist(elem, &attrs) == 0 &&
		    nvlist_lookup_nvpair(attrs, ZPROP_VALUE, &pair) != 0)
			return (B_TRUE);
		if (name[len] != '\0' ||
		    (source != ZPROP_SRC_LOCAL &&
		    source != ZPROP_SRC_RECEIVED) ||
		    nvpair_value_uint64(pair, &value) != 0 || value == 0)
			return (B_TRUE);
	}
	return (B_FALSE);
}

int
dsl_approval_check_props(dsl_dataset_t *ds, zprop_source_t source,
    nvlist_t *props, dmu_tx_t *tx)
{
	if (!approval_props_weaken(source, props))
		return (0);
	return (dsl_approval_check(ds, APPROVAL_OP_UNPROTECT, NULL, tx));
}

/*
 * A dataset that has its protection from above loses it by being moved away.
 */
static int
approval_rename_weakens(dsl_dir_t *dd, dsl_dir_t *newparent, dsl_dataset_t *ds,
    boolean_t *weakp)
{
	dsl_dataset_t *parent;
	boolean_t prot, own;
	int error;

	*weakp = B_FALSE;
	if (newparent == dd->dd_parent)
		return (0);
	error = approval_ds_protected(ds, &prot);
	if (error != 0 || !prot)
		return (error);
	error = approval_ds_own_value(ds, &own);
	if (error != 0 || own)
		return (error);

	error = dsl_dataset_hold_obj(dd->dd_pool,
	    dsl_dir_phys(newparent)->dd_head_dataset_obj, FTAG, &parent);
	if (error != 0)
		return (error);
	error = approval_ds_protected(parent, &prot);
	dsl_dataset_rele(parent, FTAG);
	*weakp = !prot;
	return (error);
}

int
dsl_approval_check_rename(dsl_dir_t *dd, dsl_dir_t *newparent, dmu_tx_t *tx)
{
	dsl_dataset_t *ds;
	boolean_t weak;
	int error;

	error = dsl_dataset_hold_obj(dd->dd_pool,
	    dsl_dir_phys(dd)->dd_head_dataset_obj, FTAG, &ds);
	if (error != 0)
		return (error);
	error = approval_rename_weakens(dd, newparent, ds, &weak);
	if (error == 0 && weak)
		error = dsl_approval_check(ds, APPROVAL_OP_UNPROTECT, NULL,
		    tx);
	dsl_dataset_rele(ds, FTAG);
	return (error);
}

/*
 * A new wrapping key goes to all the datasets below that share the old one, and
 * to the clones of them, so a protected one among them is enough.  This looks
 * at the same dsl dirs as spa_keystore_change_key_sync_impl() goes to.
 */
static int
approval_rekey_protected(dsl_pool_t *dp, uint64_t rddobj, uint64_t ddobj,
    boolean_t skip, boolean_t *protp)
{
	objset_t *mos = dp->dp_meta_objset;
	dsl_dataset_t *ds;
	dsl_dir_t *dd;
	zap_cursor_t *zc;
	zap_attribute_t *za;
	uint64_t curr;
	int error;

	error = dsl_dir_hold_obj(dp, ddobj, NULL, FTAG, &dd);
	if (error != 0)
		return (error);
	if (dd->dd_myname[0] == '$' || dd->dd_myname[0] == '%')
		goto out;
	error = dsl_dir_get_encryption_root_ddobj(dd, &curr);
	if (error == ENOENT || (error == 0 && !skip &&
	    (curr != rddobj || dsl_dir_is_clone(dd)))) {
		error = 0;
		goto out;
	}
	if (error != 0)
		goto out;

	error = dsl_dataset_hold_obj(dp, dsl_dir_phys(dd)->dd_head_dataset_obj,
	    FTAG, &ds);
	if (error != 0)
		goto out;
	error = approval_ds_protected(ds, protp);
	dsl_dataset_rele(ds, FTAG);
	if (error != 0 || *protp)
		goto out;

	zc = kmem_alloc(sizeof (*zc), KM_SLEEP);
	za = zap_attribute_alloc();
	for (zap_cursor_init(zc, mos, dsl_dir_phys(dd)->dd_child_dir_zapobj);
	    error == 0 && !*protp && zap_cursor_retrieve(zc, za) == 0;
	    zap_cursor_advance(zc)) {
		error = approval_rekey_protected(dp, rddobj,
		    za->za_first_integer, B_FALSE, protp);
	}
	zap_cursor_fini(zc);
	if (dsl_dir_phys(dd)->dd_clones != 0) {
		for (zap_cursor_init(zc, mos, dsl_dir_phys(dd)->dd_clones);
		    error == 0 && !*protp && zap_cursor_retrieve(zc, za) == 0;
		    zap_cursor_advance(zc)) {
			error = dsl_dataset_hold_obj(dp, za->za_first_integer,
			    FTAG, &ds);
			if (error != 0)
				break;
			error = approval_rekey_protected(dp, rddobj,
			    ds->ds_dir->dd_object, B_TRUE, protp);
			dsl_dataset_rele(ds, FTAG);
		}
		zap_cursor_fini(zc);
	}
	zap_attribute_free(za);
	kmem_free(zc, sizeof (*zc));
out:
	dsl_dir_rele(dd, FTAG);
	return (error);
}

/*
 * The approval is for the dataset that the command names.
 */
int
dsl_approval_check_rekey(dsl_dir_t *dd, dmu_tx_t *tx)
{
	dsl_pool_t *dp = dd->dd_pool;
	char key[APPROVAL_KEYNAME_LEN];
	boolean_t prot = B_FALSE;
	dsl_dataset_t *ds;
	uint64_t rddobj;
	int error;

	(void) tx;
	if (approval_no_policy(dp->dp_meta_objset))
		return (0);
	error = dsl_dir_get_encryption_root_ddobj(dd, &rddobj);
	if (error == 0)
		error = approval_rekey_protected(dp, rddobj, dd->dd_object,
		    B_FALSE, &prot);
	if (error != 0 || !prot)
		return (error);
	error = dsl_dataset_hold_obj(dp, dsl_dir_phys(dd)->dd_head_dataset_obj,
	    FTAG, &ds);
	if (error != 0)
		return (error);
	approval_ds_key(ds, APPROVAL_OP_CHANGE_KEY, NULL, key);
	dsl_dataset_rele(ds, FTAG);
	return (approval_check_key(dp->dp_meta_objset, key));
}

/*
 * The snapshots go over to the clone, and with them goes the say about them.
 * There is nothing to approve here: with approval=on set on the clone, which
 * needs no approval, they are as safe as before.
 */
int
dsl_approval_check_promote(dsl_dataset_t *clone, dsl_dataset_t *snap)
{
	boolean_t prot;
	int error;

	error = approval_ds_protected(snap, &prot);
	if (error != 0 || !prot)
		return (error);
	error = approval_ds_protected(clone, &prot);
	if (error == 0 && !prot)
		error = SET_ERROR(ZFS_ERR_APPROVAL_REQUIRED);
	return (error);
}

/*
 * Writing.  Everything from here on is called from sync functions, except for
 * the ioctls at the end.
 */

/*
 * Remove a request, or with id 0 the policy in force.
 */
static void
approval_remove(objset_t *mos, uint64_t obj, uint64_t id, dmu_tx_t *tx)
{
	char idstr[APPROVAL_KEYNAME_LEN];
	zap_attribute_t *za = zap_attribute_alloc();
	nvlist_t *names = fnvlist_alloc();
	zap_cursor_t zc;

	(void) snprintf(idstr, sizeof (idstr), "/%016llx", (u_longlong_t)id);

	/* The cursor does not like entries to go away under it. */
	for (zap_cursor_init(&zc, mos, obj);
	    zap_cursor_retrieve(&zc, za) == 0; zap_cursor_advance(&zc)) {
		if (strncmp(za->za_name + 1, idstr, 17) == 0)
			fnvlist_add_boolean(names, za->za_name);
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);

	for (nvpair_t *pair = nvlist_next_nvpair(names, NULL); pair != NULL;
	    pair = nvlist_next_nvpair(names, pair))
		VERIFY0(zap_remove(mos, obj, nvpair_name(pair), tx));
	fnvlist_free(names);
}

static void
approval_pending_store(objset_t *mos, uint64_t obj,
    const approval_pending_t *apd, dmu_tx_t *tx)
{
	VERIFY0(zap_update(mos, obj, APPROVAL_PENDING, sizeof (uint64_t),
	    1 + apd->apd_count, apd, tx));
}

/*
 * Remove the requests that this function returns true for.
 */
typedef boolean_t approval_select_t(objset_t *, uint64_t, uint64_t, uint64_t);

static void
approval_remove_requests(spa_t *spa, uint64_t obj, approval_select_t *select,
    uint64_t arg, const char *why, dmu_tx_t *tx)
{
	objset_t *mos = spa_meta_objset(spa);
	approval_pending_t *apd = kmem_alloc(sizeof (*apd), KM_SLEEP);
	uint64_t n = 0;

	if (approval_pending_load(mos, obj, apd) != 0) {
		kmem_free(apd, sizeof (*apd));
		return;
	}
	for (uint64_t i = 0; i < apd->apd_count; i++) {
		uint64_t id = apd->apd_ids[i];

		if (!select(mos, obj, id, arg)) {
			apd->apd_ids[n++] = id;
			continue;
		}
		approval_remove(mos, obj, id, tx);
		spa_history_log_internal(spa, "approval", tx,
		    "request=%llu %s", (u_longlong_t)id, why);
	}
	if (n != apd->apd_count) {
		apd->apd_count = n;
		approval_pending_store(mos, obj, apd, tx);
	}
	kmem_free(apd, sizeof (*apd));
}

static boolean_t
approval_select_all(objset_t *mos, uint64_t obj, uint64_t id, uint64_t arg)
{
	(void) mos, (void) obj, (void) id, (void) arg;
	return (B_TRUE);
}

static boolean_t
approval_select_one(objset_t *mos, uint64_t obj, uint64_t id, uint64_t arg)
{
	(void) mos, (void) obj;
	return (id == arg);
}

static boolean_t
approval_select_expired(objset_t *mos, uint64_t obj, uint64_t id, uint64_t now)
{
	approval_req_t ar;

	/* Nobody can do anything with one that cannot be read, either. */
	return (approval_req_load(mos, obj, id, &ar) != 0 ||
	    approval_expired_at(&ar, now));
}

/*
 * Drop the object, and with it the feature, when there is nothing in it.
 */
static void
approval_cleanup(spa_t *spa, uint64_t obj, dmu_tx_t *tx)
{
	objset_t *mos = spa_meta_objset(spa);
	approval_pending_t *apd = kmem_alloc(sizeof (*apd), KM_SLEEP);
	char name[APPROVAL_KEYNAME_LEN];

	approval_name(name, 'p', 0);
	if (zap_contains(mos, obj, name) == ENOENT &&
	    approval_pending_load(mos, obj, apd) == 0 && apd->apd_count == 0) {
		VERIFY0(zap_remove(mos, DMU_POOL_DIRECTORY_OBJECT,
		    DMU_POOL_APPROVAL, tx));
		VERIFY0(zap_destroy(mos, obj, tx));
		spa_feature_decr(spa, SPA_FEATURE_APPROVAL, tx);
	}
	kmem_free(apd, sizeof (*apd));
}

static void
approval_policy_store(objset_t *mos, uint64_t obj, uint64_t id,
    const approval_policy_t *ap, dmu_tx_t *tx)
{
	char name[APPROVAL_KEYNAME_LEN];

	approval_name(name, 'p', id);
	VERIFY0(zap_update(mos, obj, name, sizeof (uint64_t),
	    APPROVAL_POLICY_NUMS, ap, tx));
	if (ap->ap_nkeys != 0) {
		approval_name(name, 'k', id);
		VERIFY0(zap_update(mos, obj, name, 1,
		    ap->ap_nkeys * ED25519_PUBLIC_KEY_LEN, ap->ap_keys, tx));
	}
}

static void
approval_req_store(objset_t *mos, uint64_t obj, uint64_t id,
    const approval_req_t *ar, dmu_tx_t *tx)
{
	char name[APPROVAL_KEYNAME_LEN];

	approval_name(name, 'r', id);
	VERIFY0(zap_update(mos, obj, name, sizeof (uint64_t),
	    APPROVAL_REQ_NUMS, ar, tx));
}

/*
 * Use up the item of an approved request.  There is none if the target is not
 * protected, or if the caller was let through for some other reason.
 */
static void
approval_consume_key(spa_t *spa, const char *key, dmu_tx_t *tx)
{
	objset_t *mos = spa_meta_objset(spa);
	approval_policy_t *ap = kmem_alloc(sizeof (*ap), KM_SLEEP);
	char name[APPROVAL_KEYNAME_LEN + 20];
	approval_req_t ar;
	uint64_t obj, id;
	int error;

	ASSERT(dmu_tx_is_syncing(tx));

	/*
	 * The check function has just found one.  Take the same one, and not
	 * an expired one with the same item, or the good one would be left for
	 * a second time.  It may have expired since the check, though.
	 */
	error = approval_policy_current(mos, &obj, ap);
	if (error == 0) {
		error = approval_find(mos, obj, ap, key, B_FALSE, &id, &ar);
		if (error != 0)
			error = approval_find(mos, obj, ap, key, B_TRUE, &id,
			    &ar);
	}
	if (error == 0) {
		(void) snprintf(name, sizeof (name), "i/%016llx/%s",
		    (u_longlong_t)id, key);
		VERIFY0(zap_remove(mos, obj, name, tx));
		spa_history_log_internal(spa, "approval", tx,
		    "request=%llu used item=%s", (u_longlong_t)id, key);
		if (ar.ar_nitems > 1) {
			ar.ar_nitems--;
			approval_req_store(mos, obj, id, &ar, tx);
		} else {
			approval_remove_requests(spa, obj, approval_select_one,
			    id, "completed", tx);
		}
	}
	kmem_free(ap, sizeof (*ap));
}

static void
approval_consume_ds_key(dsl_dataset_t *ds, const char *key, dmu_tx_t *tx)
{
	boolean_t prot;

	if (approval_ds_protected(ds, &prot) == 0 && prot)
		approval_consume_key(ds->ds_dir->dd_pool->dp_spa, key, tx);
}

void
dsl_approval_consume(dsl_dataset_t *ds, approval_op_t op, const char *arg,
    dmu_tx_t *tx)
{
	char key[APPROVAL_KEYNAME_LEN];

	if (approval_is_leftover(ds, op))
		return;
	approval_ds_key(ds, op, arg, key);
	approval_consume_ds_key(ds, key, tx);
}

void
dsl_approval_consume_rollback(dsl_dataset_t *head, dsl_dataset_t *snap,
    dmu_tx_t *tx)
{
	char key[APPROVAL_KEYNAME_LEN];

	if (snap == NULL || snap == head->ds_dir->dd_pool->dp_origin_snap) {
		dsl_approval_consume(head, APPROVAL_OP_DESTROY, NULL, tx);
		return;
	}
	if (!dsl_dataset_modified_since_snap(head, snap))
		return;
	approval_rollback_key(head, snap, key);
	approval_consume_ds_key(head, key, tx);
}

void
dsl_approval_consume_props(dsl_dataset_t *ds, zprop_source_t source,
    nvlist_t *props, dmu_tx_t *tx)
{
	if (approval_props_weaken(source, props))
		dsl_approval_consume(ds, APPROVAL_OP_UNPROTECT, NULL, tx);
}

void
dsl_approval_consume_rename(dsl_dir_t *dd, dsl_dir_t *newparent, dmu_tx_t *tx)
{
	dsl_dataset_t *ds;
	boolean_t weak;

	VERIFY0(dsl_dataset_hold_obj(dd->dd_pool,
	    dsl_dir_phys(dd)->dd_head_dataset_obj, FTAG, &ds));
	if (approval_rename_weakens(dd, newparent, ds, &weak) == 0 && weak)
		dsl_approval_consume(ds, APPROVAL_OP_UNPROTECT, NULL, tx);
	dsl_dataset_rele(ds, FTAG);
}

void
dsl_approval_consume_rekey(dsl_dataset_t *ds, dmu_tx_t *tx)
{
	char key[APPROVAL_KEYNAME_LEN];

	approval_ds_key(ds, APPROVAL_OP_CHANGE_KEY, NULL, key);
	approval_consume_key(ds->ds_dir->dd_pool->dp_spa, key, tx);
}

void
dsl_approval_consume_pool(spa_t *spa, approval_op_t op, dmu_tx_t *tx)
{
	char key[APPROVAL_KEYNAME_LEN];

	approval_item_key(op, spa_guid(spa), 0, 0, "", key);
	approval_consume_key(spa, key, tx);
}

/*
 * The destroy of a pool is not a sync task.  It asks first, before anything is
 * torn down, and uses the approval up when nothing stands in the way any more.
 */
int
dsl_approval_pool_destroy_check(spa_t *spa)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	int error;

	if (!spa_feature_is_active(spa, SPA_FEATURE_APPROVAL))
		return (0);
	dsl_pool_config_enter(dp, FTAG);
	error = dsl_approval_check_pool(spa, spa_meta_objset(spa),
	    APPROVAL_OP_DESTROY_POOL);
	dsl_pool_config_exit(dp, FTAG);
	return (error);
}

static int
approval_pool_destroy_check(void *arg, dmu_tx_t *tx)
{
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;

	(void) arg;
	return (dsl_approval_check_pool(spa, spa_meta_objset(spa),
	    APPROVAL_OP_DESTROY_POOL));
}

static void
approval_pool_destroy_sync(void *arg, dmu_tx_t *tx)
{
	(void) arg;
	dsl_approval_consume_pool(dmu_tx_pool(tx)->dp_spa,
	    APPROVAL_OP_DESTROY_POOL, tx);
}

int
dsl_approval_pool_destroy_consume(spa_t *spa)
{
	if (!spa_feature_is_active(spa, SPA_FEATURE_APPROVAL))
		return (0);
	return (dsl_sync_task(spa_name(spa), approval_pool_destroy_check,
	    approval_pool_destroy_sync, NULL, 0,
	    ZFS_SPACE_CHECK_EXTRA_RESERVED));
}

/*
 * ZFS_IOC_APPROVAL_REQUEST
 */

typedef struct approval_request_arg {
	nvlist_t		*ara_items;	/* or */
	approval_policy_t	*ara_policy;
	uint64_t		ara_ttl;
	uint64_t		ara_now;	/* set by the check */
	uint64_t		ara_nonce[2];
	uint64_t		ara_id;		/* result */
} approval_request_arg_t;

static int
approval_item_resolve_ds(dsl_pool_t *dp, approval_op_t op, const char *name,
    const char *arg, approval_item_t *ai, approval_buf_t *ab)
{
	dsl_dataset_t *ds, *head;
	int error;

	error = dsl_dataset_hold(dp, name, FTAG, &ds);
	if (error != 0)
		return (error);

	switch (op) {
	case APPROVAL_OP_ROLLBACK:
		if (!ds->ds_is_snapshot) {
			error = SET_ERROR(EINVAL);
			break;
		}
		error = dsl_dataset_hold_obj(dp,
		    dsl_dir_phys(ds->ds_dir)->dd_head_dataset_obj, FTAG,
		    &head);
		if (error == 0) {
			approval_rollback_key(head, ds, ai->ai_key);
			dsl_dataset_rele(head, FTAG);
		}
		break;
	case APPROVAL_OP_RELEASE:
		if (!ds->ds_is_snapshot || arg[0] == '\0')
			error = SET_ERROR(EINVAL);
		approval_ds_key(ds, op, arg, ai->ai_key);
		break;
	case APPROVAL_OP_CHANGE_KEY:
		if (ds->ds_is_snapshot)
			error = SET_ERROR(EINVAL);
		zfs_fallthrough;
	default:
		approval_ds_key(ds, op, NULL, ai->ai_key);
		break;
	}

	/*
	 * The name is what the approver goes by, so have it from here and not
	 * from whoever asks.  The date and the size are there to tell the real
	 * thing from an empty one that was given its name.
	 */
	approval_print_quoted(ab, name);
	if (op == APPROVAL_OP_RELEASE) {
		approval_printf(ab, " tag=");
		approval_print_quoted(ab, arg);
	}
	approval_printf(ab, " guid=%llu object=%llu txg=%llu",
	    (u_longlong_t)dsl_dataset_phys(ds)->ds_guid,
	    (u_longlong_t)ds->ds_object,
	    (u_longlong_t)dsl_dataset_phys(ds)->ds_creation_txg);
	approval_printf(ab, " created=%llu referenced=%llu",
	    (u_longlong_t)dsl_dataset_phys(ds)->ds_creation_time,
	    (u_longlong_t)dsl_dataset_phys(ds)->ds_referenced_bytes);

	dsl_dataset_rele(ds, FTAG);
	return (error);
}

/*
 * Turn { "op", "name", "arg" } into the key and the line of an item.
 */
static int
approval_item_resolve(dsl_pool_t *dp, nvlist_t *nvl, uint64_t idx,
    approval_item_t *ai)
{
	approval_buf_t ab = { ai->ai_line, sizeof (ai->ai_line), 0 };
	const char *opname, *name, *arg = "";
	approval_op_t op;
	int error;

	if (nvlist_lookup_string(nvl, ZFS_APPROVAL_OP, &opname) != 0 ||
	    nvlist_lookup_string(nvl, ZFS_APPROVAL_NAME, &name) != 0)
		return (SET_ERROR(EINVAL));
	(void) nvlist_lookup_string(nvl, ZFS_APPROVAL_ARG, &arg);
	if (strlen(name) >= ZFS_MAX_DATASET_NAME_LEN ||
	    strlen(arg) >= ZAP_MAXNAMELEN)
		return (SET_ERROR(ENAMETOOLONG));
	error = approval_op_lookup(opname, &op);
	if (error != 0)
		return (error);
	if (arg[0] != '\0' && op != APPROVAL_OP_RELEASE)
		return (SET_ERROR(EINVAL));

	memset(ai, 0, sizeof (*ai));
	ai->ai_op = op;
	approval_printf(&ab, "%04llx %s ", (u_longlong_t)idx, opname);

	if (!approval_op_is_pool(op)) {
		return (approval_item_resolve_ds(dp, op, name, arg, ai, &ab));
	}

	if (strcmp(name, spa_name(dp->dp_spa)) != 0)
		return (SET_ERROR(EINVAL));
	approval_item_key(op, spa_guid(dp->dp_spa), 0, 0, "", ai->ai_key);
	approval_print_quoted(&ab, name);
	return (0);
}

/*
 * The longest time a request may be open for.
 */
static uint64_t
approval_ttl_limit(objset_t *mos)
{
	approval_policy_t *ap = kmem_alloc(sizeof (*ap), KM_SLEEP);
	uint64_t obj, limit = APPROVAL_MAX_TTL;

	if (approval_policy_current(mos, &obj, ap) == 0)
		limit = ap->ap_max_ttl;
	kmem_free(ap, sizeof (*ap));
	return (limit);
}

static int
approval_request_check_items(dsl_pool_t *dp, nvlist_t *items)
{
	approval_item_t *ai;
	uint64_t n = 0;
	size_t size = 0;
	int error = 0;

	ai = kmem_alloc(sizeof (*ai), KM_SLEEP);
	for (nvpair_t *pair = nvlist_next_nvpair(items, NULL);
	    pair != NULL && error == 0;
	    pair = nvlist_next_nvpair(items, pair)) {
		nvlist_t *nvl;

		if (n >= APPROVAL_MAX_ITEMS) {
			error = SET_ERROR(E2BIG);
		} else if (nvpair_value_nvlist(pair, &nvl) != 0) {
			error = SET_ERROR(EINVAL);
		} else {
			error = approval_item_resolve(dp, nvl, n++, ai);
			size += strlen(ai->ai_line) + 1;
		}
	}
	kmem_free(ai, sizeof (*ai));

	if (error == 0 && n == 0)
		error = SET_ERROR(EINVAL);
	if (error == 0 && size > APPROVAL_MAX_TEXT)
		error = SET_ERROR(E2BIG);
	return (error);
}

static int
approval_request_check(void *arg, dmu_tx_t *tx)
{
	approval_request_arg_t *ara = arg;
	dsl_pool_t *dp = dmu_tx_pool(tx);
	objset_t *mos = dp->dp_meta_objset;
	approval_policy_t *ap;
	approval_pending_t *apd;
	uint64_t obj;
	int error;

	if (!spa_feature_is_enabled(dp->dp_spa, SPA_FEATURE_APPROVAL))
		return (SET_ERROR(ENOTSUP));

	if (ara->ara_ttl < APPROVAL_MIN_TTL ||
	    ara->ara_ttl > approval_ttl_limit(mos))
		return (SET_ERROR(ERANGE));

	ap = kmem_alloc(sizeof (*ap), KM_SLEEP);
	error = approval_policy_current(mos, &obj, ap);
	kmem_free(ap, sizeof (*ap));
	if (error != 0 && error != ENOENT)
		return (error);

	/* Without a policy only one can be asked for. */
	if (error == ENOENT && (ara->ara_policy == NULL ||
	    ara->ara_policy->ap_nkeys == 0))
		return (SET_ERROR(ESRCH));

	/*
	 * The sync function has to come to the same result as this, or there
	 * is no room for the request.  So it goes by the same time, however
	 * the clock is being set.
	 */
	ara->ara_now = approval_now();
	if (approval_obj(mos, &obj) == 0) {
		uint64_t valid = 0;

		apd = kmem_alloc(sizeof (*apd), KM_SLEEP);
		error = approval_pending_load(mos, obj, apd);
		for (uint64_t i = 0; error == 0 && i < apd->apd_count; i++) {
			if (!approval_select_expired(mos, obj,
			    apd->apd_ids[i], ara->ara_now))
				valid++;
		}
		kmem_free(apd, sizeof (*apd));
		if (error != 0)
			return (error);
		if (valid >= APPROVAL_MAX_REQUESTS)
			return (SET_ERROR(EMFILE));
	}

	if (ara->ara_policy != NULL)
		return (0);
	return (approval_request_check_items(dp, ara->ara_items));
}

static uint64_t
approval_obj_create(spa_t *spa, dmu_tx_t *tx)
{
	objset_t *mos = spa_meta_objset(spa);
	uint64_t obj;

	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0, tx);
	VERIFY0(zap_add(mos, DMU_POOL_DIRECTORY_OBJECT, DMU_POOL_APPROVAL,
	    sizeof (uint64_t), 1, &obj, tx));
	spa_feature_incr(spa, SPA_FEATURE_APPROVAL, tx);
	return (obj);
}

static uint64_t
approval_request_store_items(dsl_pool_t *dp, uint64_t obj, uint64_t id,
    nvlist_t *items, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	char name[APPROVAL_KEYNAME_LEN + 20];
	approval_item_t *ai;
	uint64_t n = 0;

	ai = kmem_alloc(sizeof (*ai), KM_SLEEP);
	for (nvpair_t *pair = nvlist_next_nvpair(items, NULL); pair != NULL;
	    pair = nvlist_next_nvpair(items, pair)) {
		VERIFY0(approval_item_resolve(dp, fnvpair_value_nvlist(pair),
		    n, ai));
		(void) snprintf(name, sizeof (name), "i/%016llx/%s",
		    (u_longlong_t)id, ai->ai_key);
		/* The same thing may have been named twice. */
		if (zap_contains(mos, obj, name) == 0)
			continue;
		VERIFY0(zap_add(mos, obj, name, 1, strlen(ai->ai_line) + 1,
		    ai->ai_line, tx));
		spa_history_log_internal(dp->dp_spa, "approval", tx,
		    "request=%llu item=%s", (u_longlong_t)id, ai->ai_line + 5);
		n++;
	}
	kmem_free(ai, sizeof (*ai));
	return (n);
}

static void
approval_request_sync(void *arg, dmu_tx_t *tx)
{
	approval_request_arg_t *ara = arg;
	dsl_pool_t *dp = dmu_tx_pool(tx);
	spa_t *spa = dp->dp_spa;
	objset_t *mos = dp->dp_meta_objset;
	approval_pending_t *apd;
	approval_req_t ar = { 0 };
	uint64_t obj;

	if (approval_obj(mos, &obj) != 0)
		obj = approval_obj_create(spa, tx);
	else
		approval_remove_requests(spa, obj, approval_select_expired,
		    ara->ara_now, "expired", tx);

	apd = kmem_alloc(sizeof (*apd), KM_SLEEP);
	VERIFY0(approval_pending_load(mos, obj, apd));
	VERIFY3U(apd->apd_count, <, APPROVAL_MAX_REQUESTS);
	ara->ara_id = apd->apd_next++;
	apd->apd_ids[apd->apd_count++] = ara->ara_id;
	approval_pending_store(mos, obj, apd, tx);
	kmem_free(apd, sizeof (*apd));

	ar.ar_nonce[0] = ara->ara_nonce[0];
	ar.ar_nonce[1] = ara->ara_nonce[1];
	ar.ar_created = ara->ara_now;
	ar.ar_expires = ar.ar_created + ara->ara_ttl;
	if (ara->ara_policy != NULL) {
		ar.ar_kind = APPROVAL_KIND_POLICY;
		approval_policy_store(mos, obj, ara->ara_id, ara->ara_policy,
		    tx);
		spa_history_log_internal(spa, "approval", tx,
		    "request=%llu policy keys=%llu threshold=%llu",
		    (u_longlong_t)ara->ara_id,
		    (u_longlong_t)ara->ara_policy->ap_nkeys,
		    (u_longlong_t)ara->ara_policy->ap_threshold);
	} else {
		ar.ar_kind = APPROVAL_KIND_ITEMS;
		ar.ar_nitems = approval_request_store_items(dp, obj,
		    ara->ara_id, ara->ara_items, tx);
	}
	approval_req_store(mos, obj, ara->ara_id, &ar, tx);
}

static int
approval_policy_from_nvlist(nvlist_t *nvl, approval_policy_t *ap)
{
	uint8_t *keys;
	uint_t len = 0;
	int error;

	memset(ap, 0, sizeof (*ap));
	(void) nvlist_lookup_uint64(nvl, ZFS_APPROVAL_THRESHOLD,
	    &ap->ap_threshold);
	(void) nvlist_lookup_uint64(nvl, ZFS_APPROVAL_MAX_TTL,
	    &ap->ap_max_ttl);
	if (nvlist_lookup_uint8_array(nvl, ZFS_APPROVAL_KEYS, &keys,
	    &len) == 0) {
		if (len % ED25519_PUBLIC_KEY_LEN != 0 ||
		    len > sizeof (ap->ap_keys))
			return (SET_ERROR(EINVAL));
		memcpy(ap->ap_keys, keys, len);
		ap->ap_nkeys = len / ED25519_PUBLIC_KEY_LEN;
	}
	error = approval_policy_verify(ap);
	for (uint64_t i = 0; error == 0 && i < ap->ap_nkeys; i++) {
		if (approval_key_is_weak(ap->ap_keys[i]))
			error = SET_ERROR(EINVAL);
	}
	return (error);
}

int
dsl_approval_request(const char *pool, nvlist_t *innvl, nvlist_t *outnvl)
{
	approval_request_arg_t ara = { 0 };
	nvlist_t *policy = NULL;
	int error;

	(void) nvlist_lookup_nvlist(innvl, ZFS_APPROVAL_ITEMS, &ara.ara_items);
	(void) nvlist_lookup_nvlist(innvl, ZFS_APPROVAL_POLICY, &policy);
	if ((ara.ara_items == NULL) == (policy == NULL))
		return (SET_ERROR(EINVAL));
	ara.ara_ttl = fnvlist_lookup_uint64(innvl, ZFS_APPROVAL_TTL);
	(void) random_get_bytes((uint8_t *)ara.ara_nonce,
	    sizeof (ara.ara_nonce));

	if (policy != NULL) {
		ara.ara_policy = kmem_alloc(sizeof (approval_policy_t),
		    KM_SLEEP);
		error = approval_policy_from_nvlist(policy, ara.ara_policy);
		if (error != 0)
			goto out;
	}
	error = dsl_sync_task(pool, approval_request_check,
	    approval_request_sync, &ara, 10, ZFS_SPACE_CHECK_EXTRA_RESERVED);
	if (error == 0)
		fnvlist_add_uint64(outnvl, ZFS_APPROVAL_ID, ara.ara_id);
out:
	if (ara.ara_policy != NULL)
		kmem_free(ara.ara_policy, sizeof (approval_policy_t));
	return (error);
}

/*
 * ZFS_IOC_APPROVAL_APPROVE
 */

typedef struct approval_approve_arg {
	uint64_t	aaa_id;
	const uint8_t	*aaa_key;
	const uint8_t	*aaa_sig;
	uint64_t	aaa_nonce[2];	/* of the request that was verified */
	boolean_t	aaa_ready;	/* result */
} approval_approve_arg_t;

/*
 * A request with the policies it has to do with.
 */
typedef struct approval_state {
	uint64_t		as_obj;
	approval_req_t		as_req;
	approval_policy_t	as_cur;		/* zero if there is none */
	approval_policy_t	as_new;
	approval_policy_t	*as_newp;	/* NULL if not a policy */
} approval_state_t;

static int
approval_state_load(objset_t *mos, uint64_t id, approval_state_t *as)
{
	int error;

	memset(as, 0, sizeof (*as));
	error = approval_obj(mos, &as->as_obj);
	if (error != 0)
		return (error);
	error = approval_policy_current(mos, &as->as_obj, &as->as_cur);
	if (error != 0 && error != ENOENT)
		return (error);
	error = approval_req_load(mos, as->as_obj, id, &as->as_req);
	if (error != 0)
		return (error);
	if (as->as_req.ar_kind == APPROVAL_KIND_POLICY) {
		as->as_newp = &as->as_new;
		error = approval_policy_load(mos, as->as_obj, id, &as->as_new);
		if (error == ENOENT)
			error = SET_ERROR(EIO);
	} else if (as->as_cur.ap_nkeys == 0) {
		error = SET_ERROR(EIO);
	}
	return (error);
}

static int
approval_approve_check(void *arg, dmu_tx_t *tx)
{
	approval_approve_arg_t *aaa = arg;
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;
	approval_state_t *as = kmem_alloc(sizeof (*as), KM_SLEEP);
	approval_req_t *ar = &as->as_req;
	approval_buf_t ab;
	int cur, new = -1;
	int error;

	error = approval_state_load(spa_meta_objset(spa), aaa->aaa_id, as);
	if (error != 0)
		goto out;
	if (approval_expired(ar)) {
		error = SET_ERROR(ETIMEDOUT);
		goto out;
	}

	cur = approval_key_index(&as->as_cur, aaa->aaa_key);
	if (as->as_newp != NULL)
		new = approval_key_index(as->as_newp, aaa->aaa_key);
	if (cur == -1 && new == -1) {
		error = SET_ERROR(EACCES);
		goto out;
	}
	if ((cur == -1 || ((ar->ar_signed >> cur) & 1) != 0) &&
	    (new == -1 || ((ar->ar_newsigned >> new) & 1) != 0)) {
		error = SET_ERROR(EALREADY);
		goto out;
	}

	/*
	 * The signature is checked in open context, there is no need to hold
	 * the txg up with it.  The text of a request does not change until it
	 * is approved, so for the second time it is enough to see that this is
	 * still the same request.
	 */
	if (dmu_tx_is_syncing(tx)) {
		if (memcmp(aaa->aaa_nonce, ar->ar_nonce,
		    sizeof (ar->ar_nonce)) != 0)
			error = SET_ERROR(EAGAIN);
		goto out;
	}
	error = approval_text(spa, as->as_obj, aaa->aaa_id, ar, as->as_newp,
	    &ab);
	if (error != 0)
		goto out;
	error = approval_verify_signature(ab.ab_buf, ab.ab_len, aaa->aaa_key,
	    aaa->aaa_sig);
	vmem_free(ab.ab_buf, ab.ab_size);
	memcpy(aaa->aaa_nonce, ar->ar_nonce, sizeof (ar->ar_nonce));
out:
	kmem_free(as, sizeof (*as));
	return (error);
}

static void
approval_approve_sync(void *arg, dmu_tx_t *tx)
{
	approval_approve_arg_t *aaa = arg;
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;
	objset_t *mos = spa_meta_objset(spa);
	approval_state_t *as = kmem_alloc(sizeof (*as), KM_SLEEP);
	approval_req_t *ar = &as->as_req;
	int cur, new = -1;

	VERIFY0(approval_state_load(mos, aaa->aaa_id, as));
	cur = approval_key_index(&as->as_cur, aaa->aaa_key);
	if (cur != -1)
		ar->ar_signed |= 1ULL << cur;
	if (as->as_newp != NULL)
		new = approval_key_index(as->as_newp, aaa->aaa_key);
	if (new != -1)
		ar->ar_newsigned |= 1ULL << new;
	approval_req_store(mos, as->as_obj, aaa->aaa_id, ar, tx);

	spa_history_log_internal(spa, "approval", tx,
	    "request=%llu signed key=%d newkey=%d", (u_longlong_t)aaa->aaa_id,
	    cur, new);

	aaa->aaa_ready = approval_req_ready(ar, &as->as_cur, as->as_newp);
	if (aaa->aaa_ready && as->as_newp != NULL) {
		/*
		 * What is pending was signed under the policy that ends here,
		 * by people who may not have a say any more.
		 */
		approval_remove_requests(spa, as->as_obj, approval_select_all,
		    0, "dropped, the policy changes", tx);
		approval_remove(mos, as->as_obj, 0, tx);
		if (as->as_new.ap_nkeys != 0)
			approval_policy_store(mos, as->as_obj, 0, &as->as_new,
			    tx);
		spa_history_log_internal(spa, "approval", tx,
		    "policy in force: keys=%llu threshold=%llu",
		    (u_longlong_t)as->as_new.ap_nkeys,
		    (u_longlong_t)as->as_new.ap_threshold);
		approval_cleanup(spa, as->as_obj, tx);
	}
	kmem_free(as, sizeof (*as));
}

int
dsl_approval_approve(const char *pool, uint64_t id, const uint8_t *key,
    const uint8_t *sig, nvlist_t *outnvl)
{
	approval_approve_arg_t aaa = { 0 };
	int error;

	aaa.aaa_id = id;
	aaa.aaa_key = key;
	aaa.aaa_sig = sig;
	error = dsl_sync_task(pool, approval_approve_check,
	    approval_approve_sync, &aaa, 3, ZFS_SPACE_CHECK_EXTRA_RESERVED);
	if (error == 0)
		fnvlist_add_boolean_value(outnvl, ZFS_APPROVAL_READY,
		    aaa.aaa_ready);
	return (error);
}

/*
 * ZFS_IOC_APPROVAL_CANCEL.  Giving up an approval makes nothing possible that
 * was not before, so nobody has to sign for it.
 */

static int
approval_cancel_check(void *arg, dmu_tx_t *tx)
{
	objset_t *mos = dmu_tx_pool(tx)->dp_meta_objset;
	uint64_t id = *(uint64_t *)arg;
	char name[APPROVAL_KEYNAME_LEN];
	uint64_t obj;
	int error;

	/* 0 is not a request but what is in force. */
	if (id == 0)
		return (SET_ERROR(EINVAL));
	error = approval_obj(mos, &obj);
	if (error != 0)
		return (error);
	approval_name(name, 'r', id);
	return (zap_contains(mos, obj, name));
}

static void
approval_cancel_sync(void *arg, dmu_tx_t *tx)
{
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;
	uint64_t obj;

	VERIFY0(approval_obj(spa_meta_objset(spa), &obj));
	approval_remove_requests(spa, obj, approval_select_one,
	    *(uint64_t *)arg, "cancelled", tx);
	approval_cleanup(spa, obj, tx);
}

int
dsl_approval_cancel(const char *pool, uint64_t id)
{
	return (dsl_sync_task(pool, approval_cancel_check,
	    approval_cancel_sync, &id, 0, ZFS_SPACE_CHECK_EXTRA_RESERVED));
}

/*
 * ZFS_IOC_APPROVAL_GET
 */

static void
approval_get_policy(const approval_policy_t *ap, nvlist_t *outnvl)
{
	nvlist_t *nvl = fnvlist_alloc();

	fnvlist_add_uint64(nvl, ZFS_APPROVAL_THRESHOLD, ap->ap_threshold);
	fnvlist_add_uint64(nvl, ZFS_APPROVAL_MAX_TTL, ap->ap_max_ttl);
	fnvlist_add_uint8_array(nvl, ZFS_APPROVAL_KEYS, ap->ap_keys[0],
	    ap->ap_nkeys * ED25519_PUBLIC_KEY_LEN);
	fnvlist_add_nvlist(outnvl, ZFS_APPROVAL_POLICY, nvl);
	fnvlist_free(nvl);
}

static int
approval_get_request(spa_t *spa, uint64_t id, boolean_t text, nvlist_t *outnvl)
{
	approval_state_t *as = kmem_alloc(sizeof (*as), KM_SLEEP);
	approval_req_t *ar = &as->as_req;
	approval_buf_t ab;
	nvlist_t *nvl;
	char name[24];
	int error;

	error = approval_state_load(spa_meta_objset(spa), id, as);
	if (error != 0) {
		kmem_free(as, sizeof (*as));
		return (error);
	}

	nvl = fnvlist_alloc();
	fnvlist_add_uint64(nvl, ZFS_APPROVAL_CREATED, ar->ar_created);
	fnvlist_add_uint64(nvl, ZFS_APPROVAL_EXPIRES, ar->ar_expires);
	fnvlist_add_uint64(nvl, ZFS_APPROVAL_NITEMS, ar->ar_nitems);
	fnvlist_add_uint64(nvl, ZFS_APPROVAL_APPROVALS,
	    approval_count(ar->ar_signed, as->as_cur.ap_nkeys));
	fnvlist_add_uint64(nvl, ZFS_APPROVAL_THRESHOLD,
	    as->as_cur.ap_threshold);
	if (as->as_newp != NULL)
		fnvlist_add_uint64(nvl, ZFS_APPROVAL_NEWKEYS_MISSING,
		    approval_newkeys_missing(ar, &as->as_cur, as->as_newp));
	fnvlist_add_boolean_value(nvl, ZFS_APPROVAL_READY,
	    approval_req_ready(ar, &as->as_cur, as->as_newp) &&
	    !approval_expired(ar));
	if (text) {
		error = approval_text(spa, as->as_obj, id, ar, as->as_newp,
		    &ab);
		if (error == 0) {
			fnvlist_add_string(nvl, ZFS_APPROVAL_MESSAGE,
			    ab.ab_buf);
			vmem_free(ab.ab_buf, ab.ab_size);
		}
	}
	(void) snprintf(name, sizeof (name), "%llu", (u_longlong_t)id);
	fnvlist_add_nvlist(outnvl, name, nvl);
	fnvlist_free(nvl);
	kmem_free(as, sizeof (*as));
	return (error);
}

static int
approval_get_requests(spa_t *spa, uint64_t obj, nvlist_t *outnvl)
{
	approval_pending_t *apd = kmem_alloc(sizeof (*apd), KM_SLEEP);
	int error;

	error = approval_pending_load(spa_meta_objset(spa), obj, apd);
	for (uint64_t i = 0; error == 0 && i < apd->apd_count; i++)
		error = approval_get_request(spa, apd->apd_ids[i], B_FALSE,
		    outnvl);
	kmem_free(apd, sizeof (*apd));
	return (error);
}

/*
 * Would the operation be let through?  A command can ask before it unmounts
 * things in vain.  That something is not there is not for this to say.
 */
static int
approval_get_check(dsl_pool_t *dp, nvlist_t *nvl)
{
	approval_item_t *ai = kmem_alloc(sizeof (*ai), KM_SLEEP);
	dsl_dataset_t *ds;
	const char *name;
	int error;

	error = approval_item_resolve(dp, nvl, 0, ai);
	if (error == 0) {
		name = fnvlist_lookup_string(nvl, ZFS_APPROVAL_NAME);
		if (approval_op_is_pool(ai->ai_op)) {
			error = approval_check_key(dp->dp_meta_objset,
			    ai->ai_key);
		} else if ((error = dsl_dataset_hold(dp, name, FTAG,
		    &ds)) == 0) {
			error = approval_check_ds_key(ds, ai->ai_key);
			dsl_dataset_rele(ds, FTAG);
		}
	}
	kmem_free(ai, sizeof (*ai));
	return (error);
}

int
dsl_approval_get(const char *pool, nvlist_t *innvl, nvlist_t *outnvl)
{
	approval_policy_t *ap;
	nvlist_t *requests, *check;
	dsl_pool_t *dp;
	uint64_t obj, id;
	int error;

	error = dsl_pool_hold(pool, FTAG, &dp);
	if (error != 0)
		return (error);

	if (nvlist_lookup_nvlist(innvl, ZFS_APPROVAL_CHECK, &check) == 0) {
		error = approval_get_check(dp, check);
		dsl_pool_rele(dp, FTAG);
		return (error);
	}

	error = approval_obj(dp->dp_meta_objset, &obj);
	if (error != 0) {
		dsl_pool_rele(dp, FTAG);
		return (error == ENOENT ? 0 : error);
	}

	ap = kmem_alloc(sizeof (*ap), KM_SLEEP);
	error = approval_policy_load(dp->dp_meta_objset, obj, 0, ap);
	if (error == 0)
		approval_get_policy(ap, outnvl);
	kmem_free(ap, sizeof (*ap));

	if (error == 0 || error == ENOENT) {
		requests = fnvlist_alloc();
		if (nvlist_lookup_uint64(innvl, ZFS_APPROVAL_ID, &id) == 0)
			error = approval_get_request(dp->dp_spa, id, B_TRUE,
			    requests);
		else
			error = approval_get_requests(dp->dp_spa, obj,
			    requests);
		fnvlist_add_nvlist(outnvl, ZFS_APPROVAL_REQUESTS, requests);
		fnvlist_free(requests);
	}
	dsl_pool_rele(dp, FTAG);
	return (error);
}
