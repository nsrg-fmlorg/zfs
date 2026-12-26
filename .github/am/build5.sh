#!/bin/sh
# openzfs.ko, with assertions, for each revision
set -ux
out=/var/tmp/out; mkdir -p $out
export ASSUME_ALWAYS_YES=YES
pkg install -y autoconf automake autotools git gmake libtool pkgconf python3 >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$rel/src.txz" && tar -C / -xf /var/tmp/src.txz usr/src/sys || exit 1
git config --global --add safe.directory '*'
for x in oldc:6b7af7f90524052369115501083c18a91b29d79c newc:5bf90b0af92d43de2e5cf4831138eea071f974da \
    oldo:de7715c1e2083b5057713774e11820521825a9b5 newo:80e379d33fe6040384bf03ed307bf7b49758a34c \
    all:c745e275045e8e82dc7fd2d3f355ab89ddddc0c9; do
	v=${x%%:*} w=/var/tmp/w-${x%%:*}; git worktree add -q --detach $w ${x#*:} || exit 1
	(cd $w
	 ./autogen.sh >/dev/null 2>&1 && ./configure --with-config=kernel >/dev/null 2>&1
	 gmake -C module gitrev >/dev/null 2>&1
	 make -C module -f Makefile.bsd -j$(sysctl -n hw.ncpu) WITH_DEBUG=true >$out/build-$v.log 2>&1) || { tail -40 $out/build-$v.log; exit 1; }
	cp $(find $w/module -name openzfs.ko | head -1) $out/$v.ko || exit 1
	rm -r $w
done
sha256 $out/*.ko
