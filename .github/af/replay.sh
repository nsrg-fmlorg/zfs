#!/bin/sh
# replay.sh DIR: chmod with aclmode=full that is only in the intent log.
# AS is as.c, SETACL what sets ACLs on Linux (see dir.sh).
set -u
d=$1/rp; mkdir -p $d; rm -f $d/v; truncate -s 512m $d/v; bad=0
ck() { [ "$2" = "$3" ] && echo "ok   $1: $2" || { echo "BAD  $1: $2, expected $3"; bad=$((bad + 1)); }; }
can() { if $AS 2106 3300 "$@" >/dev/null 2>&1; then echo yes; else echo no; fi; }
fs() { if [ "$(uname)" = Linux ]; then sync "$1"; else fsync "$1"; fi || echo "fsync failed"; }
o=; [ "$(uname)" = Linux ] && o="-O acltype=nfsv4"
zpool create -f -o cachefile=none $o -O aclmode=full -O mountpoint=/rp rp $d/v || exit 1
chmod 755 /rp; echo a > /rp/f; chown 2101:3100 /rp/f; chmod 644 /rp/f
if [ "$(uname)" = Linux ]; then
	$RUNNER_TEMP/full acl /rp/f 4 0 || exit 1
else
	setfacl -a 0 user:2106:r:allow /rp/f
fi
ck "ACL set" "$(can cat /rp/f)" yes
zpool sync rp; ck "feature before" "$(zpool get -H -o value feature@acl_limit rp)" enabled
# The log has to be there before the freeze.
echo a > /rp/s; fs /rp/s; zpool sync rp
zpool freeze rp || exit 1
echo b > /rp/g; chmod 600 /rp/f; fs /rp/g; fs /rp/f
ck "after chmod" "$(can cat /rp/f)" no
zpool export rp && zpool import -o cachefile=none -d $d rp || exit 1
ck "log replayed" "$(cat /rp/g)" b
ck "mode" "$(stat -c %a /rp/f 2>/dev/null || stat -f %Lp /rp/f)" 600
ck "access" "$(can cat /rp/f)" no
zpool sync rp; ck "feature" "$(zpool get -H -o value feature@acl_limit rp)" active
chmod 640 /rp/f; ck "raised again" "$(can cat /rp/f)" yes
zpool destroy rp
echo "replay: $bad bad"; [ $bad = 0 ]
