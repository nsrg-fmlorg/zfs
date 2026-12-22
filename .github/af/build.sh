#!/bin/sh
# openzfs.ko of one variant, with assertions.  build.sh NAME REV
set -ux
v=$1 r=$2 out=/var/tmp/out; mkdir -p $out
export ASSUME_ALWAYS_YES=YES
pkg install -y autoconf automake autotools git gmake libtool pkgconf python3 >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$rel/src.txz" && tar -C / -xf /var/tmp/src.txz usr/src/sys || exit 1
git config --global --add safe.directory '*'
w=/var/tmp/w-$v; git worktree add -q --detach $w $r || exit 1
cd $w
if [ $v = deny ]; then python3 /var/tmp/s/deny.py || exit 1; git diff > $out/deny.diff; fi
./autogen.sh >/dev/null 2>&1 && ./configure --with-config=kernel >/dev/null 2>&1
gmake -C module gitrev >/dev/null 2>&1
make -C module -f Makefile.bsd -j$(sysctl -n hw.ncpu) WITH_DEBUG=true >$out/build-$v.log 2>&1 || { tail -40 $out/build-$v.log; exit 1; }
if [ $v = draft ]; then
	pkg install -y gettext-runtime ksh bash coreutils >/dev/null
	u=/var/tmp/u-$v; git worktree add -q --detach $u $r || exit 1
	(cd $u && ./autogen.sh >/dev/null 2>&1 &&
	    MAKE=gmake ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local --with-config=user >$out/configure-user.log 2>&1 &&
	    gmake -j$(sysctl -n hw.ncpu) >$out/build-user.log 2>&1 &&
	    gmake install DESTDIR=/var/tmp/dest >$out/install-user.log 2>&1) || { tail -40 $out/build-user.log; exit 1; }
	tar -C /var/tmp/dest -czf $out/draft-user.tgz usr/local/sbin usr/local/lib usr/local/bin || exit 1
fi
k=$(find $w/module -name openzfs.ko | head -1); cp $k $out/$v.ko || exit 1
sha256 $out/$v.ko
