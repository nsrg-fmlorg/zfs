/*
 * Write an NFSv4 ACL whose everyone@ ACE carries a raw access mask, and
 * read ACLs back with the raw ae_perm values.  FreeBSD only.
 *
 *   fbsd_ace lib  path mask   acl_set_file(3)
 *   fbsd_ace sys  path mask   __acl_set_file(2), bypassing libc
 *   fbsd_ace get  path        __acl_get_file(2) and acl_to_text(3)
 */
#define	_ACL_PRIVATE
#include <sys/types.h>
#include <sys/acl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	BASE	(ACL_READ_DATA | ACL_READ_ATTRIBUTES | ACL_READ_ACL | \
	ACL_SYNCHRONIZE)

static void
fill(struct acl *a, unsigned mask)
{
	memset(a, 0, sizeof (*a));
	a->acl_maxcnt = ACL_MAX_ENTRIES;
	a->acl_cnt = 2;
	a->acl_entry[0].ae_tag = ACL_USER_OBJ;
	a->acl_entry[0].ae_id = ACL_UNDEFINED_ID;
	a->acl_entry[0].ae_perm = ACL_FULL_SET;
	a->acl_entry[0].ae_entry_type = ACL_ENTRY_TYPE_ALLOW;
	a->acl_entry[1].ae_tag = ACL_EVERYONE;
	a->acl_entry[1].ae_id = ACL_UNDEFINED_ID;
	a->acl_entry[1].ae_perm = BASE | mask;
	a->acl_entry[1].ae_entry_type = ACL_ENTRY_TYPE_ALLOW;
}

int
main(int argc, char **argv)
{
	struct acl a;
	acl_t ap;
	unsigned mask;
	char *t;
	int i;

	if (argc < 3)
		return (2);
	if (strcmp(argv[1], "get") == 0) {
		memset(&a, 0, sizeof (a));
		a.acl_maxcnt = ACL_MAX_ENTRIES;
		if (__acl_get_file(argv[2], ACL_TYPE_NFS4, &a) != 0) {
			printf("get %s: errno %d (%s)\n", argv[2], errno,
			    strerror(errno));
			return (1);
		}
		for (i = 0; i < a.acl_cnt; i++)
			printf("get %s: ace %d tag 0x%x id %d type 0x%x "
			    "flags 0x%x perm 0x%08x\n", argv[2], i,
			    a.acl_entry[i].ae_tag, (int)a.acl_entry[i].ae_id,
			    a.acl_entry[i].ae_entry_type,
			    a.acl_entry[i].ae_flags,
			    (unsigned)a.acl_entry[i].ae_perm);
		if ((ap = acl_get_file(argv[2], ACL_TYPE_NFS4)) != NULL &&
		    (t = acl_to_text_np(ap, NULL, ACL_TEXT_VERBOSE |
		    ACL_TEXT_APPEND_ID)) != NULL)
			printf("text %s:\n%s", argv[2], t);
		return (0);
	}
	if (argc < 4)
		return (2);
	mask = strtoul(argv[3], NULL, 0);
	if (strcmp(argv[1], "sys") == 0) {
		fill(&a, mask);
		i = __acl_set_file(argv[2], ACL_TYPE_NFS4, &a);
	} else {
		if ((ap = acl_init(ACL_MAX_ENTRIES)) == NULL)
			return (1);
		fill(&ap->ats_acl, mask);
		ap->ats_brand = ACL_BRAND_NFS4;
		i = acl_set_file(argv[2], ACL_TYPE_NFS4, ap);
	}
	printf("set %s %s mask 0x%08x: %s errno %d (%s)\n", argv[1], argv[2],
	    BASE | mask, i == 0 ? "ok" : "FAIL", i == 0 ? 0 : errno,
	    i == 0 ? "-" : strerror(errno));
	return (i != 0);
}
