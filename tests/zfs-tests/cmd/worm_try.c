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
 * Try to change a file in one particular way.  With -c, the file is opened
 * first, and mapped if the operation is "mapped", and then the command is run
 * before the change is made.  That is for operations that use a descriptor or
 * a mapping from before the file was committed.
 *
 * Exits with 0 if the change could be made, 1 if it failed, and 2 if something
 * else went wrong.
 */

#ifndef _GNU_SOURCE
#define	_GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#else
#include <sys/extattr.h>
#endif

#define	MAP_LEN	4096

typedef struct try_arg {
	const char	*ta_path;
	const char	*ta_other;
	int		ta_fd;
	char		*ta_map;
} try_arg_t;

typedef struct try_op {
	const char	*to_name;
	int		(*to_func)(try_arg_t *ta);
	int		to_needs_fd;
} try_op_t;

static int
try_write(try_arg_t *ta)
{
	return (pwrite(ta->ta_fd, "X", 1, 0) == 1 ? 0 : -1);
}

static int
try_append(try_arg_t *ta)
{
	if (fcntl(ta->ta_fd, F_SETFL, O_APPEND) != 0)
		exit(2);
	return (write(ta->ta_fd, "X", 1) == 1 ? 0 : -1);
}

static int
try_ftruncate(try_arg_t *ta)
{
	return (ftruncate(ta->ta_fd, 1));
}

static int
try_extend(try_arg_t *ta)
{
	return (ftruncate(ta->ta_fd, 10 * 1024 * 1024));
}

static int
try_truncate(try_arg_t *ta)
{
	return (truncate(ta->ta_path, 1));
}

static int
try_open_trunc(try_arg_t *ta)
{
	return (open(ta->ta_path, O_WRONLY | O_TRUNC) >= 0 ? 0 : -1);
}

static int
try_map(try_arg_t *ta)
{
	ta->ta_map = mmap(NULL, MAP_LEN, PROT_READ | PROT_WRITE, MAP_SHARED,
	    ta->ta_fd, 0);
	return (ta->ta_map == MAP_FAILED ? -1 : 0);
}

static int
try_mapped(try_arg_t *ta)
{
	ta->ta_map[0] = 'X';
	return (msync(ta->ta_map, MAP_LEN, MS_SYNC));
}

static int
try_mmap(try_arg_t *ta)
{
	return (try_map(ta) == 0 ? try_mapped(ta) : -1);
}

/*
 * Map it for reading, and see whether it can be made writable.
 */
static int
try_mprotect(try_arg_t *ta)
{
	ta->ta_map = mmap(NULL, MAP_LEN, PROT_READ, MAP_SHARED, ta->ta_fd, 0);
	if (ta->ta_map == MAP_FAILED)
		exit(2);
	if (mprotect(ta->ta_map, MAP_LEN, PROT_READ | PROT_WRITE) != 0)
		return (-1);
	return (try_mapped(ta));
}

static int
try_punch(try_arg_t *ta)
{
#ifdef __linux__
	return (fallocate(ta->ta_fd, FALLOC_FL_PUNCH_HOLE |
	    FALLOC_FL_KEEP_SIZE, 0, MAP_LEN));
#else
	struct spacectl_range r = { 0, MAP_LEN };

	return (fspacectl(ta->ta_fd, SPACECTL_DEALLOC, &r, 0, NULL));
#endif
}

static int
try_copy(try_arg_t *ta)
{
	off_t in = 0, out = 0;
	int fd = open(ta->ta_other, O_RDONLY);

	if (fd < 0)
		exit(2);
#ifdef __linux__
	/* older libraries have no wrapper */
	return (syscall(__NR_copy_file_range, fd, &in, ta->ta_fd, &out,
	    128 * 1024, 0) > 0 ? 0 : -1);
#else
	return (copy_file_range(fd, &in, ta->ta_fd, &out, 128 * 1024,
	    0) > 0 ? 0 : -1);
#endif
}

static int
try_chmod(try_arg_t *ta)
{
	return (chmod(ta->ta_path, 0600));
}

static int
try_fchmod(try_arg_t *ta)
{
	return (fchmod(ta->ta_fd, 0600));
}

static int
try_chown(try_arg_t *ta)
{
	return (chown(ta->ta_path, 1, 1));
}

static int
try_utimes(try_arg_t *ta)
{
	struct timeval tv[2] = { { 1, 0 }, { 1, 0 } };

	return (utimes(ta->ta_path, tv));
}

static int
try_link(try_arg_t *ta)
{
	return (link(ta->ta_path, ta->ta_other));
}

static int
try_unlink(try_arg_t *ta)
{
	return (unlink(ta->ta_path));
}

static int
try_rename(try_arg_t *ta)
{
	return (rename(ta->ta_path, ta->ta_other));
}

static int
try_replace(try_arg_t *ta)
{
	return (rename(ta->ta_other, ta->ta_path));
}

static int
try_setxattr(try_arg_t *ta)
{
#ifdef __linux__
	return (setxattr(ta->ta_path, "user.try", "X", 1, 0));
#else
	return (extattr_set_file(ta->ta_path, EXTATTR_NAMESPACE_USER, "try",
	    "X", 1) == 1 ? 0 : -1);
#endif
}

static int
try_rmxattr(try_arg_t *ta)
{
#ifdef __linux__
	return (removexattr(ta->ta_path, "user.before"));
#else
	return (extattr_delete_file(ta->ta_path, EXTATTR_NAMESPACE_USER,
	    "before"));
#endif
}

static int
try_flags(try_arg_t *ta)
{
#ifdef __linux__
	int flags;

	if (ioctl(ta->ta_fd, FS_IOC_GETFLAGS, &flags) != 0)
		exit(2);
	flags ^= FS_NODUMP_FL;
	return (ioctl(ta->ta_fd, FS_IOC_SETFLAGS, &flags));
#else
	return (chflags(ta->ta_path, UF_NODUMP));
#endif
}

#ifdef __linux__
static int
try_clone(try_arg_t *ta)
{
	int fd = open(ta->ta_other, O_RDONLY);

	if (fd < 0)
		exit(2);
	return (ioctl(ta->ta_fd, FICLONE, fd));
}

static int
try_fallocate(try_arg_t *ta)
{
	return (fallocate(ta->ta_fd, 0, 0, 10 * 1024 * 1024));
}

static int
try_exchange(try_arg_t *ta)
{
	return (syscall(__NR_renameat2, AT_FDCWD, ta->ta_path, AT_FDCWD,
	    ta->ta_other, 1 << 1 /* RENAME_EXCHANGE */));
}

static int
try_setacl(try_arg_t *ta)
{
	/* version 2, with entries for user, group and others: rw------- */
	static const unsigned char acl[] = {
		2, 0, 0, 0,
		0x01, 0, 6, 0, 0xff, 0xff, 0xff, 0xff,
		0x04, 0, 0, 0, 0xff, 0xff, 0xff, 0xff,
		0x20, 0, 0, 0, 0xff, 0xff, 0xff, 0xff,
	};

	return (setxattr(ta->ta_path, "system.posix_acl_access", acl,
	    sizeof (acl), 0));
}
#endif

static const try_op_t try_ops[] = {
	{ "write",	try_write,	1 },
	{ "append",	try_append,	1 },
	{ "ftruncate",	try_ftruncate,	1 },
	{ "extend",	try_extend,	1 },
	{ "truncate",	try_truncate,	0 },
	{ "open_trunc",	try_open_trunc,	0 },
	{ "mmap",	try_mmap,	1 },
	{ "mapped",	try_mapped,	1 },
	{ "mprotect",	try_mprotect,	1 },
	{ "punch",	try_punch,	1 },
	{ "copy",	try_copy,	1 },
	{ "chmod",	try_chmod,	0 },
	{ "fchmod",	try_fchmod,	1 },
	{ "chown",	try_chown,	0 },
	{ "utimes",	try_utimes,	0 },
	{ "link",	try_link,	0 },
	{ "unlink",	try_unlink,	0 },
	{ "rename",	try_rename,	0 },
	{ "replace",	try_replace,	0 },
	{ "setxattr",	try_setxattr,	0 },
	{ "rmxattr",	try_rmxattr,	0 },
	{ "flags",	try_flags,	1 },
#ifdef __linux__
	{ "clone",	try_clone,	1 },
	{ "fallocate",	try_fallocate,	1 },
	{ "exchange",	try_exchange,	0 },
	{ "setacl",	try_setacl,	0 },
#endif
};

static void
usage(void)
{
	(void) fprintf(stderr,
	    "usage: worm_try [-c command] operation file [other file]\n");
	exit(2);
}

/*
 * A mapping that cannot be written to is a failure like any other.
 */
static void
on_signal(int sig)
{
	(void) sig;
	_exit(1);
}

static const try_op_t *
find_op(const char *name)
{
	for (size_t i = 0; i < sizeof (try_ops) / sizeof (try_ops[0]); i++) {
		if (strcmp(try_ops[i].to_name, name) == 0)
			return (&try_ops[i]);
	}
	(void) fprintf(stderr, "unknown operation %s\n", name);
	exit(2);
}

int
main(int argc, char **argv)
{
	const char *command = NULL;
	const try_op_t *op;
	try_arg_t ta = { .ta_fd = -1 };
	int c;

	while ((c = getopt(argc, argv, "c:")) != -1) {
		if (c != 'c')
			usage();
		command = optarg;
	}
	argc -= optind;
	argv += optind;
	if (argc < 2 || argc > 3)
		usage();

	op = find_op(argv[0]);
	ta.ta_path = argv[1];
	ta.ta_other = argc == 3 ? argv[2] : NULL;
	(void) signal(SIGBUS, on_signal);
	(void) signal(SIGSEGV, on_signal);

	if (op->to_needs_fd) {
		ta.ta_fd = open(ta.ta_path, O_RDWR);
		if (ta.ta_fd < 0)
			goto failed;
		if (op->to_func == try_mapped &&
		    (try_map(&ta) != 0 || try_mapped(&ta) != 0))
			return (2);
	}
	if (command != NULL && system(command) != 0) {
		(void) fprintf(stderr, "the command failed\n");
		return (2);
	}
	if (op->to_func(&ta) == 0)
		return (0);
failed:
	(void) fprintf(stderr, "%s: %s\n", argv[0], strerror(errno));
	return (1);
}
