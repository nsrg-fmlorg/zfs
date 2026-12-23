#!/bin/sh
# perf.sh base-tree new-tree rounds: time the paths that check for limits,
# without any being set. Each round loads base twice and new once, in changing
# order. The difference between the two base loads is what chance alone does.
set -e
M=/dev/shm/qos
mkdir -p $M
truncate -s 3G $M/vdev
cur=$1
load() {
	i=0
	until sudo env LD_LIBRARY_PATH=$cur/.libs $cur/.libs/zpool export p 2>$M/err; do
		i=$((i + 1)); [ $i -lt 30 ] || { cat $M/err; exit 1; }
		sleep 1
	done
	cur=$1
	sudo rmmod zfs spl
	sudo insmod $1/module/spl.ko
	sudo insmod $1/module/zfs.ko
	sudo env LD_LIBRARY_PATH=$1/.libs $1/.libs/zpool import -d $M p
}
one() {
	sudo fio --name=x --filename=$1 --rw=$2 --bs=4k --size=512M --ioengine=psync \
	    --numjobs=${3:-1} --group_reporting --time_based --runtime=4 \
	    --ramp_time=1 --output-format=json --output=$M/json >/dev/null 2>&1
	sudo python3 -c 'import json,sys; j=json.load(open(sys.argv[1]))["jobs"][0]; print(int(j["read"]["iops"]+j["write"]["iops"]))' $M/json
}
sudo rmmod zfs spl 2>/dev/null || true
sudo insmod $1/module/spl.ko; sudo insmod $1/module/zfs.ko
sudo env LD_LIBRARY_PATH=$1/.libs $1/.libs/zpool create -O recordsize=4k -O compression=off -O atime=off -O sync=disabled p $M/vdev
sudo env LD_LIBRARY_PATH=$1/.libs $1/.libs/zfs create -V 512M -s -o volblocksize=4k p/vol
sleep 2
sudo dd if=/dev/urandom of=/p/f bs=1M count=512 status=none
sudo dd if=/dev/urandom of=/dev/zd0 bs=1M count=512 status=none
: > $M/out
r=0
while [ $r -lt $3 ]; do
	r=$((r + 1))
	case $((r % 3)) in
	0) order="base again new";;
	1) order="new base again";;
	2) order="again new base";;
	esac
	for t in $order; do
		[ $t = new ] && d=$2 || d=$1
		load $d
		sleep 2
		cat /p/f > /dev/null
		sudo cat /dev/zd0 > /dev/null
		echo "$r $t read $(one /p/f randread)" >> $M/out
		echo "$r $t read4 $(one /p/f randread 4)" >> $M/out
		echo "$r $t write $(one /p/f randwrite)" >> $M/out
		echo "$r $t zvolread $(one /dev/zd0 randread)" >> $M/out
		echo "$r $t zvolwrite $(one /dev/zd0 randwrite)" >> $M/out
		echo "$r $t stat $(python3 -c '
import os,time
best=0
for k in range(3):
    n=700000; t=time.time()
    for i in range(n): os.stat("/p/f")
    best=max(best,n/(time.time()-t))
print(int(best))')" >> $M/out
	done
done
python3 - $M/out <<'P'
import sys, random, statistics as st
d = {}
for l in open(sys.argv[1]):
    r, t, w, v = l.split(); d.setdefault(w, {}).setdefault(t, {})[r] = int(v)
random.seed(1)
def ci(x):
    m = sorted(st.median(random.choices(x, k=len(x))) for _ in range(10000))
    return m[250], m[9749]
for w, t in d.items():
    rs = sorted(t["base"])
    a = [100 * (t["again"][r] / t["base"][r] - 1) for r in rs]
    # new against the mean of the two base loads of the same round
    n = [100 * (2 * t["new"][r] / (t["base"][r] + t["again"][r]) - 1) for r in rs]
    print("RESULT %-9s base %8d  base-again %+.2f%% [%+.2f, %+.2f]  new %+.2f%% [%+.2f, %+.2f]  slower in %d of %d" % (
        w, st.median(t["base"].values()), st.median(a), *ci(a),
        st.median(n), *ci(n), sum(x < 0 for x in n), len(n)))
P
