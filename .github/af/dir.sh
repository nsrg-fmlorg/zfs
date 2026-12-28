#!/bin/sh
# dir.sh POOL DIR ACLTYPE: what the review of v7 asked for.  zfs and zpool are
# in PATH, AS runs a command as somebody, SETACL is the Linux ACL tool.
# Owner 2101, member 2102:3100, both 2104:3100,3101, new group 2103:3101.
set -u
P=$1 D=$2 T=$3 M=$4
os=$(uname -s) bad=0 n=0
ck() { # name got want
	n=$((n + 1))
	if [ "$2" = "$3" ]; then echo "ok   $T $1: $2"; else echo "BAD  $T $1: $2, expected $3"; bad=$((bad + 1)); fi
}
yn() { if "$@" >/dev/null 2>&1; then echo yes; else echo no; fi; }
mode() { if [ $os = Linux ]; then stat -c %a "$1"; else stat -f %Mp%Lp "$1" | sed 's/^0*\(.\)/\1/'; fi; }
bit() { case $1 in r) echo 1 ;; w) echo 6 ;; D) echo 64 ;; d) echo 65536 ;; wD) echo 70 ;; esac; }
deny() { # path who:perm[:fd]...: these DENY ACEs, before a plain ACL
	f=$1; shift; a=""
	for e; do
		w=${e%%:*}; r=${e#*:}; p=${r%%:*}; i=${r#$p}
		if [ $os = Linux ]; then a="$a 1:$([ -n "$i" ] && echo 3 || echo 0):$w:$(bit $p)"
		else
			case $w in u*) w=user:${w#u} ;; g*) w=group:${w#g} ;; esac
			case $p in w) p=wp ;; wD) p=wpD ;; esac
			a="$a,$w:$p$([ -n "$i" ] && echo :fd):deny"
		fi
	done
	if [ $os = Linux ]; then $SETACL "$f" $a 0:0:owner@:$((0x1f01bf)) 0:0:group@:$((0x120081)) 0:0:everyone@:$((0x120081))
	else setfacl -a 0 "${a#,}" "$f"; fi || echo "setacl failed: $f"
}
acl() { if [ $os = Linux ]; then $SETACL "$1"; else getfacl -qn "$1"; fi; }
cnt() { acl "$1" | grep -c .; }
isdeny() { acl "$1" | sed -n "$2p" | if [ $os = Linux ]; then grep -q 'type 1 '; else grep -q ':deny'; fi && echo deny || echo allow; }
as() { u=$1; shift; case $u in owner) $AS 2101 3100 "$@" ;; member) $AS 2102 3100 "$@" ;; both) $AS 2104 3100,3101 "$@" ;; new) $AS 2103 3101 "$@" ;; ownerboth) $AS 2101 3100,3101 "$@" ;; esac; }
rmv() { # who dir owner-of-file
	rm -f $2/x; : > $2/x; chown $3 $2/x; as $1 rm -f $2/x >/dev/null 2>&1 </dev/null; if [ -e $2/x ]; then echo no; else echo yes; fi; }

mkdir -p $D/$T; chmod 755 $D/$T; B=$D/$T
zfs set acltype=nfsv4 $P 2>/dev/null; zfs set aclmode=$M $P
for d in grp plain sticky; do mkdir $B/$d; chown 0:3100 $B/$d; done
mkdir $B/ctl; chown 0:3101 $B/ctl; chmod 770 $B/ctl; deny $B/ctl g3100:wD; [ $os = Linux ] && zfs set aclmode=passthrough $P; chmod 770 $B/ctl; zfs set aclmode=$M $P
deny $B/grp g3100:wD; deny $B/sticky g3100:D
mkdir $B/own; chown 2101:3100 $B/own; deny $B/own u2101:D; : > $B/own/f; deny $B/own/f u2101:d
for f in sid sid2 off; do : > $B/$f; chown 2101:3100 $B/$f; deny $B/$f u2101:r g3100:r; done
mkdir $B/many; chown 2101:3100 $B/many
l=""; for i in $(seq 1 60); do l="$l u2101:w:fd g3100:w:fd"; done; deny $B/many u2101:w:fd $l
[ $T = posix ] && { zfs set acltype=posix $P; zfs unmount $P; zfs mount $P; zfs get -H -o value acltype $P; }

echo "-- a directory with a DENY of write and delete_child for its group"
chmod 770 $B/grp
ck "member creates" "$(yn as member touch $B/grp/a)" yes
ck "member deletes root's file" "$(rmv member $B/grp 0)" yes
chgrp 3101 $B/grp
ck "after chgrp, mode" "$(mode $B/grp)" 770
# With acltype=posix the mode lets one create whatever the ACL says, so
# compare with a DENY ACE that was first all along.
ck "after chgrp, a member of both groups creates" "$(yn as both touch $B/grp/b)" "$(yn as both touch $B/ctl/b)"
ck "  deletes, DENY first all along" "$(rmv both $B/ctl 0)" no
ck "after chgrp, a member of both groups deletes" "$(rmv both $B/grp 0)" no
ck "after chgrp, a member of the new group creates" "$(yn as new touch $B/grp/c)" yes
chgrp 3100 $B/grp; chmod 770 $B/grp
ck "back, member deletes" "$(rmv member $B/grp 0)" yes

echo "-- no ACL: chmod leaves it trivial"
for m in 660 670 770 604 570 370; do
	chmod $m $B/plain; o=$(isdeny $B/plain 1 2>/dev/null)
	ck "mode" "$(mode $B/plain)" $m
	[ $T = nfsv4 ] && { a=$(acl $B/plain); zfs set aclmode=discard $P; chmod $m $B/plain
	    ck "$m, the ACL that discard makes" "$(printf '%s' "$a" | cksum)" "$(printf '%s' "$(acl $B/plain)" | cksum)"; zfs set aclmode=$M $P; }
done

echo "-- sticky directory with a DENY of delete_child for its group"
chmod 1770 $B/sticky
ck "member deletes root's file" "$(rmv member $B/sticky 0)" no
[ $os = Linux ] && w=yes || w=no
ck "member deletes an own file" "$(rmv member $B/sticky 2102)" $w

echo "-- owner named: delete_child on the directory, delete on the file"
chmod 755 $B/own; chmod 644 $B/own/f
ck "owner deletes root's file" "$(rmv owner $B/own 0)" yes
if [ $T = nfsv4 ]; then
	as owner rm -f $B/own/f 2>/dev/null </dev/null
	[ $os = Linux ] && w=no || w=yes
	ck "owner deletes the file with DENY delete" "$([ -e $B/own/f ] && echo no || echo yes)" $w
fi

echo "-- one setattr changes the group or the owner and the mode"
chmod 4755 $B/sid; as ownerboth chgrp 3101 $B/sid; ck "owner's chgrp, mode" "$(mode $B/sid)" 755
chmod 4755 $B/sid2; chown 2105:3101 $B/sid2; ck "root's chown, mode" "$(mode $B/sid2 | sed 's/^4//')" 755
if [ $T = nfsv4 ]; then
	ck "owner's chgrp, owner reads" "$(yn as ownerboth cat $B/sid)" no
	ck "owner's chgrp, both reads" "$(yn as both cat $B/sid)" no
	ck "owner's chgrp, new reads" "$(yn as new cat $B/sid)" yes
	acl $B/sid
	ck "root's chown, first owner reads" "$(yn as owner cat $B/sid2)" no
	ck "root's chown, both reads" "$(yn as both cat $B/sid2)" no
	ck "root's chown, new reads" "$(yn as new cat $B/sid2)" yes
fi

echo "-- aclmode is not $M any more"
if [ $T = nfsv4 ]; then
	chown 0 $B/off; chmod 640 $B/off; a=$(acl $B/off)
	zfs set aclmode=passthrough $P; chgrp 3101 $B/off
	# With full the ACL is made for the new group, so it does not get in.
	[ $M = full ] && w="changed no" || w="same yes"
	ck "chgrp leaves the ACL" "$([ "$(acl $B/off)" = "$a" ] && echo same || echo changed)" ${w% *}
	ck "both reads" "$(yn as both cat $B/off)" ${w#* }
	zfs set aclmode=$M $P; chmod 640 $B/off
	ck "chmod with $M: both reads" "$(yn as both cat $B/off)" no
	ck "chmod with $M: new reads" "$(yn as new cat $B/off)" yes
fi

echo "-- 121 inheritable DENY ACEs of the owner and the group"
if [ $T = nfsv4 ]; then
	m=0
	for w in 0:0 2101:3100 0:3101 2101:3100; do
		for c in 770 604 755; do chmod $c $B/many; ck "mode" "$(mode $B/many)" $c; k=$(cnt $B/many); [ $k -gt $m ] && m=$k; done
		mkdir $B/many/$c-$n; chmod 604 $B/many/$c-$n; k=$(cnt $B/many/$c-$n); [ $k -gt $m ] && m=$k
		chown $w $B/many; k=$(cnt $B/many); [ $k -gt $m ] && m=$k; [ $k = 0 ] && ck "ACL reads" no yes
	done
	echo "at most $m entries"; ck "at most 254" "$([ $m -le 254 ] && echo yes || echo no)" yes
fi

if [ $T = posix ]; then
	echo "-- the mode that setfacl set stays"
	: > $B/pm; chown 0:3100 $B/pm; zfs set acltype=nfsv4 $P; deny $B/pm g3100:r; zfs set acltype=posix $P; zfs unmount $P; zfs mount $P
	chmod 644 $B/pm; setfacl -m u:2102:rwx,m::rwx $B/pm; ck "setfacl, mode" "$(mode $B/pm)" 674
	chgrp 3101 $B/pm; ck "chgrp, mode" "$(mode $B/pm)" 674
	zfs unmount $P; zfs mount $P; ck "remounted, mode" "$(mode $B/pm)" 674
fi

if [ $T = nfsv4 ]; then
	echo "-- replay of the intent log"
	for f in r1 r2; do : > $B/$f; chown 2101:3100 $B/$f; deny $B/$f u2101:r g3100:r; done
	zfs set sync=always $P; dd if=/dev/zero of=$B/sync bs=4096 count=1 conv=fsync 2>/dev/null
	zpool sync; zpool freeze ${P%%/*}
	chmod 640 $B/r1; chmod 4755 $B/r2; as ownerboth chgrp 3101 $B/r2; chgrp 3101 $B/r1; : > $B/after
	a1=$(acl $B/r1) a2=$(acl $B/r2) m1=$(mode $B/r1) m2=$(mode $B/r2)
	zpool export ${P%%/*} && zpool import -d ${VD:-/var/tmp/vd} ${P%%/*} || exit 1
	ck "replayed" "$([ -e $B/after ] && echo yes || echo no)" yes
	ck "chmod and chgrp: ACL" "$([ "$(acl $B/r1)" = "$a1" ] && echo same || echo changed)" same
	ck "suid chgrp: ACL" "$([ "$(acl $B/r2)" = "$a2" ] && echo same || echo changed)" same
	ck "modes" "$(mode $B/r1) $(mode $B/r2)" "$m1 $m2"
	acl $B/r1
	zfs set sync=standard $P
fi
echo "$M $T: $n checks, $bad bad"
exit $((bad != 0))
