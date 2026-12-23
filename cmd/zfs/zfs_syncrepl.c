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
 * zfs syncrepl: synchronous replication of a volume.
 *
 * "connect" runs on the primary and starts a command that runs "serve" on the
 * secondary, normally through ssh, which takes care of authentication and
 * encryption.  The two talk over stdin and stdout of that command:
 *
 *	connect					serve
 *	HELLO, state of the primary	->
 *					<-	HELLO, state and snapshots
 *	zero or more of
 *	   BEGIN, DATA..., END		->	(a zfs send stream)
 *					<-	RESULT
 *	GO				->
 *	frames from the kernel		->
 *					<-	acknowledgements from the kernel
 *
 * The kernel checks everything that decides who may write, and all that comes
 * after GO.  See module/zfs/zfs_syncrepl.c.
 */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libintl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/types.h>
#include <arpa/inet.h>

#include <libnvpair.h>
#include <libzfs.h>
#include <libzfs_core.h>
#include <sys/zfs_syncrepl.h>

#include "zfs_util.h"
#include "zfs_syncreplutil.h"

#define	MSG_MAGIC	0x7a737231U	/* zsr1 */
#define	MSG_MAX		(1024 * 1024)
#define	SNAP_PREFIX	"syncrepl-"
#define	SNAP_HOLD	"syncrepl"
#define	BUSY_RETRIES	100		/* of 100 ms each */

typedef enum msg_type {
	MSG_HELLO = 1,
	MSG_BEGIN,
	MSG_DATA,
	MSG_END,
	MSG_RESULT,
	MSG_GO
} msg_type_t;

/* In network byte order on the wire. */
typedef struct msg_header {
	uint32_t	mh_magic;
	uint32_t	mh_type;
	uint32_t	mh_length;
} msg_header_t;

typedef struct channel {
	int	ch_in;
	int	ch_out;
} channel_t;

static void __attribute__((format(printf, 1, 2), noreturn))
die(const char *fmt, ...)
{
	va_list ap;

	(void) fprintf(stderr, "zfs syncrepl: ");
	va_start(ap, fmt);
	(void) vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void) fprintf(stderr, "\n");
	exit(1);
}

static void __attribute__((format(printf, 1, 2)))
note(const char *fmt, ...)
{
	va_list ap;

	(void) fprintf(stderr, "zfs syncrepl: ");
	va_start(ap, fmt);
	(void) vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void) fprintf(stderr, "\n");
}

/*
 * ==========================================================================
 * Talking to the other side
 * ==========================================================================
 */

static int
write_all(int fd, const void *buf, size_t size)
{
	const char *p = buf;

	while (size > 0) {
		ssize_t n = write(fd, p, size);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return (n < 0 ? errno : EIO);
		p += n;
		size -= n;
	}
	return (0);
}

/* Returns ENOTCONN at the end of the file. */
static int
read_all(int fd, void *buf, size_t size)
{
	char *p = buf;

	while (size > 0) {
		ssize_t n = read(fd, p, size);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return (n < 0 ? errno : ENOTCONN);
		p += n;
		size -= n;
	}
	return (0);
}

static void
send_msg(channel_t *ch, msg_type_t type, const void *buf, size_t size)
{
	msg_header_t mh = {
		.mh_magic = htonl(MSG_MAGIC),
		.mh_type = htonl(type),
		.mh_length = htonl(size),
	};
	int error = write_all(ch->ch_out, &mh, sizeof (mh));

	if (error == 0 && size > 0)
		error = write_all(ch->ch_out, buf, size);
	if (error != 0)
		die("lost the peer: %s", strerror(error));
}

static void
send_nvl(channel_t *ch, msg_type_t type, nvlist_t *nvl)
{
	char *buf = NULL;
	size_t size = 0;

	if (nvlist_pack(nvl, &buf, &size, NV_ENCODE_XDR, 0) != 0)
		nomem();
	if (size > MSG_MAX)
		die("message is too large, are there too many snapshots?");
	send_msg(ch, type, buf, size);
	free(buf);
}

/*
 * Receive a message into "buf", which has room for MSG_MAX bytes.  Everything
 * the peer says before GO passes the checks here.
 */
static msg_type_t
recv_msg(channel_t *ch, void *buf, size_t *size)
{
	msg_header_t mh;
	int error = read_all(ch->ch_in, &mh, sizeof (mh));

	if (error == 0) {
		*size = ntohl(mh.mh_length);
		if (ntohl(mh.mh_magic) != MSG_MAGIC || *size > MSG_MAX)
			die("this is not a peer that I can talk to");
		error = read_all(ch->ch_in, buf, *size);
	}
	if (error != 0)
		die("lost the peer: %s", strerror(error));
	return (ntohl(mh.mh_type));
}

static nvlist_t *
recv_nvl(channel_t *ch, msg_type_t type)
{
	char *buf = safe_malloc(MSG_MAX);
	nvlist_t *nvl = NULL;
	size_t size;

	if (recv_msg(ch, buf, &size) != type ||
	    nvlist_unpack(buf, size, &nvl, 0) != 0)
		die("the peer sent something unexpected");
	free(buf);
	return (nvl);
}

/*
 * Copy from one descriptor to another until the first ends, then close both.
 */
typedef struct pump {
	int	p_in;
	int	p_out;
} pump_t;

static void *
pump_thread(void *arg)
{
	pump_t *p = arg;
	size_t size = 256 * 1024;
	char *buf = safe_malloc(size);
	ssize_t n;

	while ((n = read(p->p_in, buf, size)) != 0) {
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 || write_all(p->p_out, buf, n) != 0)
			break;
	}
	(void) close(p->p_in);
	(void) close(p->p_out);
	free(buf);
	free(p);
	return (NULL);
}

static pthread_t
start_thread(void *(*func)(void *), void *arg)
{
	pthread_t tid;
	int error = pthread_create(&tid, NULL, func, arg);

	if (error != 0)
		die("cannot create a thread: %s", strerror(error));
	return (tid);
}

static pthread_t
start_pump(int in, int out)
{
	pump_t *p = safe_malloc(sizeof (*p));

	p->p_in = in;
	p->p_out = out;
	return (start_thread(pump_thread, p));
}

static void
make_pipe(int fds[2])
{
	if (pipe(fds) != 0 || fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 ||
	    fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0)
		die("cannot create a pipe: %s", strerror(errno));
}

/*
 * ==========================================================================
 * The kernel
 * ==========================================================================
 */

static int
kernel_call(const char *volume, const char *cmd, nvlist_t *args,
    nvlist_t **out)
{
	nvlist_t *nvl = args != NULL ? args : fnvlist_alloc();
	nvlist_t *result = NULL;
	int error;

	fnvlist_add_string(nvl, SYNCREPL_CMD, cmd);
	error = lzc_syncrepl(volume, nvl, &result);
	fnvlist_free(nvl);
	if (error == 0 && out != NULL)
		*out = result;
	else
		nvlist_free(result);
	return (error);
}

/*
 * udev opens a volume for a moment each time that something happens to it.
 */
static int
kernel_call_retry(const char *volume, const char *cmd, const nvlist_t *args)
{
	int error = 0;

	for (int i = 0; i < BUSY_RETRIES; i++) {
		error = kernel_call(volume, cmd,
		    args != NULL ? fnvlist_dup(args) : NULL, NULL);
		if (error != EBUSY)
			break;
		(void) usleep(100000);
	}
	return (error);
}

static int
get_state(const char *volume, syncrepl_phys_t *srp, nvlist_t **out)
{
	nvlist_t *nvl;
	uint64_t *words;
	uint_t n;
	int error = kernel_call(volume, SYNCREPL_CMD_GET, NULL, &nvl);

	if (error != 0)
		return (error);
	if (nvlist_lookup_uint64_array(nvl, SYNCREPL_OUT_CONFIG, &words,
	    &n) != 0 || n != SYNCREPL_PHYS_WORDS) {
		nvlist_free(nvl);
		return (EPROTO);
	}
	memcpy(srp, words, sizeof (*srp));
	if (out != NULL)
		*out = nvl;
	else
		nvlist_free(nvl);
	return (0);
}

static const char *
explain(int error)
{
	switch (error) {
	case ENOENT:
		return ("the volume is not replicated");
	case ENOTSUP:
		return ("only volumes that are not encrypted, in a pool with "
		    "feature@syncrepl enabled, can be replicated");
	case EBUSY:
		return ("the volume is in use, or still connected");
	case EROFS:
		return ("the volume is not a primary");
	case EEXIST:
		return ("the volume has the wrong role for this");
	case ENOTCONN:
		return ("the peer is not connected and in sync");
	case ESTALE:
		return ("the volume was written to after the two sides parted; "
		    "to throw these writes away, run "
		    "'zfs syncrepl demote -f' on it");
	case EAGAIN:
		return ("the intent log has yet to be replayed, "
		    "open the volume once");
	default:
		return (strerror(error));
	}
}

/*
 * ==========================================================================
 * Snapshots that both sides have
 * ==========================================================================
 */

typedef struct snap_list {
	nvlist_t	*sl_guids;	/* name after the '@' -> guid */
	char		sl_newest[ZFS_MAX_DATASET_NAME_LEN];
	uint64_t	sl_newest_guid;
	nvlist_t	*sl_filter;	/* only what the peer has too */
} snap_list_t;

static boolean_t
has_guid(nvlist_t *guids, uint64_t guid)
{
	for (nvpair_t *nvp = nvlist_next_nvpair(guids, NULL); nvp != NULL;
	    nvp = nvlist_next_nvpair(guids, nvp)) {
		uint64_t val;

		if (nvpair_value_uint64(nvp, &val) == 0 && val == guid)
			return (B_TRUE);
	}
	return (B_FALSE);
}

static int
add_snap(zfs_handle_t *zhp, void *arg)
{
	snap_list_t *sl = arg;
	const char *name = strchr(zfs_get_name(zhp), '@') + 1;
	uint64_t guid = zfs_prop_get_int(zhp, ZFS_PROP_GUID);

	if (sl->sl_filter == NULL || has_guid(sl->sl_filter, guid)) {
		fnvlist_add_uint64(sl->sl_guids, name, guid);
		/* They come in the order of creation. */
		(void) strlcpy(sl->sl_newest, name, sizeof (sl->sl_newest));
		sl->sl_newest_guid = guid;
	}
	zfs_close(zhp);
	return (0);
}

static void
list_snaps(const char *volume, nvlist_t *filter, snap_list_t *sl)
{
	zfs_handle_t *zhp = zfs_open(g_zfs, volume, ZFS_TYPE_VOLUME);

	if (zhp == NULL)
		exit(1);
	memset(sl, 0, sizeof (*sl));
	sl->sl_guids = fnvlist_alloc();
	sl->sl_filter = filter;
	if (zfs_iter_snapshots_sorted(zhp, add_snap, sl, 0, 0) != 0)
		die("cannot list the snapshots of %s", volume);
	zfs_close(zhp);
}

/*
 * The last snapshot that both sides have is held, since without it a volume
 * has to be sent in full again.
 */
static void
hold_snap(const char *volume, const char *snap)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];
	nvlist_t *holds = fnvlist_alloc(), *errors = NULL;

	(void) snprintf(name, sizeof (name), "%s@%s", volume, snap);
	fnvlist_add_string(holds, name, SNAP_HOLD);
	int error = lzc_hold(holds, -1, &errors);
	if (error != 0 && error != EEXIST)
		note("cannot hold %s: %s", name, strerror(error));
	fnvlist_free(holds);
	nvlist_free(errors);
}

static void
destroy_snap(const char *volume, const char *snap)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];
	nvlist_t *rele = fnvlist_alloc(), *tags = fnvlist_alloc();
	nvlist_t *snaps = fnvlist_alloc(), *errors = NULL;

	(void) snprintf(name, sizeof (name), "%s@%s", volume, snap);
	fnvlist_add_boolean(tags, SNAP_HOLD);
	fnvlist_add_nvlist(rele, name, tags);
	(void) lzc_release(rele, &errors);
	nvlist_free(errors);
	errors = NULL;
	fnvlist_add_boolean(snaps, name);
	int error = lzc_destroy_snaps(snaps, B_FALSE, &errors);
	if (error != 0)
		note("cannot destroy %s: %s", name, strerror(error));
	nvlist_free(errors);
	fnvlist_free(snaps);
	fnvlist_free(tags);
	fnvlist_free(rele);
}

/*
 * Destroy the snapshots of earlier connections: all but "keep", or if "newer"
 * is set only those that were taken after it.
 */
static void
destroy_old_snaps(const char *volume, const char *keep, boolean_t newer)
{
	boolean_t found = !newer;
	snap_list_t sl;

	list_snaps(volume, NULL, &sl);
	for (nvpair_t *nvp = nvlist_next_nvpair(sl.sl_guids, NULL);
	    nvp != NULL; nvp = nvlist_next_nvpair(sl.sl_guids, nvp)) {
		const char *name = nvpair_name(nvp);

		if (strcmp(name, keep) == 0)
			found = B_TRUE;
		else if (found && strncmp(name, SNAP_PREFIX,
		    strlen(SNAP_PREFIX)) == 0)
			destroy_snap(volume, name);
	}
	fnvlist_free(sl.sl_guids);
}

static void
take_snap(const char *volume, char *snap, size_t size)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];
	nvlist_t *snaps = fnvlist_alloc(), *errors = NULL;
	struct timespec now;

	(void) clock_gettime(CLOCK_REALTIME, &now);
	(void) snprintf(snap, size, SNAP_PREFIX "%lld-%09ld",
	    (longlong_t)now.tv_sec, now.tv_nsec);
	if (snprintf(name, sizeof (name), "%s@%s", volume, snap) >=
	    sizeof (name))
		die("the name of the volume is too long");
	fnvlist_add_boolean(snaps, name);
	int error = lzc_snapshot(snaps, NULL, &errors);
	if (error != 0)
		die("cannot take %s: %s", name, strerror(error));
	fnvlist_free(snaps);
	nvlist_free(errors);
	hold_snap(volume, snap);
}

/*
 * ==========================================================================
 * connect
 * ==========================================================================
 */

typedef struct send_arg {
	char	sa_snap[ZFS_MAX_DATASET_NAME_LEN];
	char	sa_from[ZFS_MAX_DATASET_NAME_LEN];
	int	sa_fd;
	int	sa_error;
} send_arg_t;

static void *
send_thread(void *arg)
{
	send_arg_t *sa = arg;

	sa->sa_error = lzc_send(sa->sa_snap,
	    sa->sa_from[0] != '\0' ? sa->sa_from : NULL, sa->sa_fd,
	    LZC_SEND_FLAG_LARGE_BLOCK | LZC_SEND_FLAG_COMPRESS);
	(void) close(sa->sa_fd);
	return (NULL);
}

/*
 * Take a snapshot, and send the changes since "base", or everything if that
 * is empty.  The snapshot is the new base.
 */
static void
send_changes(channel_t *ch, const char *volume, char *base, size_t size)
{
	char snap[ZFS_MAX_DATASET_NAME_LEN];
	send_arg_t sa = { 0 };
	int fds[2];

	take_snap(volume, snap, sizeof (snap));
	make_pipe(fds);
	(void) snprintf(sa.sa_snap, sizeof (sa.sa_snap), "%s@%s", volume,
	    snap);
	if (base[0] != '\0') {
		(void) snprintf(sa.sa_from, sizeof (sa.sa_from), "%s@%s",
		    volume, base);
	}
	sa.sa_fd = fds[1];

	nvlist_t *nvl = fnvlist_alloc();
	fnvlist_add_string(nvl, "snapshot", snap);
	if (base[0] != '\0')
		fnvlist_add_string(nvl, "from", base);
	send_nvl(ch, MSG_BEGIN, nvl);
	fnvlist_free(nvl);

	pthread_t tid = start_thread(send_thread, &sa);
	char *buf = safe_malloc(MSG_MAX);
	ssize_t n;
	while ((n = read(fds[0], buf, MSG_MAX)) != 0) {
		if (n < 0 && errno != EINTR)
			die("cannot read the stream: %s", strerror(errno));
		if (n > 0)
			send_msg(ch, MSG_DATA, buf, n);
	}
	free(buf);
	(void) close(fds[0]);
	(void) pthread_join(tid, NULL);
	if (sa.sa_error != 0)
		die("cannot send %s: %s", sa.sa_snap, strerror(sa.sa_error));
	send_msg(ch, MSG_END, NULL, 0);

	nvl = recv_nvl(ch, MSG_RESULT);
	const char *text;
	if (nvlist_lookup_string(nvl, "error", &text) == 0)
		die("the peer cannot receive %s: %s", snap, text);
	fnvlist_free(nvl);
	(void) strlcpy(base, snap, size);
}

typedef struct source {
	const char	*s_volume;
	int		s_fd;		/* of the ioctl */
	int		s_error;
	boolean_t	s_done;
	pthread_mutex_t	s_lock;
	pthread_cond_t	s_cv;
} source_t;

static void *
source_thread(void *arg)
{
	source_t *s = arg;
	nvlist_t *nvl = fnvlist_alloc();

	fnvlist_add_int32(nvl, SYNCREPL_ARG_FD, s->s_fd);
	int error = kernel_call(s->s_volume, SYNCREPL_CMD_SOURCE, nvl, NULL);

	(void) pthread_mutex_lock(&s->s_lock);
	s->s_error = error;
	s->s_done = B_TRUE;
	(void) pthread_cond_signal(&s->s_cv);
	(void) pthread_mutex_unlock(&s->s_lock);
	(void) close(s->s_fd);
	return (NULL);
}

typedef struct acks {
	const char	*a_volume;
	int		a_fd;
} acks_t;

static void *
acks_thread(void *arg)
{
	acks_t *a = arg;
	nvlist_t *nvl = fnvlist_alloc();

	fnvlist_add_int32(nvl, SYNCREPL_ARG_FD, a->a_fd);
	(void) kernel_call(a->a_volume, SYNCREPL_CMD_ACKS, nvl, NULL);
	(void) close(a->a_fd);
	return (NULL);
}

static void
start_command(const char *command, channel_t *ch)
{
	int in[2], out[2];

	make_pipe(in);
	make_pipe(out);
	switch (fork()) {
	case -1:
		die("cannot fork: %s", strerror(errno));
	case 0:
		if (dup2(out[0], STDIN_FILENO) < 0 ||
		    dup2(in[1], STDOUT_FILENO) < 0)
			_exit(127);
		(void) signal(SIGPIPE, SIG_DFL);
		(void) execl("/bin/sh", "sh", "-c", command, (char *)NULL);
		_exit(127);
	}
	(void) close(out[0]);
	(void) close(in[1]);
	ch->ch_in = in[0];
	ch->ch_out = out[1];
}

/*
 * Tell the peer who we are, and find the last snapshot that both have.
 */
static void
connect_hello(channel_t *ch, const char *volume, syncrepl_phys_t *srp,
    char *base, size_t size)
{
	nvlist_t *nvl = fnvlist_alloc(), *guids;
	const char *text;
	snap_list_t sl;

	fnvlist_add_uint64_array(nvl, "state", (uint64_t *)srp,
	    SYNCREPL_PHYS_WORDS);
	send_nvl(ch, MSG_HELLO, nvl);
	fnvlist_free(nvl);

	nvl = recv_nvl(ch, MSG_HELLO);
	if (nvlist_lookup_string(nvl, "error", &text) == 0)
		die("the peer refuses: %s", text);
	base[0] = '\0';
	if (nvlist_lookup_nvlist(nvl, "snapshots", &guids) == 0) {
		list_snaps(volume, guids, &sl);
		if (sl.sl_newest[0] == '\0') {
			die("the two volumes have no snapshot in common; "
			    "destroy the one of the peer to start over");
		}
		(void) strlcpy(base, sl.sl_newest, size);
		fnvlist_free(sl.sl_guids);
	}
	fnvlist_free(nvl);
}

/*
 * Wait until the connection ends.  Returns the exit code.
 */
static int
connect_watch(source_t *s, uint64_t timeout)
{
	boolean_t announced = B_FALSE;

	(void) pthread_mutex_lock(&s->s_lock);
	while (!s->s_done) {
		boolean_t insync = B_FALSE;
		syncrepl_phys_t srp;
		struct timespec ts;
		uint64_t age = 0;
		nvlist_t *nvl;

		(void) clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec++;
		(void) pthread_cond_timedwait(&s->s_cv, &s->s_lock, &ts);
		if (s->s_done)
			break;
		(void) pthread_mutex_unlock(&s->s_lock);

		if (get_state(s->s_volume, &srp, &nvl) == 0) {
			(void) nvlist_lookup_boolean_value(nvl,
			    SYNCREPL_OUT_INSYNC, &insync);
			(void) nvlist_lookup_uint64(nvl, SYNCREPL_OUT_ACK_AGE,
			    &age);
			fnvlist_free(nvl);
		}
		if (insync && !announced) {
			note("%s is in sync", s->s_volume);
			announced = B_TRUE;
		}
		if (age > timeout * MILLISEC) {
			die("the peer has not answered for %llu seconds",
			    (u_longlong_t)age / MILLISEC);
		}
		(void) pthread_mutex_lock(&s->s_lock);
	}
	(void) pthread_mutex_unlock(&s->s_lock);

	if (s->s_error == ESHUTDOWN) {
		note("%s was disconnected on purpose", s->s_volume);
		return (0);
	}
	note("%s lost its peer: %s", s->s_volume, s->s_error == EOVERFLOW ?
	    "too many writes were waiting to be sent" :
	    strerror(s->s_error));
	return (1);
}

static int
do_connect(int argc, char **argv)
{
	char base[ZFS_MAX_DATASET_NAME_LEN];
	const char *command = NULL, *volume;
	uint64_t timeout = 15;
	syncrepl_frame_t ready;
	syncrepl_phys_t srp;
	int c, error, fds[2];
	channel_t ch;

	while ((c = getopt(argc, argv, "e:t:")) != -1) {
		char *end;

		switch (c) {
		case 'e':
			command = optarg;
			break;
		case 't':
			timeout = strtoull(optarg, &end, 10);
			if (*end != '\0' || timeout == 0 || timeout > 86400)
				die("invalid timeout '%s'", optarg);
			break;
		default:
			return (2);
		}
	}
	if (command == NULL || argc - optind != 1)
		return (2);
	volume = argv[optind];

	if ((error = get_state(volume, &srp, NULL)) != 0)
		die("%s: %s", volume, explain(error));
	if (srp.srp_role != SYNCREPL_ROLE_PRIMARY)
		die("%s: %s", volume, explain(EROFS));

	start_command(command, &ch);
	connect_hello(&ch, volume, &srp, base, sizeof (base));

	/*
	 * Writes are queued while the last snapshot is on its way.  Send most
	 * of the changes before that, unless sync writes are blocked now: then
	 * there is not much to queue, and to be done sooner is better.
	 */
	if (base[0] == '\0' || !(srp.srp_flags & SYNCREPL_FLAG_ARMED))
		send_changes(&ch, volume, base, sizeof (base));

	make_pipe(fds);
	source_t s = {
		.s_volume = volume,
		.s_fd = fds[1],
		.s_lock = PTHREAD_MUTEX_INITIALIZER,
		.s_cv = PTHREAD_COND_INITIALIZER,
	};
	(void) start_thread(source_thread, &s);
	if (read_all(fds[0], &ready, sizeof (ready)) != 0) {
		(void) pthread_mutex_lock(&s.s_lock);
		die("cannot replicate %s: %s", volume, explain(s.s_error));
	}

	send_changes(&ch, volume, base, sizeof (base));
	send_msg(&ch, MSG_GO, NULL, 0);
	destroy_old_snaps(volume, base, B_FALSE);

	int ackfds[2];
	make_pipe(ackfds);
	acks_t a = { .a_volume = volume, .a_fd = ackfds[0] };
	(void) start_pump(fds[0], ch.ch_out);

	nvlist_t *nvl = fnvlist_alloc();
	char snapname[ZFS_MAX_DATASET_NAME_LEN];
	(void) snprintf(snapname, sizeof (snapname), "%s@%s", volume, base);
	fnvlist_add_string(nvl, SYNCREPL_ARG_SNAP, snapname);
	error = kernel_call(volume, SYNCREPL_CMD_START, nvl, NULL);
	if (error != 0)
		die("cannot start to replicate %s: %s", volume,
		    explain(error));
	/* Only now, since the kernel takes no acknowledgement before. */
	(void) start_pump(ch.ch_in, ackfds[1]);
	(void) start_thread(acks_thread, &a);

	return (connect_watch(&s, timeout));
}

/*
 * ==========================================================================
 * serve
 * ==========================================================================
 */

static int
join_peer(const char *volume, uint64_t *peer)
{
	nvlist_t *args = fnvlist_alloc();
	int error;

	fnvlist_add_uint64_array(args, SYNCREPL_ARG_PEER, peer,
	    SYNCREPL_PHYS_WORDS);
	error = kernel_call_retry(volume, SYNCREPL_CMD_JOIN, args);
	fnvlist_free(args);
	return (error);
}

typedef struct recv_arg {
	char	ra_snap[ZFS_MAX_DATASET_NAME_LEN];
	int	ra_fd;
	int	ra_error;
} recv_arg_t;

static void *
recv_thread(void *arg)
{
	recv_arg_t *ra = arg;

	ra->ra_error = lzc_receive(ra->ra_snap, NULL, NULL, B_TRUE, B_FALSE,
	    ra->ra_fd);
	(void) close(ra->ra_fd);
	return (NULL);
}

/*
 * Receive the changes up to a snapshot.  The volume keeps what it has until
 * all of them are here.
 */
static void
receive_changes(channel_t *ch, const char *volume, const char *snap,
    char *buf)
{
	recv_arg_t ra = { 0 };
	boolean_t failed = B_FALSE;
	int fds[2];
	size_t size;

	make_pipe(fds);
	if (snprintf(ra.ra_snap, sizeof (ra.ra_snap), "%s@%s", volume,
	    snap) >= sizeof (ra.ra_snap))
		die("the name of the volume is too long");
	ra.ra_fd = fds[0];
	pthread_t tid = start_thread(recv_thread, &ra);

	for (;;) {
		msg_type_t type = recv_msg(ch, buf, &size);

		if (type == MSG_END)
			break;
		if (type != MSG_DATA)
			die("the peer sent something unexpected");
		if (!failed && write_all(fds[1], buf, size) != 0)
			failed = B_TRUE;
	}
	(void) close(fds[1]);
	(void) pthread_join(tid, NULL);
	if (ra.ra_error == 0)
		hold_snap(volume, snap);

	nvlist_t *nvl = fnvlist_alloc();
	if (ra.ra_error != 0)
		fnvlist_add_string(nvl, "error", strerror(ra.ra_error));
	send_nvl(ch, MSG_RESULT, nvl);
	fnvlist_free(nvl);
	if (ra.ra_error != 0)
		die("cannot receive %s: %s", ra.ra_snap,
		    strerror(ra.ra_error));
}

static void
serve_hello(channel_t *ch, const char *volume, uint64_t *peer,
    boolean_t *exists)
{
	nvlist_t *hello = recv_nvl(ch, MSG_HELLO);
	nvlist_t *reply = fnvlist_alloc();
	uint64_t *words;
	int error = 0;
	uint_t n;

	if (nvlist_lookup_uint64_array(hello, "state", &words, &n) != 0 ||
	    n != SYNCREPL_PHYS_WORDS)
		die("the peer has a different version");
	memcpy(peer, words, n * sizeof (uint64_t));
	fnvlist_free(hello);

	*exists = zfs_dataset_exists(g_zfs, volume, ZFS_TYPE_DATASET);
	if (*exists) {
		syncrepl_phys_t srp;

		/* Don't take over a volume that is not meant for this. */
		error = get_state(volume, &srp, NULL);
		if (error == 0)
			error = join_peer(volume, peer);
	}
	if (error != 0) {
		fnvlist_add_string(reply, "error", explain(error));
	} else if (*exists) {
		snap_list_t sl;

		list_snaps(volume, NULL, &sl);
		fnvlist_add_nvlist(reply, "snapshots", sl.sl_guids);
		fnvlist_free(sl.sl_guids);
	}
	send_nvl(ch, MSG_HELLO, reply);
	fnvlist_free(reply);
	if (error != 0)
		die("%s: %s", volume, explain(error));
}

static int
do_serve(int argc, char **argv)
{
	char last[ZFS_MAX_DATASET_NAME_LEN] = "";
	uint64_t peer[SYNCREPL_PHYS_WORDS];
	channel_t ch = { .ch_in = STDIN_FILENO, .ch_out = STDOUT_FILENO };
	const char *volume, *snap, *from;
	boolean_t exists;
	int error, infds[2], outfds[2];
	msg_type_t type;
	size_t size;

	if (argc != 2)
		return (2);
	volume = argv[1];

	serve_hello(&ch, volume, peer, &exists);

	char *buf = safe_malloc(MSG_MAX);
	while ((type = recv_msg(&ch, buf, &size)) != MSG_GO) {
		nvlist_t *nvl;

		if (type != MSG_BEGIN ||
		    nvlist_unpack(buf, size, &nvl, 0) != 0 ||
		    nvlist_lookup_string(nvl, "snapshot", &snap) != 0 ||
		    strncmp(snap, SNAP_PREFIX, strlen(SNAP_PREFIX)) != 0 ||
		    strpbrk(snap, "/@#%") != NULL)
			die("the peer sent something unexpected");
		/*
		 * A receive cannot go back beyond a snapshot that is held.
		 * There are such if this side was the primary before.
		 */
		if (exists && nvlist_lookup_string(nvl, "from", &from) == 0)
			destroy_old_snaps(volume, from, B_TRUE);
		receive_changes(&ch, volume, snap, buf);
		if (!exists) {
			error = join_peer(volume, peer);
			if (error != 0)
				die("%s: %s", volume, explain(error));
			exists = B_TRUE;
		}
		(void) strlcpy(last, snap, sizeof (last));
		fnvlist_free(nvl);
	}
	free(buf);
	if (last[0] == '\0')
		die("the peer sent something unexpected");
	destroy_old_snaps(volume, last, B_FALSE);

	make_pipe(infds);
	make_pipe(outfds);
	(void) start_pump(ch.ch_in, infds[1]);
	pthread_t tid = start_pump(outfds[0], ch.ch_out);

	nvlist_t *args = fnvlist_alloc();
	fnvlist_add_int32(args, SYNCREPL_ARG_FD, infds[0]);
	fnvlist_add_int32(args, SYNCREPL_ARG_ACKFD, outfds[1]);
	error = kernel_call_retry(volume, SYNCREPL_CMD_TARGET, args);
	fnvlist_free(args);
	(void) close(outfds[1]);
	(void) pthread_join(tid, NULL);

	if (error != 0)
		die("%s: %s", volume, explain(error));
	note("%s: the primary closed the connection", volume);
	return (0);
}

/*
 * ==========================================================================
 * Administration
 * ==========================================================================
 */

static int
do_enable(int argc, char **argv)
{
	uint64_t policy = SYNCREPL_POLICY_WAIT;
	int c, error;

	while ((c = getopt(argc, argv, "p:")) != -1) {
		if (c != 'p')
			return (2);
		if (strcmp(optarg, "wait") == 0)
			policy = SYNCREPL_POLICY_WAIT;
		else if (strcmp(optarg, "continue") == 0)
			policy = SYNCREPL_POLICY_CONTINUE;
		else
			die("invalid policy '%s'", optarg);
	}
	if (argc - optind != 1)
		return (2);

	nvlist_t *args = fnvlist_alloc();
	fnvlist_add_uint64(args, SYNCREPL_ARG_POLICY, policy);
	error = kernel_call(argv[optind], SYNCREPL_CMD_ENABLE, args, NULL);
	if (error == EBUSY) {
		die("%s: the policy cannot change while the peer relies on it",
		    argv[optind]);
	}
	if (error != 0)
		die("%s: %s", argv[optind], explain(error));
	return (0);
}

/*
 * What to say when a command needs -f.
 */
static const char *
force_warning(const char *cmd)
{
	if (strcmp(cmd, SYNCREPL_CMD_PROMOTE) == 0) {
		return ("this volume may lack sync writes that the primary "
		    "completed.\nIf the primary is gone for good, or was "
		    "demoted, use -f");
	}
	if (strcmp(cmd, SYNCREPL_CMD_ALONE) == 0) {
		return ("the peer cannot be told that it must not be promoted "
		    "any more.\nMake sure that it was not, and will not be, "
		    "then use -f");
	}
	return ("the peer relies on the state of this volume.\n"
	    "If the replica is to be given up, use -f");
}

static int
do_change(const char *cmd, int argc, char **argv)
{
	boolean_t force = B_FALSE;
	int c, error;

	while ((c = getopt(argc, argv, "f")) != -1) {
		if (c != 'f')
			return (2);
		force = B_TRUE;
	}
	if (argc - optind != 1)
		return (2);

	nvlist_t *args = fnvlist_alloc();
	if (force)
		fnvlist_add_boolean(args, SYNCREPL_ARG_FORCE);
	error = kernel_call_retry(argv[optind], cmd, args);
	fnvlist_free(args);
	if (error == EPERM && !force)
		die("%s: %s", argv[optind], force_warning(cmd));
	if (error != 0)
		die("%s: %s", argv[optind], explain(error));
	return (0);
}

static const char *
describe(const syncrepl_phys_t *srp, nvlist_t *nvl)
{
	boolean_t attached = B_FALSE, insync = B_FALSE;

	if (srp->srp_role == SYNCREPL_ROLE_SECONDARY) {
		if (srp->srp_flags & SYNCREPL_FLAG_PROMOTABLE)
			return ("promotable");
		if (srp->srp_flags & SYNCREPL_FLAG_DISCARD)
			return ("discard");
		if (srp->srp_flags & SYNCREPL_FLAG_STALE)
			return ("stale");
		return ("unknown");
	}
	(void) nvlist_lookup_boolean_value(nvl, SYNCREPL_OUT_ATTACHED,
	    &attached);
	(void) nvlist_lookup_boolean_value(nvl, SYNCREPL_OUT_INSYNC, &insync);
	if (insync)
		return ("insync");
	if (attached)
		return ("syncing");
	return ((srp->srp_flags & SYNCREPL_FLAG_ARMED) ? "blocked" : "alone");
}

static int
do_status(int argc, char **argv)
{
	syncrepl_phys_t srp;
	uint64_t val;
	nvlist_t *nvl;
	int error;

	if (argc != 2)
		return (2);
	error = get_state(argv[1], &srp, &nvl);
	if (error != 0)
		die("%s: %s", argv[1], explain(error));

	(void) printf("volume:\t%s\n", argv[1]);
	(void) printf("role:\t%s\n", srp.srp_role == SYNCREPL_ROLE_PRIMARY ?
	    "primary" : "secondary");
	(void) printf("policy:\t%s\n", srp.srp_policy ==
	    SYNCREPL_POLICY_WAIT ? "wait" : "continue");
	(void) printf("state:\t%s\n", describe(&srp, nvl));
	(void) printf("gen:\t%016llx\n", (u_longlong_t)srp.srp_gen);
	if (nvlist_lookup_uint64(nvl, SYNCREPL_OUT_QUEUED, &val) == 0)
		(void) printf("queued:\t%llu\n", (u_longlong_t)val);
	fnvlist_free(nvl);
	return (0);
}

int
zfs_syncrepl_main(int argc, char **argv)
{
	const char *cmd;

	if (argc < 2)
		return (2);
	cmd = argv[1];
	argc--;
	argv++;
	optind = 1;
	(void) signal(SIGPIPE, SIG_IGN);

	if (strcmp(cmd, "enable") == 0)
		return (do_enable(argc, argv));
	if (strcmp(cmd, "connect") == 0)
		return (do_connect(argc, argv));
	if (strcmp(cmd, "serve") == 0)
		return (do_serve(argc, argv));
	if (strcmp(cmd, "status") == 0)
		return (do_status(argc, argv));
	if (strcmp(cmd, SYNCREPL_CMD_DISABLE) == 0 ||
	    strcmp(cmd, SYNCREPL_CMD_PROMOTE) == 0 ||
	    strcmp(cmd, SYNCREPL_CMD_DEMOTE) == 0 ||
	    strcmp(cmd, SYNCREPL_CMD_ALONE) == 0)
		return (do_change(cmd, argc, argv));
	return (2);
}
