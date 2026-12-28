#!/bin/sh
# FreeBSD: every commit builds; -Wextra on the touched files, base against
# tip; ZTS -T acl on the tip.
set -ux
BASE=$1 TIP=$2
out=/var/tmp/afout; mkdir -p $out
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake \
    ksh libtool pkgconf python3 sudo fio rsync bash coreutils >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$rel/src.txz"
tar -C / -xf /var/tmp/src.txz usr/src/sys; rm -f /var/tmp/src.txz
git config --global --add safe.directory '*'
ncpu=$(sysctl -n hw.ncpu)
pw useradd zts -m -s /bin/sh || true
echo 'zts ALL=(ALL) NOPASSWD: ALL' > /usr/local/etc/sudoers.d/zts
fail=0
files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
: > $out/series.txt
for c in $(git rev-list --reverse $BASE..$TIP) $BASE; do
	w=/var/tmp/w-$c; git worktree add -q --detach $w $c
	(cd $w && ./autogen.sh >/dev/null 2>&1 && ./configure --with-config=kernel >/dev/null 2>&1 &&
	    gmake -C module gitrev >/dev/null 2>&1;
	    make -C module -f Makefile.bsd -j$ncpu WITH_DEBUG=true WERROR= \
	    "CWARNEXTRA+=-Wextra -Wall" >$out/wx-$c.log 2>&1) && r=OK || { r=FAIL; fail=1; tail -30 $out/wx-$c.log; }
	echo "$r $(git log -1 --format='%h %s' $c)" >> $out/series.txt
	grep 'warning:' $out/wx-$c.log | sed -e "s|$w/||" -e 's|^\.\./||' -e 's/:[0-9]*:[0-9]*:/:/' |
	    sed -E 's|^.*/?(module/)|\1|' | grep -E "($files):" | sort -u > $out/wx-$c.txt
done
cat $out/series.txt
wc -l $out/wx-$BASE.txt $out/wx-$TIP.txt
comm -13 $out/wx-$BASE.txt $out/wx-$TIP.txt | tee $out/wx-new.txt
[ -s $out/wx-new.txt ] && fail=1

git checkout -q $TIP
./autogen.sh >/dev/null 2>&1 &&
./configure --prefix=/usr/local --with-libintl-prefix=/usr/local --enable-debug >$out/configure.log 2>&1 &&
gmake -j$ncpu >$out/build.log 2>&1 && gmake install >$out/install.log 2>&1 || { tail -40 $out/build.log; exit 1; }
kldstat -n zfs >/dev/null 2>&1 && kldunload zfs
kldstat -n openzfs >/dev/null 2>&1 && kldunload openzfs
kldload /boot/modules/openzfs.ko || exit 1
sysctl -n vfs.zfs.version.module
chmod 755 /usr/local/share/zfs
sudo -u zts -i env PATH=/usr/local/sbin:/usr/local/bin:/sbin:/bin:/usr/sbin:/usr/bin \
    /usr/local/share/zfs/zfs-tests.sh -vx -s 2G -T acl,aclmode_keepdeny,zpool_get > $out/zts.log 2>&1 || fail=1
grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts.log | tee $out/zts-summary.txt
sed -n '/^Results Summary/,$p' $out/zts.log
tar -C /var/tmp -czf $out/zts-results.tgz test_results || true
for l in $(find /var/tmp/test_results -name log); do grep -B30 -A3 'FAIL\]' $l | tail -120; done
exit $fail
