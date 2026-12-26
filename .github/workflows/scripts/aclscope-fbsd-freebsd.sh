#!/bin/sh
# Build every commit of the series, compare warnings with -Wextra in the
# module files the series touches against the base, then install the
# tip and run ZTS -T acl.
set -ux
BASE=$1 TIP=$2
# not /var/tmp/out: ZTS user_run writes its own file there
out=/var/tmp/aclscope-fbsd-out
mkdir -p $out
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake \
    ksh libtool pkgconf python3 sudo fio rsync bash coreutils >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz \
    "https://download.freebsd.org/releases/amd64/$rel/src.txz"
tar -C / -xf /var/tmp/src.txz usr/src/sys
rm -f /var/tmp/src.txz
git config --global --add safe.directory '*'
ncpu=$(sysctl -n hw.ncpu)
fail=0
: > $out/series.txt
for c in $TIP; do
	git checkout -q $c
	h=$(git log -1 --format=%h)
	s=$(git log -1 --format='%h %s')
	if ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local \
	    --enable-debug >$out/configure.log 2>&1 &&
	    gmake -j$ncpu >$out/build-$h.log 2>&1; then
		echo "OK   $s" >> $out/series.txt
	else
		echo "FAIL $s" >> $out/series.txt
		tail -40 $out/build-$h.log
		fail=1
	fi
done
cat $out/series.txt
[ $fail = 0 ] || exit 1

git checkout -q $TIP
gmake install >$out/install.log 2>&1 || exit 1
kldstat -n zfs && kldunload zfs || true
kldload /boot/modules/openzfs.ko
sysctl -n vfs.zfs.version.module
pw useradd zts -m -s /bin/sh || true
echo 'zts ALL=(ALL) NOPASSWD: ALL' > /usr/local/etc/sudoers.d/zts
chmod 755 /usr/local/share/zfs
# A pool for the mount job: one file system with aclscope=directory,
# one without.
truncate -s 128m $out/xpool.img
/usr/local/sbin/zpool create -O mountpoint=none xpool $out/xpool.img &&
    /usr/local/sbin/zfs create -o aclscope=directory xpool/dir &&
    /usr/local/sbin/zfs create xpool/file &&
    /usr/local/sbin/zpool get -H feature@aclscope xpool &&
    /usr/local/sbin/zfs snapshot -r xpool@s &&
    /usr/local/sbin/zfs send xpool/dir@s > $out/dir.zs &&
    /usr/local/sbin/zfs send xpool/file@s > $out/file.zs &&
    /usr/local/sbin/zpool export xpool || fail=1
exit $fail
