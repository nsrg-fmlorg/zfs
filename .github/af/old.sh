#!/bin/sh
# old.sh: a pool and a stream with aclmode=full, at modules that do not know
# the value: base (master without the change) and the one FreeBSD 15.2 has.
set -u
out=/var/tmp/out; mkdir -p $out; K=/var/tmp/ko; P=/usr/local/sbin:/usr/local/bin:$PATH
unl() { kldstat -qn openzfs.ko && { kldunload openzfs.ko || exit 1; }; kldstat -qn zfs.ko && { kldunload zfs.ko || exit 1; }; }
load() { unl; mkdir -p /var/tmp/m && cp $K/$1.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1; echo "== $1 $(sysctl -n vfs.zfs.version.module)"; }
env ASSUME_ALWAYS_YES=YES pkg install -y gettext-runtime >/dev/null 2>&1
tar -C / -xf $K/draft-user.tgz && ldconfig -m /usr/local/lib
new() { env PATH=$P "$@"; }
old() { env PATH=/sbin:/bin:/usr/sbin:/usr/bin "$@"; }
r() { "$@"; echo "   -> rc $? : $*"; }
d=/var/tmp/pool; mkdir -p $d; truncate -s 512m $d/z.img; truncate -s 512m $d/n.img
state() { echo "   feature: $(new zpool get -H -o value feature@acl_limit z)"; }
{
load draft
new zpool create -f -o feature@tinyzap=disabled -o cachefile=none -O mountpoint=/z z $d/z.img || exit 1; state
new zfs create z/plain; new zfs create -o aclmode=full z/full; new zfs create z/full/child
touch /z/full/f; chown 2101:3100 /z/full/f; setfacl -a 0 user:2101:r:deny,user:2102:r:deny /z/full/f; chmod 604 /z/full/f; new zpool sync z
state; new zfs snapshot -r z@s
new zfs send z/full@s > /var/tmp/full.s; new zfs send -p z/full@s > /var/tmp/full-p.s; new zfs send -R z/full@s > /var/tmp/full-R.s
new zfs send z/full/child@s > /var/tmp/child.s; new zfs send -p z/plain@s > /var/tmp/plain.s
cp /var/tmp/*.s $out/; new zpool export z
xz -T0 -c $d/z.img > $out/z.img.xz
for m in base stock; do
	if [ $m = base ]; then load base; run=new; else unl; kldload zfs || exit 1; echo "== stock $(sysctl -n vfs.zfs.version.module)"; run=old; fi
	echo "-- import"; r $run zpool import -o cachefile=none -d $d z
	echo "-- import, read-only"; r $run zpool import -o cachefile=none -o readonly=on -d $d z
	r getfacl -qn /z/full/f; r chmod 600 /z/full/f; r $run zpool export z
	[ $m = base ] && no="-o feature@acl_limit=disabled -o feature@aclmode_keepdeny=disabled" || no=
	r $run zpool create -f $no -o cachefile=none -O mountpoint=/n n $d/n.img
	for s in plain full full-p full-R child; do
		echo "-- receive $s"; r $run zfs receive -u n/$s < /var/tmp/$s.s
	done
	$run zfs list -r -o name,aclmode n; $run zpool destroy n
done
load draft
r new zpool import -o cachefile=none -d $d z; state; getfacl -qn /z/full/f
new zfs destroy -r z/full; echo "zfs destroy"; state; r new zpool export z
load base
echo "-- import after that"; r new zpool import -o cachefile=none -d $d z; r new zpool export z
unl; kldload zfs; echo "== stock"; r old zpool import -o cachefile=none -d $d z; r old zpool destroy z
} > $out/old.txt 2>&1
cat $out/old.txt
dmesg | grep -iE 'panic|assert|VERIFY' | head
echo done
