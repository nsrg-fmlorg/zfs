#!/bin/sh
# build.sh stock|fixed: smbd and vfs_zfsacl
set -u
BASE=d90569e95e19be34c7e4b8b7d18b7cd0025ac330 S=/var/tmp/s out=/var/tmp/out W=/var/tmp/w; mkdir -p $out
export ASSUME_ALWAYS_YES=yes PATH=$PATH:/usr/local/bin:/usr/local/sbin
pkg install -y git-lite python3 perl5 p5-Parse-Yapp p5-JSON bison flex pkgconf popt gnutls libtasn1 readline libsunacl gmake > $out/pkg.log 2>&1 || exit 1
mkdir -p $W/samba && cd $W/samba && git init -q . && git remote add origin https://github.com/samba-team/samba.git && git fetch -q --depth 1 origin $BASE && git checkout -q --detach FETCH_HEAD || exit 1
git config user.name ci; git config user.email ci@localhost
[ $1 = stock ] || git am -q $S/000*.patch || exit 1
python3 $S/nopath.py || exit 1
export PYTHONHASHSEED=1 WAF_MAKE=1 CPPFLAGS=-I/usr/local/include LDFLAGS=-L/usr/local/lib
python3 buildtools/bin/waf configure --enable-debug --without-ad-dc --without-ldb-lmdb --disable-python --without-pam --without-ads --without-ldap --without-winbind --without-json --without-libarchive --without-systemd --disable-cups --disable-avahi --without-quotas --without-gettext --with-shared-modules=vfs_zfsacl --with-modulesdir=$W/samba/bin/modules --bundled-libraries='ALL,!popt' > $out/conf.log 2>&1 || { tail -20 $out/conf.log; exit 1; }
python3 buildtools/bin/waf build --targets=smbd/smbd,smbpasswd,smbcacls,samba-dcerpcd,rpcd_lsad,rpcd_classic,vfs_zfsacl -j$(sysctl -n hw.ncpu) > $out/build.log 2>&1 || { grep -A8 'error:' $out/build.log | head -40; tail -5 $out/build.log; exit 1; }
grep -A6 -E '(vfs_zfsacl|nfs4_acls).*warning' $out/build.log; echo built
