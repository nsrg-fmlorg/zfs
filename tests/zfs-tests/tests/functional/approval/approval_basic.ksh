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
#	A protected dataset can be destroyed once enough approvers have signed
#	for it, and only once.  Nothing changes on a pool without a policy.
#
# STRATEGY:
#	1. Without a policy, everything goes on as ever.
#	2. Put a policy in force; all of its keys have to sign.
#	3. A destroy is refused before, and with too few signatures.
#	4. It works after the second signature, and uses the approval up.
#	5. Remove the policy, and everything is as before.
#

verify_runnable "global"

log_assert "Destroying a protected dataset takes the approval of others"
log_onexit appr_cleanup

appr_setup

# No policy: the property alone does nothing, and the feature is not in use.
log_must zfs create $PROT/free
log_must zfs snapshot $PROT/free@s
log_must zfs destroy $PROT/free@s
log_must zfs destroy $PROT/free
log_must test "$(appr_feature)" = enabled
log_mustnot zpool approval request $APPR_POOL destroy $PROT
log_must test "$(appr_feature)" = enabled

log_must zfs create $PROT/fs
log_must zfs snapshot $PROT/fs@s
log_must zfs snapshot $OPEN@s

appr_ask policy -n 2 $APPR_POOL $APPR_DIR/{a,b,c}.pub
appr_sign $ID a b
# c has not shown yet that somebody has its private key.
log_must eval "zpool approval status $APPR_POOL | grep -q 'policy: none'"
log_must zfs snapshot $PROT/fs@t
log_must zfs destroy $PROT/fs@t
appr_sign $ID c
log_must eval "zpool approval status $APPR_POOL | grep -q 'policy: 2 of 3'"
log_must test "$(appr_feature)" = active

# What is not protected is as free as before.
log_must zfs destroy $OPEN@s

appr_refused zfs destroy $PROT/fs@s
appr_ask request $APPR_POOL destroy $PROT/fs@s
appr_refused zfs destroy $PROT/fs@s
appr_sign $ID a
appr_refused zfs destroy $PROT/fs@s
# The same person twice is not two people.
log_must appr_sign_text $ID a
log_mustnot_expect "already" zpool approval approve $APPR_POOL $ID \
    $APPR_DIR/text.sig
appr_refused zfs destroy $PROT/fs@s
appr_sign $ID c
log_must test "$(appr_status $ID)" = approved
log_must zfs destroy $PROT/fs@s
appr_gone $PROT/fs@s
log_must test -z "$(appr_status $ID)"

# The same name again is something else, and the approval is gone anyway.
log_must zfs snapshot $PROT/fs@s
appr_refused zfs destroy $PROT/fs@s
log_mustnot zpool approval approve $APPR_POOL $ID $APPR_DIR/text.sig

appr_ask policy -d $APPR_POOL
appr_sign $ID a
log_must test "$(appr_feature)" = active
appr_sign $ID b
log_must test "$(appr_feature)" = enabled
log_must zfs destroy $PROT/fs@s

log_pass "A protected dataset is destroyed with an approval, and once"
