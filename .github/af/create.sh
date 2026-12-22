#!/bin/sh
# create.sh ACLINHERIT...: creation under inheritable ACLs, four modules
set -u
out=/var/tmp/out; mkdir -p $out; K=/var/tmp/ko
cc -Wall -Wno-unused-parameter -O1 -o /var/tmp/cmv /var/tmp/s/cmv.c || exit 1
C=/var/tmp/cmv; Z="-o cachefile=none -O mountpoint=/z"
load() { kldstat -qn openzfs.ko && { kldunload openzfs.ko || exit 1; }; kldstat -qn zfs.ko && { kldunload zfs.ko || exit 1; }; mkdir -p /var/tmp/m && cp $K/$1.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1; echo "== $1 $(sysctl -n vfs.zfs.version.module) $(sha256 -q $K/$1.ko)"; }
if [ -f $K/draft-user.tgz ]; then
	env ASSUME_ALWAYS_YES=YES pkg install -y gettext-runtime >/dev/null 2>&1
	tar -C / -xf $K/draft-user.tgz && ldconfig -m /usr/local/lib; export PATH=/usr/local/sbin:/usr/local/bin:$PATH
	echo "userland $(which zfs) $(zfs version 2>/dev/null | head -1)"
fi
for v in base draft; do
	load $v
	truncate -s 0 /var/tmp/z.img; truncate -s 2g /var/tmp/z.img; zpool create -f $([ $v = base ] && echo -o feature@aclmode_full=disabled) $Z z /var/tmp/z.img || exit 1; chmod 755 /z
	ams="discard groupmask passthrough"; [ $v = draft ] && ams="discard groupmask passthrough full"
	for ai in $*; do for am in $ams; do
		zfs create -o aclinherit=$ai -o aclmode=$am z/$ai-$am || exit 1
		$C make /z/$ai-$am "ai=$ai am=$am"
	done; done > $out/acl-$1-$v.txt 2>&1
	wc -l $out/acl-$1-$v.txt
	cd /; zpool destroy z || exit 1
done
dmesg | grep -iE 'panic|assert|VERIFY' | head
echo done
