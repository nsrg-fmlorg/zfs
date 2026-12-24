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

/*
 * Running commands here and on the other machine.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include <libzfs.h>
#include "zmove.h"

/* How often to look whether a command has finished, in milliseconds. */
#define	RUN_POLL_MS	5

/* No command that zmove reads the output of has more to say. */
#define	RUN_MAX_OUTPUT	(64 * 1024 * 1024)

volatile sig_atomic_t zmove_interrupted;
boolean_t zmove_uninterruptible = B_FALSE;
int zmove_verbose;

static __attribute__((noreturn)) void
nomem(void)
{
	(void) fprintf(stderr, "zmove: out of memory\n");
	exit(1);
}

void *
xmalloc(size_t size)
{
	void *p = calloc(1, size);

	if (p == NULL)
		nomem();
	return (p);
}

char *
xstrdup(const char *s)
{
	char *p = strdup(s);

	if (p == NULL)
		nomem();
	return (p);
}

char *
xasprintf(const char *fmt, ...)
{
	va_list ap;
	char *s;

	va_start(ap, fmt);
	if (vasprintf(&s, fmt, ap) == -1)
		nomem();
	va_end(ap);
	return (s);
}

uint64_t
now_ms(void)
{
	struct timespec ts;

	(void) clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void
cmd_add(cmd_t *cmd, const char *arg)
{
	if (cmd->cmd_argc + 1 >= cmd->cmd_size) {
		cmd->cmd_size += 32;
		cmd->cmd_argv = realloc(cmd->cmd_argv,
		    cmd->cmd_size * sizeof (char *));
		if (cmd->cmd_argv == NULL)
			nomem();
	}
	cmd->cmd_argv[cmd->cmd_argc++] = xstrdup(arg);
	cmd->cmd_argv[cmd->cmd_argc] = NULL;
}

cmd_t *
cmd_new(const char *arg, ...)
{
	cmd_t *cmd = xmalloc(sizeof (cmd_t));
	va_list ap;

	va_start(ap, arg);
	for (; arg != NULL; arg = va_arg(ap, const char *))
		cmd_add(cmd, arg);
	va_end(ap);
	return (cmd);
}

void
cmd_free(cmd_t *cmd)
{
	for (int i = 0; i < cmd->cmd_argc; i++)
		free(cmd->cmd_argv[i]);
	free(cmd->cmd_argv);
	free(cmd);
}

/*
 * Quote for a shell: everything between single quotes stands for itself.
 */
static char *
shell_quote(const char *arg)
{
	char *quoted = xmalloc(strlen(arg) * 4 + 3);
	char *q = quoted;

	*q++ = '\'';
	for (; *arg != '\0'; arg++) {
		if (*arg == '\'') {
			(void) memcpy(q, "'\\''", 4);
			q += 4;
		} else {
			*q++ = *arg;
		}
	}
	*q++ = '\'';
	*q = '\0';
	return (quoted);
}

/*
 * Turn a command into one to be run by way of rsh, a command such as
 * "ssh root@host" which takes a line for the shell as its last argument.
 * Frees cmd.  Without rsh it stays the way it is.
 */
cmd_t *
cmd_remote(const char *rsh, cmd_t *cmd)
{
	cmd_t *remote;
	char *line, *words, *last;

	if (rsh == NULL)
		return (cmd);

	remote = xmalloc(sizeof (cmd_t));
	words = xstrdup(rsh);
	for (char *w = strtok_r(words, " \t", &last); w != NULL;
	    w = strtok_r(NULL, " \t", &last))
		cmd_add(remote, w);
	free(words);

	line = xstrdup("exec");
	for (int i = 0; i < cmd->cmd_argc; i++) {
		char *quoted = shell_quote(cmd->cmd_argv[i]);
		char *longer = xasprintf("%s %s", line, quoted);

		free(quoted);
		free(line);
		line = longer;
	}
	cmd_add(remote, line);
	free(line);
	cmd_free(cmd);
	return (remote);
}

static pid_t
cmd_start(cmd_t *cmd, int in, int out)
{
	pid_t parent = getpid();
	pid_t pid;

	if (zmove_verbose > 1) {
		(void) fprintf(stderr, "+");
		for (int i = 0; i < cmd->cmd_argc; i++)
			(void) fprintf(stderr, " %s", cmd->cmd_argv[i]);
		(void) fprintf(stderr, "\n");
	}

	pid = fork();
	if (pid != 0)
		return (pid);

	/*
	 * A process group of its own: ^C is for zmove to act upon, and all
	 * there is to a command can be killed at once.
	 */
	(void) setpgid(0, 0);
#ifdef __linux__
	(void) prctl(PR_SET_PDEATHSIG, SIGKILL);
	if (getppid() != parent)
		_exit(126);
#else
	(void) parent;
#endif
	(void) signal(SIGINT, SIG_DFL);
	(void) signal(SIGTERM, SIG_DFL);
	(void) signal(SIGHUP, SIG_DFL);
	(void) signal(SIGPIPE, SIG_DFL);

	if (in == -1)
		in = open("/dev/null", O_RDONLY);
	if (in != STDIN_FILENO)
		(void) dup2(in, STDIN_FILENO);
	if (out == -1)
		out = STDERR_FILENO;
	(void) dup2(out, STDOUT_FILENO);

	(void) execvp(cmd->cmd_argv[0], cmd->cmd_argv);
	(void) fprintf(stderr, "zmove: %s: %s\n", cmd->cmd_argv[0],
	    strerror(errno));
	_exit(127);
}

/*
 * Append what there is to read to *bufp.  Returns B_FALSE at the end.
 */
static boolean_t
read_output(int fd, char **bufp, size_t *lenp)
{
	char chunk[8192];
	ssize_t n;

	while ((n = read(fd, chunk, sizeof (chunk))) > 0) {
		if (*lenp + n > RUN_MAX_OUTPUT)
			return (B_FALSE);
		*bufp = realloc(*bufp, *lenp + n + 1);
		if (*bufp == NULL)
			nomem();
		(void) memcpy(*bufp + *lenp, chunk, n);
		*lenp += n;
		(*bufp)[*lenp] = '\0';
	}
	return (n == -1 && (errno == EAGAIN || errno == EINTR));
}

/*
 * Wait for npids processes until the time is deadline, 0 for no limit.  The
 * status is that of the last one to fail.
 */
static int
cmd_wait(pid_t *pids, int npids, uint64_t deadline, int fd, char **bufp)
{
	int left = npids;
	int result = 0;
	boolean_t killed = B_FALSE;
	size_t len = 0;

	while (left > 0) {
		boolean_t progress = B_FALSE;

		if (fd != -1)
			(void) read_output(fd, bufp, &len);

		for (int i = 0; i < npids; i++) {
			int status;

			if (pids[i] <= 0 ||
			    waitpid(pids[i], &status, WNOHANG) != pids[i])
				continue;
			pids[i] = 0;
			left--;
			progress = B_TRUE;
			if (killed)
				continue;
			if (!WIFEXITED(status))
				result = RUN_FAILED;
			else if (WEXITSTATUS(status) != 0)
				result = WEXITSTATUS(status);
		}
		if (left == 0 || progress)
			continue;

		if (!killed && zmove_interrupted && !zmove_uninterruptible)
			result = RUN_INTERRUPTED;
		else if (!killed && deadline != 0 && now_ms() >= deadline)
			result = RUN_TIMEOUT;
		else {
			struct pollfd pfd = { .fd = fd, .events = POLLIN };

			(void) poll(&pfd, 1, RUN_POLL_MS);
			continue;
		}

		killed = B_TRUE;
		for (int i = 0; i < npids; i++) {
			if (pids[i] > 0) {
				(void) kill(-pids[i], SIGKILL);
				(void) kill(pids[i], SIGKILL);
			}
		}
	}
	if (fd != -1)
		(void) read_output(fd, bufp, &len);
	return (result);
}

/*
 * Run a command, and free it.  Its output goes to *outp, for the caller to
 * free, or to stderr.
 */
int
cmd_run(cmd_t *cmd, uint64_t deadline, char **outp)
{
	int fds[2] = { -1, -1 };
	pid_t pid;
	int error;

	if (outp != NULL) {
		*outp = xstrdup("");
		if (pipe(fds) == -1) {
			cmd_free(cmd);
			return (RUN_FAILED);
		}
		(void) fcntl(fds[0], F_SETFD, FD_CLOEXEC);
		(void) fcntl(fds[1], F_SETFD, FD_CLOEXEC);
		(void) fcntl(fds[0], F_SETFL, O_NONBLOCK);
	}

	pid = cmd_start(cmd, -1, fds[1]);
	if (fds[1] != -1)
		(void) close(fds[1]);
	if (pid == -1)
		error = RUN_FAILED;
	else
		error = cmd_wait(&pid, 1, deadline, fds[0], outp);
	if (fds[0] != -1)
		(void) close(fds[0]);
	cmd_free(cmd);
	return (error);
}

/*
 * Run "from | to", and free both.
 */
int
cmd_pipe(cmd_t *from, cmd_t *to, uint64_t deadline)
{
	int fds[2];
	pid_t pids[2];
	int error;

	if (pipe(fds) == -1) {
		cmd_free(from);
		cmd_free(to);
		return (RUN_FAILED);
	}
	(void) fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	(void) fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	pids[0] = cmd_start(from, -1, fds[1]);
	pids[1] = cmd_start(to, fds[0], -1);
	(void) close(fds[0]);
	(void) close(fds[1]);
	if (pids[0] == -1 || pids[1] == -1) {
		for (int i = 0; i < 2; i++) {
			if (pids[i] > 0) {
				(void) kill(-pids[i], SIGKILL);
				(void) waitpid(pids[i], NULL, 0);
			}
		}
		error = RUN_FAILED;
	} else {
		error = cmd_wait(pids, 2, deadline, -1, NULL);
	}
	cmd_free(from);
	cmd_free(to);
	return (error);
}
