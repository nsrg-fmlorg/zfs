#!/bin/sh
# openzfs.ko for base, tip and new, with assertions
set -ux
BASE=$1 TIP=$2 NEW=$3 out=/var/tmp/out; mkdir -p $out
export ASSUME_ALWAYS_YES=YES
pkg install -y autoconf automake autotools git gmake libtool pkgconf python3 >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$rel/src.txz" && tar -C / -xf /var/tmp/src.txz usr/src/sys || exit 1
git config --global --add safe.directory '*'
git show $TIP:module/os/freebsd/zfs/zfs_acl.c >/dev/null || exit 1
for v in base new; do
	r=$TIP; [ $v = base ] && r=$BASE; [ $v = new ] && r=$NEW
	w=/var/tmp/w-$v; git worktree add -q --detach $w $r || exit 1
	(cd $w
	 ./autogen.sh >/dev/null 2>&1 && ./configure --with-config=kernel >/dev/null 2>&1
	 gmake -C module gitrev >/dev/null 2>&1
	 make -C module -f Makefile.bsd -j$(sysctl -n hw.ncpu) WITH_DEBUG=true >$out/build-$v.log 2>&1) || { tail -40 $out/build-$v.log; exit 1; }
	k=$(find $w/module -name openzfs.ko | head -1); cp $k $out/$v.ko || exit 1
done
sha256 $out/*.ko
