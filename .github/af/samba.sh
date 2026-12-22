#!/bin/sh
# What Samba's vfs_zfsacl shows of an ACL after chmod, per aclmode.
set -u
out=/var/tmp/out; mkdir -p $out; K=/var/tmp/ko
export ASSUME_ALWAYS_YES=YES
p=$(pkg search -q '^samba4[0-9]*-' | sort | tail -1); pkg install -y $p >/dev/null 2>&1 || { echo "no samba package"; exit 0; }
echo "package $p"
kldstat -qn openzfs.ko && kldunload openzfs.ko; kldstat -qn zfs.ko && kldunload zfs.ko
mkdir -p /var/tmp/m && cp $K/draft.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1
pw groupadd proj -g 3100; pw groupadd other -g 3101
pw useradd m1 -u 2101 -g proj -m; pw useradd m2 -u 2102 -g proj -m; pw useradd o1 -u 2103 -g other -m
if [ -f $K/draft-user.tgz ]; then
	env ASSUME_ALWAYS_YES=YES pkg install -y gettext-runtime >/dev/null 2>&1
	tar -C / -xf $K/draft-user.tgz && ldconfig -m /usr/local/lib; export PATH=/usr/local/sbin:/usr/local/bin:$PATH
	echo "userland $(which zfs) $(zfs version 2>/dev/null | head -1)"
fi
truncate -s 512m /var/tmp/z.img; zpool create -f -o cachefile=none -O mountpoint=/z z /var/tmp/z.img || exit 1; chmod 755 /z
cat > /usr/local/etc/smb4.conf <<E
[global]
 workgroup = W
 server role = standalone server
 log level = 1
[z]
 path = /z
 read only = no
 vfs objects = zfsacl
 nfs4:mode = special
 nfs4:acedup = merge
 nfs4:chown = yes
E
testparm -s 2>&1 | tail -12
printf 'pw12345\npw12345\n' | smbpasswd -s -a m1
service samba_server onestart || smbd -D
sleep 3
cc -Wall -O1 -o /var/tmp/acc /var/tmp/s/acc.c || exit 1
S="smbcacls //127.0.0.1/z -U m1%pw12345"
for am in discard passthrough groupmask full; do
	zfs create -o aclmode=$am z/$am; chown 2101:3100 /z/$am
	f=/z/$am/f; touch $f; chown 2101:3100 $f
	setfacl -a 0 user:2102:rwxp:allow,group:3101:r:allow $f
	echo "##### aclmode=$am, before chmod"; getfacl -qn $f; $S $am/f
	chmod 640 $f
	echo "##### aclmode=$am, after chmod 640"; getfacl -qn $f; echo "access owner/m2/o1: $(/var/tmp/acc $f)"; $S $am/f
	echo "##### aclmode=$am, Samba adds read for o1, then getfacl"
	$S $am/f --add 'ACL:o1:ALLOWED/0x0/READ'; echo "rc $?"; getfacl -qn $f; stat -f '%Sp' $f; echo "access owner/m2/o1: $(/var/tmp/acc $f)"; $S $am/f
	echo "##### aclmode=$am, chmod 600 after that"; chmod 600 $f; getfacl -qn $f; $S $am/f
done > $out/samba.txt 2>&1
cat $out/samba.txt
echo done
