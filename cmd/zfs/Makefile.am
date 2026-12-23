# SPDX-License-Identifier: CDDL-1.0
zfs_CFLAGS = $(AM_CFLAGS) $(LIBCRYPTO_CFLAGS)

sbin_PROGRAMS   += zfs
CPPCHECKTARGETS += zfs

zfs_SOURCES = \
	%D%/zfs_iter.c \
	%D%/zfs_iter.h \
	%D%/zfs_main.c \
	%D%/zfs_project.c \
	%D%/zfs_projectutil.h \
	%D%/zfs_util.h \
	%D%/zfs_worm.c \
	%D%/zfs_worm_fingerprint.c \
	%D%/zfs_worm_log.c \
	%D%/zfs_wormutil.h

zfs_LDADD = \
	libzfs.la \
	libzfs_core.la \
	libnvpair.la

zfs_LDADD += $(LIBCRYPTO_LIBS)

if BUILD_FREEBSD
zfs_LDADD += -lgeom -ljail
endif
