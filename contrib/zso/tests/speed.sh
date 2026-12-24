#!/bin/bash
# What the cache gives over a slow line, next to NFS and to asking each time.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
T=${T:?}/speed; KEY=$T/key; P=zsov
rm -rf "${T:?}"; mkdir -p "$T/c" "$T/n"; make_key
truncate -s 1G "$T/a"
trap 'tc qdisc del dev lo root 2>/dev/null; umount -lf "$T/n" 2>/dev/null
    exportfs -u 127.0.0.1:$T/m 2>/dev/null; kill $S $C 2>/dev/null
    umount -l "$T/c" 2>/dev/null; sleep 1
    zpool destroy -f $P 2>/dev/null' EXIT
zpool create -O mountpoint="$T/m" $P "$T/a"
mkdir "$T/m/small"; for i in $(seq 300); do echo $i > "$T/m/small/$i"; done
head -c 100000000 /dev/urandom > "$T/m/big"; zpool sync $P
NFS=0
if exportfs -o rw,no_root_squash,fsid=77 127.0.0.1:"$T/m" &&
    mount -t nfs4 -o vers=4.2 127.0.0.1:"$T/m" "$T/n"; then NFS=1; else
	echo "no NFS here"; fi
tc qdisc add dev lo root netem delay 10ms
t() {
	local a; a=$(date +%s.%N); "$@" > /dev/null || echo "failed: $*"
	echo "$(date +%s.%N) - $a" | bc | xargs printf '%.2f s'
}
big() { dd if="$1/big" bs=1M status=none; }
small() { cat "$1"/small/*; }
measure() {
	echo "$1: 300 small files $(t small "$2"), again $(t small "$2");" \
	    "100 MB $(t big "$2"), again $(t big "$2")," \
	    "with cat $(t cat "$2/big")"
}
ping -c 3 -q 127.0.0.1 | tail -1
for g in 10000 0; do
	mkdir "$T/store$g"; chmod 700 "$T/store$g"
	"$BIN/zsod" -g $g -k "$KEY" -l 127.0.0.1:7898 "$T/m" > "$T/o.out" \
	    2> "$T/o.log" & S=$!
	wait_for "$T/o.out" "zsod: ready"
	"$BIN/zcachefs" -k "$KEY" -c "$T/store$g" 127.0.0.1:7898 "$T/c" \
	    > "$T/c.out" 2> "$T/c.log" & C=$!
	wait_for "$T/c.out" "zcachefs: ready"
	measure "zcachefs, at most $g delegations" "$T/c"
	echo "  $(getfattr --only-values -n user.zcache.state "$T/c")"
	umount -l "$T/c"; wait $C; kill $S; wait $S 2>/dev/null
done
[ $NFS = 1 ] && measure "NFSv4.2" "$T/n"
exit 0
