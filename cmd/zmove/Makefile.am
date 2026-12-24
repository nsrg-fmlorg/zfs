# SPDX-License-Identifier: CDDL-1.0
sbin_PROGRAMS   += zmove
CPPCHECKTARGETS += zmove

zmove_CPPFLAGS = $(AM_CPPFLAGS) -DZMOVE_HOOKDIR=\"$(zfsexecdir)/zmove.d\"

zmove_SOURCES = \
	%D%/zmove.c \
	%D%/zmove.h \
	%D%/zmove_exec.c

zmove_LDADD = \
	libzfs.la \
	libzfs_core.la \
	libnvpair.la

zmovehookdir = $(zfsexecdir)/zmove.d
dist_zmovehook_SCRIPTS = \
	%D%/hooks/nfs \
	%D%/hooks/nvmet
dist_zmovehook_DATA = \
	%D%/hooks/common
SHELLCHECKSCRIPTS += $(dist_zmovehook_SCRIPTS)
