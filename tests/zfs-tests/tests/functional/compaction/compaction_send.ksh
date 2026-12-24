#!/bin/ksh -p
# SPDX-License-Identifier: CDDL-1.0
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# https://opensource.org/license/CDDL-1.0.
#

#
# Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/tests/functional/compaction/compaction.kshlib

#
# DESCRIPTION:
#	Datasets with packed blocks can be sent and received, also compressed,
#	raw and incrementally.
#

verify_runnable "global"
log_assert "Datasets with packed blocks can be sent and received."
log_onexit compaction_cleanup

compaction_pool 3 12 raidz1
typeset key=$TEST_BASE_DIR/compaction.sums.key
log_must eval "head -c 32 /dev/urandom > $key"

log_must zfs create -o compaction=all $TESTPOOL/plain
log_must zfs create -o compaction=all -o encryption=on -o keyformat=raw \
    -o keylocation=file://$key $TESTPOOL/crypt

for fs in plain crypt; do
	mixed_files /$TESTPOOL/$fs/a
	# Something to compress
	log_must eval "od -v -tx1 /dev/urandom | head -c 1M | \
	    split -a 4 -b 3000 - /$TESTPOOL/$fs/c."
	log_must zfs snapshot $TESTPOOL/$fs@1
	log_must eval "find /$TESTPOOL/$fs/a -type f -name '*[a-m]' | xargs rm"
	mixed_files /$TESTPOOL/$fs/b
	log_must zfs snapshot $TESTPOOL/$fs@2
	save_sums /$TESTPOOL/$fs

	for opt in "" "-c" "-Lec" "-w"; do
		[[ $fs == "crypt" && $opt != "-w" && -n $opt ]] && continue
		for value in off all; do
			log_must eval "zfs send $opt $TESTPOOL/$fs@1 | \
			    zfs recv -o compaction=$value $TESTPOOL/recv"
			log_must eval "zfs send $opt -i @1 $TESTPOOL/$fs@2 | \
			    zfs recv $TESTPOOL/recv"
			if [[ $fs == "crypt" && $opt == "-w" ]]; then
				log_must zfs load-key -L file://$key \
				    $TESTPOOL/recv
				log_must zfs mount $TESTPOOL/recv
			fi
			check_sums /$TESTPOOL/recv
			log_note "$fs '$opt' $value:" \
			    "$(get_prop used $TESTPOOL/recv)"
			log_must zfs destroy -r $TESTPOOL/recv
		done
	done
done

log_must zpool export $TESTPOOL
log_must zpool import -d $COMPACTION_DIR -l $TESTPOOL
check_sums /$TESTPOOL/crypt
check_scrub

log_pass "Datasets with packed blocks can be sent and received."
