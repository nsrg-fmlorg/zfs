/*
 * Common part of the zso programs: messages, connections, versions.
 */
#ifndef ZSO_H
#define	ZSO_H

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <openssl/ssl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define	ZSO_PROTO		1
#define	ZSO_PORT		"7878"
#define	ZSO_CHUNK		(1024 * 1024)	/* unit of data in the cache */
#define	ZSO_MSGMAX		(ZSO_CHUNK + 256 * 1024)
#define	ZSO_HANDLEMAX		128		/* MAX_HANDLE_SZ */
#define	ZSO_NAMEMAX		1023		/* zfs longname */
#define	ZSO_IDLEN		16
#define	ZSO_IDHEX		(ZSO_IDLEN * 2 + 1)
#define	ZSO_KEYLEN		32
#define	ZSO_MARGIN_MS		1000		/* origin waits longer than L */

/* From sys/fs/zfs.h of a ZFS that has ZFS_IOC_GETCHANGE. */
struct zso_ver {
	uint64_t	pool_epoch;
	uint64_t	ds_guid;
	uint64_t	ds_epoch;
	uint64_t	mount_id;
	uint64_t	object;
	uint64_t	gen;
	uint64_t	seq;
	uint64_t	flags;
};
#define	ZSO_VER_STABLE		0x1
#define	ZSO_VER_SYNCED		0x2
#define	ZSO_VER_FROZEN		0x4
#define	ZSO_IOC_GETCHANGE	_IOR(0x83, 5, struct zso_ver)
#define	ZSO_IOC_ENABLECHANGE	_IO(0x83, 6)

enum zso_op {
	OP_HELLO = 1,
	/* origin of a cache */
	OP_SESSION, OP_RENEW, OP_EVENTS, OP_INVAL,
	OP_LOOKUP, OP_GETATTR, OP_LIST, OP_READLINK, OP_READVER, OP_STATFS,
	/* member of a scale-out cluster */
	OP_MINFO, OP_MENTRY, OP_MOBJ, OP_MCREATE, OP_MCREATEOBJ, OP_MMKDIR,
	OP_MPUTPTR, OP_MRENAME, OP_MEXPORT, OP_MUNLINK, OP_MUNLINKOBJ,
	OP_MFREEZE, OP_MUNFREEZE, OP_MLISTDIR, OP_MLISTRAW, OP_MSETATTR,
	OP_MREAD, OP_MWRITE, OP_MFSYNC, OP_MSYMLINK, OP_MREADLINK, OP_MLOCK,
	OP_MDIRTIME, OP_MFORMAT,
	OP_MAX
};

/*
 * A message under construction, or one that is being read.  Reading past the
 * end sets err and returns zeros, so a decoder checks once, at its end.
 */
struct buf {
	uint8_t	*p;
	size_t	len;
	size_t	cap;
	size_t	pos;
	bool	err;
};

struct conn {
	int	fd;
	SSL	*ssl;
};

void	buf_init(struct buf *);
void	buf_free(struct buf *);
void	buf_reset(struct buf *);
void	put_u8(struct buf *, uint8_t);
void	put_u32(struct buf *, uint32_t);
void	put_u64(struct buf *, uint64_t);
void	put_data(struct buf *, const void *, size_t);
void	put_str(struct buf *, const char *);
void	put_ver(struct buf *, const struct zso_ver *);
void	put_attr(struct buf *, const struct stat *);
uint8_t	get_u8(struct buf *);
uint32_t get_u32(struct buf *);
uint64_t get_u64(struct buf *);
const void *get_data(struct buf *, size_t *, size_t);
bool	get_str(struct buf *, char *, size_t);
void	get_ver(struct buf *, struct zso_ver *);
void	get_attr(struct buf *, struct stat *);
bool	get_done(const struct buf *);

SSL_CTX	*tls_init(const char *, bool);
struct conn *conn_dial(SSL_CTX *, const char *, int);
struct conn *conn_accept(SSL_CTX *, int, int);
void	conn_timeout(struct conn *, int);
void	conn_free(struct conn *);
int	conn_send(struct conn *, uint32_t, const struct buf *);
int	conn_recv(struct conn *, uint32_t *, struct buf *);
int	conn_call(struct conn *, enum zso_op, const struct buf *,
	    struct buf *);

bool	ver_same(const struct zso_ver *, const struct zso_ver *);
bool	name_ok(const char *);
int64_t	now_ms(void);
void	*xmalloc(size_t);
void	*xcalloc(size_t, size_t);
char	*xstrdup(const char *);
void	random_bytes(void *, size_t);
void	id_new(char *);
bool	id_ok(const char *);

#endif
