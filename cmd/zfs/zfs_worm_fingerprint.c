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

/*
 * The fingerprint of a WORM file
 * ------------------------------
 *
 * This is text that tells everything about a committed file that must not
 * change: the SHA-256 of its contents and of its extended attributes, and its
 * other attributes.  It ends with the SHA-256 of itself.  Kept somewhere else,
 * it shows later that the file is what it was.  It is not a signature: whoever
 * can replace the fingerprint can make up another one.
 *
 * Nothing in it depends on how the file is stored, so it stays the same when
 * the dataset is sent to another pool, except for which dataset it is in.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <openssl/evp.h>
#include <sys/fs/zfs.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#ifdef __linux__
#include <sys/xattr.h>
#else
#include <sys/extattr.h>
#endif

#include "zfs_wormutil.h"

#define	FP_MAGIC	"zfs-worm-fingerprint 1"
#define	FP_LAST		"fingerprint"
#define	FP_HEX_LEN	(32 * 2 + 1)
#define	FP_LINE_MAX	(5 * MAXPATHLEN)
#define	FP_READ_SIZE	(1024 * 1024)
#define	FP_XATTR_MAX	(64 * 1024)

/*
 * How a later value compares to what is in the fingerprint.
 */
typedef enum fp_rule {
	FP_SAME,		/* must be the same */
	FP_GROWS,		/* may be higher, but not lower */
	FP_TELL			/* may be different, but say so */
} fp_rule_t;

typedef enum fp_field {
	FP_SIZE,
	FP_SHA256,
	FP_XATTRS,
	FP_UID,
	FP_GID,
	FP_MODE,
	FP_MTIME,
	FP_COMMIT_TIME,
	FP_COMMIT_CLOCK,
	FP_EXPIRY,
	FP_OBJECT,
	FP_DATASET,
	FP_NFIELDS
} fp_field_t;

static const struct {
	const char	*fd_name;
	fp_rule_t	fd_rule;
} fp_fields[FP_NFIELDS] = {
	[FP_SIZE] =		{ "size",		FP_SAME },
	[FP_SHA256] =		{ "sha256",		FP_SAME },
	[FP_XATTRS] =		{ "xattrs",		FP_SAME },
	[FP_UID] =		{ "uid",		FP_SAME },
	[FP_GID] =		{ "gid",		FP_SAME },
	[FP_MODE] =		{ "mode",		FP_SAME },
	[FP_MTIME] =		{ "mtime",		FP_SAME },
	[FP_COMMIT_TIME] =	{ "commit_time",	FP_SAME },
	[FP_COMMIT_CLOCK] =	{ "commit_clock",	FP_SAME },
	[FP_EXPIRY] =		{ "expiry",		FP_GROWS },
	[FP_OBJECT] =		{ "object",		FP_SAME },
	[FP_DATASET] =		{ "dataset",		FP_TELL },
};

typedef struct fp {
	char	fp_path[MAXPATHLEN];
	char	fp_value[FP_NFIELDS][FP_HEX_LEN];
} fp_t;

static void
fp_hex(const unsigned char *hash, unsigned int len, char *buf)
{
	for (unsigned int i = 0; i < len; i++)
		(void) snprintf(buf + 2 * i, 3, "%02x", hash[i]);
}

static EVP_MD_CTX *
fp_hash_begin(void)
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();

	if (ctx == NULL || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
		(void) fprintf(stderr, "SHA-256 is not available\n");
		exit(1);
	}

	return (ctx);
}

static void
fp_hash_add(EVP_MD_CTX *ctx, const void *data, size_t len)
{
	if (EVP_DigestUpdate(ctx, data, len) != 1) {
		(void) fprintf(stderr, "cannot compute SHA-256\n");
		exit(1);
	}
}

static void
fp_hash_end(EVP_MD_CTX *ctx, char *buf)
{
	unsigned char hash[EVP_MAX_MD_SIZE];
	unsigned int len;

	if (EVP_DigestFinal_ex(ctx, hash, &len) != 1) {
		(void) fprintf(stderr, "cannot compute SHA-256\n");
		exit(1);
	}
	EVP_MD_CTX_free(ctx);
	fp_hex(hash, len, buf);
}

static int
fp_hash_contents(int fd, char *buf)
{
	EVP_MD_CTX *ctx = fp_hash_begin();
	char *data = malloc(FP_READ_SIZE);
	ssize_t len;
	int error = 0;

	if (data == NULL)
		error = ENOMEM;
	while (error == 0 && (len = read(fd, data, FP_READ_SIZE)) != 0) {
		if (len > 0)
			fp_hash_add(ctx, data, len);
		else if (errno != EINTR)
			error = errno;
	}
	free(data);
	fp_hash_end(ctx, buf);

	return (error);
}

/*
 * The names of the extended attributes that every user can have, each ending
 * with a NUL.  Without any this returns 0.
 */
static ssize_t
fp_xattr_list(int fd, char *list, size_t size)
{
#ifdef __linux__
	return (flistxattr(fd, list, size));
#else
	/* Each name has its length in front, and no NUL. */
	unsigned char *raw = malloc(size);
	ssize_t len, off = 0, out = 0;

	if (raw == NULL)
		return (-1);
	len = extattr_list_fd(fd, EXTATTR_NAMESPACE_USER, raw, size / 8);
	while (len > 0 && off < len) {
		size_t n = raw[off];

		(void) snprintf(list + out, size - out, "user.%.*s", (int)n,
		    (char *)raw + off + 1);
		out += strlen(list + out) + 1;
		off += n + 1;
	}
	free(raw);

	return (len < 0 ? -1 : out);
#endif
}

static ssize_t
fp_xattr_get(int fd, const char *name, char *value, size_t size)
{
#ifdef __linux__
	return (fgetxattr(fd, name, value, size));
#else
	return (extattr_get_fd(fd, EXTATTR_NAMESPACE_USER,
	    name + strlen("user."), value, size));
#endif
}

static int
fp_compare_names(const void *a, const void *b)
{
	return (strcmp(*(const char *const *)a, *(const char *const *)b));
}

/*
 * Hash the names and values of the extended attributes, in the order of their
 * names.  Only those of the user namespace are taken, as the others cannot be
 * read by everybody.
 */
static int
fp_hash_xattrs(int fd, char *buf)
{
	EVP_MD_CTX *ctx = fp_hash_begin();
	char *list = malloc(FP_XATTR_MAX), *value = malloc(FP_XATTR_MAX);
	const char **names = calloc(FP_XATTR_MAX, sizeof (char *));
	size_t count = 0;
	ssize_t len = 0;
	int error = 0;

	if (list == NULL || value == NULL || names == NULL) {
		error = ENOMEM;
	} else if ((len = fp_xattr_list(fd, list, FP_XATTR_MAX)) < 0) {
		error = errno == ENOTSUP ? 0 : errno;
		len = 0;
	}

	for (ssize_t off = 0; error == 0 && off < len;
	    off += strlen(list + off) + 1) {
		if (strncmp(list + off, "user.", strlen("user.")) == 0)
			names[count++] = list + off;
	}
	if (count > 0)
		qsort(names, count, sizeof (names[0]), fp_compare_names);

	for (size_t i = 0; error == 0 && i < count; i++) {
		char size[32];

		len = fp_xattr_get(fd, names[i], value, FP_XATTR_MAX);
		if (len < 0) {
			error = errno;
			break;
		}
		(void) snprintf(size, sizeof (size), "%zd", len);
		fp_hash_add(ctx, names[i], strlen(names[i]) + 1);
		fp_hash_add(ctx, size, strlen(size) + 1);
		fp_hash_add(ctx, value, len);
	}
	free(names);
	free(value);
	free(list);
	fp_hash_end(ctx, buf);

	return (error);
}

static void __attribute__((format(printf, 3, 4)))
fp_set(fp_t *fp, fp_field_t field, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	(void) vsnprintf(fp->fp_value[field], FP_HEX_LEN, fmt, ap);
	va_end(ap);
}

static void
fp_set_attributes(fp_t *fp, const struct stat *st, const zfs_worm_args_t *zwa)
{
	fp_set(fp, FP_SIZE, "%" PRIu64, (uint64_t)st->st_size);
	fp_set(fp, FP_UID, "%" PRIu64, (uint64_t)st->st_uid);
	fp_set(fp, FP_GID, "%" PRIu64, (uint64_t)st->st_gid);
	fp_set(fp, FP_MODE, "%04o", (unsigned int)(st->st_mode & 07777));
	fp_set(fp, FP_MTIME, "%" PRIi64 ".%09ld", (int64_t)st->st_mtim.tv_sec,
	    (long)st->st_mtim.tv_nsec);
	fp_set(fp, FP_COMMIT_TIME, "%" PRIu64,
	    (uint64_t)zwa->zwa_commit_time);
	fp_set(fp, FP_COMMIT_CLOCK, "%" PRIu64,
	    (uint64_t)zwa->zwa_commit_clock);
	/* It can only become later, also if the retention has yet to begin. */
	fp_set(fp, FP_EXPIRY, "%" PRIu64,
	    (zwa->zwa_state & ZFS_WORM_STATE_WAITING) ? 0 :
	    (uint64_t)zwa->zwa_expiry);
	fp_set(fp, FP_OBJECT, "%" PRIu64, (uint64_t)zwa->zwa_object);
	fp_set(fp, FP_DATASET, "%" PRIu64, (uint64_t)zwa->zwa_dataset);
}

/*
 * Take the fingerprint of a file.  On failure this has printed why.
 */
static int
fp_take(const char *path, fp_t *fp)
{
	zfs_worm_args_t zwa = { .zwa_cmd = ZFS_WORM_CMD_STATUS };
	struct stat st;
	const char *why = NULL;
	int fd, error = 0;

	fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
	if (fd < 0 || fstat(fd, &st) != 0)
		error = errno;
	else if (ioctl(fd, ZFS_IOC_WORM, &zwa) != 0)
		why = "not a file on ZFS, or WORM is not supported";
	else if ((zwa.zwa_state & ZFS_WORM_STATE_COMMITTED) == 0)
		why = "the file is not committed";
	else if (zwa.zwa_state & ZFS_WORM_STATE_APPEND)
		why = "the file can still be appended to";
	else if ((error = fp_hash_contents(fd, fp->fp_value[FP_SHA256])) == 0)
		error = fp_hash_xattrs(fd, fp->fp_value[FP_XATTRS]);
	if (fd >= 0)
		(void) close(fd);

	if (error != 0)
		why = strerror(error);
	if (why != NULL) {
		(void) fprintf(stderr, "cannot take the fingerprint of "
		    "'%s': %s\n", path, why);
		return (-1);
	}
	fp_set_attributes(fp, &st, &zwa);

	return (0);
}

/*
 * Names are written with everything in octal that could end a line, and read
 * back the same way.
 */
static void
fp_escape(const char *str, char *buf, size_t size)
{
	size_t len = 0;

	for (const unsigned char *c = (const unsigned char *)str;
	    *c != '\0' && len + 5 <= size; c++) {
		if (iscntrl(*c) || *c == '\\')
			len += snprintf(buf + len, size - len, "\\%03o", *c);
		else
			buf[len++] = *c;
	}
	buf[len] = '\0';
}

static int
fp_unescape(const char *str, char *buf, size_t size)
{
	size_t len = 0;

	while (*str != '\0' && len + 1 < size) {
		unsigned int c = (unsigned char)*str++;

		if (c == '\\') {
			c = 0;
			for (int i = 0; i < 3; i++, str++) {
				if (*str < '0' || *str > '7')
					return (-1);
				c = c * 8 + (*str - '0');
			}
			if (c == 0 || c > 0377)
				return (-1);
		}
		buf[len++] = (char)c;
	}
	buf[len] = '\0';

	return (*str == '\0' ? 0 : -1);
}

/*
 * Print a line, and take it into the hash.
 */
static void
fp_print_line(EVP_MD_CTX *ctx, const char *name, const char *value)
{
	(void) printf("%s %s\n", name, value);
	fp_hash_add(ctx, name, strlen(name));
	fp_hash_add(ctx, " ", 1);
	fp_hash_add(ctx, value, strlen(value));
	fp_hash_add(ctx, "\n", 1);
}

static void
fp_print(const char *path, const fp_t *fp)
{
	EVP_MD_CTX *ctx = fp_hash_begin();
	static char buf[4 * MAXPATHLEN + 1];

	(void) printf("%s\n", FP_MAGIC);
	fp_hash_add(ctx, FP_MAGIC "\n", strlen(FP_MAGIC) + 1);
	fp_escape(path, buf, sizeof (buf));
	fp_print_line(ctx, "file", buf);
	for (int i = 0; i < FP_NFIELDS; i++)
		fp_print_line(ctx, fp_fields[i].fd_name, fp->fp_value[i]);
	fp_hash_end(ctx, buf);
	(void) printf("%s %s\n", FP_LAST, buf);
}

int
zfs_worm_do_fingerprint(int argc, char **argv)
{
	static fp_t fp;
	int ret = 0;

	if (getopt(argc, argv, "") != -1) {
		(void) fprintf(stderr, "invalid option '%c'\n", optopt);
		return (ZFS_WORM_USAGE);
	}
	argc -= optind;
	argv += optind;
	if (argc == 0) {
		(void) fprintf(stderr, "missing file argument\n");
		return (ZFS_WORM_USAGE);
	}

	for (int i = 0; i < argc; i++) {
		if (strlen(argv[i]) >= MAXPATHLEN ||
		    fp_take(argv[i], &fp) != 0)
			ret = 1;
		else
			fp_print(argv[i], &fp);
	}
	if (fflush(stdout) != 0 || ferror(stdout)) {
		(void) fprintf(stderr, "cannot write the fingerprint\n");
		ret = 1;
	}

	return (ret);
}

/*
 * Read a line of the form "name value", and take it into the hash.  Returns
 * the value, or NULL if it is not there.
 */
static char *
fp_read_line(FILE *f, EVP_MD_CTX *ctx, const char *name, char *line)
{
	size_t len;

	if (fgets(line, FP_LINE_MAX, f) == NULL)
		return (NULL);
	len = strlen(line);
	if (len == 0 || line[len - 1] != '\n')
		return (NULL);
	if (ctx != NULL)
		fp_hash_add(ctx, line, len);
	line[len - 1] = '\0';

	len = strlen(name);
	if (strncmp(line, name, len) != 0 || line[len] != ' ')
		return (NULL);

	return (line + len + 1);
}

/*
 * Read a fingerprint.  Returns 1 if there is one, 0 at the end of the file, or
 * -1 if there is something else.
 */
static int
fp_read(FILE *f, char *line, fp_t *fp)
{
	char hash[FP_HEX_LEN];
	EVP_MD_CTX *ctx;
	char *value;
	int ok;

	if (fgets(line, FP_LINE_MAX, f) == NULL)
		return (ferror(f) ? -1 : 0);
	if (strcmp(line, FP_MAGIC "\n") != 0)
		return (-1);

	ctx = fp_hash_begin();
	fp_hash_add(ctx, line, strlen(line));
	value = fp_read_line(f, ctx, "file", line);
	ok = value != NULL &&
	    fp_unescape(value, fp->fp_path, sizeof (fp->fp_path)) == 0;
	for (int i = 0; ok && i < FP_NFIELDS; i++) {
		value = fp_read_line(f, ctx, fp_fields[i].fd_name, line);
		ok = value != NULL && strlcpy(fp->fp_value[i], value,
		    FP_HEX_LEN) < FP_HEX_LEN;
	}
	fp_hash_end(ctx, hash);
	if (ok) {
		value = fp_read_line(f, NULL, FP_LAST, line);
		ok = value != NULL && strcmp(value, hash) == 0;
	}

	return (ok ? 1 : -1);
}

/*
 * Compare a file with its fingerprint, and print what is different.  Returns
 * whether that is all right.
 */
static boolean_t
fp_compare(const char *path, const fp_t *was, const fp_t *is, boolean_t quiet)
{
	boolean_t ok = B_TRUE;

	for (int i = 0; i < FP_NFIELDS; i++) {
		const char *old = was->fp_value[i], *new = is->fp_value[i];
		boolean_t allowed;

		if (strcmp(old, new) == 0)
			continue;
		allowed = fp_fields[i].fd_rule == FP_TELL ||
		    (fp_fields[i].fd_rule == FP_GROWS &&
		    strtoull(new, NULL, 10) > strtoull(old, NULL, 10));
		if (!allowed)
			ok = B_FALSE;
		if (!allowed || !quiet) {
			(void) printf("%s: %s was %s, is %s%s\n", path,
			    fp_fields[i].fd_name, old, new,
			    allowed ? " (allowed)" : "");
		}
	}
	if (!ok || !quiet)
		(void) printf("%s: %s\n", path, ok ? "OK" : "DIFFERENT");

	return (ok);
}

static int
fp_verify_all(FILE *f, const char *name, boolean_t quiet)
{
	fp_t *was = malloc(sizeof (*was)), *is = malloc(sizeof (*is));
	char *line = malloc(FP_LINE_MAX);
	static char path[4 * MAXPATHLEN + 1];
	int count = 0, found = -1, ret = 0;

	if (was == NULL || is == NULL || line == NULL) {
		(void) fprintf(stderr, "out of memory\n");
		exit(1);
	}

	while ((found = fp_read(f, line, was)) == 1) {
		count++;
		fp_escape(was->fp_path, path, sizeof (path));
		if (fp_take(was->fp_path, is) != 0 ||
		    !fp_compare(path, was, is, quiet))
			ret = 1;
	}
	if (found < 0 || count == 0) {
		(void) fprintf(stderr, "'%s' is not a fingerprint, or was "
		    "changed, after %d good ones\n", name, count);
		ret = 1;
	}
	free(line);
	free(is);
	free(was);

	return (ret);
}

int
zfs_worm_do_verify(int argc, char **argv)
{
	boolean_t quiet = B_FALSE;
	const char *name = "standard input";
	FILE *f = stdin;
	int c, ret;

	while ((c = getopt(argc, argv, "q")) != -1) {
		switch (c) {
		case 'q':
			quiet = B_TRUE;
			break;
		default:
			(void) fprintf(stderr, "invalid option '%c'\n",
			    optopt);
			return (ZFS_WORM_USAGE);
		}
	}
	argc -= optind;
	argv += optind;
	if (argc > 1) {
		(void) fprintf(stderr, "too many arguments\n");
		return (ZFS_WORM_USAGE);
	}

	if (argc == 1) {
		name = argv[0];
		if ((f = fopen(name, "r")) == NULL) {
			(void) fprintf(stderr, "cannot open '%s': %s\n", name,
			    strerror(errno));
			return (1);
		}
	}
	ret = fp_verify_all(f, name, quiet);
	if (f != stdin)
		(void) fclose(f);

	return (ret);
}
