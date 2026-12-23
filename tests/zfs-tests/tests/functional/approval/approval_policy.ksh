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
#	The policy can only be changed by the approvers, and only good signatures of
#	their keys count.
#
# STRATEGY:
#	1. Refuse signatures by other keys, for other texts and namespaces.
#	2. Refuse policies with unusable keys.
#	3. Change the policy with the old and the new keys signing.
#	4. What was approved under the old policy is dropped.
#

verify_runnable "global"

log_assert "Only the approvers can change the policy"
log_onexit appr_cleanup

appr_setup

log_must zfs snapshot $PROT@s
appr_enroll

# Not an approver.
appr_ask request $APPR_POOL destroy $PROT@s
typeset -i id=$ID
log_must appr_sign_text $id d
log_mustnot_expect "not one of the approvers" zpool approval approve \
    $APPR_POOL $id $APPR_DIR/text.sig

# The signature for another request, for a changed text, or for another use.
appr_ask request $APPR_POOL destroy $PROT@s
log_must appr_sign_text $ID a
log_mustnot_expect "not good" zpool approval approve $APPR_POOL $id \
    $APPR_DIR/text.sig
log_must zpool approval cancel $APPR_POOL $ID
log_must eval "zpool approval show $APPR_POOL $id | \
    sed 's/@s/@t/' > $APPR_DIR/text"
log_must rm -f $APPR_DIR/text.sig
log_must ssh-keygen -q -Y sign -n zfs-approval -f $APPR_DIR/a $APPR_DIR/text
log_mustnot_expect "not good" zpool approval approve $APPR_POOL $id \
    $APPR_DIR/text.sig
log_must eval "zpool approval show $APPR_POOL $id > $APPR_DIR/text"
log_must rm -f $APPR_DIR/text.sig
log_must ssh-keygen -q -Y sign -n file -f $APPR_DIR/a $APPR_DIR/text
log_mustnot_expect "namespace" zpool approval approve $APPR_POOL $id \
    $APPR_DIR/text.sig
# Even when the command is made to believe that the namespace is right.
python3 -c "
import base64
lines = open('$APPR_DIR/text.sig').read().split()
b = base64.b64decode(''.join(lines[3:-3]))
assert b'\\0\\0\\0\\4file' in b
b = b.replace(b'\\0\\0\\0\\4file', b'\\0\\0\\0\\14zfs-approval')
print('-----BEGIN SSH SIGNATURE-----')
print(base64.b64encode(b).decode())
print('-----END SSH SIGNATURE-----')
" > $APPR_DIR/forged || log_fail "cannot change the namespace"
log_must mv $APPR_DIR/forged $APPR_DIR/text.sig
log_mustnot_expect "not good" zpool approval approve $APPR_POOL $id \
    $APPR_DIR/text.sig
appr_refused zfs destroy $PROT@s

# The same key twice, a key of low order, and more approvers than keys.
log_mustnot zpool approval policy -n 2 $APPR_POOL $APPR_DIR/{a,a}.pub
python3 -c "
import base64
k = b'\0\0\0\13ssh-ed25519\0\0\0\40' + b'\1' + b'\0' * 31
print('ssh-ed25519', base64.b64encode(k).decode())
" > $APPR_DIR/weak.pub || log_fail "cannot make a weak key"
log_mustnot zpool approval policy -n 1 $APPR_POOL $APPR_DIR/weak.pub
log_mustnot zpool approval policy -n 3 $APPR_POOL $APPR_DIR/{a,b}.pub

# From a, b, c to b, c, d: two of the old ones and the new one have to sign.
appr_sign $id a b
log_must test "$(appr_status $id)" = approved
appr_ask policy -n 2 $APPR_POOL $APPR_DIR/{b,c,d}.pub
appr_sign $ID d a
log_must eval "zpool approval status $APPR_POOL | \
    grep -q \"$(cut -d' ' -f2 $APPR_DIR/a.pub)\""
appr_sign $ID b
log_mustnot eval "zpool approval status $APPR_POOL | \
    grep -q \"$(cut -d' ' -f2 $APPR_DIR/a.pub)\""
log_must test -z "$(appr_status $id)"
appr_refused zfs destroy $PROT@s

appr_ask request $APPR_POOL destroy $PROT@s
log_must appr_sign_text $ID a
log_mustnot zpool approval approve $APPR_POOL $ID $APPR_DIR/text.sig
appr_sign $ID c d
log_must zfs destroy $PROT@s

# There is an end to the number of open requests.
log_must zfs snapshot $PROT@s
typeset -i i
for ((i = 0; i < 32; i++)); do
	appr_ask request $APPR_POOL destroy $PROT@s
done
log_mustnot_expect "too many" zpool approval request $APPR_POOL \
    destroy $PROT@s
log_must zpool approval cancel $APPR_POOL $ID
appr_ask policy -d $APPR_POOL
appr_sign $ID b c
log_must test "$(appr_feature)" = enabled

log_pass "Only the approvers can change the policy"
