/*
 * Replace the NFSv4 ACL of a file through system.nfs4_acl_xdr
 * (openzfs/zfs#16967).  Each argument after the path is one ACE:
 *   type:flags:who:mask
 * type 0 allow, 1 deny; who is owner@, group@, everyone@, u<uid> or
 * g<gid>; flags and mask are numbers (RFC 8881 6.2.1).
 * With only a path, print the ACL.
 */
#include <sys/types.h>
#include <sys/xattr.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	NAME	"system.nfs4_acl_xdr"
static uint32_t buf[1024];

int
main(int argc, char **argv)
{
	uint32_t *p = buf;
	unsigned type, flags, mask;
	char who[32];
	ssize_t n;
	int i, cnt;

	if (argc < 2)
		return (2);
	if (argc == 2) {
		if ((n = getxattr(argv[1], NAME, buf, sizeof (buf))) < 0) {
			perror("getxattr");
			return (1);
		}
		p++;
		cnt = ntohl(*p++);
		for (i = 0; i < cnt; i++, p += 5)
			printf("  type %u flags 0x%02x iflag %u mask 0x%08x "
			    "who %u\n", ntohl(p[0]), ntohl(p[1]), ntohl(p[2]),
			    ntohl(p[3]), ntohl(p[4]));
		return (0);
	}
	*p++ = htonl(0);
	*p++ = htonl(argc - 2);
	for (i = 2; i < argc; i++) {
		if (sscanf(argv[i], "%u:%i:%31[^:]:%i", &type, &flags, who,
		    &mask) != 4)
			return (2);
		*p++ = htonl(type);
		if (strcmp(who, "owner@") == 0) {
			*p++ = htonl(flags); *p++ = htonl(1); *p++ = htonl(mask);
			*p++ = htonl(1);
		} else if (strcmp(who, "group@") == 0) {
			*p++ = htonl(flags); *p++ = htonl(1); *p++ = htonl(mask);
			*p++ = htonl(2);
		} else if (strcmp(who, "everyone@") == 0) {
			*p++ = htonl(flags); *p++ = htonl(1); *p++ = htonl(mask);
			*p++ = htonl(3);
		} else if (who[0] == 'u') {
			*p++ = htonl(flags); *p++ = htonl(0); *p++ = htonl(mask);
			*p++ = htonl(atoi(who + 1));
		} else if (who[0] == 'g') {
			*p++ = htonl(flags | 0x40); *p++ = htonl(0);
			*p++ = htonl(mask); *p++ = htonl(atoi(who + 1));
		} else
			return (2);
	}
	if (setxattr(argv[1], NAME, buf, (char *)p - (char *)buf, 0) != 0) {
		perror("setxattr");
		return (1);
	}
	return (0);
}
