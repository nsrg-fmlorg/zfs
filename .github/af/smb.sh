#!/bin/sh
# smb.sh REV: aclmode=full, and a client that saves the ACL through Samba.
set -u
out=/var/tmp/afout; mkdir -p $out; w=/var/tmp/w; bad=0
export ASSUME_ALWAYS_YES=YES MAKE=gmake
( fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$(freebsd-version -k | sed 's/-p[0-9]*$//')/src.txz" && tar -C / -xf /var/tmp/src.txz usr/src/sys && rm /var/tmp/src.txz ) &
pkg install -y autoconf automake autotools gettext-runtime git gmake ksh libtool pkgconf python3 bash >/dev/null 2>&1
p=$(pkg search -q '^samba4[0-9]*-' | sort | tail -1); pkg install -y $p >/dev/null 2>&1 || exit 1; echo "package $p"
wait
git config --global --add safe.directory '*'; cc -o /var/tmp/as .github/af/as.c && cc -O1 -o /var/tmp/back .github/af/back.c || exit 1
git worktree add -q --detach $w $1 && cd $w || exit 1
{ ./autogen.sh && ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local --enable-debug &&
    gmake -j$(sysctl -n hw.ncpu) && gmake install; } >$out/build.log 2>&1 || { tail -40 $out/build.log; exit 1; }
kldstat -qn zfs && kldunload zfs; kldload /boot/modules/openzfs.ko || exit 1
export PATH=/usr/local/sbin:/usr/local/bin:$PATH
pw groupadd proj -g 3100; pw groupadd other -g 3101
pw useradd owner -u 2101 -g proj -m; pw useradd sato -u 2102 -g other -m; pw useradd hana -u 2103 -g other -m
truncate -s 512m /var/tmp/z.img; zpool create -f -o cachefile=none -O aclmode=full -O mountpoint=/z z /var/tmp/z.img || exit 1
chmod 777 /z
cat > /usr/local/etc/smb4.conf <<C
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
C
printf 'pw12345\npw12345\n' | smbpasswd -s -a owner; service samba_server onestart >/dev/null || smbd -D; sleep 3
X="smbcacls //127.0.0.1/z -U owner%pw12345"
ck() { [ "$2" = "$3" ] && echo "ok   $1: $2" || { echo "BAD  $1: $2, expected $3"; bad=$((bad + 1)); }; }
acc() { r=; /var/tmp/as $1 $2 cat $f >/dev/null 2>&1 && r=r; /var/tmp/as $1 $2 sh -c "echo a >> $f" 2>/dev/null && r=${r}w; echo "${r:-none}"; }
new() { f=/z/$1; echo a > $f; chown 2101:3100 $f; chmod 640 $f; setfacl -a 0 user:2102:rwp:allow $f; ck "$1: sato, ACL set" $(acc 2102 3101) rw; chmod 640 $f; ck "$1: sato, chmod 640" $(acc 2102 3101) r; }
save() { "$@" || { echo "BAD  $*"; bad=$((bad + 1)); }; }
{
new same
echo "-- as SMB shows it"; $X same; getfacl -qn $f
echo "-- the ACL is saved as it is shown"
l=$($X same | sed -n 's/^ACL://p' | sed 's/^/ACL:/' | tr '\n' ',' | sed 's/,$//'); save $X same --set "$l"
getfacl -qn $f; ck "same: sato, saved" $(acc 2102 3101) r; ck "same: owner" $(acc 2101 3100) rw; ck "same: mode" $(stat -f %Lp $f) 640
chmod 660 $f; ck "same: sato, chmod 660 (forgotten)" $(acc 2102 3101) r; ck "same: group" $(acc 2109 3100) rw
new hana
echo "-- hana is given read and write"; save $X hana --add 'ACL:hana:ALLOWED/0x0/RW'
getfacl -qn $f; ck "hana: hana" $(acc 2103 3101) rw; ck "hana: sato" $(acc 2102 3101) r; ck "hana: owner" $(acc 2101 3100) rw
echo "mode $(stat -f %Lp $f)"
new none
chmod 660 $f; ck "none: sato, not saved, chmod 660" $(acc 2102 3101) rw
echo "-- the ACL is saved as it is shown, other modes"
all() { echo "owner=$(acc 2101 3100) group=$(acc 2109 3100) sato=$(acc 2102 3101) other=$(acc 2110 3101)"; }
for m in 600 640 660 604 460 406 644 666 440 060 006 620; do
	new m$m >/dev/null; chmod $m $f; b=$(all); s=$(getfacl -qn $f | tr -s ' \n' ' ')
	l=$($X m$m | sed -n 's/^ACL:/ACL:/p' | tr '\n' ',' | sed 's/,$//'); $X m$m --set "$l"; r=$?
	a=$(all); echo "mode $m, set returned $r, mode now $(stat -f %Lp $f)"; echo "   shown:  $s"; echo "   before: $b"; echo "   after:  $a"
	for i in $b; do k=${i%%=*}; v=${i#*=}; n=$(echo "$a" | tr ' ' '\n' | sed -n "s/^$k=//p")
		[ $v = none ] && v=; [ $n = none ] && n=
		case $n in *r*) case $v in *r*) ;; *) echo "BAD  $m $k gained r"; bad=$((bad + 1));; esac;; esac
		case $n in *w*) case $v in *w*) ;; *) echo "BAD  $m $k gained w"; bad=$((bad + 1));; esac;; esac
		[ "$v" = "$n" ] || echo "     $k: '$v' became '$n'"
	done
done
echo "-- a DENY that an earlier ALLOW had overridden"
f=/z/over; echo a > $f; chown 2101:3100 $f; setfacl -b $f; chmod 644 $f; setfacl -a 3 user:2102:r:deny $f; getfacl -qn $f
ck "over: sato, ACL set" $(acc 2102 3101) r; chmod 644 $f; getfacl -qn $f; ck "over: sato, chmod 644" $(acc 2102 3101) none; ck "over: other" $(acc 2110 3101) r
echo "-- a DENY that an ALLOW for the same user had overridden"
for m in full keepdeny; do
	zfs create -o aclmode=$m z/n$m; f=/z/n$m/f; echo a > $f; chown 2101:3100 $f; chmod 640 $f; setfacl -a 0 user:2102:r:deny $f; setfacl -a 0 user:2102:rwp:allow $f; getfacl -qn $f
	ck "$m named: sato, ACL set" $(acc 2102 3101) rw; chmod 640 $f; getfacl -qn $f; echo "$m named: sato, chmod 640: $(acc 2102 3101)"
done
echo "-- keepdeny, every mode"; zfs create -o aclmode=keepdeny -o sync=disabled z/b; /var/tmp/back /z/b 1
echo "smb: $bad bad"
} 2>&1 | tee $out/smb.txt
grep -q '^smb: 0 bad' $out/smb.txt
