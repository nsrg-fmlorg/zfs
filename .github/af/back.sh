#!/bin/sh
# back.sh: DENY ACEs that name the owner and the owning group, on FreeBSD:
# the files of back.c, and who may delete in a directory.
set -u
out=/var/tmp/out; mkdir -p $out; K=/var/tmp/ko
cc -Wall -O1 -o /var/tmp/back /var/tmp/s/back.c || exit 1
kldstat -qn openzfs.ko && kldunload openzfs.ko; kldstat -qn zfs.ko && kldunload zfs.ko
mkdir -p /var/tmp/m && cp $K/draft.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1
env ASSUME_ALWAYS_YES=YES pkg install -y gettext-runtime >/dev/null 2>&1
tar -C / -xf $K/draft-user.tgz && ldconfig -m /usr/local/lib; export PATH=/usr/local/sbin:/usr/local/bin:$PATH
pw groupadd proj -g 3100; pw groupadd other -g 3101
pw useradd u1 -u 2101 -g proj; pw useradd m2 -u 2102 -g proj; pw useradd o1 -u 2103 -g other
truncate -s 1g /var/tmp/z.img; zpool create -f -o cachefile=none -O mountpoint=/z z /var/tmp/z.img || exit 1; chmod 755 /z
zfs create -o aclmode=full z/f
{
zfs set sync=disabled z
time /var/tmp/back /z/f 1
del() { # user file
	touch $2; chown $3 $2; su -m $1 -c "rm -f $2" 2>/dev/null
	[ -e $2 ] && { rm -f $2; printf 'no '; } || printf 'yes '
}
d=/z/f/d
for m in 755 775 777 1775 1777 0570 0370 0070 0077; do for who in none user:2101 group:3100 both; do
	rm -rf $d; mkdir $d; chown 2101:3100 $d
	case $who in none) ;; both) setfacl -a 0 user:2101:D:deny,group:3100:D:deny $d ;; *) setfacl -a 0 $who:D:deny $d ;; esac
	chmod $m $d; chmod $m $d
	printf '%s' "dir $m deny D $who | mode $(stat -f %OLp $d) $(getfacl -q $d | wc -l | tr -d ' ') entries | owner, member, other delete root's: "
	del u1 $d/x 0:0; del m2 $d/x 0:0; del o1 $d/x 0:0
	printf '| their own: '
	del u1 $d/x 2101; del m2 $d/x 2102; del o1 $d/x 2103
	chown 0:0 $d; chmod $m $d
	printf '| after chown 0:0, chmod: '
	del u1 $d/x 0:0; del m2 $d/x 0:0; del o1 $d/x 0:0; echo
	[ $m = 775 -o $m = 1775 ] && { chown 2101:3100 $d; chmod $m $d; getfacl -qn $d; }
done; done
# chgrp keeps what a directory passes on
d=/z/f/inh; mkdir $d; chown 2101:3100 $d
setfacl -a 0 user:2102:rwxp:fd:allow,group:3100:w:fd:deny $d; chmod 750 $d
echo "inherit, before chgrp"; getfacl -qn $d
chgrp 3101 $d; echo "after chgrp, mode $(stat -f %OLp $d)"; getfacl -qn $d
touch $d/f; echo "file below"; getfacl -qn $d/f
} > $out/back.txt 2>&1
cat $out/back.txt
zpool export z && zpool import -d /var/tmp z || exit 1
zpool destroy z; dmesg | grep -iE 'panic|assert|VERIFY' | head
echo done
