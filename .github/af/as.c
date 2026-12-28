/* as UID GID[,GID...] COMMAND...: run COMMAND with these ids */
#include <sys/types.h>
#include <grp.h>
#include <stdlib.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	gid_t g[16];
	int n = 0;
	char *p = argv[2];

	if (argc < 4)
		return (2);
	do {
		g[n++] = strtol(p, &p, 10);
	} while (*p++ == ',' && n < 16);
	if (setgroups(n, g) || setgid(g[0]) || setuid(atoi(argv[1])))
		return (3);
	execvp(argv[3], argv + 3);
	return (4);
}
