set -e
W=$1
uname -i -v
uname -i | grep -q KEEPDENY
cc -Wall -O2 -o /root/t $W/af/t.c
mdmfs -s 256m -o nfsv4acls md /mnt
mount | grep /mnt
chmod 755 /mnt; cd /mnt; touch f; mkdir d
for v in 0 1; do
	sysctl vfs.acl_nfs4_chmod_keep_deny=$v
	echo "== $([ $v = 1 ] && echo 'new form' || echo 'as it is today')"
	/root/t 20000
done
rm -f x; touch x; chown 2101:2201 x
setfacl -m u:2102:r::deny,u:2101:w::deny,g:2201:w::deny,u:2103:r::allow x
echo '-- before'; getfacl -n x
chmod 664 x; echo '-- chmod 664'; getfacl -n x
chgrp 2209 x; echo '-- chgrp 2209'; getfacl -n x
chmod 604 x; echo '-- chmod 604'; getfacl -n x
cd /; umount /mnt; 
dmesg | grep -iE 'panic|KASSERT|invalid ACL|lock order' || echo 'dmesg clean'
