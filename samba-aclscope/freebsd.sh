#!/bin/sh
#
# Run as root in the FreeBSD VM, in a checkout of zakinko/zfs: build
# and load this OpenZFS, install Samba from packages, run probe.sh.
#
set -ux
HERE=$1
OUT=/var/tmp/out
mkdir -p $OUT
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake \
    libtool pkgconf python3 >/dev/null || exit 1
sp=$(pkg search -q '^samba4[0-9]*-' | sort -V | tail -1)
echo "samba package $sp" | tee $OUT/versions.txt
pkg install -y $sp >/dev/null || exit 1
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz \
    "https://download.freebsd.org/releases/amd64/$rel/src.txz" || exit 1
tar -C / -xf /var/tmp/src.txz usr/src/sys
rm -f /var/tmp/src.txz
git config --global --add safe.directory "$PWD"
git log -1 --format='zfs %H %s' | tee -a $OUT/versions.txt
./autogen.sh >$OUT/autogen.log 2>&1
./configure --prefix=/usr/local --with-libintl-prefix=/usr/local \
    >$OUT/configure.log 2>&1 || exit 1
gmake -j$(sysctl -n hw.ncpu) >$OUT/build.log 2>&1 || { tail -50 $OUT/build.log; exit 1; }
gmake install >$OUT/install.log 2>&1 || exit 1
kldstat -n zfs && kldunload zfs
kldload /boot/modules/openzfs.ko || exit 1
if kldstat -n zfs.ko >/dev/null 2>&1; then exit 1; fi
echo "module $(sysctl -n vfs.zfs.version.module)" | tee -a $OUT/versions.txt
freebsd-version -k | tee -a $OUT/versions.txt
find /usr/local/lib -name 'zfsacl.so' -o -name 'nfs4acl_xattr.so' | tee -a $OUT/versions.txt
PY=$(ls /usr/local/bin/python3.* | grep -v config | head -1)
for p in /usr/local/bin/python3.*; do
	$p -c 'import samba' 2>/dev/null && PY=$p
done
echo "python $PY" | tee -a $OUT/versions.txt
PY=$PY sh $HERE/probe.sh freebsd $OUT $HERE
cat $OUT/probe.txt
