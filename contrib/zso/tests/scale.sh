#!/bin/bash
# The cluster: scale.sh [test...]
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
T=${T:?}/scale; KEY=$T/key
PY="python3 $HERE/t.py"
ID=0123456789abcdef0123456789abcdef
NNAME=3
declare -a PID
CLI1= CLI2=
A=$T/c1 B=$T/c2 R=$T/ref

pool() { # member
	truncate -s 512M "$T/img$1/a"
	zpool create -O mountpoint="$T/m$1" -O xattr=sa zsos$1 "$T/img$1/a"
}
start() { # member
	"$BIN/zsod" -m -k "$KEY" -l 127.0.0.1:$((7880 + $1)) "$T/m$1" \
	    > "$T/zsod$1.out" 2>> "$T/zsod$1.log" & PID[$1]=$!
	wait_for "$T/zsod$1.out" "zsod: ready"
}
stop() { kill -9 ${PID[$1]}; wait ${PID[$1]} 2>/dev/null; PID[$1]=; }
config() { # members, in the order of their index
	echo "cluster $ID"
	for _m in "$@"; do echo "member 127.0.0.1:$((7880 + _m))"; done
}
mnt() { # 1 or 2, options
	_c=$1; shift
	"$BIN/zscalefs" "$@" -k "$KEY" -c "$T/config" "$T/c$_c" \
	    >> "$T/client$_c.log" 2>&1 &
	eval "CLI$_c=$!"; wait_mount "$T/c$_c"
}
umnt() {
	eval "_p=\$CLI$1"; [ -n "$_p" ] || return
	umount -l "$T/c$1" 2>/dev/null; wait $_p 2>/dev/null
	eval "CLI$1="
}
fsck() { "$BIN/zscalefs" -C "$@" -k "$KEY" -c "$T/config" 2>> "$T/fsck.log"; }
setup() {
	rm -rf "${T:?}"; mkdir -p "$A" "$B" "$R"; make_key
	for m in 0 1 2 3; do mkdir "$T/img$m"; done
	for m in 0 1 2; do
		pool $m; "$BIN/zsod" -F $ID:$m:$NNAME "$T/m$m"; start $m
	done
	config 0 1 2 > "$T/config"
}
teardown() {
	umnt 1; umnt 2
	for m in 0 1 2 3; do [ -n "${PID[$m]}" ] && stop $m
		zpool destroy -f zsos$m 2>/dev/null; done
}
files() { # count: the same files in the cluster and in the reference
	for i in $(seq 0 $(($1 - 1))); do
		head -c $((i * 97 + 1)) /dev/urandom | tee "$R/f$i" > "$A/f$i"
	done
}
clean() { # a check that finds nothing
	OUT=$(fsck); E=$?
	same "fsck: $(echo "$OUT" | tail -1)" 0 $E
	[ $E = 0 ] || echo "$OUT" | head -20
}
per_member() { for m in 0 1 2; do
	find "$T/m$m/d" "$T/m$m/o" -type f -size +0 | wc -l; done | xargs; }

# Each seed works in a directory of its own.
t_model() {
	mnt 1
	for seed in 1 2 3; do mkdir "$A/s$seed" "$R/s$seed"
		check "as a local file system, seed $seed" \
		    $PY model "$R/s$seed" $seed 4000 "$A/s$seed"; done
	clean
}
t_model_two() {
	mnt 1; mnt 2
	for seed in 11 12; do mkdir "$A/s$seed" "$R/s$seed"
		check "the same by two clients in turn, seed $seed" $PY model \
		    "$R/s$seed" $seed 4000 "$A/s$seed" "$B/s$seed"; done
	clean
}
t_spread() {
	mnt 1; files 300; N=$(per_member); echo "  files per member: $N"
	set -- $N
	check "every member has a share" [ $1 -gt 60 -a $2 -gt 60 -a $3 -gt 60 ]
	check "contents" diff -r "$R" "$A"
	S=$(df -k --output=size "$A" | tail -1)
	W=0; for m in 0 1 2; do
		W=$((W + $(df -k --output=size "$T/m$m" | tail -1))); done
	check "the size is the sum ($S of $W)" \
	    [ $((W - S)) -lt 1000 -a $((S - W)) -lt 1000 ]
	head -c 20000000 /dev/urandom > "$T/big"; cp "$T/big" "$A/big"
	check "a large file" cmp "$T/big" "$A/big"
	flock -n "$A/f1" true 2>/dev/null; check "locks are refused" [ $? != 0 ]
	ln "$A/f1" "$A/hl" 2>/dev/null; check "hard links are refused" [ $? != 0 ]
	clean
}
t_down() {
	mnt 1; files 300; mkdir "$A/sub" "$A/new"; stop 1
	check "right data or EHOSTDOWN" $PY down "$A" 300 "$R"
	ls "$A" > "$T/ls.out" 2> "$T/ls.err"; E=$?
	N=$(grep -c '^f' "$T/ls.out")
	check "ls gives the others ($N) and fails" \
	    [ $E != 0 -a "$N" -gt 100 -a "$N" -lt 300 ]
	e=0; made=0; for i in $(seq 40); do
		if (echo new > "$A/new$i") 2>> "$T/new.err"; then
			made=$((made + 1)); echo new > "$R/new$i"
			[ "$(cat "$A/new$i")" = new ] || e=1
		fi
	done
	same "the others say EHOSTDOWN" $((40 - made)) \
	    "$(grep -c 'Host is down' "$T/new.err")"
	check "new files go on on the others ($made of 40)" \
	    [ $e = 0 -a $made -gt 10 -a $made -lt 40 ]
	rmdir "$A/sub" 2>/dev/null; check "rmdir needs all" [ $? != 0 ]
	$PY rewrite "$A" 300 "$R" while-down
	start 1; sleep 2.5; rmdir "$A/sub" "$A/new"
	check "after it came back" diff -r "$R" "$A"
	clean
}
# The pool itself goes away below a server that stays.
t_pool_gone() {
	mnt 1; files 100; stop 2; zpool export -f zsos2
	check "right data or EHOSTDOWN" $PY down "$A" 100 "$R"
	zpool import -d "$T/img2" zsos2; start 2; sleep 2.5
	check "after import" diff -r "$R" "$A"; clean
}
t_cut() {
	mnt 1; files 60; cut_net 7881; A0=$(date +%s)
	check "right data or EHOSTDOWN" $PY down "$A" 60 "$R"
	N=$(($(date +%s) - A0)); echo "  60 reads took $N s"
	check "no long wait" [ $N -lt 60 ]
	join_net 7881; sleep 3
	check "after it came back" diff -r "$R" "$A"; clean
}
# Members are killed and started while clients rename files.
t_chaos() {
	mnt 1; mnt 2; mkdir "$A/d0" "$A/d1" "$A/d2" "$A/d3"
	for d in 0 1 2 3; do for i in $(seq 0 99); do
		echo "$d/$i" > "$A/d$d/$i"; done; done
	$PY shuffle "$A" 1 & W1=$!; $PY shuffle "$B" 2 & W2=$!
	for m in 1 0 2 1 2 0; do sleep 1.5; stop $m; sleep 1; start $m; done
	sleep 2; kill -9 $W1 $W2; wait $W1 $W2 2>/dev/null; sleep 3
	OUT=$($PY contents "$A"); echo "  $OUT"
	check "no file is lost" [ "${OUT#*different=400 }" != "$OUT" ]
	umnt 1; umnt 2
	ZSO_FSCK_YOUNG=1 fsck -r | tail -5; mnt 1
	OUT=$($PY contents "$A"); echo "  after fsck: $OUT"
	check "nor by fsck" [ "${OUT#*different=400 }" != "$OUT" ]
	N=$(ZSO_FSCK_YOUNG=1 fsck | tail -1); echo "  $N"
}
t_crash_rename() {
	export ZSO_CRASH_RENAME=1; mnt 1; unset ZSO_CRASH_RENAME
	mkdir "$A/x"; for i in $(seq 0 9); do echo "$i" > "$A/x/$i"; done
	for i in $(seq 0 9); do
		mv "$A/x/$i" "$A/x/to$i" 2>/dev/null || break
	done
	check "(the client died in a rename)" [ $i -lt 9 ]
	umnt 1; mnt 1
	same "both names, the same file" "$i $i" \
	    "$(cat "$A/x/$i" "$A/x/to$i" | xargs)"
	OUT=$(ZSO_FSCK_YOUNG=1 fsck -r); echo "$OUT" | sed 's/^/  /'
	check "fsck finds it" [ "$(echo "$OUT" | grep -c 'second name')" = 1 ]
	same "and one name is left" "$i" \
	    "$(cat "$A/x/$i" "$A/x/to$i" 2>/dev/null | xargs)"
	clean
	OUT=$($PY contents "$A"); check "no file is lost: $OUT" \
	    [ "${OUT#*different=10 }" != "$OUT" ]
}
t_races() {
	mnt 1; mnt 2; check "O_EXCL has one winner" $PY excl "$A" "$B" 200
	check "splice sees the writes of another" \
	    sh -c "printf %016d 0 > '$A/s'; $PY splice '$A/s' '$B/s' 0.05"
	$PY append "$A/log" one 500 & W1=$!
	$PY append "$B/log" two 500 & W2=$!
	wait $W1 $W2
	same "two clients append" "1000 1000" \
	    "$(wc -l < "$A/log") $(grep -cE '^(one|two) [0-9]{6}$' "$A/log")"
	# A directory is removed while another client makes files in it.
	lost=0; for i in $(seq 60); do
		mkdir "$A/r$i"; (echo x > "$B/r$i/f") 2>/dev/null & W=$!
		rmdir "$A/r$i" 2>/dev/null; wait $W; M=$?
		if [ $M = 0 ] && [ "$(cat "$A/r$i/f" 2>/dev/null)" != x ]; then
			lost=$((lost + 1)); fi
	done; same "rmdir against create" 0 $lost
	# Two renames that would make a loop.
	loop=0; for i in $(seq 40); do
		mkdir -p "$A/p$i/a" "$A/q$i/b"
		mv -T "$A/p$i" "$A/q$i/b/p" 2>/dev/null & W=$!
		mv -T "$B/q$i" "$B/p$i/a/q" 2>/dev/null; wait $W
		[ -d "$A/p$i" -o -d "$A/q$i" ] || loop=$((loop + 1))
	done; same "directories do not go into each other" 0 $loop
	clean
}
t_add() {
	mnt 1; files 60; umnt 1
	pool 3; "$BIN/zsod" -F $ID:3:$NNAME "$T/m3"; start 3
	config 0 1 2 3 > "$T/config"
	# The others are half full, so that the new one is preferred.
	for m in 0 1 2; do
		head -c 200M /dev/urandom > "$T/m$m/fill"; zpool sync zsos$m
	done
	mnt 1; for i in $(seq 60 159); do
		echo "late $i" | tee "$R/f$i" > "$A/f$i"; done
	N=$(find "$T/m3/o" -type f | wc -l)
	check "the new member gets files ($N of 100)" [ $N -gt 80 ]
	check "contents" diff -r "$R" "$A"; clean
	for i in $(seq 60 99); do
		mv "$A/f$i" "$A/g$i"; mv "$R/f$i" "$R/g$i"; done
	for i in $(seq 100 119); do rm "$A/f$i"; rm "$R/f$i"; done
	check "renamed and removed" diff -r "$R" "$A"
	same "objects" 80 "$(find "$T/m3/o" -type f | wc -l)"; clean
	stop 3
	echo later > "$A/later"; same "new files go on" later "$(cat "$A/later")"
	same "EHOSTDOWN for its files" 1 \
	    "$(cat "$A/g60" 2>&1 | grep -c 'Host is down')"
	start 3; sleep 2.5; same "and back" "late 60" "$(cat "$A/g60")"
}
again() { # writes a script that starts member m again, with a step before
	cat <<E
kill -9 ${PID[$m]}; sleep 0.5; $1
"$BIN/zsod" -m -k "$KEY" -l 127.0.0.1:$((7880 + m)) "$T/m$m" \
    > "$T/again.out" 2>> "$T/zsod$m.log" &
echo \$! > "$T/again.pid"; sleep 3
E
}
t_fsync() {
	mnt 1; echo x > "$A/f"
	m=0; for i in 0 1 2; do
		[ -n "$(find "$T/m$i/d" -name f)" ] && m=$i; done
	same "nothing happened" "fsync: ok" "$($PY fsync "$A/f" "true")"
	again "zpool export -f zsos$m && zpool import -d '$T/img$m' zsos$m" \
	    > "$T/reboot.sh"
	same "the member was started again" "fsync: EIO" \
	    "$($PY fsync "$A/f" "sh $T/reboot.sh")"
	PID[$m]=$(cat "$T/again.pid"); again true > "$T/restart.sh"
	same "only the server was, and the data is safe" "fsync: ok" \
	    "$($PY fsync "$A/f" "sh $T/restart.sh")"
	PID[$m]=$(cat "$T/again.pid")
}
# What ZFS does with a member goes on as before.
t_zfs() {
	mnt 1; files 100; zfs snapshot zsos1@a
	echo changed > "$A/f1"; echo changed > "$R/f1"
	stop 1; zfs snapshot zsos1@b
	truncate -s 512M "$T/img3/a"; zpool create zsos3 "$T/img3/a"
	zfs send -R zsos1@b | zfs receive -F -o mountpoint="$T/m3" zsos3/m
	zpool destroy zsos1; mkdir -p "$T/m1"
	zfs set mountpoint="$T/m1" zsos3/m; start 1; sleep 2.5
	check "a member moved to another pool with send and receive" \
	    diff -r "$R" "$A"
	zpool scrub -w zsos0
	same "scrub" 1 "$(zpool status zsos0 | grep -c 'No known data')"
	clean; stop 1
}
t_wrong() {
	"$BIN/zsod" -F $ID:0:3 "$T/m0" 2>/dev/null
	check "a directory in use is not formatted" [ $? != 0 ]
	mkdir "$T/e"
	timeout 3 "$BIN/zsod" -m -k "$KEY" -l 127.0.0.1:7890 "$T/e" 2>/dev/null
	check "a directory without a format is not served" [ $? = 1 ]
	timeout 3 "$BIN/zsod" -m -k "$KEY" -l 127.0.0.1:7890 "$T/m0" 2>/dev/null
	check "nor one that another server has" [ $? = 1 ]
	for spec in "x" "$ID:0" "$ID:9999:3" "$ID:0:0" "../../../../../../:0:3"; do
		"$BIN/zsod" -F "$spec" "$T/e" 2>/dev/null
		same "format '$spec' is refused" 1 $?
	done
	config 1 0 2 > "$T/c.swap"; config 0 1 > "$T/c.few"
	sed "s/$ID/ffffffffffffffffffffffffffffffff/" "$T/config" > "$T/c.other"
	printf 'cluster %s\nmember\nfoo bar\n' $ID > "$T/c.junk"
	head -c 3000 /dev/urandom > "$T/c.rand"
	for c in swap other few junk rand; do
		timeout 20 "$BIN/zscalefs" -k "$KEY" -c "$T/c.$c" "$A" \
		    2> "$T/wrong.err"; E=$?
		same "configuration '$c' is refused" 1 $E
	done
}
# Bad contents of a member.
t_damage() {
	export ZSO_FSCK_YOUNG=1; mnt 1; mkdir "$A/dir"; files 40
	top=d/00000000000000000000000000000000; n=0
	for m in 0 1 2; do for f in $(cd "$T/m$m/$top" && ls -d f* | head -4); do
		n=$((n + 1)); case $((n % 6)) in
		0) V=junk ;; 1) V="99 $ID" ;; 2) V="1 ../../../../etc/passwd" ;;
		3) V="4294967296 $ID" ;; 4) V="1 $ID" ;;
		5) V=$(head -c 200 /dev/zero | tr '\0' 9) ;; esac
		: > "$T/m$m/$top/$f"
		setfattr -n trusted.zso.ptr -v "$V" "$T/m$m/$top/$f"
		: > "$R/$f.skip"
		cat "$A/$f" > "$T/x" 2>&1; E=$?
		check "pointer '$(echo "$V" | head -c 40)' is refused" [ $E != 0 ]
	done; done
	for m in 0 1 2; do [ -e "$T/m$m/$top/dir" ] &&
	    setfattr -n trusted.zso.dir -v "../../../../root" "$T/m$m/$top/dir"
	done
	ls "$A/dir" > "$T/x" 2>&1; check "a bad directory is refused" [ $? != 0 ]
	e=0; for i in $(seq 0 39); do [ -e "$R/f$i.skip" ] ||
	    cmp "$R/f$i" "$A/f$i" || e=1; done
	same "the others are as before" 0 $e
	fsck | tail -1; unset ZSO_FSCK_YOUNG
	for m in 0 1 2; do kill -0 ${PID[$m]}; same "member $m runs" 0 $?; done
}

ALL="model model_two spread down pool_gone cut chaos crash_rename races add
    fsync zfs wrong damage"
[ $# -gt 0 ] || set -- $ALL
trap 'join_net 7881 2>/dev/null; teardown' EXIT
mkdir -p "$T.logs"
for t in "$@"; do
	echo "== $t"; BEFORE=$FAILS; setup; "t_$t"; teardown
	[ $FAILS = $BEFORE ] || tail -n 20 "$T"/*.log
	for l in "$T"/*.log; do
		[ -s "$l" ] && { echo "# $t"; cat "$l"; } >> "$T.logs/${l##*/}"
	done
done
T=$T.logs; touch "$T/x.log"
finish
