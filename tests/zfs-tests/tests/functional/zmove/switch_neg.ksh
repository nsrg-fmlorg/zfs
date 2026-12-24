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
#	A dataset can't be switched to one that differs, is in use, or can't be
#	read, and it stays in use as it was if that fails.
#
# STRATEGY:
#	1. Try to switch a mounted file system and an open volume to what is
#	   not a copy of it, for various reasons
#	2. Verify that the writer goes on on the source
#

verify_runnable "global"

function cleanup
{
	zinject -c all >/dev/null
	cleanup_zmove
}

function refused # error arguments
{
	typeset want=$1 out
	shift

	out=$(dataset_move switch "$@" 2>&1) &&
	    log_fail "switch $* succeeded"
	log_note "switch $*: $out"
	[[ $out == *"$want"* ]] || log_fail "expected $want"
	check_writer
}

log_onexit cleanup
log_assert "A dataset can only be switched to its copy"

fs=$SRCPOOL/neg
vol=$SRCPOOL/negvol
log_must zfs create $fs
log_must zfs create -V 64M $vol
block_device_wait /dev/zvol/$vol

for src in $fs $vol; do
	target=/$fs/file
	set -A inactive -- -o canmount=noauto
	if [[ $src == $vol ]]; then
		target=/dev/zvol/$vol
		set -A inactive -- -o volmode=none
	fi
	dst=$DSTPOOL/${src##*/}
	rm -f $LEDGER
	log_must zfs snapshot $src@first
	log_must eval "zfs send $src@first | zfs recv -u -o readonly=on \
	    ${inactive[*]} $dst"
	start_writer $target

	refused "Text file busy" $src $dst
	refused "Invalid argument" $src $src
	refused "Invalid argument" $src $dst readonly=7
	refused "Invalid argument" $src $dst quota=1
	[[ $src == $vol ]] || refused "No such file" $dst $src

	hold_and_copy $src $dst
	refused "No such file" $src $DSTPOOL/none
	log_must zfs snapshot $src@more
	refused "Invalid cross-device link" $src $dst
	log_must zfs destroy $src@more
	log_must zfs snapshot $dst@more
	refused "Invalid cross-device link" $src $dst
	log_must zfs destroy $dst@more

	other=$SRCPOOL/neg
	[[ $src == $fs ]] && other=$SRCPOOL/negvol
	refused "" $src $other

	if [[ $src == $fs ]]; then
		log_must zfs set readonly=off mountpoint=$TEST_BASE_DIR/zmove.neg $dst
		log_must zfs mount $dst
		refused "busy" $src $dst
		log_must zfs unmount $dst
		log_must zfs mount $dst
		log_must touch $TEST_BASE_DIR/zmove.neg/x
		log_must zfs unmount $dst
		refused "Text file busy" $src $dst
	fi
	release_writes
	sleep 1
	stop_writer
	log_must dataset_move verify $target $LEDGER
done

log_pass "A dataset can only be switched to its copy"
