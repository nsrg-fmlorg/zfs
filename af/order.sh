#!/bin/sh
# order.sh stock|fixed base|full: what the owner and a member may do before
# and after an SMB client adds an entry for somebody else, and after a chmod.
set -u
v=$1 z=$2 S=/var/tmp/s out=/var/tmp/out B=/var/tmp/w/samba/bin R=/var/tmp/w/r
export PATH=$B:/usr/local/sbin:/usr/local/bin:$PATH ASSUME_ALWAYS_YES=yes
mode=discard
if [ $z = full ]; then
	pkg install -y gettext-runtime >/dev/null 2>&1
	kldstat -qn openzfs.ko && kldunload openzfs.ko; kldstat -qn zfs.ko && kldunload zfs.ko
	mkdir -p /var/tmp/m && cp /var/tmp/ko/draft.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1
	tar -C / -xf /var/tmp/ko/draft-user.tgz && ldconfig -m /usr/local/lib || exit 1; mode=full
else kldload -n zfs; fi
zfs version
pw groupadd proj -g 3100; pw groupadd other -g 3101
pw useradd m1 -u 2101 -g proj; pw useradd m2 -u 2102 -g proj; pw useradd o1 -u 2103 -g other
truncate -s 1g /var/tmp/z.img
zpool create -f -o cachefile=none -O mountpoint=/z -O aclmode=$mode -O sync=disabled z /var/tmp/z.img || exit 1; chmod 755 /z
mkdir -p $R/p $R/n $R/log; chmod 700 $R/p; CF=$R/smb.conf
cat > $CF <<C
[global]
 workgroup = W
 server role = standalone server
 log file = $R/log/log.%m
 lock directory = $R
 state directory = $R
 cache directory = $R
 pid directory = $R
 private dir = $R/p
 ncalrpc dir = $R/n
 interfaces = 127.0.0.1
 bind interfaces only = yes
 smb ports = 445
 disable netbios = yes
 load printers = no
 rpc start on demand helpers = no
 vfs objects = zfsacl
[simple]
 path = /z
 read only = no
 zfsacl:restore_order = yes
[special]
 path = /z
 read only = no
 nfs4:mode = special
 zfsacl:restore_order = yes
[off]
 path = /z
 read only = no
C
for u in m1 m2 o1; do printf 'pw12345\npw12345\n' | smbpasswd -c $CF -s -a $u || exit 1; done
samba-dcerpcd -s $CF -D $B/rpcd_lsad $B/rpcd_classic; sleep 2; smbd -s $CF -D; sleep 3; [ -f $R/smbd.pid ] || exit 1
cc -Wall -O1 -o /var/tmp/acc $S/acc.c || exit 1
A=/var/tmp/acc
smb() { s=$1; shift; smbcacls -s $CF //127.0.0.1/$s -U m1%pw12345 "$@" >/dev/null 2>&1; echo $?; }
acl1() { getfacl -qn $1 | tr -d ' ' | tr '\n' ' '; }
new() { rm -f $1; touch $1; chown 2101:3100 $1; for i in $3; do setfacl -a 0 $i $1; done; chmod $2 $1; }
echo x > /z/w; chown 2101:3100 /z/w; chmod 644 /z/w
[ $(smb simple w --add ACL:o1:ALLOWED/0x0/FULL) = 0 ] && getfacl -qn /z/w | grep -q 'user:2103:rwx' || { echo "cannot store an ACL"; smbcacls -s $CF //127.0.0.1/simple -U m1%pw12345 w --add ACL:o1:ALLOWED/0x0/FULL; getfacl -n /z/w; tail -5 $R/log/*; exit 1; }
# share, names denied, first digit
all() {
	case $2 in
	none) n= ;; owner) n=user:2101:rwx::deny ;; group) n=group:3100:rw::deny ;;
	both) n='user:2101:w::deny group:3100:r::deny' ;; member) n=user:2102:r::deny ;;
	esac
	for g in 0 1 2 3 4 5 6 7; do for o in 0 1 2 3 4 5 6 7; do
		m=$3$g$o; f=/z/$1-$2-$m; new $f $m "$n"
		b=$($A $f) ba=$(acl1 $f); r=$(smb $1 ${f#/z/} --add 'ACL:o1:ALLOWED/0x0/READ')
		c=$($A $f) ca=$(acl1 $f); smb $1 ${f#/z/} --add 'ACL:o1:ALLOWED/0x0/CHANGE' >/dev/null
		d=$($A $f) da=$(acl1 $f); chmod $m $f
		echo "$1 $2 $m | rc $r | $b | $c | $d | $($A $f) | $ba | $ca | $da | $(acl1 $f)"
	done; done > $out/all-$1-$2-$3.txt
}
if [ $z = full ]; then N='none owner group both member'; else N=none; fi
for n in $N; do for u in 0 4 6 7; do for s in simple special; do all $s $n $u & done; done; wait; done
for u in 0 6; do all off none $u & done; wait
cat $out/all-*-*-*.txt > $out/all.txt; rm $out/all-*-*-*.txt
# a DENY the client adds must hold, for the owner as well
for s in simple special; do for m in 644 664 604 707 640 777; do for a in 'Unix Group\proj:DENIED/0x0/READ' 'm1:DENIED/0x0/READ' 'o1:DENIED/0x0/READ' 'm2:DENIED/0x0/READ'; do
	f=/z/d-$s-$m-$(echo "$a" | tr -cd 'a-z0-9'); new $f $m ''; b=$($A $f)
	r=$(smb $s ${f#/z/} --add "ACL:$a"); echo "$s $m $a | rc $r | $b | $($A $f) | $(acl1 $f)"
done; done; done > $out/deny.txt
# entries that new files inherit, and one that is inherited, before a chmod
for s in simple special; do
	d=/z/i-$s; mkdir $d; chown 2101:3100 $d
	setfacl -b $d; setfacl -a 0 owner@:rwxpDaARWcCos:fd:allow,group@:wxp:fd:deny,everyone@:rxaRcs:fd:allow $d
	b=$($A $d); r=$(smb $s ${d#/z/} --add 'ACL:o1:ALLOWED/0x0/READ')
	echo "$s dir | rc $r | $b | $($A $d) | $(acl1 $d)"
	echo x > $d/f; chown 2101:3100 $d/f; echo "$s file created below | $($A $d/f) | $(acl1 $d/f)"
	b=$($A $d/f) ba=$(acl1 $d/f); r=$(smb $s ${d#/z/}/f -I copy)
	echo "$s inheritance turned off, entries kept | rc $r | $b | $($A $d/f) | $ba | $(acl1 $d/f)"
	d=/z/j-$s; mkdir $d; chown 2101:3100 $d; setfacl -a 0 user:2102:rw:fd:deny $d
	f=$d/f; echo x > $f; chown 2101:3100 $f; chmod 664 $f; b=$($A $f) ba=$(acl1 $f)
	r=$(smb $s ${f#/z/} --add 'ACL:o1:ALLOWED/0x0/CHANGE')
	echo "$s inherited DENY for m2, chmod | rc $r | $b | $($A $f) | $ba | $(acl1 $f)"
done > $out/inherit.txt
python3 $S/sum.py $out | tee $out/sum.txt
kill $(cat $R/smbd.pid) $(cat $R/samba-dcerpcd.pid); cp $R/log/log.* $out/ 2>/dev/null; echo done
