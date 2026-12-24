#!/bin/bash
# Garbage from a peer that has the key, in both directions.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
T=${T:?}/fuzz; KEY=$T/key; ID=0123456789abcdef0123456789abcdef
N=${N:-40000} mounted=0 smounted=0
rm -rf "${T:?}"; mkdir -p "$T/store" "$T/c"; chmod 700 "$T/store"; make_key
truncate -s 512M "$T/a"
trap 'kill $S $F 2>/dev/null; umount -l "$T/c" 2>/dev/null; sleep 1
    zpool destroy -f zsof 2>/dev/null' EXIT
zpool create -O mountpoint="$T/m" zsof "$T/a"
zfs create zsof/o; zfs create zsof/s
echo x > "$T/m/o/f"; echo 1 > "$T/m/outside"
outside() { (find "$T/m/outside" /etc /root -newer "$T/stamp" -type f \
    2>/dev/null; ls -a "$T/m") | md5sum; }

touch "$T/stamp"; BEFORE=$(outside)
"$BIN/zsod" -k "$KEY" -L 5 -l 127.0.0.1:7895 "$T/m/o" > "$T/o.out" \
    2> "$T/o.log" & S=$!
wait_for "$T/o.out" "zsod: ready"
check "origin" "$BIN/zfuzz" client "$KEY" 127.0.0.1:7895 1 $N origin
kill -0 $S; same "the origin still runs" 0 $?
same "and its file is the same" x "$(cat "$T/m/o/f")"
kill $S; wait $S

"$BIN/zsod" -F $ID:0:1 "$T/m/s"
"$BIN/zsod" -m -k "$KEY" -l 127.0.0.1:7896 "$T/m/s" > "$T/s.out" \
    2> "$T/s.log" & S=$!
wait_for "$T/s.out" "zsod: ready"
for seed in 1 2 3; do
	check "member, seed $seed" "$BIN/zfuzz" client "$KEY" \
	    127.0.0.1:7896 $seed $N $ID
done
kill -0 $S; same "the member still runs" 0 $?
printf 'cluster %s\nmember 127.0.0.1:7896\n' $ID > "$T/config"
"$BIN/zscalefs" -C -k "$KEY" -c "$T/config" 2> "$T/fsck.log" | tail -1
kill $S; wait $S
same "nothing outside was touched" "$BEFORE" "$(outside)"

use() { # mount point: anything, as long as it returns
	for i in 1 2 3; do
		timeout 20 ls -lR "$1"; timeout 20 cat "$1/a" "$1/b/c"
		timeout 20 stat -f "$1"; timeout 20 getfattr -d "$1"
		echo x | timeout 20 tee "$1/new"; timeout 20 mkdir "$1/d"
		timeout 20 mv "$1/a" "$1/b"; timeout 20 rmdir "$1/zz"
	done > /dev/null 2>&1
}
serve() { # seed
	"$BIN/zfuzz" server "$KEY" 7897 "$1" > "$T/f.out" 2>> "$T/f.log" & F=$!
	wait_for "$T/f.out" ready
}
for seed in $(seq 1 12); do
	serve $seed
	"$BIN/zcachefs" -k "$KEY" -c "$T/store" 127.0.0.1:7897 "$T/c" \
	    >> "$T/zc.log" 2>&1 & S=$!
	i=0
	until grep -q " $T/c " /proc/mounts || ! kill -0 $S 2>/dev/null || [ $i -gt 100 ]
	do sleep 0.1; i=$((i + 1)); done
	if grep -q " $T/c " /proc/mounts; then
		use "$T/c"; kill -0 $S 2>/dev/null; same "zcachefs, seed $seed" 0 $?
		mounted=$((mounted + 1))
	else
		echo "  seed $seed: not mounted, $(tail -1 "$T/zc.log")"
	fi
	umount -l "$T/c" 2>/dev/null; kill $S 2>/dev/null; wait $S 2>/dev/null
	kill $F; wait $F 2>/dev/null
done
printf 'cluster %s\nmember 127.0.0.1:7897\n' $ID > "$T/config"
for seed in $(seq 1 30); do
	serve $seed
	timeout 20 "$BIN/zscalefs" -C -r -k "$KEY" -c "$T/config" \
	    >> "$T/sc.log" 2>&1
	E=$?; check "zscalefs -C, seed $seed ($E)" [ $E -le 1 -o $E = 124 ]
	[ $((seed % 5)) = 0 ] && {
	"$BIN/zscalefs" -k "$KEY" -c "$T/config" "$T/c" >> "$T/sc.log" 2>&1 & S=$!
	i=0; until grep -q " $T/c " /proc/mounts || ! kill -0 $S 2>/dev/null ||
	    [ $i -gt 100 ]; do sleep 0.1; i=$((i + 1)); done
	if grep -q " $T/c " /proc/mounts; then
		use "$T/c"; kill -0 $S 2>/dev/null; same "zscalefs, seed $seed" 0 $?
		smounted=$((smounted + 1))
	fi
	umount -l "$T/c" 2>/dev/null; kill $S 2>/dev/null; wait $S 2>/dev/null; }
	kill $F; wait $F 2>/dev/null
done
check "(enough of them were mounted: $mounted and $smounted)" \
    [ $mounted -gt 6 -a $smounted -gt 2 ]
finish
