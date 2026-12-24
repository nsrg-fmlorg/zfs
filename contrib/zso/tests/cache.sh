#!/bin/bash
# The cache: cache.sh [test...]
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
T=$T/cache; KEY=$T/key
PY="python3 $HERE/t.py"
P=zsoc PORT=7878 L=4
O=$T/o C=$T/c
SRV= CLI=

server() { # options
	"$BIN/zsod" -k "$KEY" -L $L "$@" "$O" > "$T/zsod.out" 2>> "$T/zsod.log" &
	SRV=$!
	wait_for "$T/zsod.out" "zsod: ready"
}
client() { # options
	# The options may ask for another store.
	"$BIN/zcachefs" -k "$KEY" -c "$T/store" "$@" 127.0.0.1:$PORT "$C" \
	    > "$T/zcachefs.out" 2>> "$T/zcachefs.log" &
	CLI=$!
	wait_for "$T/zcachefs.out" "zcachefs: ready"
}
stop_server() { # signal
	[ -n "$SRV" ] && kill "$1" $SRV 2>/dev/null; wait $SRV 2>/dev/null; SRV=
}
gone() { flock -w $((L + 3)) "$1" true; }	# and its guard, too
stop_client() {
	[ -n "$CLI" ] || return
	umount -l "$C" 2>/dev/null; kill $CLI 2>/dev/null
	wait $CLI 2>/dev/null; CLI=
}
stop_all() { stop_client; stop_server -TERM; gone "$O"; }
setup() {
	rm -rf "${T:?}"; mkdir -p "$T/store" "$C" "$T/img"; chmod 700 "$T/store"
	make_key; truncate -s 768M "$T/img/a"
	zpool create -O mountpoint="$O" $P "$T/img/a"
	echo 3600 > /sys/module/zfs/parameters/zfs_txg_timeout
}
teardown() {
	stop_all; zpool destroy -f $P 2>/dev/null
	echo 5 > /sys/module/zfs/parameters/zfs_txg_timeout
}
counter() { getfattr --only-values -n user.zcache.state "$C" 2>/dev/null; }

t_basic() {
	server; mkdir "$O/d"; echo one > "$O/d/f"; ln -s f "$O/d/l"
	head -c 5000000 /dev/urandom > "$O/d/big"; mkfifo "$O/d/p"
	: > "$O/d/empty"; truncate -s 3M "$O/d/hole"
	for i in $(seq 1500); do echo "$i" > "$O/d/n$i"; done
	client; sleep 1.5
	same "contents" one "$(cat "$C/d/f")"
	check "a file of several chunks" cmp "$O/d/big" "$C/d/big"
	check "holes" cmp "$O/d/hole" "$C/d/hole"
	same "empty" "" "$(cat "$C/d/empty")"
	same "link" "f one" "$(readlink "$C/d/l") $(cat "$C/d/l")"
	same "listing" "$(ls -a "$O/d" | md5sum)" "$(ls -a "$C/d" | md5sum)"
	same "attributes" "$(stat -c '%n %a %s %Y %U %h' "$O"/d/n1* | md5sum)" \
	    "$(cd "$C" && stat -c "$O/%n %a %s %Y %U %h" d/n1* | md5sum)"
	check "no such file" [ ! -e "$C/d/none" ]
	touch "$C/d/f" 2> "$T/err"; touch "$C/d/new" 2>> "$T/err"
	same "read only" 2 "$(grep -c 'Read-only' "$T/err")"
	echo "  stats: $(counter)"
}

# A read that starts after a write returned never sees the older contents.
t_race() {
	server; echo > "$O/f"; client
	for how in open keep mmap rename; do
		check "race, $how" $PY race "$O/f" "$C/f" $how 8
	done
	check "a store to a dirty page" $PY mmaphole "$O/m" "$C/m"
	printf '%016d' 0 > "$O/s"
	check "splice" $PY splice "$O/s" "$C/s" 0.05
	[ "$ZSO_BREAK" = nodeleg ] ||
	    check "splice with a grant" $PY splice "$O/s" "$C/s" 1.3
}
t_race_nodeleg() {
	server -g 0; echo > "$O/f"; client
	for how in open keep mmap rename; do
		check "race without delegations, $how" \
		    $PY race "$O/f" "$C/f" $how 5
	done
	printf '%016d' 0 > "$O/s"
	check "splice without delegations" $PY splice "$O/s" "$C/s" 0.05
}

# GNU truncate opens with O_NONBLOCK, which does not wait for a delegation.
trunc() {
	for _i in 1 2 3; do truncate -s 0 "$1" 2>/dev/null && return
		sleep 0.1; done
}
t_names() {
	server; mkdir -p "$O/a/b" "$O/z"; echo 1 > "$O/a/f"; client; sleep 1.2
	ls "$C/a" "$C/a/b" > /dev/null; cat "$C/a/f" > /dev/null
	[ ! -e "$C/a/new" ]; echo n > "$O/a/new"
	same "a name that did not exist" n "$(cat "$C/a/new")"
	sleep 1.2; cat "$C/a/new" > /dev/null; rm "$O/a/new"
	check "unlink" [ ! -e "$C/a/new" ]
	sleep 1.2; cat "$C/a/f" > /dev/null; mv "$O/a/f" "$O/a/g"
	check "rename" [ ! -e "$C/a/f" -a "$(cat "$C/a/g")" = 1 ]
	sleep 1.2; stat "$C/a/g" > /dev/null; chmod 600 "$O/a/g"
	same "chmod" 600 "$(stat -c %a "$C/a/g")"
	sleep 1.2; stat "$C/a/g" > /dev/null; chown 5:6 "$O/a/g"
	same "chown" 5:6 "$(stat -c %u:%g "$C/a/g")"
	sleep 1.2; cat "$C/a/g" > /dev/null; trunc "$O/a/g"
	same "truncate" 0 "$(stat -c %s "$C/a/g")"
	sleep 1.2; ls "$C/a/b" > /dev/null; mv "$O/a/b" "$O/z/b"; mkdir "$O/a/b"
	: > "$O/a/b/x"
	same "a directory replaced" "x|" "$(ls "$C/a/b")|$(ls "$C/z/b")"
	sleep 1.2; ls "$C/z" > /dev/null; ln "$O/a/g" "$O/z/g"
	same "hard link" 2 "$(stat -c %h "$C/a/g")"
	same "listing" "b g" "$(ls "$C/z" | xargs)"
}

t_rights() {
	server; echo secret > "$O/s"; chmod 600 "$O/s"; mkdir "$O/pd"
	echo x > "$O/pd/x"; chmod 700 "$O/pd"; chmod 755 "$T" "$O" "$C"
	zfs set acltype=posix $P
	echo acl > "$O/acl"; setfacl -m u:1:r-- "$O/acl"; client
	N="setpriv --reuid=65534 --regid=65534 --clear-groups"
	$N cat "$C/s" > /dev/null 2>&1; same "mode of a file" 1 $?
	$N cat "$C/pd/x" > /dev/null 2>&1; same "mode of a directory" 1 $?
	$N cat "$C/acl" > /dev/null 2>&1
	same "a file with an ACL is for the owner only" 1 $?
	same "for root" acl "$(cat "$C/acl")"
	zfs create $P/child; echo c > "$O/child/f"
	same "another dataset is not entered" "" "$(ls "$C/child" 2>/dev/null)"
}

# The same number of changes after a rollback, so that seq comes back.
t_rollback() {
	server $1; echo a0 > "$O/f"; client
	zfs snapshot $P@s
	echo b1 > "$O/f"; same "before" b1 "$(cat "$C/f")"
	sleep 1.2; cat "$C/f" > /dev/null; V1=$($PY ver "$O/f" | grep seq=)
	# No read in between, so what the cache has is still b1.
	zfs rollback $P@s; echo c1 > "$O/f"
	same "(seq is the same)" "$V1" "$($PY ver "$O/f" | grep seq=)"
	same "rollback and as many writes" c1 "$(cat "$C/f")"
	sleep 1.2; cat "$C/f" > /dev/null; zfs rollback $P@s
	same "rollback" a0 "$(cat "$C/f")"
	stop_all
}
t_rollback_nodeleg() { t_rollback "-g 0"; }
# The cache is away while it happens.
t_rollback_away() {
	server; echo a0 > "$O/f"; client; zfs snapshot $P@s
	echo b1 > "$O/f"; cat "$C/f" > /dev/null; stop_client
	zfs rollback $P@s; echo c1 > "$O/f"; client
	same "rollback while the cache was away" c1 "$(cat "$C/f")"
}

t_receive() {
	server; echo a0 > "$O/f"; zfs snapshot $P@s
	zfs send $P@s | zfs receive -o mountpoint="$T/r" $P/r
	stop_server -TERM; O2=$O; O=$T/r; server; client
	same "received" a0 "$(cat "$C/f")"; sleep 1.2; cat "$C/f" > /dev/null
	echo b1 > "$O2/f"; zfs snapshot $P@s2
	zfs send -i s $P@s2 | zfs receive -F $P/r
	same "receive -F" b1 "$(cat "$C/f")"
	O=$O2
}

# The disk as it was at the last txg, which is what a power cut leaves.
t_crash() {
	server; echo a0 > "$O/f"; client; cat "$C/f" > /dev/null
	zpool sync $P; cp --sparse=always "$T/img/a" "$T/img.saved"
	echo b1 > "$O/f"; same "before" b1 "$(cat "$C/f")"
	V1=$($PY ver "$O/f" | grep seq=)
	F1=$($PY ver "$O/f" | sed -n 's/flags=//p')
	stop_server -9; gone "$O"; zpool export -f $P
	cp --sparse=always "$T/img.saved" "$T/img/a"
	zpool import -f -d "$T/img" $P; same "(the write is lost)" a0 "$(cat "$O/f")"
	echo c1 > "$O/f"
	same "(seq is the same, and was not synced)" "$V1 0x1" \
	    "$($PY ver "$O/f" | grep seq=) $F1"
	server; sleep 3
	same "a crash and as many writes" c1 "$(cat "$C/f")"
}
t_rewind() {
	server; echo a0 > "$O/f"; client; zpool checkpoint $P
	echo b1 > "$O/f"; zpool sync $P; cat "$C/f" > /dev/null
	sleep 1.2; same "before" b1 "$(cat "$C/f")"
	V1=$($PY ver "$O/f" | grep seq=)
	stop_server -9; gone "$O"; zpool export $P
	zpool import -d "$T/img" --rewind-to-checkpoint $P; echo c1 > "$O/f"
	same "(seq is the same)" "$V1" "$($PY ver "$O/f" | grep seq=)"
	server; sleep 3
	same "a rewind and as many writes" c1 "$(cat "$C/f")"
}
t_reimport() {
	server; head -c 9000000 /dev/urandom > "$O/f"; zpool sync $P; client
	# The first cmp sets the atime, and a version is good after an import
	# only if the cache has seen that all of the file is on the disk.
	cmp "$O/f" "$C/f"; zpool sync $P; sleep 1.2; cmp "$O/f" "$C/f"
	stop_server -TERM; zpool export $P; zpool import -d "$T/img" $P
	server; sleep 3; A=$(counter)
	check "contents" cmp "$O/f" "$C/f"
	B=$(counter); echo "  $A -> $B"
	same "an orderly import keeps the cache" \
	    "$(echo "$A" | tr ' ' '\n' | grep fetch)" \
	    "$(echo "$B" | tr ' ' '\n' | grep fetch)"
}

# The cable is pulled while the cache holds a grant.
t_cut() {
	server; echo old > "$O/f"; client; sleep 1.2; cat "$C/f" > /dev/null
	$PY watch "$C/f" "$T/watch.log" 25 & W=$!
	sleep 1; cut_net $PORT
	A=$(date +%s.%N); echo new > "$O/f"; B=$(date +%s.%N)
	echo "  the writer waited $(echo "$B - $A" | bc) s (lease $L s)"
	check "the writer waits, and not longer than needed" \
	    [ "$(echo "$B - $A > 0.5 && $B - $A < $L + 3" | bc)" = 1 ]
	sleep 5; same "cut off for long" "" "$(cat "$C/f" 2> "$T/err")"
	check "EHOSTUNREACH" grep -q 'No route to host' "$T/err"
	join_net $PORT; wait $W
	check "no old contents after the write" \
	    $PY judge "$T/watch.log" "$B" old
	same "and it comes back" new "$(cat "$C/f")"
	printf '%016d' 7 > "$O/s"; sleep 1.2
	$PY splicecut "$C/s" $((L + 2)) & W=$!; sleep 1; cut_net $PORT
	wait $W; same "pages of the kernel go as well" 0 $?; join_net $PORT
}
t_stale() {
	server; echo old > "$O/f"; mkdir "$O/d"; : > "$O/d/x"; client -s
	sleep 1.2; ls -l "$C" "$C/d" > /dev/null; cat "$C/f" > /dev/null
	S0=$(getfattr --only-values -n user.zcache.state "$C/f")
	cut_net $PORT; echo new > "$O/f"; echo "  state: $S0"
	check "marked as current" [ "${S0#stale}" = "$S0" ]
	same "-s: old contents" old "$(timeout 60 cat "$C/f")"
	same "-s: listing" x "$(timeout 60 ls "$C/d")"
	S1=$(getfattr --only-values -n user.zcache.state "$C/f")
	echo "  state: $S1"
	check "marked as stale" [ "${S1#stale}" != "$S1" ]
	join_net $PORT; sleep 6; same "current again" new "$(cat "$C/f")"
	S2=$(getfattr --only-values -n user.zcache.state "$C/f")
	check "marked as current again" [ "${S2#stale}" = "$S2" ]
}
t_slowack() {
	server; echo old > "$O/f"; export ZSO_SLOWACK=1; client
	unset ZSO_SLOWACK; sleep 1.2; cat "$C/f" > /dev/null
	$PY watch "$C/f" "$T/watch.log" 8 & W=$!
	sleep 1; A=$(date +%s.%N); echo new > "$O/f"; B=$(date +%s.%N); wait $W
	echo "  it waited $(echo "$B - $A" | bc) s"
	check "the writer waits for the answer" \
	    [ "$(echo "$B - $A > 2.5 && $B - $A < 2 * $L + 2" | bc)" = 1 ]
	check "no old contents after the write" \
	    $PY judge "$T/watch.log" "$B" old
}
# An orderly end does not make a writer wait.
t_stop() {
	server; echo old > "$O/f"; client; sleep 1.2; cat "$C/f" > /dev/null
	stop_server -TERM; gone "$O"; A=$(date +%s.%N); echo new > "$O/f"
	B=$(date +%s.%N); check "no wait after an orderly end" \
	    [ "$(echo "$B - $A < 0.5" | bc)" = 1 ]
	N=$(cat "$C/f" 2>&1); check "no old contents ($N)" [ "$N" != old ]
	server; sleep 3; same "a new server" new "$(cat "$C/f")"
}
# The server is killed while a cache has a grant, once with the line cut too.
killed() {
	$PY watch "$C/f" "$T/watch.log" 14 & W=$!
	sleep 1; [ -z "$1" ] || cut_net $PORT; kill -9 $SRV
	A=$(date +%s.%N); echo new > "$O/f"; B=$(date +%s.%N)
	echo "  the writer waited $(echo "$B - $A" | bc) s"
	[ -z "$1" ] || join_net $PORT
	server; wait $W
	check "no old contents after the write" \
	    $PY judge "$T/watch.log" "$B" old
	same "a new server" new "$(cat "$C/f")"
}
t_killed() {
	server; echo old > "$O/f"; client; sleep 1.2; killed ""
	stop_all; echo old > "$O/f"; server; client; sleep 1.2; killed cut
}
t_store() {
	server; for i in $(seq 40); do head -c 1000000 /dev/urandom > "$O/f$i"; done
	zpool sync $P; client -m 10
	for i in $(seq 40); do cmp "$O/f$i" "$C/f$i" || bad "f$i"; done
	U=$(du -sm "$T/store" | cut -f1)
	check "the limit of 10 MiB ($U)" [ "$U" -le 13 ]
	stop_client
	# Damage every file of the store, in a different way.
	n=0; for f in $(find "$T/store" -type f); do n=$((n + 1)); case $((n % 5)) in
	0) printf 'X' | dd of="$f" bs=1 seek=$((n * 37 % 4000)) conv=notrunc status=none ;;
	1) truncate -s $((n * 1000 % 900000)) "$f" ;;
	2) : > "$f" ;;
	3) head -c 200000 /dev/urandom | dd of="$f" conv=notrunc status=none ;;
	4) tail -c 1000 "$f" > "$f.t"; cat "$f.t" >> "$f" ; rm "$f.t" ;;
	esac; done; echo "  damaged $n files"; check "(there were some)" [ $n -gt 3 ]
	client -m 100; e=0
	for i in $(seq 40); do cmp "$O/f$i" "$C/f$i" || e=1; done
	same "damaged files of the store are not used" 0 $e
	# And while it runs.
	find "$T/store" -type f | while read -r f; do
		head -c 4096 /dev/urandom | dd of="$f" bs=4096 seek=2 conv=notrunc status=none
	done; e=0
	for i in $(seq 40); do cmp "$O/f$i" "$C/f$i" || e=1; done
	same "damaged while in use" 0 $e
	kill -0 $CLI; same "still runs" 0 $?
}
t_grants() {
	server -g 20; mkdir "$O/d"; for i in $(seq 200); do echo $i > "$O/d/$i"; done
	client; e=0
	for r in 1 2; do for i in $(seq 200); do
		[ "$(cat "$C/d/$i")" = $i ] || e=1; done; done
	same "more files than grants" 0 $e
	for i in 1 100 200; do echo n$i > "$O/d/$i"; done
	same "and changes" "n1 n100 n200" \
	    "$(cat "$C/d/1" "$C/d/100" "$C/d/200" | xargs)"
}
# Two caches, and a write must tell both.
t_two() {
	server; echo 0 > "$O/f"; client; mkdir -p "$T/store2" "$T/c2"
	chmod 700 "$T/store2"
	"$BIN/zcachefs" -k "$KEY" -c "$T/store2" 127.0.0.1:$PORT "$T/c2" \
	    > "$T/z2.out" 2>> "$T/z2.log" & Z2=$!
	wait_for "$T/z2.out" ready; e=0
	for i in $(seq 1 60); do echo $i > "$O/f"
		[ "$(cat "$C/f" "$T/c2/f" | xargs)" = "$i $i" ] || e=1
		sleep 0.1; done
	same "two caches" 0 $e
	umount -l "$T/c2"; wait $Z2
}
t_key() {
	server; (umask 077; openssl rand -hex 32 > "$T/other"); export L
	timeout 20 "$BIN/zcachefs" -k "$T/other" -c "$T/store" \
	    127.0.0.1:$PORT "$C" > "$T/k.out" 2>&1
	check "another key is refused" [ $? != 0 ]
	check "and nothing is mounted" sh -c "! mountpoint -q '$C'"
	chmod 644 "$T/other"
	timeout 5 "$BIN/zcachefs" -k "$T/other" -c "$T/store" \
	    127.0.0.1:$PORT "$C" > "$T/k.out" 2>&1
	check "a key that others can read is refused" [ $? = 1 ]
	(echo garbage; head -c 100000 /dev/urandom) | timeout 5 nc -q1 127.0.0.1 $PORT > /dev/null
	echo x > "$O/f"; client; same "the server still runs" x "$(cat "$C/f")"
}
t_scrub() {
	server; echo 1 > "$O/f"; client; sleep 1.2; cat "$C/f" > /dev/null
	zfs snapshot $P@x; zfs send $P@x > "$T/stream"; zpool scrub -w $P
	same "snapshot, send and scrub do not disturb" 1 "$(cat "$C/f")"
	same "no errors" 1 "$(zpool status $P | grep -c 'No known data errors')"
	zpool export $P 2> /dev/null; check "export is refused while served" [ $? != 0 ]
}

ALL="basic race race_nodeleg names rights rollback rollback_nodeleg
    rollback_away receive crash rewind reimport cut stale slowack stop
    killed store grants two key scrub"
[ $# -gt 0 ] || set -- $ALL
trap 'join_net $PORT 2>/dev/null; teardown' EXIT
mkdir -p "$T.logs"
for t in "$@"; do
	echo "== $t"; BEFORE=$FAILS; setup; "t_$t"; teardown
	[ $FAILS = $BEFORE ] || tail -n 20 "$T"/*.log
	for l in zsod zcachefs z2; do
		[ -s "$T/$l.log" ] && { echo "# $t"; cat "$T/$l.log"; } >> "$T.logs/$l.log"
	done
done
T=$T.logs; touch "$T/x.log"
finish
