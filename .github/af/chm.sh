#!/bin/sh
# chmod on base and on the change: each aclmode, round trip of the 512
# modes, reverse-slope modes, named entries, directories and what they
# pass on, chown, export/import, send/recv, the draft's mode computation,
# an older module importing aclmode=full, and a pool for Linux.
set -u
out=/var/tmp/out; mkdir -p $out; K=/var/tmp/ko
cc -Wall -O1 -o /var/tmp/acc /var/tmp/s/acc.c || exit 1
cc -Wall -Wno-unused-parameter -O1 -o /var/tmp/cmv /var/tmp/s/cmv.c || exit 1
A=/var/tmp/acc
load() { kldstat -qn openzfs.ko && { kldunload openzfs.ko || exit 1; }; kldstat -qn zfs.ko && { kldunload zfs.ko || exit 1; }; mkdir -p /var/tmp/m && cp $K/$1.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1; echo "== $1 $(sysctl -n vfs.zfs.version.module)"; }
mk() { truncate -s 0 /var/tmp/z.img; truncate -s 1g /var/tmp/z.img; zpool create -f -o cachefile=none -O mountpoint=/z z /var/tmp/z.img || exit 1; chmod 755 /z; }
acl1() { getfacl -qn $1 | tr -d ' ' | tr '\n' ' '; }
# setcase FILE CASE: the ACL before the chmod
setcase() {
	case $2 in
	trivial) ;;
	named) setfacl -a 0 user:2102:rwxp:allow,user:2103:rwxp:allow $1 ;;
	named-deny) setfacl -a 0 user:2102:r:deny,group:3101:r:deny $1 ;;
	named-owner) setfacl -a 0 user:2101:rwxp:allow $1 ;;
	named-ogroup-deny) setfacl -a 0 group:3100:wp:deny $1 ;;
	other-bits) setfacl -a 0 everyone@:dC:allow,group@:d:deny,user:2102:dC:allow $1 ;;
	esac
}
CASES="trivial named named-deny named-owner named-ogroup-deny other-bits"
MODES="640 470 047 707 604 000 777 460"
one() { # label am
	v=$1 am=$2 d=/z/$am
	zfs create -o aclmode=$am z/$am || return
	for c in $CASES; do
		f=$d/rt-$c; touch $f; chown 2101:3100 $f; chmod 644 $f; setcase $f $c
		echo "$v am=$am rt $c |$($A rt $f)"
		for m in $MODES; do
			f=$d/f-$c-$m; touch $f; chown 2101:3100 $f; chmod 644 $f; setcase $f $c
			b="$($A $f)"
			chmod $m $f; e=$?
			a1="$($A $f) | $(acl1 $f)"; chmod $m $f; a2="$($A $f) | $(acl1 $f)"
			[ "$a1" = "$a2" ] && ag=same || ag="DIFFERS $a2"
			echo "$v am=$am chmod $c $m | rc $e | before $b | after $a1 | again $ag"
		done
	done
	f=$d/twice; touch $f; chown 2101:3100 $f; setcase $f named
	for i in 1 2 3 4 5; do chmod 640 $f; printf '%s ' "$(getfacl -q $f | wc -l | tr -d ' ')"; done | sed "s/^/$v am=$am entries after each of five chmod 640: /"; echo
	# a directory, and what is made below it afterwards
	t=$d/dir; mkdir $t; chown 2101:3100 $t
	setfacl -a 0 owner@:rwxpD:fd:allow,group@:rwxp:fd:allow,user:2102:rwxp:fd:allow,everyone@:r:fd:deny,user:2103:rx:f:allow $t
	b="$($A $t)"; chmod 750 $t
	echo "$v am=$am dir chmod 750 | before $b | after $($A $t) | $(acl1 $t)"
	(umask 022; touch $t/f; mkdir $t/s; touch $t/s/g); chown 2101:3100 $t/f $t/s $t/s/g
	for x in f s s/g; do echo "$v am=$am dir below $x | $($A $t/$x) | $(acl1 $t/$x)"; done
	# chown
	f=$d/chown; touch $f; chown 2101:3100 $f; setcase $f named; chmod 640 $f
	b="$($A $f)"; chown 2102:3101 $f
	echo "$v am=$am chown to 2102:3101 | before $b | after $($A $f) | $(acl1 $f)"
	f=$d/audit; touch $f; setfacl -a 0 everyone@:w:S:audit $f 2>&1 | sed "s/^/$v am=$am audit entry: /"
}
if [ -f $K/draft-user.tgz ]; then
	env ASSUME_ALWAYS_YES=YES pkg install -y gettext-runtime >/dev/null 2>&1
	tar -C / -xf $K/draft-user.tgz && ldconfig -m /usr/local/lib; export PATH=/usr/local/sbin:/usr/local/bin:$PATH
	echo "userland $(which zfs) $(zfs version 2>/dev/null | head -1)"
fi
for v in base draft; do
	load $v; mk
	ams="discard groupmask passthrough restricted"; [ $v = draft ] && ams="$ams full"
	for am in $ams; do one $v $am; done > $out/chmod-$v.txt 2>&1
	wc -l $out/chmod-$v.txt
	/var/tmp/cmv dump /z | sort > $out/dump-$v-1.txt
	zpool export z && zpool import -d /var/tmp z || exit 1
	/var/tmp/cmv dump /z | sort > $out/dump-$v-2.txt
	cmp $out/dump-$v-1.txt $out/dump-$v-2.txt && echo "$v: export/import, $(wc -l < $out/dump-$v-1.txt) objects unchanged"
	zfs snapshot -r z@s
	for am in $ams; do
		zfs send -p z/$am@s | zfs recv z/r-$am || exit 1
		/var/tmp/cmv dump /z/$am | sort > /var/tmp/a.txt; /var/tmp/cmv dump /z/r-$am | sort > /var/tmp/b.txt
		cmp /var/tmp/a.txt /var/tmp/b.txt && echo "$v: send/recv aclmode=$am $(zfs get -H -o value,source aclmode z/r-$am | tr '\t' ' ') objects unchanged"
	done
	if [ $v = draft ]; then
		# the mode computation of 10.5
		sysctl vfs.zfs.acl_mode_draft=1
		for am in discard passthrough full; do
			zfs create -o aclmode=$am z/d-$am
			for c in trivial named named-owner named-ogroup-deny; do
				f=/z/d-$am/rt-$c; touch $f; chown 2101:3100 $f; chmod 644 $f; setcase $f $c
				echo "draft10.5 am=$am rt $c | after setfacl $($A $f) |$($A rt $f)"
			done
			f=/z/d-$am/f070; touch $f; chown 2101:3100 $f; chmod 070 $f
			echo "draft10.5 am=$am chmod 070 | $($A $f) | $(acl1 $f)"
		done > $out/mode-draft.txt 2>&1
		sysctl vfs.zfs.acl_mode_draft=0
		cat $out/mode-draft.txt
		# a module that does not know aclmode=full
		zpool export z; load base; zpool import -d /var/tmp z || exit 1
		{ zfs get -H -o name,value,source aclmode z/full
		f=/z/full/f-named-640; echo "base module, before | $($A $f) | $(acl1 $f)"
		chmod 600 $f; echo "base module, chmod 600 rc $? | $($A $f) | $(acl1 $f)"
		zfs set aclmode=full z/discard; echo "base module, zfs set aclmode=full rc $?"; } > $out/older-module.txt 2>&1
		cat $out/older-module.txt
		zpool export z; load draft; zpool import -d /var/tmp z || exit 1
	fi
	cd /; zpool destroy z || exit 1
done
# A pool for Linux, made by the change.
truncate -s 256m $out/fi.img
zpool create -o cachefile=none -O mountpoint=/fi fi $out/fi.img || exit 1; chmod 755 /fi
for am in passthrough full; do
	zfs create -o aclmode=$am fi/$am
	for c in $CASES; do for m in 640 470 047; do
		f=/fi/$am/f-$c-$m; touch $f; chown 2101:3100 $f; chmod 644 $f; setcase $f $c; chmod $m $f
		echo "freebsd am=$am $c $m | $($A $f)"
	done; done
	# set by setfacl, never by chmod
	for c in named-owner named-ogroup-deny; do
		f=/fi/$am/s-$c; touch $f; chown 2101:3100 $f; chmod 664 $f; setcase $f $c
		echo "freebsd am=$am setfacl $c | $($A $f) | $(acl1 $f)"
	done
done > $out/fi-freebsd.txt 2>&1
cat $out/fi-freebsd.txt
zpool export fi; xz -T0 $out/fi.img
dmesg | grep -iE 'panic|assert|VERIFY' | head
echo done
