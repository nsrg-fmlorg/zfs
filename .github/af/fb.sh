#!/bin/sh
# fb.sh REV BACK: build REV on FreeBSD with assertions and run dir.sh, back.c and full.c.
set -u
out=/var/tmp/afout; mkdir -p $out; w=/var/tmp/w
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake ksh libtool pkgconf python3 bash >/dev/null 2>&1
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$rel/src.txz" && tar -C / -xf /var/tmp/src.txz usr/src/sys && rm /var/tmp/src.txz || exit 1
git config --global --add safe.directory '*'
git worktree add -q --detach $w $1 || exit 1
cc -Wall -o /var/tmp/as .github/af/as.c && cc -Wall -O1 -o /var/tmp/back .github/af/back.c && cc -Wall -Wextra -O1 -o /var/tmp/full .github/af/full.c && cp .github/af/dir.sh .github/af/replay.sh .github/af/setid.sh /var/tmp/ || exit 1
cd $w
{ ./autogen.sh && ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local --enable-debug &&
    gmake -j$(sysctl -n hw.ncpu) && gmake install; } >$out/build.log 2>&1 || { tail -60 $out/build.log; exit 1; }
kldstat -qn zfs && kldunload zfs; kldload /boot/modules/openzfs.ko || exit 1
export PATH=/usr/local/sbin:/usr/local/bin:$PATH; sysctl -n vfs.zfs.version.module
mkdir -p /var/tmp/vd; truncate -s 1g /var/tmp/vd/a
zpool create -f -O mountpoint=/z z /var/tmp/vd/a && chmod 755 /z && r=0
for m in keepdeny full; do
	zfs create z/$m; AS=/var/tmp/as sh /var/tmp/dir.sh z/$m /z/$m nfsv4 $m 2>&1 | tee $out/dir-$m.txt
	tail -1 $out/dir-$m.txt | grep -q ' 0 bad' || r=1
	zfs create -o aclmode=$m -o sync=disabled z/b$m; /var/tmp/back /z/b$m 4 2>&1 | tee $out/back-$m.txt
done
zfs create -o aclmode=full -o sync=disabled z/f; /var/tmp/full /z/f 2>&1 | tee $out/full.txt
grep -q '^full: 0 bad' $out/full.txt || r=1
AS=/var/tmp/as sh /var/tmp/replay.sh /var/tmp 2>&1 | tee $out/replay.txt; grep -q "^replay: 0 bad" $out/replay.txt || r=1
AS=/var/tmp/as sh /var/tmp/setid.sh /var/tmp 2>&1 | tee $out/setid.txt; grep -q "^setid: 0 bad" $out/setid.txt || r=1
zpool get feature@acl_limit,feature@aclmode_keepdeny z
zpool destroy z; dmesg | grep -iE 'panic|assert|VERIFY' | head
exit $r
