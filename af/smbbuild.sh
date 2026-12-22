#!/bin/sh
set -ux
export ASSUME_ALWAYS_YES=YES BATCH=yes
pkg install -y git-lite python3 >/dev/null
git clone -q --depth 1 --filter=blob:none --sparse https://github.com/freebsd/freebsd-ports.git /usr/ports || exit 1
cd /usr/ports && git sparse-checkout set --no-cone '/*' '!/*/*/' /Mk/ /Templates/ /Keywords/ /net/samba425/ /lang/python*/ /sysutils/libsunacl/ >/dev/null || git sparse-checkout disable
[ -d Mk/Uses ] && [ -d net/samba425 ] || git sparse-checkout disable
git log -1 --format='ports %H %cd'
cd net/samba425 && make install-missing-packages >/var/tmp/deps.log 2>&1 || tail -20 /var/tmp/deps.log
make patch >/var/tmp/patch.log 2>&1 || { tail -30 /var/tmp/patch.log; exit 1; }
f=$(ls work/samba-*/source3/modules/vfs_zfsacl.c 2>/dev/null || find / -xdev -name vfs_zfsacl.c | head -1)
python3 /var/tmp/s/zfsacl.py $f && echo "patched $f" || exit 1
make package >/var/tmp/build.log 2>&1 || { tail -60 /var/tmp/build.log; exit 1; }
grep -A6 'vfs_zfsacl.c.*warning' /var/tmp/build.log
mkdir -p /var/tmp/out; cp $(find . -name 'samba425*.pkg' | head -1) /var/tmp/out/samba.pkg && ls -l /var/tmp/out
