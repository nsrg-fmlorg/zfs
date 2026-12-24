#!/bin/bash
# What existing programs do in the same situations.  Nothing here can fail; it
# prints what happens.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
T=${T:?}/compare; P=zsow
rm -rf "${T:?}"; mkdir -p "$T/n" "$T/u"
truncate -s 256M "$T/1"; truncate -s 256M "$T/2"
trap 'umount -lf "$T/n" "$T/u" 2>/dev/null
    exportfs -u 127.0.0.1:$T/m1 2>/dev/null; sleep 1
    zpool destroy -f ${P}1; zpool destroy -f ${P}2' EXIT
zpool create -O mountpoint="$T/m1" ${P}1 "$T/1"
zpool create -O mountpoint="$T/m2" ${P}2 "$T/2"

echo "== NFSv4.2 and a rollback"
if exportfs -o rw,no_root_squash,fsid=78 127.0.0.1:"$T/m1" &&
    mount -t nfs4 -o vers=4.2 127.0.0.1:"$T/m1" "$T/n"; then
	F=$T/m1/f N=$T/n/f
	echo a0 > "$F"; zfs snapshot ${P}1@s
	echo b1 > "$F"; echo "read: $(cat "$N")"; cat "$N" > /dev/null
	zfs rollback ${P}1@s
	echo "after a rollback to a0, NFS reads: $(cat "$N")"
	echo c1 > "$F"; echo "after a write of c1, NFS reads: $(cat "$N")"
	exec 5< "$N"; head -c 1 <&5 > /dev/null; zfs rollback ${P}1@s
	echo "open during the rollback to a0: $(cat /proc/self/fd/5 2>&1)"
	exec 5<&-; cat "$N" > /dev/null; cut_net 2049
	timeout -s KILL 15 cat "$N" > "$T/x" 2>&1
	echo "server cut off, a cached file, at most 15 s: status $?, $(cat "$T/x")"
	join_net 2049; umount -lf "$T/n"
else echo "no NFS here"; fi

echo "== mergerfs and a branch that is gone"
mkdir -p "$T/m1/b" "$T/m2/b"
if mergerfs -o category.create=rand,cache.files=off,minfreespace=1M \
    "$T/m1/b=RW:$T/m2/b=RW" "$T/u"; then
	for i in $(seq 100); do echo old > "$T/u/f$i"; done
	echo "files: $(ls "$T/u" | wc -l)"; zfs unmount ${P}2
	ls "$T/u" > "$T/ls" 2> "$T/err"; E=$?
	echo "one gone: ls gives $(wc -l < "$T/ls"), status $E, $(cat "$T/err")"
	# Again, as after a boot at which one pool did not come.
	umount -l "$T/u"; sleep 1
	mergerfs -o category.create=ff,cache.files=off,minfreespace=1M \
	    "$T/m1/b=RW:$T/m2/b=RW" "$T/u"; echo "mounted again: $?"
	i=1; while [ -e "$T/u/f$i" ] && [ $i -lt 100 ]; do i=$((i + 1)); done
	echo "f$i: $(cat "$T/u/f$i" 2>&1)"
	echo new > "$T/u/f$i" && echo "made again: $(cat "$T/u/f$i")"
	zfs mount ${P}2; sleep 1
	echo "back: branches have $(cat "$T/m1/b/f$i" "$T/m2/b/f$i" | xargs)," \
	    "mergerfs reads $(cat "$T/u/f$i")"
else echo "no mergerfs"; fi
exit 0
