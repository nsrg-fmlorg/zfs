#!/bin/sh
# chmod with ACEs that name the owner or the owning group, base and tip.
set -u
out=/var/tmp/out; mkdir -p $out; K=/var/tmp/ko; S=/var/tmp/s
export ASSUME_ALWAYS_YES=YES; pkg install -y gettext-runtime python3 >/dev/null 2>&1
cc -Wall -O1 -o /var/tmp/acc $S/acc.c || exit 1
A=/var/tmp/acc
load() { kldstat -qn openzfs.ko && { kldunload openzfs.ko || exit 1; }; kldstat -qn zfs.ko && { kldunload zfs.ko || exit 1; }; mkdir -p /var/tmp/m && cp $K/$1.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1; echo "== $1 $(sysctl -n vfs.zfs.version.module)"; }
acl1() { getfacl -qn $1 | tr -d ' ' | tr '\n' ' '; }
setcase() {
	case $2 in
	trivial) ;;
	named) setfacl -a 0 user:2102:rwxp:allow,user:2103:rwxp:allow $1 ;;
	named-deny) setfacl -a 0 user:2102:r:deny,group:3101:r:deny $1 ;;
	owner-allow) setfacl -a 0 user:2101:rwxp:allow $1 ;;
	owner-deny) setfacl -a 0 user:2101:r:deny $1 ;;
	owner-more) setfacl -a 0 user:2101:rwxpdDC:allow $1 ;;
	ogroup-allow) setfacl -a 0 group:3100:rwxp:allow $1 ;;
	ogroup-deny) setfacl -a 0 group:3100:wp:deny $1 ;;
	ogroup-more) setfacl -a 0 group:3100:rwxpdD:allow $1 ;;
	ogroup-deny-more) setfacl -a 0 group:3100:wpd:deny $1 ;;
	ogroup-deny-member) setfacl -a 0 group:3100:rwxp:deny,user:2102:rwxp:allow $1 ;;
	owner-deny-other) setfacl -a 0 user:2101:r:deny,group:3100:r:allow $1 ;;
	owner-allow-first) setfacl -a 0 user:2101:rwp:allow,group:3100:rwp:deny $1 ;;
	other-bits) setfacl -a 0 everyone@:dC:allow,group@:d:deny,user:2102:dC:allow $1 ;;
	esac
}
CASES="trivial named named-deny owner-allow owner-deny owner-more ogroup-allow ogroup-deny ogroup-more ogroup-deny-more ogroup-deny-member owner-deny-other owner-allow-first other-bits"
one() {
	v=$1 am=$2 d=/z/$am; zfs create -o aclmode=$am -o aclinherit=passthrough z/$am || exit 1
	for c in $CASES; do
		f=$d/rt-$c; touch $f; chown 2101:3100 $f; chmod 644 $f; setcase $f $c
		echo "$v am=$am rt $c |$($A rt $f)"
		for m in 640 470 047 707 604 000 777 460; do
			f=$d/f-$c-$m; touch $f; chown 2101:3100 $f; chmod 644 $f; setcase $f $c
			b="$($A $f)"; chmod $m $f; e=$?
			a1="$($A $f) | $(acl1 $f)"; chmod $m $f; a2="$($A $f) | $(acl1 $f)"
			[ "$a1" = "$a2" ] && ag=same || ag="DIFFERS $a2"
			echo "$v am=$am chmod $c $m | rc $e | before $b | after $a1 | again $ag"
		done
	done
	for fl in fd f d fdn fdi; do
		t=$d/dir-$fl; mkdir $t; chown 2101:3100 $t
		setfacl -a 0 user:2101:rwxp:$fl:allow,group:3100:rwxpD:$fl:allow,group:3100:C:$fl:deny,user:2102:rwxp:$fl:allow $t
		touch $t/f1; mkdir $t/s1; b="$(acl1 $t/f1)/$(acl1 $t/s1)"
		chmod 750 $t; echo "$v am=$am dir $fl chmod 750 | $($A $t) | $(acl1 $t)"
		x="$(acl1 $t)"; chmod 750 $t; [ "$x" = "$(acl1 $t)" ] || echo "$v am=$am dir $fl again DIFFERS $(acl1 $t)"
		touch $t/f2; mkdir $t/s2; a="$(acl1 $t/f2)/$(acl1 $t/s2)"
		[ "$a" = "$b" ] && echo "$v am=$am dir $fl inherits as before" || echo "$v am=$am dir $fl inherits DIFFERENT | $b | $a"
	done
	# an ACL that takes more than the bonus buffer holds, each entry of which splits
	t=$d/big; mkdir $t; chown 2101:3100 $t; i=0
	while [ $i -lt 50 ]; do setfacl -a 0 group:3100:rwxpD:fd:allow $t; setfacl -a 0 user:2102:r:fd:deny $t; i=$((i+1)); done
	echo "$v am=$am big before $(getfacl -q $t | wc -l)"; chmod 750 $t; echo "$v am=$am big after rc $? $(getfacl -q $t | wc -l) | $($A $t)"
}
pw groupadd proj -g 3100; pw groupadd other -g 3101
for v in base draft; do
	load $v; truncate -s 0 /var/tmp/z.img; truncate -s 1g /var/tmp/z.img
	zpool create -f -o cachefile=none -O mountpoint=/z z /var/tmp/z.img || exit 1; chmod 755 /z
	for am in discard groupmask passthrough restricted; do one $v $am; done > $out/chm2-$v.txt 2>&1
	# owner, group and mode in one SETATTR
	for am in passthrough groupmask; do echo "/z/$am -maproot=root 127.0.0.1"; done > /etc/exports
	service rpcbind onestart; service mountd onestart; service nfsd onestart; service mountd onereload; sleep 2
	for am in passthrough groupmask; do for c in owner-allow owner-deny ogroup-allow ogroup-deny; do
		f=/z/$am/nfs-$c; touch $f; chown 0:0 $f; chmod 644 $f; setcase $f $c
		s=$(python3 $S/nfs3set.py /z/$am nfs-$c 640 2101 3100 2>&1 | tail -1)
		echo "$v am=$am nfs $c 640 | $s | $($A $f) | $(acl1 $f)"
	done; done 2>&1 | tee $out/nfs-$v.txt
	service nfsd onestop; service mountd onestop; sleep 1
	zpool export z && zpool import -d /var/tmp z || exit 1
	zpool scrub -w z; zpool status z | grep -E 'errors|scan'
	cd /; zpool destroy z || exit 1
done
dmesg | grep -iE 'panic|assert|VERIFY' | head
echo done
