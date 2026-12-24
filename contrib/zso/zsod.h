/*
 * The server.  One process serves one directory, normally the root of a
 * dataset, either as the origin of caches or as a member of a cluster.
 */
#ifndef ZSOD_H
#define	ZSOD_H

#include <fcntl.h>

#include "zso.h"

struct fh {
	struct file_handle	h;
	unsigned char		data[ZSO_HANDLEMAX];
};

struct client {
	struct conn	*conn;
	struct session	*session;	/* origin */
	struct peer	*peer;		/* member */
	uint64_t	epoch;
	bool		locked;
};

extern int rootfd;
extern int64_t lease_ms;
extern int max_grants;

int	fh_get(int, struct fh *);
int	fh_open(const struct fh *, struct stat *, int *);
void	put_fh(struct buf *, const struct fh *);
bool	get_fh(struct buf *, struct fh *);
int	fd_reopen(int, int);

void	origin_init(void);
int	origin_op(struct client *, uint32_t, struct buf *, struct buf *);
void	origin_close(struct client *);

void	guard_start(void);
void	guard_end(void);

void	member_init(void);
void	member_format(const char *);
int	member_op(struct client *, uint32_t, struct buf *, struct buf *);
void	member_close(struct client *);

#endif
