/*
 * The client side of a scale-out cluster.
 */
#ifndef CLUSTER_H
#define	CLUSTER_H

#include "member.h"

struct mfh {			/* a handle, as the member gave it */
	uint32_t	type;
	uint32_t	len;
	uint8_t		data[ZSO_HANDLEMAX];
};

struct ent {
	enum member_kind	kind;
	struct stat		st;
	struct mfh		fh;
	uint32_t		member;		/* where fh is good */
	char			dirid[ZSO_IDHEX];	/* MK_DIR */
	bool			has_ptr;
	struct member_ptr	ptr;
	char			target[PATH_MAX + 1];
};

struct minfo {
	bool		up;
	uint64_t	frsize, blocks, bfree, bavail, files, ffree;
};

extern int nmember;
extern int nname;

void	cluster_init(const char *, const char *);
int	mcall(int, enum zso_op, const struct buf *, struct buf *, bool);
int	mlock_get(struct conn **);
void	mlock_put(struct conn *);
int	member_info(int, struct minfo *);
int	member_of(const char *, const char *);

void	put_mfh(struct buf *, const struct mfh *);
bool	get_ent(struct buf *, struct ent *, int);
bool	get_mptr(struct buf *, struct member_ptr *);

int	ent_raw(const char *, const char *, struct ent *);
int	ent_get(const char *, const char *, struct ent *);
int	ent_follow(struct ent *);
int	obj_get(uint32_t, const char *, struct ent *);
int	obj_unlink(const struct member_ptr *);
int	name_unlink(const char *, const char *, bool, const struct mfh *);
int	name_putptr(const char *, const char *, const struct member_ptr *,
	    bool);
int	dir_make(const char *, const char *, const char *, const struct stat *,
	    bool, bool, const char *, struct ent *);
int	dir_freeze(const char *);
void	dir_unfreeze(const char *);

typedef void list_fn(void *, const char *, uint8_t, const struct ent *);
int	list_member(int, enum zso_op, const char *, uint32_t, bool, list_fn *,
	    void *);

int	fsck(bool);

#endif
