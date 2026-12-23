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
# Copyright (c) 2026, Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/tests/functional/approval/approval.kshlib

#
# DESCRIPTION:
#	An approval is good until it expires or is cancelled, and setting the
#	clock back does not bring it back.
#
# STRATEGY:
#	1. Let an approved request expire.
#	2. Cancel an approved request.
#	3. Set the clock back to before a request was made.
#

verify_runnable "global"

log_assert "An approval ends when it expires or is cancelled"
log_onexit appr_cleanup

appr_setup

function restore_clock
{
	[[ -n $shifted ]] && date -s "@$(($(date +%s) + 7200))"
	shifted=
	appr_cleanup
}
typeset shifted=
log_onexit restore_clock

log_must zfs snapshot $PROT@s
log_must zfs snapshot $PROT@t
appr_enroll

log_mustnot zpool approval request -t 59 $APPR_POOL destroy $PROT@s
log_mustnot zpool approval request -t 8d $APPR_POOL destroy $PROT@s
appr_ask request -t 60 $APPR_POOL destroy $PROT@s
appr_sign $ID a b
appr_ask request -t 60 $APPR_POOL destroy $PROT@t
log_must appr_sign_text $ID a
log_must sleep 62
appr_refused zfs destroy $PROT@s
log_mustnot_expect "expired" zpool approval approve $APPR_POOL $ID \
    $APPR_DIR/text.sig
appr_exists $PROT@s

appr_grant destroy $PROT@s
log_must zpool approval cancel $APPR_POOL $ID
log_mustnot zpool approval cancel $APPR_POOL $ID
appr_refused zfs destroy $PROT@s

appr_grant destroy $PROT@s
log_must eval "date -s @$(($(date +%s) - 7200)) >/dev/null"
shifted=yes
appr_refused zfs destroy $PROT@s
log_must eval "date -s @$(($(date +%s) + 7200)) >/dev/null"
shifted=
log_must zfs destroy $PROT@s

log_pass "An approval ends when it expires or is cancelled"
