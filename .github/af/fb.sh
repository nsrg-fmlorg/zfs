#!/bin/sh
# fb.sh REV BACK: build REV on FreeBSD with assertions and run dir.sh (back.c).
set -u
out=/var/tmp/afout; mkdir -p $out; w=/var/tmp/w
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake ksh libtool pkgconf python3 bash >/dev/null 2>&1
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$rel/src.txz" && tar -C / -xf /var/tmp/src.txz usr/src/sys && rm /var/tmp/src.txz || exit 1
git config --global --add safe.directory '*'
git worktree add -q --detach $w $1 || exit 1
cc -Wall -o /var/tmp/as .github/af/as.c && cc -Wall -O1 -o /var/tmp/back .github/af/back.c && cp .github/af/dir.sh /var/tmp/ || exit 1
cd $w
{ ./autogen.sh && ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local --enable-debug &&
    gmake -j$(sysctl -n hw.ncpu) && gmake install; } >$out/build.log 2>&1 || { tail -60 $out/build.log; exit 1; }
kldstat -qn zfs && kldunload zfs; kldload /boot/modules/openzfs.ko || exit 1
export PATH=/usr/local/sbin:/usr/local/bin:$PATH; sysctl -n vfs.zfs.version.module
mkdir -p /var/tmp/vd; truncate -s 1g /var/tmp/vd/a
zpool create -f -O mountpoint=/z z /var/tmp/vd/a && chmod 755 /z && zfs create z/t || exit 1
AS=/var/tmp/as sh /var/tmp/dir.sh z/t /z/t nfsv4 2>&1 | tee $out/dir.txt
tail -1 $out/dir.txt | grep -q ' 0 bad'; r=$?
if [ "$2" = yes ]; then zfs create -o aclmode=full -o sync=disabled z/b; /var/tmp/back /z/b 1 2>&1 | tee $out/back.txt; fi
zpool destroy z; dmesg | grep -iE 'panic|assert|VERIFY' | head
exit $r
