#!/bin/bash
# What system.nfs4_acl_xdr of #16967 does with an access mask bit ZFS has
# no name for, and with an ACE type above 16 bits.
set -x
out=$RUNNER_TEMP/out
mkdir -p $out
exec > >(tee $out/probe.log) 2>&1
TIP=$(git rev-parse HEAD~1)
cp .github/workflows/scripts/xdrace.c $RUNNER_TEMP/
git checkout -q $TIP
git log -1 --format='%H %s'
./autogen.sh >/dev/null 2>&1
./configure --enable-debug --enable-debug-kmem --with-config=all >/dev/null || exit 1
make -j$(nproc) -s >/dev/null 2>$out/build.log || { tail -40 $out/build.log; exit 1; }
sudo make install >/dev/null 2>&1 || exit 1
sudo ldconfig; sudo depmod -a
sudo ./scripts/zfs.sh -u >/dev/null 2>&1 || true
sudo ./scripts/zfs.sh || exit 1
uname -r; cat /sys/module/zfs/version
grep -q '^2\.4\.99' /sys/module/zfs/version || exit 1
gcc -Wall -o $RUNNER_TEMP/xdrace $RUNNER_TEMP/xdrace.c || exit 1
X=$RUNNER_TEMP/xdrace
truncate -s 512M $RUNNER_TEMP/vdev
sudo zpool create -O acltype=nfsv4 -O aclmode=passthrough \
    -O aclinherit=passthrough -O mountpoint=/t t $RUNNER_TEMP/vdev || exit 1
sudo zfs create t/fs
zfs get -H acltype,aclmode,aclinherit,xattr t/fs

echo "== A: access mask bits ZFS has no name for"
for m in 0x00120081 0x00320081 0x00520081 0x00920081 0x00f20081 0x01120081; do
	f=/t/fs/mask-$m; sudo touch $f
	sudo $X set $f 0 $m
	sudo $X get $f | grep 'ace 1'
done

echo "== B: ACE type above 16 bits"
# everyone@ READ_DATA|WRITE_DATA|READ_ATTRIBUTES|READ_ACL|SYNCHRONIZE
RW=0x00120083
for t in 0x0 0x1 0x10000 0x10001 0x5; do
	f=/t/fs/type-$t
	sudo sh -c "echo base > $f"; sudo chmod 600 $f
	sudo $X set $f $t $RW
	sudo $X get $f | grep 'ace 1'
	if sudo -u nobody sh -c "echo nobody >> $f" 2>/dev/null; then
		echo "type $t: nobody could write"
	else
		echo "type $t: nobody could not write"
	fi
	sudo cat $f
done

echo "== C: removing the xattr (strip) as a user without write_acl"
f=/t/fs/strip-nobody
sudo touch $f
sudo $X set $f 0 0x00120081
sudo -u nobody $X rm $f
sudo $X get $f | grep 'ace\|aclflags'
echo "-- control: the same user setting the xattr"
sudo -u nobody $X set $f 0 0x001f01ff
sudo $X get $f | grep 'ace 1'
echo "-- control: root strips"
sudo $X rm $f
sudo $X get $f | grep 'aclflags'

echo "== D: kmem_used across set, and across set+strip"
K=/proc/sys/kernel/spl/kmem/kmem_used
f=/t/fs/leak; sudo touch $f
sudo $X set $f 0 0x00120081 >/dev/null; sudo $X rm $f >/dev/null
k0=$(cat $K)
for i in $(seq 2000); do sudo $X set $f 0 0x00120081 >/dev/null; done
k1=$(cat $K)
for i in $(seq 2000); do sudo $X set $f 0 0x00120081 >/dev/null; sudo $X rm $f >/dev/null; done
k2=$(cat $K)
echo "kmem_used before $k0, after 2000 set $k1 (+$((k1-k0))), after 2000 set+strip $k2 (+$((k2-k1)))"

echo "== E: root without CAP_DAC_OVERRIDE/CAP_DAC_READ_SEARCH/CAP_FOWNER"
sudo zfs create -o acltype=posix t/px
for d in fs px; do
	f=/t/$d/rootcap
	sudo sh -c "echo secret > $f"; sudo chown 65534:65534 $f; sudo chmod 600 $f
	[ $d = fs ] && sudo $X set $f 0 0 && sudo $X get $f | grep ace
	if sudo capsh --drop=cap_dac_override,cap_dac_read_search,cap_fowner -- -c "cat $f" >/dev/null 2>&1; then
		echo "$d: root without the capabilities could read"
	else
		echo "$d: root without the capabilities could not read"
	fi
	sudo capsh --print | grep -i 'current' | head -1
done

echo "== after export and import"
sudo zpool export t && sudo zpool import -d $RUNNER_TEMP t || exit 1
for f in /t/fs/*; do sudo $X get $f | grep 'ace 1'; done
sudo zpool destroy t

echo "== ZTS -T acl"
python3 -c 'import libzfsacl, zfsacltests; print(libzfsacl.__file__)' 2>&1 | tee $out/python-import.txt
/usr/local/share/zfs/zfs-tests.sh -v -T acl > $out/zts.log 2>&1
grep -E '^Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts.log | tee $out/zts-summary.txt
sed -n '/^Results Summary/,$p' $out/zts.log
(cd /var/tmp/test_results/current && tar -czf $out/zts-results.tgz .) || true
exit 0
