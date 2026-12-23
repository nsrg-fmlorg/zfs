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
# Copyright (c) 2026 by Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/tests/functional/dedup/dedup_autopause.kshlib

#
# DESCRIPTION:
#	Dedup is paused if it does not find duplicates, and resumed if it does.
#	Blocks deduplicated earlier stay intact and are freed correctly.
#
# STRATEGY:
#	1. Check that nothing happens with dedup_autopause off.
#	2. Write unique data and check that dedup gets paused.
#	3. Check that the table hardly grows, also after an import.
#	4. Read and remove data that was deduplicated before.
#	5. Write duplicates and check that dedup is resumed, and works.
#	6. Check that turning the property off resumes dedup.
#

verify_runnable "global"
log_onexit autopause_cleanup
log_assert "Dedup is paused and resumed depending on what it saves"

autopause_setup
log_must test "$(get_pool_prop dedup_autopause $DAPOOL)" = off
log_mustnot zpool set dedup_autopause=2 $DAPOOL
log_mustnot zpool set dedup_paused=on $DAPOOL

write_unique old 32
log_must dd if=/$DAFS/old of=/$DAFS/old.copy bs=1M status=none
write_unique off 96
check_paused off
typeset sum=$(xxh128digest /$DAFS/old)

log_note "Pause"
log_must zpool set dedup_autopause=on $DAPOOL
log_must zpool events -c
typeset -i entries=$(ddt_entries)
write_unique a 32
check_paused off
write_unique b 48
check_paused on
log_must test $(($(ddt_entries) - entries)) -ge 640
log_must eval "zpool events $DAPOOL | grep -q dedup_paused"
log_must eval "zpool history -i $DAPOOL | grep -q 'dedup paused'"
log_must eval "zpool status -D $DAPOOL | grep -q 'dedup: paused'"

log_note "One in four of 768 blocks is still deduplicated"
entries=$(ddt_entries)
write_unique c 96
check_paused on
typeset -i added=$(($(ddt_entries) - entries))
log_note "$added entries added"
log_must test $added -ge 100 -a $added -le 300

log_note "The state is kept over an import"
check_da
check_paused on
entries=$(ddt_entries)
write_unique d 64
log_must test $(($(ddt_entries) - entries)) -le 220

log_note "Blocks deduplicated before"
log_must test "$(xxh128digest /$DAFS/old.copy)" = "$sum"
typeset -i saved=$(get_pool_prop dedupsaved $DAPOOL)
log_must test $saved -ge $((32 * 1048576))
log_must rm /$DAFS/old
sync_da
log_must test "$(xxh128digest /$DAFS/old.copy)" = "$sum"
log_must rm /$DAFS/old.copy
sync_da
check_da

log_note "Resume"
log_must zpool events -c
write_unique e 96
check_paused on
for i in 1 2; do
	log_must dd if=/$DAFS/e of=/$DAFS/e.$i bs=1M status=none
	sync_da
done
check_paused off
log_must eval "zpool events $DAPOOL | grep -q dedup_resumed"
write_unique f 32
saved=$(get_pool_prop dedupsaved $DAPOOL)
log_must dd if=/$DAFS/f of=/$DAFS/f.copy bs=1M status=none
sync_da
log_must test $(($(get_pool_prop dedupsaved $DAPOOL) - saved)) -ge \
    $((31 * 1048576))
check_da

log_note "Off resumes at once"
write_unique g 160
write_unique h 160
check_paused on
log_must zpool set dedup_autopause=off $DAPOOL
sync_da
check_paused off
entries=$(ddt_entries)
write_unique i 32
log_must test $(($(ddt_entries) - entries)) -ge 256

log_must zfs destroy $DAFS
sync_da
log_must zpool wait -t free $DAPOOL
sync_da
check_da
log_must test $(ddt_entries) -le 8

log_pass "Dedup is paused and resumed depending on what it saves"
