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
#	A file can be committed so that all that can be done to it is to append.
#
# STRATEGY:
#	1. Check that appending works, and nothing else, also with descriptors
#	   from before the commit
#	2. Check that what was appended is protected from a rollback, and is
#	   replayed after a crash
#	3. Commit the file for good, and check that it cannot be appended to
#	4. Send it while it grows, encrypted and raw too, and check that the
#	   receiving side refuses a file that begins with something else
#

verify_runnable "global"

typeset POOL=${TESTPOOL}append
typeset FS=$POOL/fs
typeset DIR=/$POOL/fs
typeset SLOG=$TEST_BASE_DIR/worm_append.slog
typeset DATA=$TEST_BASE_DIR/worm_append.data
typeset EXPECT=$TEST_BASE_DIR/worm_append.expect
typeset KEY=$TEST_BASE_DIR/worm_append.key
typeset STREAM=$TEST_BASE_DIR/worm_append.stream

function cleanup
{
	worm_pool_destroy $POOL
	rm -f $SLOG $DATA $EXPECT $KEY $STREAM
}

function append # path bs count
{
	log_must dd if=/dev/urandom of=$DATA bs=$2 count=$3
	log_must eval "cat $DATA >>$1"
	log_must eval "cat $DATA >>$EXPECT"
}

log_onexit cleanup
log_assert "Files can be committed so that they can only be appended to"

worm_pool_create $POOL -O mountpoint=/$POOL
log_must truncate -s 128m $SLOG
log_must zpool add $POOL log $SLOG
worm_create $FS -o sync=always
log_must dd if=/dev/zero of=$DIR/first conv=fdatasync,fsync bs=1 count=1

# nothing but appending works
typeset ops="write ftruncate extend truncate open_trunc mmap mprotect"
ops+=" punch copy chmod fchmod chown utimes link unlink rename"
is_linux && ops+=" setxattr"
worm_mkfile $DIR/other
for op in $ops; do
	worm_mkfile $DIR/$op
	typeset print="$(xxh128digest $DIR/$op)"
	worm_try -c "zfs worm append -r 1h $DIR/$op" $op $DIR/$op $DIR/other
	log_must test $? -eq 1
	log_must test "$(worm_state $DIR/$op)" = "append"
	log_must test "$(xxh128digest $DIR/$op)" = "$print"
done
worm_mkfile $DIR/fd
log_must worm_try -c "zfs worm append -r 1h $DIR/fd" append $DIR/fd $DIR/other

log_must zfs snapshot $FS@before
log_must dd if=/dev/urandom of=$DIR/log bs=1000 count=1
log_must cp $DIR/log $EXPECT
log_must zfs worm append -r 1h $DIR/log
append $DIR/log 100 3
append $DIR/log 1M 1
append $DIR/log 777 1
log_must cmp $DIR/log $EXPECT
log_mustnot zfs worm fingerprint $DIR/log
log_mustnot eval "echo x >$DIR/log"
log_mustnot dd if=/dev/zero of=$DIR/log bs=1 count=1 conv=notrunc
log_mustnot worm_try unlink $DIR/log
log_must cmp $DIR/log $EXPECT

# rollback
log_must zfs snapshot $FS@a
append $DIR/log 500 1
log_must zpool sync $POOL
log_mustnot zfs rollback $FS@a
log_must cmp $DIR/log $EXPECT

# replay
log_must zpool sync $POOL
log_must zpool freeze $POOL
append $DIR/log 3000 2
log_must zfs unmount $FS
log_must zpool export $POOL
log_must zpool import -f -d $TEST_BASE_DIR $POOL
log_must cmp $DIR/log $EXPECT
log_must test "$(worm_state $DIR/log)" = "append"

# for good
log_must zfs worm append -r 2h $DIR/log
log_mustnot zfs worm append -r 1h $DIR/log
log_must test "$(worm_state $DIR/log)" = "append"
typeset expiry=$(worm_expiry $DIR/log)
log_must zfs set wormretention=60 $FS
log_must zfs worm commit $DIR/log
log_must test "$(worm_state $DIR/log)" = "retained"
log_must test "$(worm_expiry $DIR/log)" = "$expiry"
log_mustnot eval "echo x >>$DIR/log"
log_mustnot zfs worm append -r 3h $DIR/log
log_must cmp $DIR/log $EXPECT
log_must test $(worm_log_count $POOL append $FS) -ge 1
log_must test $(worm_log_count $POOL commit $FS) -eq 1

# sending
log_must eval "echo password >$KEY"
for mode in plain encrypted raw; do
	typeset src=$POOL/$mode dst=$POOL/$mode.recv
	typeset opts="" sendopts="" recvopts="-o readonly=on"

	if [[ $mode != "plain" ]]; then
		opts="-o encryption=on -o keyformat=passphrase"
		opts+=" -o keylocation=file://$KEY"
	fi
	[[ $mode == "encrypted" ]] && recvopts+=" ${opts/-o encryption=on/}"
	[[ $mode == "encrypted" ]] && recvopts+=" -o encryption=on"
	[[ $mode == "raw" ]] && sendopts="-w"

	worm_create $src $opts
	log_must dd if=/dev/urandom of=/$src/log bs=1000 count=1
	log_must cp /$src/log $EXPECT
	log_must zfs worm append -r 25 /$src/log
	log_must zfs snapshot $src@1
	log_must eval "zfs send $sendopts $src@1 | zfs receive $recvopts $dst"
	append /$src/log 1000 5
	log_must zfs snapshot $src@2
	append /$src/log 128k 5
	append /$src/log 1000 1
	log_must zfs snapshot $src@3
	append /$src/log 1000 1
	log_must zfs snapshot $src@4
	for i in 2 3 4; do
		log_must eval "zfs send $sendopts -i @$((i - 1)) $src@$i |
		    zfs receive $dst"
	done
	if [[ $mode == "raw" ]]; then
		log_must zfs load-key -L file://$KEY $dst
		log_must zfs mount $dst
	fi
	log_must cmp /$dst/log $EXPECT
	log_must test "$(worm_state /$dst/log)" = "append"

	#
	# Have a file that expires earlier on the sending side, see worm_recv,
	# and replace it there with one that has the same object number.
	#
	src=$POOL/$mode.src dst=$POOL/$mode.dst
	worm_create $src $opts
	log_must dd if=/dev/urandom of=/$src/log bs=128k count=6
	log_must cp /$src/log $EXPECT
	log_must zfs worm append -r 20 /$src/log
	log_must zfs snapshot $src@1
	log_must eval "zfs send $sendopts $src@1 >$STREAM"
	log_must sleep 15
	log_must eval "zfs receive $recvopts $dst <$STREAM"

	typeset obj=$(get_objnum /$src/log)
	while [[ $(worm_remaining /$src/log) != "0" ]]; do
		sleep 1
	done
	log_must rm /$src/log
	log_must zfs unmount $src
	log_must zpool sync $POOL
	log_must zfs mount $src
	log_must dd if=/dev/urandom of=/$src/log bs=128k count=7
	log_must test $(get_objnum /$src/log) -eq $obj
	log_must zfs worm append -r 2h /$src/log
	log_must zfs snapshot $src@2
	log_mustnot eval "zfs send $sendopts -i @1 $src@2 | zfs receive $dst"
	if [[ $mode == "raw" ]]; then
		log_must zfs load-key -L file://$KEY $dst
		log_must zfs mount $dst
	fi
	log_must cmp /$dst/log $EXPECT
done

log_pass "Files can be committed so that they can only be appended to"
