// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://www.illumos.org/license/CDDL.
 */

/*
 * Copyright (c) 2026, Showta Ishizaki
 */

#ifndef _ZMOVE_H
#define	_ZMOVE_H

#include <sys/types.h>
#include <stdarg.h>
#include <stdint.h>

#ifdef	__cplusplus
extern "C" {
#endif

/* What run() returns when there is no exit status. */
#define	RUN_FAILED	(-1)	/* could not be started or was killed */
#define	RUN_TIMEOUT	(-2)
#define	RUN_INTERRUPTED	(-3)

/* ssh exits with this if the command may or may not have been run. */
#define	RUN_RSH_ERROR	255

typedef struct cmd {
	int cmd_argc;
	int cmd_size;
	char **cmd_argv;
} cmd_t;

/* A signal asked to stop; only looked at where that is safe. */
extern volatile sig_atomic_t zmove_interrupted;
/* Commands are run to their end, even if interrupted. */
extern boolean_t zmove_uninterruptible;
extern int zmove_verbose;

extern void *xmalloc(size_t);
extern char *xstrdup(const char *);
extern char *xasprintf(const char *, ...)
    __attribute__((format(printf, 1, 2)));

extern uint64_t now_ms(void);

extern cmd_t *cmd_new(const char *, ...) __attribute__((sentinel));
extern void cmd_add(cmd_t *, const char *);
extern void cmd_free(cmd_t *);
extern cmd_t *cmd_remote(const char *, cmd_t *);

extern int cmd_run(cmd_t *, uint64_t, char **);
extern int cmd_pipe(cmd_t *, cmd_t *, uint64_t);

#ifdef	__cplusplus
}
#endif

#endif	/* _ZMOVE_H */
