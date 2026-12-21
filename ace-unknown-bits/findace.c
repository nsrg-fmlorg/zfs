/*
 * Scan a raw (decompressed) block for ZFS FUID ACE headers of an
 * everyone@ ACE (z_type 0, z_flags ACE_EVERYONE 0x4000, host byte order)
 * whose mask carries the base bits 0x00120081, and print the stored mask.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int
main(int argc, char **argv)
{
	static unsigned char b[1 << 20];
	size_t n, i;
	uint16_t t, f;
	uint32_t m;
	FILE *fp;

	if (argc < 2 || (fp = fopen(argv[1], "rb")) == NULL)
		return (2);
	n = fread(b, 1, sizeof (b), fp);
	for (i = 0; i + 8 <= n; i += 4) {
		memcpy(&t, b + i, 2);
		memcpy(&f, b + i + 2, 2);
		memcpy(&m, b + i + 4, 4);
		if (t == 0 && f == 0x4000 && (m & 0x001fffff) == 0x00120081)
			printf("ondisk %s +0x%zx: everyone@ allow mask 0x%08x\n",
			    argv[2] ? argv[2] : argv[1], i, m);
	}
	return (0);
}
