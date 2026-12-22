#!/bin/sh
# order.sh stock|fixed: the owner's access before and after an SMB client
# writes an ACL back with the DENY ACEs first.  ZFS is the one of the release.
set -u
v=$1 out=/var/tmp/out; mkdir -p $out
export ASSUME_ALWAYS_YES=YES PATH=/usr/local/sbin:/usr/local/bin:$PATH
if [ $v = fixed ]; then pkg add $out/samba.pkg || exit 1; else pkg install -y samba425 >/dev/null || exit 1; fi
pkg info | grep '^samba4'; uname -r; kldload -n zfs; zfs version
pw groupadd proj -g 3100; pw groupadd other -g 3101
pw useradd m1 -u 2101 -g proj; pw useradd m2 -u 2102 -g proj; pw useradd o1 -u 2103 -g other
truncate -s 512m /var/tmp/z.img
zpool create -f -o cachefile=none -O mountpoint=/z -O aclmode=discard z /var/tmp/z.img || exit 1
chmod 755 /z
cat > /usr/local/etc/smb4.conf <<S
[global]
 workgroup = W
 server role = standalone server
[simple]
 path = /z
 read only = no
 vfs objects = zfsacl
[special]
 path = /z
 read only = no
 vfs objects = zfsacl
 nfs4:mode = special
S
printf 'pw12345\npw12345\n' | smbpasswd -s -a m1
smbd -D; sleep 3
cc -Wall -O1 -o /var/tmp/acc /var/tmp/s/acc.c || exit 1
A=/var/tmp/acc
smb() { s=$1; shift; smbcacls //127.0.0.1/$s -U m1%pw12345 "$@" >/dev/null 2>&1; echo $?; }
acl1() { getfacl -qn $1 | tr -d ' ' | tr '\n' ' '; }
new() { touch $1; chown 2101:3100 $1; chmod $2 $1; }
# all modes: give another user read
all() {
	for u in $2; do for g in 0 1 2 3 4 5 6 7; do for o in 0 1 2 3 4 5 6 7; do
		m=$u$g$o f=$1-$m; new /z/$f $m
		b=$($A /z/$f) ba=$(acl1 /z/$f)
		r=$(smb $1 $f --add 'ACL:o1:ALLOWED/0x0/READ')
		echo "$v $1 $m | rc $r | $b | $($A /z/$f) | $ba| $(acl1 /z/$f)"
	done; done; done > $out/all-$v-$1-$2.txt
}
for s in simple special; do for u in 0 4 6 7; do all $s $u & done; done; wait
cat $out/all-$v-*.txt > $out/all-$v.txt
# a DENY the client adds must hold, for the owner as well
for s in simple special; do for m in 644 664 604 707 640 777; do
	for a in 'Unix Group\proj:DENIED/0x0/READ' 'o1:DENIED/0x0/READ' 'm2:DENIED/0x0/READ'; do
		f=d-$s-$m-$(echo "$a" | tr -cd 'a-z0-9'); new /z/$f $m; b=$($A /z/$f)
		r=$(smb $s $f --add "ACL:$a")
		echo "$v $s $m $a | rc $r | $b | $($A /z/$f) | $(acl1 /z/$f)"
	done
done; done > $out/deny-$v.txt
new /z/twice 604
for i in 1 2 3; do smb special twice --add "ACL:o1:ALLOWED/0x0/$i"; acl1 /z/twice; echo; done > $out/twice-$v.txt
awk -F'|' '{split($3,b," ");split($4,a," ");split(b[2],x,"/");split(a[2],y,"/");n++; if($2!~/rc 0/)e++; else {if(x[1]!=y[1]){o++;l=l" "$1} if(x[2]!=y[2])g++}} END{print n" cases, "e+0" not set, owner changed "o+0", member changed "g+0;print l}' $out/all-$v.txt
echo done
