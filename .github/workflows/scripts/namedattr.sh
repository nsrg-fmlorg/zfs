#!/bin/sh
# Stock FreeBSD ZFS: is a user extattr the same object as a named
# attribute, and does each path ask the ACL for the same right?
truncate -s 256m /var/tmp/na.img
zpool create -f -O acltype=nfsv4 -O aclmode=passthrough napool /var/tmp/na.img
pw useradd u1 -u 4001 -m 2>/dev/null
for x in dir sa; do
	echo "######## xattr=$x"
	zfs create -o xattr=$x -o mountpoint=none napool/$x
	mkdir -p /mnt/$x
	mount -t zfs -o namedattr napool/$x /mnt/$x
	mount | grep " /mnt/$x "
	chmod 777 /mnt/$x
	f=/mnt/$x/f; echo data > $f; chmod 644 $f
	setextattr user one hello $f
	runat $f "echo world > two"
	echo "-- named attributes:"; runat $f "ls -1"
	echo "-- user extattrs:"; lsextattr -q user $f
	echo "-- named one: $(runat $f 'cat one' 2>&1)"
	echo "-- extattr two: $(getextattr -q user two $f 2>&1)"
	setfacl -a 0 u:u1:R::deny $f
	echo "-- u1, READ_NAMED_ATTRS denied:"
	su -m u1 -c "getextattr -q user one $f" >/dev/null 2>&1 && echo "   extattr read: allowed" || echo "   extattr read: denied"
	su -m u1 -c "runat $f 'cat one'" >/dev/null 2>&1 && echo "   named read:   allowed" || echo "   named read:   denied"
	su -m u1 -c "cat $f" >/dev/null 2>&1 && echo "   data read:    allowed" || echo "   data read:    denied"
done
zpool destroy napool
exit 0
