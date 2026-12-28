#!/bin/sh
# setid.sh DIR: with aclmode=full, does losing the setuid bit cost the access
# that an ACL gives a named user?  AS is as.c, SETACL what sets ACLs on Linux.
set -u
d=$1/sp; mkdir -p $d; rm -f $d/v; truncate -s 512m $d/v; bad=0
L=; [ "$(uname)" = Linux ] && L=yes
ck() { [ "$2" = "$3" ] && echo "ok   $1: $2" || { echo "BAD  $1: $2, expected $3"; bad=$((bad + 1)); }; }
sato() { if $AS 2106 3300 "$@" >/dev/null 2>&1; then echo yes; else echo no; fi; }
wr() { sato sh -c "echo x >> $1"; }
md() { stat -c %a $1 2>/dev/null || stat -f %Mp%Lp $1; }
fs() { if [ $L ]; then sync "$1"; else fsync "$1"; fi || echo "fsync failed"; }
new() {	# FILE MODE: the owner is 2101:3100, and the ACL lets 2106 write
	echo abc > $1; chown 2101:3100 $1; chmod $2 $1
	if [ $L ]; then
		$SETACL $1 0:0:u2106:0x27 0:0:owner@:0x1e01bf 0:0:group@:0x1200a9 0:0:everyone@:0x120088 || echo "BAD  setacl"
	else
		setfacl -a 0 user:2106:rwxp:allow $1
	fi
}
o=; [ $L ] && o="-O acltype=nfsv4"
zpool create -f -o cachefile=none $o -O aclmode=full -O mountpoint=/sp sp $d/v || exit 1
chmod 755 /sp; cd /sp
new w 4750; echo "mode $(md w)"
ck "write" "$(wr w)" yes; echo "mode $(md w)"; ck "write again" "$(wr w)" yes
new t 4750
ck "truncate" "$(sato truncate -s 1 t)" yes; echo "mode $(md t)"; ck "write after truncate" "$(wr t)" yes
new e 4750
ck "O_TRUNC" "$(sato sh -c 'echo y > e')" yes; echo "mode $(md e)"; ck "write after O_TRUNC" "$(wr e)" yes
new g 4750
$AS 2101 3100,3101 chgrp 3101 g || echo "BAD  chgrp"; echo "mode $(md g)"; ck "write after chgrp" "$(wr g)" yes
new c 4750; chown 2102 c; echo "mode $(md c)"; ck "write after chown" "$(wr c)" yes
new b 6750; chmod 750 b; ck "write after dropping both by chmod" "$(wr b)" yes
# a limit is still set by every other mode, and stays
new l 4750; chmod 4751 l; ck "write after another mode" "$(wr l)" no
chmod 751 l; ck "write after dropping setuid then" "$(wr l)" no
new a 750; chmod 4750 a; ck "write after adding setuid" "$(wr a)" no
new s 750; chmod 750 s; ck "write after the same mode" "$(wr s)" no
new h 4750; chmod 4700 h; chmod 700 h; ck "read" "$(sato cat h)" no; chmod 770 h; ck "write after 770" "$(wr h)" yes
# the setuid bit that a write dropped, replayed from the log
new r 4750; echo a > s2; fs s2; zpool sync sp
zpool freeze sp || exit 1
ck "write, in the log" "$(wr r)" yes; fs r; m=$(md r)
cd /; zpool export sp && zpool import -o cachefile=none -d $d sp || exit 1; cd /sp
ck "replayed" "$(cat r | wc -l | tr -d ' ')" 2; ck "mode replayed" "$(md r)" "$m"; ck "write after the replay" "$(wr r)" yes
cd /; zpool destroy sp
echo "setid: $bad bad"; [ $bad = 0 ]
