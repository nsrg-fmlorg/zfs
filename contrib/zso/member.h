/*
 * What a member and a client of a scale-out cluster both know.
 */
#ifndef MEMBER_H
#define	MEMBER_H

#include "zso.h"

#define	MEMBER_MAX	256
#define	MEMBER_ROOTID	"00000000000000000000000000000000"

enum member_kind { MK_FILE = 1, MK_DIR, MK_PTR, MK_BAD };

/* where a file is, if it is not where its name is */
struct member_ptr {
	uint32_t	member;
	char		oid[ZSO_IDHEX];
};

struct member_info {
	char		cluster[ZSO_IDHEX];
	uint32_t	index;
	uint32_t	nname;		/* members 0 to nname - 1 have names */
};

/* OP_MSETATTR */
#define	MS_MODE		0x1
#define	MS_OWNER	0x2
#define	MS_SIZE		0x4
#define	MS_TIMES	0x8

#endif
