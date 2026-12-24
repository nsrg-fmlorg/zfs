#!/bin/bash
# Cold vdev on zcoldd on an S3 compatible server, all on this machine.
# Usage: coldtier-s3.sh <versitygw> <zcoldd> [dir]
# With ONLY_KILL set, just kill the daemon during a move and tell what becomes
# of the pool.  That is for a module without the fix.
S3GW=$1 ZCOLDD=$2
W=${3:-/mnt/coldtier} POOL=cs3 MNT=${3:-/mnt/coldtier}/fs DEV=/dev/nbd0 PORT=7070
export AWS_ACCESS_KEY_ID=testkey AWS_SECRET_ACCESS_KEY=testsecret
step=start
say() { echo; echo "=== $(date +%T) $*"; step=$*; echo "$*" >$W/step; }
die() {
	echo "FAILED in: $step: $*"
	zpool status -v $POOL; zpool list -v $POOL; tail -n 30 $W/zcoldd.log $W/gw.log
	cat $W/state/status; dmesg | tail -40; exit 1
}
must() { echo "+ $*"; "$@" || die "$*"; }
mustnot() { echo "+ (must fail) $*"; "$@" && die "succeeded: $*"; return 0; }

gw_start() {
	ROOT_ACCESS_KEY=testkey ROOT_SECRET_KEY=testsecret $S3GW --port 127.0.0.1:$PORT \
	    posix $W/bucket-root >>$W/gw.log 2>&1 &
	GW=$!
	for i in $(seq 50); do curl -s -o /dev/null http://127.0.0.1:$PORT/ && return; sleep .2; done
	die "no S3 server"
}
gw_stop() { kill -9 $GW; wait $GW 2>/dev/null; }
zc_start() {
	cat $W/zcoldd.log >>$W/zcoldd.old; : >$W/zcoldd.log
	$ZCOLDD "$@" -d 3 -t 10 -l 128M -b bkt -p tank -s $W/state -u http://127.0.0.1:$PORT \
	    $W/sock >>$W/zcoldd.log 2>&1 &
	ZC=$!
	for i in $(seq 200); do
		kill -0 $ZC 2>/dev/null || return 1
		grep -q "^zcoldd: serving" $W/zcoldd.log && return 0
		sleep .1
	done
	return 1
}
zc_stop() { kill $ZC; wait $ZC || die "zcoldd exit $?"; }
nbd_up() { must nbd-client -unix $W/sock $DEV -b 4096 -timeout 20; udevadm settle; }
nbd_down() { must nbd-client -d $DEV; for i in $(seq 50); do nbd-client -c $DEV >/dev/null || return 0; sleep .1; done; sleep 1; }
status() { python3 -c "import json;print(json.load(open('$W/state/status'))['$1'])"; }
objects() { find $W/bucket-root/bkt/tank -type f | wc -l; }
bucket_mb() { du -sm $W/bucket-root/bkt | cut -f1; }
cold_mb() { zpool sync $POOL; echo $(($(zpool get -Hpo value allocated $POOL $VDEV) >> 20)); }
settle() { for i in 1 2 3 4 5; do zpool sync -f $POOL; done; }
# Frees reach the vdev as TRIM some txgs later.
trimmed() { for i in $(seq 40); do zpool sync -f $POOL; sleep .1; done; }
uploaded() {
	for i in $(seq 120); do
		kill -USR1 $ZC; sleep 2.5
		[ "$(status staged)" = 0 ] && { echo "staged 0, objects $(objects), bucket $(bucket_mb) MB"; return 0; }
	done
	return 1
}
imp() { must zpool import -d /dev -d $W $POOL; }
# Forget everything in memory.
remount() { must zpool export $POOL; imp; }
sums() { (cd $MNT && sha256sum -c --quiet $W/sums); }
health() { zpool get -Ho value health $POOL; }
clean_scrub() {
	must zpool scrub -w $POOL
	zpool status -v $POOL
	zpool status $POOL | grep -q "No known data errors" || die scrub
	zpool status $POOL | grep -q "repaired 0B.*with 0 errors" || die scrub
}

# A stuck txg can't be killed.  Tell where it is.
watchdog() {
	while sleep 10; do
		[ "$(cat $W/step)" = "$last" ] && n=$((n + 1)) || n=0
		last=$(cat $W/step)
		[ $n -eq 30 ] || continue
		echo "STUCK in: $last"; cat /proc/spl/kstat/zfs/$POOL/state
		dmesg -c >$W/dmesg; tail -40 $W/dmesg
		echo w >/proc/sysrq-trigger; sleep 1; dmesg | grep -v srso_return | head -200
		tail -60 /proc/spl/kstat/zfs/dbgmsg; tail -20 $W/zcoldd.log
	done
}

mkdir -p $W/bucket-root $W/state $MNT; : >$W/zcoldd.log
modprobe nbd || die nbd
echo 1 >/sys/module/zfs/parameters/zfs_trim_txg_batch
say "S3 server, bucket, device, pool"
watchdog &
WD=$!
trap "kill $WD" EXIT
gw_start
must curl -sf -X PUT --aws-sigv4 aws:amz:us-east-1:s3 -u testkey:testsecret http://127.0.0.1:$PORT/bkt
must zc_start -c 2G
nbd_up
must blockdev --getsize64 $DEV
cat /sys/block/nbd0/queue/{discard_max_bytes,logical_block_size,write_cache}
truncate -s 2G $W/normal
must zpool create -f -o ashift=12 -m $MNT -O compression=off -O coldtier=on $POOL $W/normal
must zpool add -f $POOL cold $DEV
zpool status $POOL; VDEV=$(zpool list -vHP $POOL | awk '/nbd/ {print $1}'); echo "vdev $VDEV"

if [ -n "$ONLY_KILL" ]; then
	say "move to a daemon that was just killed (only this)"
	head -c 100M /dev/urandom >$MNT/f1; zpool sync $POOL
	kill -9 $ZC; timeout 20 zfs rewrite -P -T cold $MNT/f1; echo "rc=$?"
	zpool sync $POOL & s=$!; sleep 60
	kill -0 $s 2>/dev/null && echo "sync: STUCK" || echo "sync: returned"
	echo "state: $(cat /proc/spl/kstat/zfs/$POOL/state)"
	dmesg | grep -iE 'nbd|suspend' | tail; grep -E 'probe|fault|suspend' /proc/spl/kstat/zfs/dbgmsg | tail
	exit 0
fi

say "move"
for i in 1 2 3; do head -c 100M /dev/urandom >$MNT/f$i; done
mkdir $MNT/d; for i in $(seq 200); do head -c 37000 /dev/urandom >$MNT/d/$i; done
(cd $MNT && sha256sum f1 f2 f3 d/* >$W/sums)
zpool sync $POOL
n0=$(zpool get -Hpo value allocated $POOL $W/normal)
time must zfs rewrite -v -P -T cold $MNT/f1 $MNT/f2
must zfs rewrite -P -r -T cold $MNT/d
settle; zpool list -v $POOL
n1=$(zpool get -Hpo value allocated $POOL $W/normal)
echo "normal class: $((n0 >> 20)) MB before, $((n1 >> 20)) MB after, cold $(cold_mb) MB"
[ $((n0 - n1)) -gt $((190 << 20)) ] || die "space not freed"
must uploaded
du -sm $W/state/stage
[ "$(bucket_mb)" -gt 200 ] || die "bucket too small"

say "read from the store"
remount; g0=$(status gets)
time must sums
sleep 3; echo "GETs: $(($(status gets) - g0))"
[ $(($(status gets) - g0)) -gt 100 ] || die "not read from the store"
remount
python3 .github/workflows/lat.py $MNT/f1
clean_scrub

say "recall"
o0=$(objects)
must zfs rewrite -P -T normal $MNT/f2
trimmed; must uploaded
echo "objects $o0 before, $(objects) after, cold $(cold_mb) MB"
[ "$(objects)" -lt "$o0" ] || die "objects not deleted"
must sums

say "store goes away"
remount
gw_stop
time mustnot dd if=$MNT/f1 of=/dev/null bs=128k count=1
time mustnot dd if=$MNT/f1 of=/dev/null bs=128k count=1 skip=100
must sha256sum $MNT/f2
must dd if=/dev/urandom of=$MNT/new bs=1M count=20 conv=fsync
zpool status $POOL
say "moves during the outage are staged"
must zfs rewrite -P -T cold $MNT/f3
sleep 3; cat $W/state/status
say "more than fits is kept in the normal class"
timeout 40 zfs rewrite -P -T cold $MNT/f2; echo "rc=$?"
zpool sync $POOL; sleep 3; cat $W/state/status; zpool status $POOL; echo "cold $(cold_mb) MB"
must sha256sum $MNT/f2
[ "$(health)" != SUSPENDED ] || die suspended
say "export and import during the outage"
remount
must sha256sum $MNT/f2
mustnot dd if=$MNT/f1 of=/dev/null bs=128k count=1
say "daemon restarts during the outage"
must zpool export $POOL; nbd_down; zc_stop
must zc_start; nbd_up; imp

say "store is back"
gw_start; sleep 8
must zpool clear $POOL
must sums
must zfs rewrite -P -T cold $MNT/f2
must uploaded
remount; must sums; clean_scrub

recover() {
	nbd-client -d $DEV; must zc_start; nbd_up
	must zpool clear $POOL; sleep 1; [ "$(health)" = ONLINE ] || die "not online again"
}
for d in .02 .05 .1 .15 .2 .3 .4 .6; do
	say "daemon is killed $d s into a move"
	must zfs rewrite -P -T normal $MNT/f1; settle; must uploaded
	(sleep $d; kill -9 $ZC) & timeout 20 zfs rewrite -P -T cold $MNT/f1; echo "rc=$?"
	wait $ZC; zpool sync $POOL; sleep 1
	echo "$(health), f1 and the rest in cold: $(cold_mb) MB"
	recover; remount; must sums
done
clean_scrub

say "daemon is killed during a move"
head -c 40M /dev/urandom >$MNT/x; zpool sync $POOL; c0=$(cold_mb)
must zfs rewrite -P -T cold $MNT/x
must zfs rewrite -P -T normal $MNT/f1
settle; must uploaded; c1=$(cold_mb)
[ $((c1 - c0)) -lt -50 ] || die "f1 is still there"
(sleep .2; kill -9 $ZC) & timeout 20 zfs rewrite -P -T cold $MNT/f1; echo "rc=$?"
wait $ZC; zpool sync $POOL; sleep 2; zpool status $POOL
[ "$(health)" != SUSPENDED ] || die suspended
must sha256sum $MNT/new
say "write and delete without the device, then it is back"
head -c 20M /dev/urandom >$MNT/w; ws=$(sha256sum <$MNT/w); c2=$(cold_mb); rm $MNT/x; settle
c3=$(cold_mb); echo "x deleted without the device: cold $c2 -> $c3 MB"
[ $((c2 - c3)) -ge 39 ] || die "x not freed"
nbd-client -d $DEV; must zc_start; nbd_up
must zpool clear $POOL; sleep 2; zpool status $POOL
[ "$(health)" = ONLINE ] || die "not online again"
must sums; must uploaded; remount; must sums; clean_scrub
[ "$(sha256sum <$MNT/w)" = "$ws" ] || die "write lost"
o0=$(objects); echo "back: cold $(cold_mb) MB, objects $o0, bucket $(bucket_mb) MB"
must zpool trim -w $POOL; must uploaded; echo "after zpool trim: objects $(objects)"
[ "$(objects)" -lt "$o0" ] || die "deleted data stays in the store"

say "state directory is lost"
must zfs rewrite -P -r -T cold $MNT; settle; must uploaded
must zpool export $POOL; nbd_down; zc_stop
rm -r $W/state/*; must zc_start -R; nbd_up
imp; must sums; clean_scrub

say "damage in the store"
must zpool export $POOL
obj=$(ls -S $W/bucket-root/bkt/tank | sed -n 5p); echo "object $obj"
head -c 4096 /dev/urandom | dd of=$W/bucket-root/bkt/tank/$obj bs=4096 seek=300 conv=notrunc status=none
imp
zpool scrub -w $POOL; zpool status -v $POOL
zpool status -v $POOL | grep -q "$MNT/" || die "damage not found"

say "delete all"
rm -rf $MNT/*; trimmed; must uploaded; zpool list -v $POOL
echo "objects $(objects), bucket $(bucket_mb) MB"; [ "$(bucket_mb)" -lt 40 ] || die "store not emptied"
must zpool export $POOL; must zdb -bcc -e -p /dev -p $W $POOL
nbd_down; zc_stop; gw_stop
cat $W/zcoldd.old $W/zcoldd.log
echo "ALL GOOD"
