/* setacl FILE < text: store an NFSv4 ACL exactly as given */
#include <sys/types.h>
#include <sys/acl.h>
#include <err.h>
#include <stdio.h>
int main(int c, char **v) {
	static char b[65536]; acl_t a;
	(void)c; b[fread(b, 1, sizeof (b) - 1, stdin)] = 0;
	if ((a = acl_from_text(b)) == NULL) err(1, "from_text");
	if (acl_set_file(v[1], ACL_TYPE_NFS4, a)) err(1, "set");
	return (0);
}
