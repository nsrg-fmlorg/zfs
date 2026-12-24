# SPDX-License-Identifier: CDDL-1.0
sbin_PROGRAMS   += zcoldd
CPPCHECKTARGETS += zcoldd

zcoldd_CFLAGS = $(AM_CFLAGS) $(ZCOLDD_CFLAGS)

zcoldd_SOURCES = \
	%D%/nbd.c \
	%D%/nbd.h \
	%D%/s3.c \
	%D%/s3.h \
	%D%/store.c \
	%D%/store.h \
	%D%/zcoldd.c

zcoldd_LDADD = $(ZCOLDD_LIBS) $(ZLIB_LIBS) -lpthread
