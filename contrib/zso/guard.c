/*
 * What if the origin server is killed?  The kernel would take back all of its
 * delegations at once and let writers go on, but the caches may use what they
 * have until their sessions run out.  So a second process shares the table of
 * descriptors.  It does nothing until the server is gone, and then keeps the
 * delegations for as long as a session can last.
 *
 * It also keeps the lock on the directory, and a new server waits for that.
 */
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "zsod.h"

static volatile int *clean;	/* shared by the two processes */

/* Tell the caches, and let a new server have the port. */
static void
close_sockets(void)
{
	const struct dirent *de;
	struct stat st;
	DIR *dp;
	int fd;

	if ((dp = opendir("/proc/self/fd")) == NULL)
		return;
	while ((de = readdir(dp)) != NULL) {
		fd = atoi(de->d_name);
		if (fd == dirfd(dp) || fstat(fd, &st) != 0 ||
		    !S_ISSOCK(st.st_mode))
			continue;
		(void)shutdown(fd, SHUT_RDWR);
		(void)close(fd);
	}
	(void)closedir(dp);
}

static void
guard(int pidfd)
{
	struct pollfd pfd = { .fd = pidfd, .events = POLLIN };
	int64_t end;
	sigset_t set;

	(void)prctl(PR_SET_NAME, "zsod-guard");
	/* The server is the one to stop. */
	(void)sigfillset(&set);
	(void)sigprocmask(SIG_BLOCK, &set, NULL);
	while (poll(&pfd, 1, -1) != 1)
		if (errno != EINTR)
			_exit(1);
	if (*clean)
		_exit(0);
	end = now_ms() + lease_ms + ZSO_MARGIN_MS;
	close_sockets();
	while (now_ms() < end)
		(void)usleep(50000);
	_exit(0);
}

/* Called while there is one thread, and no connection. */
void
guard_start(void)
{
	int pidfd;
	long pid;

#ifdef ZSO_TEST_HOOKS
	const char *hook = getenv("ZSO_BREAK");

	if (hook != NULL && strcmp(hook, "noguard") == 0) {
		clean = xcalloc(1, sizeof(*clean));
		return;
	}
#endif

	clean = mmap(NULL, sizeof(*clean), PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (clean == MAP_FAILED)
		err(1, "mmap");
	if ((pidfd = (int)syscall(SYS_pidfd_open, getpid(), 0)) == -1)
		err(1, "pidfd_open");
	/* fork(), except that the descriptors are shared. */
	pid = syscall(SYS_clone, CLONE_FILES | SIGCHLD, NULL, NULL, NULL, 0);
	if (pid == -1)
		err(1, "clone");
	if (pid == 0)
		guard(pidfd);
}

/* All delegations were given back in order. */
void
guard_end(void)
{

	*clean = 1;
}
