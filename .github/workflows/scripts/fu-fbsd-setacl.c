/* Replace the NFSv4 ACL of a file with the one given as text. */
#include <sys/types.h>
#include <sys/acl.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	acl_t acl;

	if (argc != 3)
		return (2);
	if ((acl = acl_from_text(argv[2])) == NULL) {
		perror("acl_from_text");
		return (1);
	}
	if (acl_set_file(argv[1], ACL_TYPE_NFS4, acl) != 0) {
		perror("acl_set_file");
		return (1);
	}
	return (0);
}
