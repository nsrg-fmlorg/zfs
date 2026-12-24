#!/bin/bash
# The part in ZFS: the version of a file, the epochs, leases at a rollback.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
PY="python3 $HERE/t.py"
T=$T/zfs; rm -rf "${T:?}"; mkdir -p "$T"; cd "$T" || exit 1
P=zsoz
trap 'zpool destroy -f $P 2>/dev/null; zpool destroy -f ${P}2 2>/dev/null' EXIT
trap 'echo "line $LINENO: a command failed" >&2' ERR

v() { $PY ver "$1" | sed -n "s/^$2=//p"; }
enable() { python3 - "$1" <<'E'
import fcntl, os, sys, errno
try:
    fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 0x8306)
    print("ok")
except OSError as e:
    print(errno.errorcode[e.errno])
E
}

truncate -s 256M a b
zpool create -O mountpoint="$T/m" $P "$T/a"
zfs create $P/d; F=$T/m/d/f; echo one > "$F"

echo "off by default"
same "no epoch of the dataset" 0x0 "$(v "$F" ds_epoch)"
same "no epoch of the pool" 0x0 "$(v "$F" pool_epoch)"
zfs snapshot $P/d@s0; zfs send $P/d@s0 | md5sum > s0.sum
same "nothing in the MOS" 0 "$(zdb -dddd $P | grep -c change_epoch)"

echo "enable"
chmod 755 "$T" "$T/m" "$T/m/d"
same "only root enables" EACCES "$(setpriv --reuid=65534 --regid=65534 \
    --clear-groups python3 -c 'import fcntl,os,sys,errno
try: fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 0x8306); print("ok")
except OSError as e: print(errno.errorcode[e.errno])' "$F")"
same "not on a snapshot" EROFS "$(enable "$T/m/d/.zfs/snapshot/s0")"
zfs set readonly=on $P/d
same "not when readonly" EROFS "$(enable "$F")"
zfs set readonly=off $P/d
same "enable" ok "$(enable "$F")"
E=$(v "$F" ds_epoch) PE=$(v "$F" pool_epoch)
check "epoch of the dataset" [ "$E" != 0x0 ]
check "epoch of the pool" [ "$PE" != 0x0 ]
same "enable again" ok "$(enable "$F")"
same "it stays" "$E" "$(v "$F" ds_epoch)"
zfs send $P/d@s0 | md5sum | cmp - s0.sum
same "the send stream is the same" 0 $?

echo "seq"
S=$(v "$F" seq); echo two > "$F"
check "a write counts" [ "$(v "$F" seq)" != "$S" ]
S=$(v "$F" seq); chmod 600 "$F"
check "chmod counts" [ "$(v "$F" seq)" != "$S" ]
S=$(v "$F" seq); cat "$F" > /dev/null
same "a read does not" "$S" "$(v "$F" seq)"
D=$T/m/d; S=$(v "$D" seq); touch "$D/x"
check "a new name counts for the directory" [ "$(v "$D" seq)" != "$S" ]
zpool sync $P
same "synced" 0x3 "$(v "$F" flags)"
$PY ctime "$F" && ok "each write has another seq" || bad "seq repeats"

echo "epoch"
zfs snapshot $P/d@s1; echo three > "$F"
zfs rollback $P/d@s1
E2=$(v "$F" ds_epoch)
check "rollback replaces it" [ "$E2" != "$E" ]
M=$(v "$F" mount_id)
zpool export $P; zpool import -d "$T" $P
same "export and import keep it" "$E2" "$(v "$F" ds_epoch)"
same "and that of the pool" "$PE" "$(v "$F" pool_epoch)"
check "but not the mount id" [ "$(v "$F" mount_id)" != "$M" ]
zfs clone $P/d@s1 $P/c
same "a clone starts without" 0x0 "$(v "$T/m/c/f" ds_epoch)"

zpool checkpoint $P; echo four > "$F"; zpool export $P
zpool import -d "$T" --rewind-to-checkpoint $P
check "a rewind replaces that of the pool" [ "$(v "$F" pool_epoch)" != "$PE" ]
PE=$(v "$F" pool_epoch)
zpool export $P; zpool import -F -d "$T" $P
check "so does import -F" [ "$(v "$F" pool_epoch)" != "$PE" ]

echo "receive"
zpool create -O mountpoint="$T/m2" ${P}2 "$T/b"
zfs send $P/d@s1 | zfs receive ${P}2/r
same "a received dataset starts without" 0x0 "$(v "$T/m2/r/f" ds_epoch)"
enable "$T/m2/r/f" > /dev/null
E=$(v "$T/m2/r/f" ds_epoch)
echo five > "$F"; zfs snapshot $P/d@s2
zfs send -i s1 $P/d@s2 | zfs receive -F ${P}2/r
same "contents" five "$(cat "$T/m2/r/f")"
check "a receive replaces it" [ "$(v "$T/m2/r/f" ds_epoch)" != "$E" ]

echo "leases"
KINDS="lease deleg"
python3 -c 'import fcntl, os, sys
fcntl.fcntl(os.open(sys.argv[1], os.O_RDONLY), 1024 + 15, bytes(8))' "$F" \
    2>/dev/null || { KINDS=lease; echo "  no F_SETDELEG in this kernel"; }
for kind in $KINDS; do
	for what in "rollback" "receive"; do
		rm -f ready
		if [ $what = rollback ]; then
			zfs snapshot $P/d@l; G=$F
			$PY lease "$G" ready $kind > out & W=$!
			while [ ! -e ready ]; do sleep 0.1; done
			timeout 60 zfs rollback $P/d@l; R=$?
			wait $W; zfs destroy $P/d@l
		else
			echo $kind > "$F"; zfs snapshot $P/d@r$kind
			L=$(zfs list -Ht snapshot -o name -s createtxg ${P}2/r |
			    tail -1); G=$T/m2/r/f
			$PY lease "$G" ready $kind > out & W=$!
			while [ ! -e ready ]; do sleep 0.1; done
			zfs send -i "@${L#*@}" $P/d@r$kind |
			    timeout 60 zfs receive -F ${P}2/r; R=$?
			wait $W
		fi
		same "$what breaks a $kind" "broken 0" "$(cat out) $R"
	done
done
# A holder that does not answer costs lease-break-time, not more.
B=$(cat /proc/sys/fs/lease-break-time); echo 3 > /proc/sys/fs/lease-break-time
python3 -c 'import fcntl,os,signal,sys,time
signal.pthread_sigmask(signal.SIG_BLOCK, [signal.SIGIO])
fd = os.open(sys.argv[1], os.O_RDONLY); fcntl.fcntl(fd, fcntl.F_SETLEASE, fcntl.F_RDLCK)
open("held", "w").close(); time.sleep(12)' "$F" & W=$!
while [ ! -e held ]; do sleep 0.1; done
zfs snapshot $P/d@l; A=$(date +%s); zfs rollback $P/d@l; N=$(($(date +%s) - A))
check "a silent holder delays a rollback for 3 s ($N s)" [ $N -ge 2 -a $N -le 7 ]
wait $W; echo "$B" > /proc/sys/fs/lease-break-time

echo "pool"
zpool scrub -w $P; zpool scrub -w ${P}2
same "scrub" 2 "$(zpool status $P ${P}2 | grep -c 'errors: No known data errors')"
timeout 60 zdb -d $P > zdb.out 2>&1; same "zdb" 0 $?
zfs promote $P/c; echo x > "$T/m/c/f"; echo "promoted"
timeout 60 zfs destroy -r $P/d; same "destroy" 0 $?
same "promote and destroy" x "$(cat "$T/m/c/f")"
trap - ERR
finish
