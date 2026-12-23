// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
 */

/*
 * Give a secondary volume frames that a primary would never send, and check
 * that each is refused.  Their checksums are right, so that the checks of the
 * fields are what is tested.
 *
 *	syncrepl_frame volume [random frames]
 *
 * The frames that are random may be valid by chance, so of these it is only
 * checked that the kernel survives them.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libnvpair.h>
#include <libzfs_core.h>
#include <sys/zfs_syncrepl.h>

#define	HUGE_OFFSET	(1ULL << 62)

typedef struct frame_test {
	const char	*ft_what;
	int		ft_error;
	uint32_t	ft_type;
	uint32_t	ft_arg;
	uint64_t	ft_offset;
	uint64_t	ft_length;
} frame_test_t;

static const frame_test_t tests[] = {
	{ "flush", 0, SYNCREPL_FRAME_FLUSH, 0, 0, 0 },
	{ "no type", EPROTO, 0, 0, 0, 0 },
	{ "unknown type", EPROTO, SYNCREPL_NUM_FRAMES, 0, 0, 0 },
	{ "ready", EPROTO, SYNCREPL_FRAME_READY, 0, 0, 0 },
	{ "ack", EPROTO, SYNCREPL_FRAME_ACK, 0, 0, 0 },
	{ "flush with arg", EPROTO, SYNCREPL_FRAME_FLUSH, 1, 0, 0 },
	{ "flush with length", EPROTO, SYNCREPL_FRAME_FLUSH, 0, 0, 512 },
	{ "mark none", EPROTO, SYNCREPL_FRAME_MARK, 0, 0, 0 },
	{ "unknown mark", EPROTO, SYNCREPL_FRAME_MARK, SYNCREPL_NUM_MARKS,
	    0, 0 },
	{ "mark with offset", EPROTO, SYNCREPL_FRAME_MARK, 1, 512, 0 },
	{ "empty write", EPROTO, SYNCREPL_FRAME_WRITE, 0, 0, 0 },
	{ "write too large", EPROTO, SYNCREPL_FRAME_WRITE, 0, 0,
	    SYNCREPL_MAX_DATA + 512 },
	{ "write beyond end", EPROTO, SYNCREPL_FRAME_WRITE, 0, HUGE_OFFSET,
	    512 },
	{ "write that wraps", EPROTO, SYNCREPL_FRAME_WRITE, 0, -512ULL,
	    1024 },
	{ "unaligned write", EPROTO, SYNCREPL_FRAME_WRITE, 0, 1, 512 },
	{ "unaligned length", EPROTO, SYNCREPL_FRAME_WRITE, 0, 0, 513 },
	{ "free of too much", EPROTO, SYNCREPL_FRAME_FREE, 0, 0,
	    HUGE_OFFSET },
	{ "free that wraps", EPROTO, SYNCREPL_FRAME_FREE, 0, 512, -512ULL },
	{ "empty free", EPROTO, SYNCREPL_FRAME_FREE, 0, 0, 0 },
	{ "free with arg", EPROTO, SYNCREPL_FRAME_FREE, 1, 0, 512 },
};

/*
 * The fletcher4 of a frame.  The tests run on the host that made the frame.
 */
static void
seal(syncrepl_frame_t *srf)
{
	const uint32_t *p = (const uint32_t *)srf;
	uint64_t a = 0, b = 0, c = 0, d = 0;

	memset(srf->srf_cksum, 0, sizeof (srf->srf_cksum));
	for (size_t i = 0; i < sizeof (*srf) / sizeof (*p); i++) {
		a += p[i];
		b += a;
		c += b;
		d += c;
	}
	srf->srf_cksum[0] = a;
	srf->srf_cksum[1] = b;
	srf->srf_cksum[2] = c;
	srf->srf_cksum[3] = d;
}

/*
 * Returns the error of the kernel.  "acked" is the number of an
 * acknowledgement, if there was one.
 */
static int
apply(const char *volume, const syncrepl_frame_t *srf, size_t size,
    uint64_t *acked)
{
	nvlist_t *args = fnvlist_alloc(), *out = NULL;
	syncrepl_frame_t ack;
	int in[2], back[2], error;

	if (pipe(in) != 0 || pipe(back) != 0) {
		perror("pipe");
		exit(2);
	}
	if (write(in[1], srf, size) != size) {
		perror("write");
		exit(2);
	}
	(void) close(in[1]);

	fnvlist_add_string(args, SYNCREPL_CMD, SYNCREPL_CMD_TARGET);
	fnvlist_add_int32(args, SYNCREPL_ARG_FD, in[0]);
	fnvlist_add_int32(args, SYNCREPL_ARG_ACKFD, back[1]);
	error = lzc_syncrepl(volume, args, &out);
	fnvlist_free(args);
	nvlist_free(out);

	(void) close(in[0]);
	(void) close(back[1]);
	*acked = 0;
	if (read(back[0], &ack, sizeof (ack)) == sizeof (ack))
		*acked = ack.srf_seq;
	(void) close(back[0]);
	return (error);
}

static int
expect(const char *what, int error, int expected)
{
	int bad = (error != expected);

	(void) printf("%s: %s%s\n", what, strerror(error), bad ? " WRONG" : "");
	return (bad);
}

int
main(int argc, char **argv)
{
	syncrepl_frame_t srf = { 0 };
	uint64_t acked;
	int error, failed = 0;

	if (argc < 2) {
		(void) fprintf(stderr, "usage: syncrepl_frame volume "
		    "[random frames]\n");
		return (2);
	}
	if (libzfs_core_init() != 0) {
		perror("libzfs_core_init");
		return (2);
	}

	for (size_t i = 0; i < sizeof (tests) / sizeof (tests[0]); i++) {
		const frame_test_t *ft = &tests[i];

		srf.srf_magic = SYNCREPL_FRAME_MAGIC;
		srf.srf_type = ft->ft_type;
		srf.srf_arg = ft->ft_arg;
		srf.srf_seq = 1000 + i;
		srf.srf_offset = ft->ft_offset;
		srf.srf_length = ft->ft_length;
		seal(&srf);
		error = apply(argv[1], &srf, sizeof (srf), &acked);
		failed += expect(ft->ft_what, error, ft->ft_error);
		if (acked != (ft->ft_error == 0 ? srf.srf_seq : 0)) {
			(void) printf("%s: acknowledged %llu\n", ft->ft_what,
			    (unsigned long long)acked);
			failed++;
		}
	}

	memset(&srf, 0, sizeof (srf));
	srf.srf_magic = SYNCREPL_FRAME_MAGIC;
	srf.srf_type = SYNCREPL_FRAME_FLUSH;
	seal(&srf);
	failed += expect("cut off",
	    apply(argv[1], &srf, sizeof (srf) / 2, &acked), EPIPE);
	srf.srf_seq = 1;
	failed += expect("wrong checksum",
	    apply(argv[1], &srf, sizeof (srf), &acked), ECKSUM);
	srf.srf_magic++;
	seal(&srf);
	failed += expect("wrong magic",
	    apply(argv[1], &srf, sizeof (srf), &acked), EPROTO);

	srand(getpid());
	for (int i = argc > 2 ? atoi(argv[2]) : 0; i > 0; i--) {
		uint8_t *p = (uint8_t *)&srf;

		srf.srf_magic = SYNCREPL_FRAME_MAGIC;
		for (size_t j = offsetof(syncrepl_frame_t, srf_type);
		    j < sizeof (srf); j++)
			p[j] = rand() % 2 ? 0 : rand();
		srf.srf_type = rand() % (SYNCREPL_NUM_FRAMES + 1);
		seal(&srf);
		(void) apply(argv[1], &srf, sizeof (srf), &acked);
	}

	(void) printf("%d wrong\n", failed);
	libzfs_core_fini();
	return (failed != 0);
}
