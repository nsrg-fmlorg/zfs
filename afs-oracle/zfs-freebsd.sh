#!/bin/sh
#
# Run as root in the FreeBSD VM, in a checkout of zakinko/zfs: build
# and load this OpenZFS, make a dataset with aclscope=directory, the
# same users as the AFS cell, and run probe.py against it.
#
set -eux
HERE=$1
OUT=/var/tmp/out
mkdir -p $OUT
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake \
    ksh libtool pkgconf python3 sudo >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz \
    "https://download.freebsd.org/releases/amd64/$rel/src.txz"
tar -C / -xf /var/tmp/src.txz usr/src/sys
rm -f /var/tmp/src.txz
git config --global --add safe.directory "$PWD"
git log -1 --format='zfs %H %s' | tee $OUT/versions.txt
./autogen.sh >$OUT/autogen.log 2>&1
./configure --prefix=/usr/local --with-libintl-prefix=/usr/local \
    >$OUT/configure.log 2>&1
gmake -j$(sysctl -n hw.ncpu) >$OUT/build.log 2>&1 || { tail -50 $OUT/build.log; exit 1; }
gmake install >$OUT/install.log 2>&1
kldstat -n zfs && kldunload zfs || true
kldload /boot/modules/openzfs.ko
if kldstat -n zfs.ko >/dev/null 2>&1; then exit 1; fi
echo "module $(sysctl -n vfs.zfs.version.module) tool $(/usr/local/sbin/zfs version | head -1)" | tee -a $OUT/versions.txt
freebsd-version -k | tee -a $OUT/versions.txt
truncate -s 2g /var/tmp/pool.img
/usr/local/sbin/zpool create opool /var/tmp/pool.img
/usr/local/sbin/zfs create -o acltype=nfsv4 -o aclinherit=passthrough \
    -o aclscope=directory -o mountpoint=/oracle opool/oracle
/usr/local/sbin/zfs get acltype,aclinherit,aclmode,aclscope opool/oracle | tee -a $OUT/versions.txt
chmod 0755 /oracle
pw groupadd grp -g 3000
pw useradd admin -u 2000 -g grp -m
pw useradd alice -u 2001 -g grp -m
pw useradd bob -u 2002 -g grp -m
pw useradd carol -u 2003 -m
# bob alone is in grp, as in the AFS cell; the others take a group of
# their own as primary so the group entry does not reach them.
pw groupadd alice -g 2001; pw usermod alice -g alice
pw groupadd admin -g 2000; pw usermod admin -g admin
id alice; id bob; id carol
# Does a chown keep the mode chmod set?
{ mkdir /oracle/chownmode && touch /oracle/chownmode/f &&
  chmod 0400 /oracle/chownmode/f && ls -l /oracle/chownmode/f &&
  chown alice /oracle/chownmode/f && ls -l /oracle/chownmode/f &&
  getfacl /oracle/chownmode/f; rm -rf /oracle/chownmode; } 2>&1 | tee $OUT/chownmode.txt
python3 $HERE/probe.py drive --backend zfs --root /oracle --out $OUT/zfs.json
