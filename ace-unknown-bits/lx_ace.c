/*
 * Write and read an NFSv4 ACL through an xattr, with the everyone@ ACE
 * carrying a raw access mask.  Linux only.
 *
 *   lx_ace zfs set path mask   system.nfs4_acl_xdr (OpenZFS PR 16967 format)
 *   lx_ace zfs get path
 *   lx_ace nfs set path mask   system.nfs4_acl (Linux NFSv4 client format,
 *   lx_ace nfs get path        sent to the server as is)
 */
#include <sys/types.h>
#include <sys/xattr.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	BASE	0x00120081u	/* READ_DATA|READ_ATTRIBUTES|READ_ACL|SYNCHRONIZE */
#define	FULL	0x001f01ffu

static uint32_t buf[1024];

static size_t
putwho(uint32_t *p, const char *s)
{
	size_t n = strlen(s);

	*p = htonl(n);
	memset(p + 1, 0, (n + 3) & ~3);
	memcpy(p + 1, s, n);
	return (1 + (n + 3) / 4);
}

int
main(int argc, char **argv)
{
	const char *name;
	uint32_t *p = buf, mask;
	ssize_t n;
	int zfs, i, cnt;

	if (argc < 4)
		return (2);
	zfs = strcmp(argv[1], "zfs") == 0;
	name = zfs ? "system.nfs4_acl_xdr" : "system.nfs4_acl";
	if (strcmp(argv[2], "get") == 0) {
		n = getxattr(argv[3], name, buf, sizeof (buf));
		if (n < 0) {
			printf("get %s: errno %d (%s)\n", argv[3], errno,
			    strerror(errno));
			return (1);
		}
		if (zfs) {
			printf("get %s: aclflags 0x%x\n", argv[3], ntohl(*p++));
			cnt = ntohl(*p++);
			for (i = 0; i < cnt; i++, p += 5)
				printf("get %s: ace %d type %u flag 0x%x "
				    "iflag 0x%x mask 0x%08x who 0x%x\n",
				    argv[3], i, ntohl(p[0]), ntohl(p[1]),
				    ntohl(p[2]), ntohl(p[3]), ntohl(p[4]));
		} else {
			cnt = ntohl(*p++);
			for (i = 0; i < cnt; i++) {
				uint32_t l = ntohl(p[3]);
				printf("get %s: ace %d type %u flag 0x%x "
				    "mask 0x%08x who %.*s\n", argv[3], i,
				    ntohl(p[0]), ntohl(p[1]), ntohl(p[2]),
				    (int)l, (char *)(p + 4));
				p += 4 + (l + 3) / 4;
			}
		}
		return (0);
	}
	if (argc < 5)
		return (2);
	mask = BASE | strtoul(argv[4], NULL, 0);
	if (zfs) {
		*p++ = htonl(0);	/* aclflags */
		*p++ = htonl(2);
		/* type, flag, iflag (ACEI4_SPECIAL_WHO 1), mask, who */
		*p++ = htonl(0); *p++ = htonl(0); *p++ = htonl(1);
		*p++ = htonl(FULL); *p++ = htonl(1);	/* OWNER@ */
		*p++ = htonl(0); *p++ = htonl(0); *p++ = htonl(1);
		*p++ = htonl(mask); *p++ = htonl(3);	/* EVERYONE@ */
	} else {
		*p++ = htonl(2);
		*p++ = htonl(0); *p++ = htonl(0); *p++ = htonl(FULL);
		p += putwho(p, "OWNER@");
		*p++ = htonl(0); *p++ = htonl(0); *p++ = htonl(mask);
		p += putwho(p, "EVERYONE@");
	}
	i = setxattr(argv[3], name, buf, (char *)p - (char *)buf, 0);
	printf("set %s %s mask 0x%08x: %s errno %d (%s)\n", argv[1], argv[3],
	    mask, i == 0 ? "ok" : "FAIL", i == 0 ? 0 : errno,
	    i == 0 ? "-" : strerror(errno));
	return (i != 0);
}
