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
 * Copyright (c) 2026, Showta Ishizaki
 */

/*
 * The server side of the NBD protocol, fixed newstyle negotiation with simple
 * replies, after doc/proto.md of the nbd project.  All numbers are big endian.
 */

#include <sys/socket.h>
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nbd.h"
#include "store.h"

#define	NBD_THREADS		16	/* requests at a time, per connection */
#define	NBD_MAX_REQUEST		(32U << 20)
#define	NBD_MAX_OPTION		4096

#define	NBD_MAGIC		0x4e42444d41474943ULL	/* "NBDMAGIC" */
#define	NBD_OPT_MAGIC		0x49484156454f5054ULL	/* "IHAVEOPT" */
#define	NBD_OPT_REPLY_MAGIC	0x3e889045565a9ULL
#define	NBD_REQUEST_MAGIC	0x25609513U
#define	NBD_REPLY_MAGIC		0x67446698U

/* handshake flags */
#define	NBD_FLAG_FIXED_NEWSTYLE	(1 << 0)
#define	NBD_FLAG_NO_ZEROES	(1 << 1)

/* transmission flags */
#define	NBD_FLAG_HAS_FLAGS	(1 << 0)
#define	NBD_FLAG_SEND_FLUSH	(1 << 2)
#define	NBD_FLAG_SEND_FUA	(1 << 3)
#define	NBD_FLAG_SEND_TRIM	(1 << 5)
#define	NBD_FLAG_SEND_WRITE_ZEROES (1 << 6)
#define	NBD_FLAG_CAN_MULTI_CONN	(1 << 8)
#define	NBD_FLAGS		(NBD_FLAG_HAS_FLAGS | NBD_FLAG_SEND_FLUSH | \
	NBD_FLAG_SEND_FUA | NBD_FLAG_SEND_TRIM | NBD_FLAG_SEND_WRITE_ZEROES | \
	NBD_FLAG_CAN_MULTI_CONN)

/* options */
#define	NBD_OPT_EXPORT_NAME	1
#define	NBD_OPT_ABORT		2
#define	NBD_OPT_LIST		3
#define	NBD_OPT_INFO		6
#define	NBD_OPT_GO		7

#define	NBD_REP_ACK		1U
#define	NBD_REP_SERVER		2U
#define	NBD_REP_INFO		3U
#define	NBD_REP_ERR_UNSUP	0x80000001U
#define	NBD_REP_ERR_INVALID	0x80000003U

#define	NBD_INFO_EXPORT		0
#define	NBD_INFO_BLOCK_SIZE	3

/* requests */
#define	NBD_CMD_READ		0
#define	NBD_CMD_WRITE		1
#define	NBD_CMD_DISC		2
#define	NBD_CMD_FLUSH		3
#define	NBD_CMD_TRIM		4
#define	NBD_CMD_WRITE_ZEROES	6
#define	NBD_CMD_FLAG_FUA	(1 << 0)

#define	NBD_EPERM		1
#define	NBD_EIO			5
#define	NBD_ENOMEM		12
#define	NBD_EINVAL		22
#define	NBD_ENOSPC		28

typedef struct conn {
	int		cn_fd;
	const s3_conf_t	*cn_s3;
	pthread_mutex_t	cn_recvlock;
	pthread_mutex_t	cn_sendlock;
	int		cn_gone;	/* cn_recvlock */
} conn_t;

typedef struct request {
	uint16_t	rq_flags;
	uint16_t	rq_type;
	uint8_t		rq_cookie[8];
	uint64_t	rq_offset;
	uint32_t	rq_length;
} request_t;

/* A buffer that grows to what is needed. */
typedef struct buffer {
	char	*b_data;
	size_t	b_size;
} buffer_t;

static uint16_t
get16(const uint8_t *p)
{
	return ((uint16_t)(p[0] << 8 | p[1]));
}

static uint32_t
get32(const uint8_t *p)
{
	return ((uint32_t)get16(p) << 16 | get16(p + 2));
}

static uint64_t
get64(const uint8_t *p)
{
	return ((uint64_t)get32(p) << 32 | get32(p + 4));
}

static uint8_t *
put16(uint8_t *p, uint16_t v)
{
	p[0] = v >> 8;
	p[1] = v & 0xff;
	return (p + 2);
}

static uint8_t *
put32(uint8_t *p, uint32_t v)
{
	return (put16(put16(p, v >> 16), v & 0xffff));
}

static uint8_t *
put64(uint8_t *p, uint64_t v)
{
	return (put32(put32(p, v >> 32), v & 0xffffffffU));
}

static int
recv_full(int fd, void *buf, size_t len)
{
	char *p = buf;

	while (len > 0) {
		ssize_t n = read(fd, p, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return (-1);
		p += n;
		len -= n;
	}
	return (0);
}

static int
send_full(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len > 0) {
		ssize_t n = write(fd, p, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return (-1);
		p += n;
		len -= n;
	}
	return (0);
}

static int
buffer_fit(buffer_t *b, size_t size)
{
	char *p;

	if (size <= b->b_size)
		return (0);
	if ((p = realloc(b->b_data, size)) == NULL)
		return (-1);
	b->b_data = p;
	b->b_size = size;
	return (0);
}

/*
 * ---- negotiation ----
 */

static int
opt_reply(int fd, uint32_t opt, uint32_t type, const void *data, uint32_t len)
{
	uint8_t buf[20], *p = buf;

	p = put64(p, NBD_OPT_REPLY_MAGIC);
	p = put32(p, opt);
	p = put32(p, type);
	(void) put32(p, len);
	if (send_full(fd, buf, sizeof (buf)) != 0)
		return (-1);
	return (len == 0 ? 0 : send_full(fd, data, len));
}

/*
 * There is one export, and any name will do for it.  The sizes are sent asked
 * for or not, as the client must know them to stay within.
 */
static int
opt_info(int fd, uint32_t opt, const uint8_t *data, uint32_t len)
{
	uint8_t export[12], bs[14], *p;

	if (len < 6 || get32(data) > len - 6 ||
	    len != 4 + get32(data) + 2 +
	    2 * (uint32_t)get16(data + 4 + get32(data)))
		return (opt_reply(fd, opt, NBD_REP_ERR_INVALID, NULL, 0));

	p = put16(export, NBD_INFO_EXPORT);
	p = put64(p, store_size());
	(void) put16(p, NBD_FLAGS);
	p = put16(bs, NBD_INFO_BLOCK_SIZE);
	p = put32(p, SECT_SIZE);
	p = put32(p, SECT_SIZE);
	(void) put32(p, NBD_MAX_REQUEST);
	if (opt_reply(fd, opt, NBD_REP_INFO, export, sizeof (export)) != 0 ||
	    opt_reply(fd, opt, NBD_REP_INFO, bs, sizeof (bs)) != 0)
		return (-1);
	return (opt_reply(fd, opt, NBD_REP_ACK, NULL, 0));
}

static int
opt_list(int fd, uint32_t len)
{
	static const uint8_t noname[4];

	if (len != 0)
		return (opt_reply(fd, NBD_OPT_LIST, NBD_REP_ERR_INVALID,
		    NULL, 0));
	if (opt_reply(fd, NBD_OPT_LIST, NBD_REP_SERVER, noname,
	    sizeof (noname)) != 0)
		return (-1);
	return (opt_reply(fd, NBD_OPT_LIST, NBD_REP_ACK, NULL, 0));
}

/* The answer to the old way of choosing an export. */
static int
export_name_reply(int fd, int no_zeroes)
{
	uint8_t buf[8 + 2 + 124] = { 0 };

	(void) put16(put64(buf, store_size()), NBD_FLAGS);
	return (send_full(fd, buf, no_zeroes ? 10 : sizeof (buf)));
}

static int
negotiate(int fd)
{
	uint8_t hello[18], cflags[4], hdr[16], data[NBD_MAX_OPTION];
	uint32_t opt, len;
	int no_zeroes;

	(void) put16(put64(put64(hello, NBD_MAGIC), NBD_OPT_MAGIC),
	    NBD_FLAG_FIXED_NEWSTYLE | NBD_FLAG_NO_ZEROES);
	if (send_full(fd, hello, sizeof (hello)) != 0 ||
	    recv_full(fd, cflags, sizeof (cflags)) != 0)
		return (-1);
	no_zeroes = (get32(cflags) & NBD_FLAG_NO_ZEROES) != 0;

	for (;;) {
		if (recv_full(fd, hdr, sizeof (hdr)) != 0 ||
		    get64(hdr) != NBD_OPT_MAGIC)
			return (-1);
		opt = get32(hdr + 8);
		len = get32(hdr + 12);
		if (len > sizeof (data) || recv_full(fd, data, len) != 0)
			return (-1);

		switch (opt) {
		case NBD_OPT_EXPORT_NAME:
			return (export_name_reply(fd, no_zeroes));
		case NBD_OPT_ABORT:
			(void) opt_reply(fd, opt, NBD_REP_ACK, NULL, 0);
			return (-1);
		case NBD_OPT_LIST:
			if (opt_list(fd, len) != 0)
				return (-1);
			break;
		case NBD_OPT_INFO:
		case NBD_OPT_GO:
			if (opt_info(fd, opt, data, len) != 0)
				return (-1);
			/* After a valid GO, the client starts right away. */
			if (opt == NBD_OPT_GO && len >= 6 &&
			    get32(data) <= len - 6 && len == 6 + get32(data) +
			    2 * (uint32_t)get16(data + 4 + get32(data)))
				return (0);
			break;
		default:
			if (opt_reply(fd, opt, NBD_REP_ERR_UNSUP, NULL,
			    0) != 0)
				return (-1);
			break;
		}
	}
}

/*
 * ---- transmission ----
 */

static uint32_t
errno_to_nbd(int err)
{
	switch (err) {
	case 0:
		return (0);
	case EPERM:
		return (NBD_EPERM);
	case ENOMEM:
		return (NBD_ENOMEM);
	case EINVAL:
		return (NBD_EINVAL);
	case ENOSPC:
	case EDQUOT:
		return (NBD_ENOSPC);
	default:
		return (NBD_EIO);
	}
}

/*
 * Take the next request off the socket, along with the data of a write.
 */
static int
request_recv(conn_t *cn, request_t *rq, buffer_t *b)
{
	uint8_t hdr[28];

	if (recv_full(cn->cn_fd, hdr, sizeof (hdr)) != 0 ||
	    get32(hdr) != NBD_REQUEST_MAGIC)
		return (-1);
	rq->rq_flags = get16(hdr + 4);
	rq->rq_type = get16(hdr + 6);
	memcpy(rq->rq_cookie, hdr + 8, sizeof (rq->rq_cookie));
	rq->rq_offset = get64(hdr + 16);
	rq->rq_length = get32(hdr + 24);
	if (rq->rq_type == NBD_CMD_DISC)
		return (-1);
	if (rq->rq_type != NBD_CMD_WRITE)
		return (0);
	/* There is no way to skip data but to read it. */
	if (rq->rq_length > NBD_MAX_REQUEST ||
	    buffer_fit(b, rq->rq_length) != 0)
		return (-1);
	return (recv_full(cn->cn_fd, b->b_data, rq->rq_length));
}

static int
request_valid(const request_t *rq)
{
	return (rq->rq_length != 0 && rq->rq_length % SECT_SIZE == 0 &&
	    rq->rq_offset % SECT_SIZE == 0 && rq->rq_offset < store_size() &&
	    rq->rq_length <= store_size() - rq->rq_offset);
}

static int
request_do(s3_t *s3, const request_t *rq, buffer_t *b)
{
	int err;

	if (rq->rq_type == NBD_CMD_FLUSH)
		return (store_flush());
	if (!request_valid(rq))
		return (EINVAL);

	switch (rq->rq_type) {
	case NBD_CMD_READ:
		if (rq->rq_length > NBD_MAX_REQUEST)
			return (EINVAL);
		if (buffer_fit(b, rq->rq_length) != 0)
			return (ENOMEM);
		return (store_read(s3, b->b_data, rq->rq_offset,
		    rq->rq_length));
	case NBD_CMD_WRITE:
		err = store_write(b->b_data, rq->rq_offset, rq->rq_length);
		break;
	case NBD_CMD_TRIM:
	case NBD_CMD_WRITE_ZEROES:
		err = store_trim(rq->rq_offset, rq->rq_length);
		break;
	default:
		return (EINVAL);
	}
	if (err == 0 && (rq->rq_flags & NBD_CMD_FLAG_FUA) != 0)
		err = store_flush();
	return (err);
}

static int
request_reply(conn_t *cn, const request_t *rq, int err, const buffer_t *b)
{
	uint8_t hdr[16];
	int rc;

	(void) put32(put32(hdr, NBD_REPLY_MAGIC), errno_to_nbd(err));
	memcpy(hdr + 8, rq->rq_cookie, sizeof (rq->rq_cookie));

	(void) pthread_mutex_lock(&cn->cn_sendlock);
	rc = send_full(cn->cn_fd, hdr, sizeof (hdr));
	if (rc == 0 && err == 0 && rq->rq_type == NBD_CMD_READ)
		rc = send_full(cn->cn_fd, b->b_data, rq->rq_length);
	(void) pthread_mutex_unlock(&cn->cn_sendlock);
	return (rc);
}

/*
 * Every thread takes a request, serves it and answers it.
 */
static void *
conn_thread(void *arg)
{
	conn_t *cn = arg;
	buffer_t b = { NULL, 0 };
	request_t rq;
	s3_t *s3;

	if ((s3 = s3_open(cn->cn_s3)) == NULL)
		return (NULL);
	for (;;) {
		(void) pthread_mutex_lock(&cn->cn_recvlock);
		if (!cn->cn_gone && request_recv(cn, &rq, &b) != 0)
			cn->cn_gone = 1;
		if (cn->cn_gone) {
			(void) pthread_mutex_unlock(&cn->cn_recvlock);
			break;
		}
		(void) pthread_mutex_unlock(&cn->cn_recvlock);

		if (request_reply(cn, &rq, request_do(s3, &rq, &b), &b) != 0)
			(void) shutdown(cn->cn_fd, SHUT_RDWR);
	}
	s3_close(s3);
	free(b.b_data);
	return (NULL);
}

static void *
conn_main(void *arg)
{
	conn_t *cn = arg;
	pthread_t tid[NBD_THREADS];
	int n = 0;

	if (negotiate(cn->cn_fd) == 0) {
		warnlog("client connected");
		while (n < NBD_THREADS && pthread_create(&tid[n], NULL,
		    conn_thread, cn) == 0)
			n++;
		for (int i = 0; i < n; i++)
			(void) pthread_join(tid[i], NULL);
		(void) store_flush();
		warnlog("client disconnected");
	}
	(void) close(cn->cn_fd);
	(void) pthread_mutex_destroy(&cn->cn_recvlock);
	(void) pthread_mutex_destroy(&cn->cn_sendlock);
	free(cn);
	return (NULL);
}

/*
 * Serve a new connection on its own, and return at once.
 */
void
nbd_serve(int fd, const s3_conf_t *conf)
{
	conn_t *cn = calloc(1, sizeof (*cn));
	pthread_attr_t attr;
	pthread_t tid;

	if (cn == NULL) {
		(void) close(fd);
		return;
	}
	cn->cn_fd = fd;
	cn->cn_s3 = conf;
	(void) pthread_mutex_init(&cn->cn_recvlock, NULL);
	(void) pthread_mutex_init(&cn->cn_sendlock, NULL);
	(void) pthread_attr_init(&attr);
	(void) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&tid, &attr, conn_main, cn) != 0) {
		(void) close(fd);
		free(cn);
	}
	(void) pthread_attr_destroy(&attr);
}
