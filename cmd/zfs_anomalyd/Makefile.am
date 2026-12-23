# SPDX-License-Identifier: CDDL-1.0
sbin_PROGRAMS   += zfs_anomalyd
CPPCHECKTARGETS += zfs_anomalyd

zfs_anomalyd_SOURCES = \
	%D%/anomaly_score.c \
	%D%/anomaly_score.h \
	%D%/zfs_anomalyd.c

zfs_anomalyd_LDADD = \
	libzfs.la \
	libzfs_core.la \
	libnvpair.la

nodist_zfsexec_SCRIPTS = \
	%D%/zfs-anomaly-notify

SUBSTFILES        += $(nodist_zfsexec_SCRIPTS)
SHELLCHECKSCRIPTS += $(nodist_zfsexec_SCRIPTS)
$(call SHELLCHECK_OPTS,$(nodist_zfsexec_SCRIPTS)): SHELLCHECK_SHELL = sh
