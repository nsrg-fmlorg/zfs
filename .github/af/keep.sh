#!/bin/sh
# keep.sh draft|keep: ACLs put in DENY-first order after a chmod with
# aclmode=full, by setacl and through Samba.
set -u
v=$1 out=/var/tmp/out K=/var/tmp/ko; mkdir -p $out
export ASSUME_ALWAYS_YES=YES
p=$(pkg search -q '^samba4[0-9]*-' | sort | tail -1); pkg install -y $p gettext-runtime >/dev/null 2>&1 || exit 1
echo "package $(pkg info | grep '^samba4')"; ls -l /usr/local/lib/shared-modules/vfs/zfsacl.so
kldstat -qn openzfs.ko && kldunload openzfs.ko; kldstat -qn zfs.ko && kldunload zfs.ko
mkdir -p /var/tmp/m && cp $K/$v.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1
tar -C / -xf $K/draft-user.tgz && ldconfig -m /usr/local/lib; export PATH=/usr/local/sbin:/usr/local/bin:$PATH
pw groupadd proj -g 3100; pw groupadd other -g 3101
pw useradd m1 -u 2101 -g proj -m; pw useradd m2 -u 2102 -g proj -m; pw useradd o1 -u 2103 -g other -m
truncate -s 512m /var/tmp/z.img; zpool create -f -o cachefile=none -O mountpoint=/z z /var/tmp/z.img || exit 1; chmod 755 /z
cat > /usr/local/etc/smb4.conf <<S
[global]
 workgroup = W
 server role = standalone server
[z]
 path = /z
 read only = no
 vfs objects = zfsacl
 nfs4:mode = special
 nfs4:acedup = merge
 nfs4:chown = yes
S
printf 'pw12345\npw12345\n' | smbpasswd -s -a m1
service samba_server onestart || smbd -D
cc -Wall -O1 -o /var/tmp/acc /var/tmp/s/acc.c && cc -Wall -O1 -o /var/tmp/setacl /var/tmp/s/setacl.c || exit 1
A=/var/tmp/acc
smb() { smbcacls //127.0.0.1/z -U m1%pw12345 "$@" >/dev/null 2>&1; echo "$?"; }
acl1() { getfacl -qn $1 | tr -d ' ' | tr '\n' ' '; }
sorted() { getfacl -qn $1 | grep ':deny'; getfacl -qn $1 | grep ':allow'; }
setcase() {
	case $2 in
	named) setfacl -a 0 user:2102:rwxp:allow,user:2103:rwxp:allow $1 ;;
	named-deny) setfacl -a 0 user:2102:r:deny,group:3101:r:deny $1 ;;
	named-owner) setfacl -a 0 user:2101:rwxp:allow $1 ;;
	named-owner-deny) setfacl -a 0 user:2101:rx:deny $1 ;;
	both-deny) setfacl -a 0 user:2101:rwp:deny,group:3100:rx:deny $1 ;;
	named-ogroup-deny) setfacl -a 0 group:3100:wp:deny $1 ;;
	other-bits) setfacl -a 0 everyone@:dC:allow,group@:d:deny,user:2102:dC:allow $1 ;;
	esac
}
i=0; while ! smbclient -L 127.0.0.1 -U m1%pw12345 >/dev/null 2>&1 && [ $i -lt 20 ]; do sleep 1; i=$((i+1)); done
zfs create -o aclmode=full z/f; chown 2101:3100 /z/f
part() { # kind case
	k=$1 c=$2
	for m in 640 470 047 707 604 000 777 460; do
		for t in set smb deny gdeny; do
			n=$k-$c-$m-$t; f=/z/f/$n
			[ $k = file ] && touch $f || mkdir $f
			chown 2101:3100 $f; chmod 644 $f; setcase $f $c; chmod $m $f
			L="$v $k $c $m"
			echo "$L $t 0-chmod | rc 0 | $($A $f) | $(acl1 $f)"
			case $t in
			set)
				sorted $f | /var/tmp/setacl $f; echo "$L $t 1-sorted | rc $? | $($A $f) | $(acl1 $f)" ;;
			smb)
				r=$(smb f/$n --add 'ACL:o1:ALLOWED/0x0/0x1'); echo "$L $t 1-add-o1-r | rc $r | $($A $f) | $(acl1 $f)"
				r=$(smb f/$n --add 'ACL:m2:ALLOWED/0x0/0x20'); echo "$L $t 2-add-m2-x | rc $r | $($A $f) | $(acl1 $f)"
				chmod $m $f; echo "$L $t 3-chmod-again | rc $? | $($A $f) | $(acl1 $f)" ;;
			deny)
				r=$(smb f/$n --add 'ACL:o1:DENIED/0x0/0x1'); echo "$L $t 1-deny-o1-r | rc $r | $($A $f) | $(acl1 $f)" ;;
			gdeny)
				r=$(smb f/$n --add 'ACL:Unix Group\proj:DENIED/0x0/0x1'); echo "$L $t 1-gdeny-r | rc $r | $($A $f) | $(acl1 $f)" ;;
			esac
		done
	done > $out/keep-$v-$k-$c.txt 2>&1
}
for c in trivial named named-deny named-owner named-owner-deny both-deny named-ogroup-deny other-bits; do part file $c & done
part dir named &
wait_n=0; wait
cat $out/keep-$v-*.txt > $out/keep-$v.txt; wc -l $out/keep-$v.txt
sum() { for f in /z/f/*; do echo "$(stat -f '%N %p' $f) $(acl1 $f)"; done; }
sum > /var/tmp/a; zpool export z && zpool import -d /var/tmp z && sum > /var/tmp/b
cmp /var/tmp/a /var/tmp/b && echo "export/import: unchanged" || diff /var/tmp/a /var/tmp/b | head
dmesg | grep -iE 'panic|assert|VERIFY|lock order' | head
service samba_server onestop >/dev/null 2>&1; pkill smbd; sleep 2
cd /; zpool destroy z && kldunload openzfs.ko && echo "unloaded"; dmesg | grep -i 'leak' | head
echo done
