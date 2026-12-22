/*
 * acc PATH...		mode, and what three users can do: owner 2101:3100,
 *			member 2102:3100, other 2103:3101
 * acc rt PATH		chmod to each of the 512 modes; count those that
 *			do not read back
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const struct { uid_t u; gid_t g; } us[] = {
	{ 2101, 3100 }, { 2102, 3100 }, { 2103, 3101 } };

static int
try(int u, const char *p, int how)
{
	char b[1200];
	pid_t pid;
	int st, f;

	if ((pid = fork()) == 0) {
		if (setgroups(1, &us[u].g) || setgid(us[u].g) ||
		    setuid(us[u].u))
			_exit(99);
		switch (how) {
		case 'r': f = open(p, O_RDONLY); break;
		case 'w': f = open(p, O_WRONLY); break;
		case 'x': f = access(p, X_OK); break;
		case 's': f = chdir(p); break;
		default:
			snprintf(b, sizeof (b), "%s/.t%d", p, u);
			f = open(b, O_CREAT|O_WRONLY, 0600);
			if (f >= 0)
				unlink(b);
		}
		_exit(f < 0);
	}
	waitpid(pid, &st, 0);
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int
main(int argc, char **argv)
{
	struct stat sb;
	const char *k;
	int i, u, m, bad = 0;

	if (argc == 3 && strcmp(argv[1], "rt") == 0) {
		for (m = 0; m < 512; m++) {
			if (chmod(argv[2], m) || stat(argv[2], &sb))
				return (1);
			if ((sb.st_mode & 0777) != (mode_t)m && bad++ < 6)
				printf(" %03o->%03o", m, sb.st_mode & 0777);
		}
		printf(" | %d of 512 differ\n", bad);
		return (0);
	}
	for (i = 1; i < argc; i++) {
		if (stat(argv[i], &sb))
			return (1);
		k = S_ISDIR(sb.st_mode) ? "rsf" : "rwx";
		printf("%04o ", sb.st_mode & 07777);
		for (u = 0; u < 3; u++) {
			for (m = 0; m < 3; m++)
				putchar(try(u, argv[i], k[m]) ? k[m] : '-');
			if (u < 2)
				putchar('/');
		}
	}
	printf("\n");
	return (0);
}
