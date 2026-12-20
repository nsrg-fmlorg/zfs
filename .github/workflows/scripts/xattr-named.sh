#!/bin/sh
# Does an NFSv4 ACL entry for READ_NAMED_ATTRS / WRITE_NAMED_ATTRS govern
# user extended attributes on ZFS, locally and over NFSv4?  Run as root
# with the module under test loaded.  $1 names the run (base or tip).
set -u
label=$1
os=$(uname -s)
pool=xn$$
img=/var/tmp/$pool.img
dd if=/dev/zero of=$img bs=1m count=256 2>/dev/null ||
    dd if=/dev/zero of=$img bs=1M count=256 2>/dev/null
zpool create -f -O acltype=nfsv4 -O xattr=sa -O aclmode=passthrough \
    -O aclinherit=passthrough $pool $img || exit 1
id u1 >/dev/null 2>&1 || {
	if [ $os = FreeBSD ]; then pw useradd u1 -u 4001 -m; else useradd -u 4001 -m u1; fi
}
d=/$pool; [ $os = FreeBSD ] || d=$(zfs get -H -o value mountpoint $pool)
chmod 777 $d

as_u1() { if [ $os = FreeBSD ]; then su -m u1 -c "$*"; else su u1 -s /bin/sh -c "$*"; fi; }
xset() { if [ $os = FreeBSD ]; then setextattr user t "$2" "$1"; else setfattr -n user.t -v "$2" "$1"; fi; }
xget_u1() { if [ $os = FreeBSD ]; then as_u1 "getextattr -q user t $1"; else as_u1 "getfattr --only-values -n user.t $1"; fi; }
xset_u1() { if [ $os = FreeBSD ]; then as_u1 "setextattr user t $2 $1"; else as_u1 "setfattr -n user.t -v $2 $1"; fi; }
# deny <right: R or W> <file>
deny() {
	if [ $os = FreeBSD ]; then setfacl -a 0 u:u1:$1::deny $2
	else nfs4_setfacl -a D::4001:$(echo $1 | tr RW nN) $2; fi
}

res=/var/tmp/xattr-named-$label.txt
: > $res
check() {	# name expect(ok|denied) command...
	n=$1 e=$2; shift 2
	if "$@" >/dev/null 2>&1; then g=ok; else g=denied; fi
	v=PASS; [ $g = $e ] || v=MISS
	echo "$v $label $n: expected $e, got $g" | tee -a $res
}

run() {		# where dir server-side-dir
	# The ACL is set on the server's side of the file: Linux's stock
	# nfsd cannot hand an NFSv4 ACL to ZFS.
	w=$1 p=$2 s=${3:-$2}
	f=$p/f1; rm -f $f; echo data > $f; chmod 644 $f; xset $f v
	check "$w read, plain 0644" ok xget_u1 $f
	deny R $s/f1
	check "$w read, READ_NAMED_ATTRS denied" denied xget_u1 $f
	check "$w data, READ_NAMED_ATTRS denied" ok as_u1 "cat $f"
	f=$p/f2; rm -f $f; echo data > $f; chmod 600 $f; xset $f v
	check "$w read, plain 0600" denied xget_u1 $f
	f=$p/f3; rm -f $f; echo data > $f; chmod 666 $f
	check "$w write, plain 0666" ok xset_u1 $f w
	deny W $s/f3
	check "$w write, WRITE_NAMED_ATTRS denied" denied xset_u1 $f w2
	check "$w data, WRITE_NAMED_ATTRS denied" ok as_u1 "echo x >> $f"
	f=$p/f4; rm -f $f; echo data > $f; chmod 644 $f
	check "$w write, plain 0644" denied xset_u1 $f w
	# An ACL of its own, the mode still 0666: owner@, group@ and
	# everyone@ as chmod leaves them, and an entry for someone else.
	f=$p/f5; rm -f $f; echo data > $f; chmod 666 $f
	if [ $os = FreeBSD ]; then setfacl -a 0 u:nobody:r::allow $s/f5
	else nfs4_setfacl -a A::65534:r $s/f5; fi
	check "$w write, 0666 with an ACL" ok xset_u1 $f w
}

run local $d

# Over NFSv4, on the same host.
m=/var/tmp/$pool.mnt; mkdir -p $m
if [ $os = FreeBSD ]; then
	sysctl vfs.nfsd.enable_stringtouid=1 vfs.nfs.enable_uidtostring=1 >/dev/null
	printf 'V4: /\n%s -maproot=root localhost\n' $d > /etc/exports
	sysrc -q rpcbind_enable=YES nfs_server_enable=YES nfsv4_server_enable=YES \
	    nfsuserd_enable=YES mountd_enable=YES >/dev/null
	service rpcbind onestart; service nfsuserd onestart
	service mountd onestart; service nfsd onestart
	mount -t nfs -o nfsv4 localhost:$d $m || echo "MISS $label nfs mount" | tee -a $res
else
	echo "$d localhost(rw,no_root_squash,sync,no_subtree_check)" > /etc/exports
	systemctl start nfs-server
	exportfs -ra
	mount -t nfs4 -o vers=4.2 localhost:$d $m || echo "MISS $label nfs mount" | tee -a $res
fi
mount | grep " $m " && run nfs $m $d
umount $m || umount -f $m
mount | grep " $m " && echo "MISS $label still mounted" | tee -a $res
if [ $os = FreeBSD ]; then service nfsd onestop; service mountd onestop; : > /etc/exports
else exportfs -ua; : > /etc/exports; systemctl stop nfs-server; fi
zpool destroy $pool; rm -f $img
grep -c PASS $res; grep MISS $res
exit 0
