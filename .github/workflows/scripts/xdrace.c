/*
 * Write and read system.nfs4_acl_xdr (the format of openzfs/zfs#16967)
 * with an everyone@ ACE of a given type and access mask.
 *
 *   xdrace set path type mask    owner@ allow full, everyone@ type/mask
 *   xdrace get path
 *   xdrace rm path               removexattr, print what it returns
 */
#include <sys/types.h>
#include <sys/xattr.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	FULL	0x001f01ffu

static uint32_t buf[1024];

int
main(int argc, char **argv)
{
	const char *name = "system.nfs4_acl_xdr";
	uint32_t *p = buf, type, mask;
	ssize_t n;
	int i, cnt;

	if (argc < 3)
		return (2);
	if (strcmp(argv[1], "rm") == 0) {
		errno = 0;
		i = removexattr(argv[2], name);
		printf("rm %s: returned %d errno %d (%s)\n", argv[2], i, errno,
		    strerror(errno));
		return (i != 0);
	}
	if (strcmp(argv[1], "get") == 0) {
		n = getxattr(argv[2], name, buf, sizeof (buf));
		if (n < 0) {
			printf("get %s: errno %d (%s)\n", argv[2], errno,
			    strerror(errno));
			return (1);
		}
		printf("get %s: aclflags 0x%x\n", argv[2], ntohl(*p++));
		cnt = ntohl(*p++);
		for (i = 0; i < cnt; i++, p += 5)
			printf("get %s: ace %d type 0x%x flag 0x%x iflag 0x%x "
			    "mask 0x%08x who 0x%x\n", argv[2], i, ntohl(p[0]),
			    ntohl(p[1]), ntohl(p[2]), ntohl(p[3]), ntohl(p[4]));
		return (0);
	}
	if (argc < 5)
		return (2);
	type = strtoul(argv[3], NULL, 0);
	mask = strtoul(argv[4], NULL, 0);
	*p++ = htonl(0);	/* aclflags */
	*p++ = htonl(2);
	/* type, flag, iflag (ACEI4_SPECIAL_WHO 1), mask, who */
	*p++ = htonl(0); *p++ = htonl(0); *p++ = htonl(1);
	*p++ = htonl(FULL); *p++ = htonl(1);	/* OWNER@ */
	*p++ = htonl(type); *p++ = htonl(0); *p++ = htonl(1);
	*p++ = htonl(mask); *p++ = htonl(3);	/* EVERYONE@ */
	i = setxattr(argv[2], name, buf, (char *)p - (char *)buf, 0);
	printf("set %s type 0x%x mask 0x%08x: %s errno %d (%s)\n", argv[2],
	    type, mask, i == 0 ? "ok" : "FAIL", i == 0 ? 0 : errno,
	    i == 0 ? "-" : strerror(errno));
	return (i != 0);
}
