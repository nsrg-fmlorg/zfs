#!/bin/sh
# freebsd.sh: build and test inside the VM, as root
set -e
export ASSUME_ALWAYS_YES=YES
df -h / | tail -1; freebsd-version -k; sysctl -n hw.ncpu
pkg install -y autoconf automake autotools base64 bash checkbashisms fio gettext \
    gettext-runtime git gmake gsed jq ksh libtool pkgconf python python3 pamtester \
    rsync sudo xxhash >/dev/null
r=$(freebsd-version -k | sed 's/-p[0-9]*$//')
[ -d /usr/src/sys ] || fetch -qo - https://download.freebsd.org/releases/amd64/$r/src.txz | tar -xJf - -C /
ls -d /usr/src/sys
pw useradd zts -m -s /bin/sh 2>/dev/null || true
echo 'zts ALL=(ALL) NOPASSWD: ALL' > /usr/local/etc/sudoers.d/zts
git config --system --add safe.directory '*'
chown -R zts .
su -m zts -c 'export HOME=/home/zts MAKE=gmake; set -e
./autogen.sh >/dev/null 2>&1
./configure --prefix=/usr/local --with-libintl-prefix=/usr/local --enable-debug >configure.log || { tail -40 config.log; exit 1; }
gmake -j4 >make.log 2>&1 || { grep -n -A8 "error:\|Error " make.log | head -120; exit 1; }
grep -A6 "warning:" make.log | grep -A6 "iolimit\|ioweight\|zfs_vnops\|zvol_os\|vdev_queue\|dmu_tx" | head -40 || true'
echo "BUILD ok"
kldstat -qn zfs && kldunload zfs || true
./scripts/zfs-helpers.sh -i >/dev/null || true
su -m zts -c 'HOME=/home/zts sudo -E ./scripts/zfs.sh'
sysctl vfs.zfs.version.module
mkdir -p /mnt/zts; chmod 1777 /mnt/zts /mnt
su -m zts -c "HOME=/home/zts SHARD=$SHARD PATH=$PATH:/usr/local/bin:/usr/local/sbin sh .github/qos/run.sh 120"
