#!/bin/sh
# On FreeBSD's own ZFS: a pool with inheritable entries, for Linux.
set -ux
out=/var/tmp/amw-out; mkdir -p $out
truncate -s 256m $out/fi.img
zpool create -O mountpoint=/fi fi $out/fi.img || exit 1
zfs create fi/d; zfs create -o acltype=nfsv4 fi/n
chmod 755 /fi
for x in d n; do
	d=/fi/$x/top; mkdir $d
	setfacl -a 0 owner@:full_set:fd:allow $d
	setfacl -a 1 group@:rwxpaRcs:fd:allow $d
	setfacl -a 2 everyone@:rxaRcs:fd:allow $d
	getfacl $d
	d=/fi/$x/dw; mkdir $d; chmod 777 $d
	setfacl -a 0 everyone@:write_data/append_data:fd:deny $d
	d=/fi/$x/gw; mkdir $d; chmod 777 $d
	setfacl -a 0 group@:rwxpaRcs:fd:allow $d
	setfacl -a 0 group@:write_data/append_data:fd:deny $d
done
zpool export fi; xz -T0 $out/fi.img
