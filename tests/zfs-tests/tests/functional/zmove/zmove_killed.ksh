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
# https://www.illumos.org/license/CDDL.
#

#
# Copyright (c) 2026, Showta Ishizaki
#

. $STF_SUITE/tests/functional/zmove/zmove.kshlib

#
# DESCRIPTION:
#	No matter when zmove is killed, the dataset stays in service, and
#	zmove recover and start can continue.
#
# STRATEGY:
#	1. Start to move a file system and a volume in use, and kill zmove after
#	   a random time, many times
#	2. Recover, and verify that exactly one of the two is writable and
#	   that the writer has not failed
#	3. Verify that zmove abort leaves nothing behind
#

verify_runnable "global"
log_onexit cleanup_zmove
log_assert "zmove can be killed at any time"

function in_service # dataset
{
	[[ $(get_prop readonly $1) == off ]] || return 1
	[[ $(get_prop type $1) == volume ]] || [[ $(get_prop mounted $1) == yes ]]
}

fs=$SRCPOOL/kill
vol=$SRCPOOL/killvol
log_must zfs create $fs
log_must zfs create -V 64M $vol
block_device_wait /dev/zvol/$vol
mnt=$(get_prop mountpoint $fs)

for src in $fs $vol; do
	target=$mnt/file
	[[ $src == $vol ]] && target=$(readlink -f /dev/zvol/$vol)
	dst=$DSTPOOL/${src##*/}
	rm -f $LEDGER
	start_writer $target
	typeset -i moved=0 round=0

	while ((round++ < 40)); do
		timeout -s KILL $((RANDOM % 25 / 10.0 + 0.05)) \
		    zmove start -i 0.1 $src $dst
		rc=$?
		check_writer
		if ((rc != 0)); then
			zmove recover $src
			rc=$?
		fi
		if ((rc == 0)) && datasetexists $dst && in_service $dst; then
			log_mustnot in_service $src
			((moved++))
			log_must zfs destroy -r $src
			t=$src
			src=$dst
			dst=$t
		else
			log_must in_service $src
		fi
	done
	log_note "moved $moved times in $((round - 1)) rounds"
	sleep 1
	stop_writer
	[[ $src == $DSTPOOL/killvol || $src == $SRCPOOL/killvol ]] &&
	    target=/dev/zvol/$src
	log_must dataset_move verify $target $LEDGER
	((moved > 0)) || log_fail "it was never moved"

	if [[ $(zfs get -Ho value org.openzfs.zmove:phase $src) == - ]]; then
		timeout -s KILL 0.8 zmove start -w -i 0.1 $src $dst
		zmove recover $src
	fi
	log_must zmove abort $src
	log_mustnot datasetexists $dst
	log_must test -z "$(zfs list -Ho name -d 1 -t snapshot $src)"
	log_mustnot eval "zfs get -Ho property all $src | grep openzfs.zmove"
	check_moved $src $target
	# It may be mounted below the other pool, which can't be exported then.
	log_must_busy zfs destroy -r $src
done

log_pass "zmove can be killed at any time"
