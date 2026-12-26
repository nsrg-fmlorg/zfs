#!/bin/sh
# run.sh acl|special|replay|recv [aclinherit...]: old, base, tip in turn; UFS once
set -u
what=$1; shift; out=/var/tmp/out; mkdir -p $out; K=/var/tmp/ko
cc -Wall -Wno-unused-parameter -O1 -o /var/tmp/cmv /var/tmp/s/cmv.c || exit 1
C=/var/tmp/cmv; Z="-o cachefile=none -O mountpoint=/z"
load() { kldstat -qn openzfs.ko && { kldunload openzfs.ko || exit 1; }; kldstat -qn zfs.ko && { kldunload zfs.ko || exit 1; }; mkdir -p /var/tmp/m && cp $K/$1.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1; echo "== $1 $(sysctl -n vfs.zfs.version.module) $(sha256 -q $K/$1.ko)"; }
mk() { truncate -s 0 /var/tmp/z.img; truncate -s 2g /var/tmp/z.img; zpool create -f $Z z /var/tmp/z.img || exit 1; chmod 755 /z; }
rm0() { cd /; zpool destroy z || exit 1; }
date
case $what in
acl|special)
	for v in base new; do
		load $v; mk; t0=$(date +%s)
		for ai in $*; do for am in discard groupmask passthrough restricted; do
			zfs create -o aclinherit=$ai -o aclmode=$am z/$ai-$am
			sp=; [ $what = special ] && sp=1
			$C make /z/$ai-$am "ai=$ai am=$am" $sp
		done; done > $out/$what-$1-$v.txt 2>&1
		echo "$v $(wc -l < $out/$what-$1-$v.txt) lines $(($(date +%s)-t0))s"
		rm0
	done
	if [ $1 = restricted ]; then
		truncate -s 1g /var/tmp/u.img; md=$(mdconfig -f /var/tmp/u.img); newfs -U /dev/$md >/dev/null; mkdir -p /u; mount -o nfsv4acls /dev/$md /u || exit 1
		$C make /u "ufs" ${sp:-} > $out/$what-ufs.txt 2>&1; wc -l $out/$what-ufs.txt
	fi ;;
replay)
	# the log written and replayed by each, and written by one, replayed by another
	for p in base:base new:new base:new new:base; do
		w=${p%:*} r=${p#*:}; load $w; mk
		zfs create -o sync=always -o aclinherit=restricted z/a; zfs create -o sync=always -o aclinherit=restricted -o aclmode=restricted z/b
		zfs create -o sync=always -o aclinherit=passthrough z/c
		for x in a b c; do touch /z/$x/.s; done; zpool sync z; zpool freeze z || exit 1
		for x in a b c; do $C make /z/$x $x special >/dev/null; done
		for x in a b c; do $C dump /z/$x | sed "s/^/$x/"; done | sort > $out/replay-$w-$r-before.txt
		zpool export -f z || zpool export z; load $r
		zpool import -N -d /var/tmp z || exit 1; zdb -ivv z/a 2>/dev/null | grep -c TX_ ; zfs mount -a; mount | grep -c ' on /z'
		for x in a b c; do $C dump /z/$x | sed "s/^/$x/"; done | sort > $out/replay-$w-$r-after.txt
		sysctl kstat.zfs.misc.zil 2>/dev/null | grep -i replay
		wc -l $out/replay-$w-$r-*.txt; cmp $out/replay-$w-$r-before.txt $out/replay-$w-$r-after.txt && echo "$w -> $r same"
		diff $out/replay-$w-$r-before.txt $out/replay-$w-$r-after.txt | head -20
		rm0
	done ;;
recv)
	# made and sent by base; received, read and added to by tip, and base again
	load base; mk; zfs create -o aclinherit=restricted z/s; $C make /z/s s >/dev/null
	$C dump /z/s | sort > $out/recv-src.txt; zfs snapshot z/s@1; zfs send -p z/s@1 > /var/tmp/s.zfs; rm0
	for v in base new; do
		load $v; mk; zfs recv z/r < /var/tmp/s.zfs || exit 1
		zfs get -H -o property,value,source aclinherit,aclmode z/r
		$C dump /z/r | sort > $out/recv-$v.txt; cmp $out/recv-src.txt $out/recv-$v.txt && echo "$v: received objects unchanged"
		for d in allow3-077 group-modify-022 deny-w-everyone-022 deny-delete_child-002 named-owner-077; do for q in "" /d /d/d; do
			for um in 022 077; do su -m root -c "umask $um; touch /z/r/$d$q/new$um; mkdir /z/r/$d$q/newd$um"; done; done; done
		$C dump /z/r | grep /new | sort > $out/recvnew-$v.txt; wc -l $out/recvnew-$v.txt
		rm0
	done
	# what new made reads the same after an export and import
	load new; mk
	for ai in restricted noallow; do zfs create -o aclinherit=$ai z/$ai; $C make /z/$ai $ai special >/dev/null; $C make /z/$ai $ai >/dev/null; done
	for ai in restricted noallow; do $C dump /z/$ai; done | sort > $out/remount-before.txt
	zpool export z; zpool import -d /var/tmp z || exit 1
	for ai in restricted noallow; do $C dump /z/$ai; done | sort > $out/remount-after.txt
	wc -l $out/remount-before.txt; cmp $out/remount-before.txt $out/remount-after.txt && echo "remount: same"
	rm0 ;;
esac
date; dmesg | grep -iE 'panic|assert|VERIFY|lock order' | head
echo done
