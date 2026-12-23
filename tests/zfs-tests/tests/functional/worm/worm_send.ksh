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
# Copyright (c) 2026, Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/tests/functional/worm/worm.kshlib

#
# DESCRIPTION:
#	Files that are sent to another pool are retained there for no less
#	time than was left, whatever the clocks of the pools say.
#
# STRATEGY:
#	1. Create pools with clocks that are behind and ahead of the source
#	2. Send full and incremental streams, encrypted and raw, over more
#	   than one pool and back again
#	3. Check that a pool without the feature refuses them
#

verify_runnable "global"

typeset pools="worm_old worm_src worm_new"
typeset key=$TEST_BASE_DIR/worm_send.key

function cleanup
{
	worm_pool_destroy $pools worm_nofeat
	rm -f $key
}
log_onexit cleanup
log_assert "Sending WORM files does not shorten their retention"

#
# Check that a file is retained on the other side, for not less than on this
# side.  This side is looked at last, so that time passing cannot help.
#
function check_file # source target
{
	typeset -i there=$(worm_remaining $2)
	typeset -i here=$(worm_remaining $1)

	log_note "$1: $here left, $2: $there left"
	log_must test "$(worm_state $2)" = "retained"
	log_must test $there -ge $here
	log_must test $there -le $((here + 60))
	log_must cmp $1 $2
	log_mustnot worm_try unlink $2
	log_mustnot worm_try write $2
}

# worm_old has the oldest clock, and that of worm_new is the youngest.
for pool in $pools; do
	worm_pool_create $pool
	worm_create $pool/clock
	log_must sleep 10
done
log_must eval "echo password > $key"

for raw in "" "-w"; do
	SRC=worm_src/fs
	typeset opts=""
	[[ -n $raw ]] && opts="-o encryption=on -o keyformat=passphrase
	    -o keylocation=file://$key"

	worm_create $SRC $opts
	worm_mkcommitted /$SRC/one 1000
	log_must zfs snapshot $SRC@1
	worm_mkcommitted /$SRC/two 2000
	worm_mkfile /$SRC/plain
	log_must zfs snapshot $SRC@2
	log_must zfs worm commit -r 3000 /$SRC/one
	log_must rm /$SRC/plain
	worm_mkcommitted /$SRC/three 1500
	log_must zfs snapshot $SRC@3

	for pool in worm_old worm_new; do
		log_must eval "zfs send $raw $SRC@1 | zfs recv $pool/fs"
		if [[ -n $raw ]]; then
			log_must test "$(get_prop keystatus $pool/fs)" = \
			    "unavailable"
		fi
		log_must eval "zfs send $raw -i @1 $SRC@2 | zfs recv $pool/fs"
		log_must eval "zfs send $raw -i @2 $SRC@3 | zfs recv $pool/fs"
		if [[ -n $raw ]]; then
			log_must zfs load-key -L file://$key $pool/fs
			log_must zfs mount $pool/fs
		fi
		log_must mounted $pool/fs
		for file in one two three; do
			check_file /$SRC/$file /$pool/fs/$file
		done
		log_mustnot test -e /$pool/fs/plain
		log_must test "$(get_prop worm $pool/fs)" = "enterprise"
	done

	# from the pool with the old clock to the one with the new one, and back
	log_must eval "zfs send $raw worm_old/fs@3 | zfs recv worm_new/hop2"
	log_must eval "zfs send $raw worm_new/hop2@3 | zfs recv worm_src/hop3"
	for ds in worm_new/hop2 worm_src/hop3; do
		if [[ -n $raw ]]; then
			log_must zfs load-key -L file://$key $ds
			log_must zfs mount $ds
		fi
		check_file /$SRC/one /$ds/one
	done

	# This is known without the key, too.
	log_must zfs destroy worm_new/hop2@3
	if [[ -n $raw ]]; then
		log_must zfs unmount worm_new/hop2
		log_must zfs unload-key worm_new/hop2
	fi
	log_mustnot zfs destroy worm_new/hop2

	# and into the file system where it all started
	worm_mkcommitted /worm_new/fs/four 1200
	log_must zfs snapshot worm_new/fs@4
	log_must eval "zfs send $raw -i @3 worm_new/fs@4 | zfs recv -F $SRC"
	check_file /worm_new/fs/four /$SRC/four
	check_file /worm_new/fs/one /$SRC/one

	worm_destroy worm_old/fs worm_new/fs worm_src/hop3 $SRC
	[[ -n $raw ]] && log_must zfs load-key -L file://$key worm_new/hop2
	worm_destroy worm_new/hop2
done

worm_pool_create worm_nofeat -o feature@worm=disabled
log_mustnot zfs create -o worm=enterprise worm_nofeat/fs
worm_create worm_src/fs
worm_mkcommitted /worm_src/fs/file 1000
log_must zfs snapshot worm_src/fs@1
log_mustnot eval "zfs send worm_src/fs@1 | zfs recv worm_nofeat/fs"

log_pass "Sending WORM files does not shorten their retention"
