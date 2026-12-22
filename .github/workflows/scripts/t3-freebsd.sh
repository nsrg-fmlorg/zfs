#!/bin/sh
# Build each commit; -Wextra on the touched files, base against tip;
# ZTS: the new tests on base (expected to fail), on the first commit,
# and -T acl on the tip; the A1-A4 measurement on base and tip.
set -ux
BASE=$1 TIP=$2
out=/var/tmp/amw-out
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
pw useradd zts -m -s /bin/sh || true
echo 'zts ALL=(ALL) NOPASSWD: ALL' > /usr/local/etc/sudoers.d/zts
fail=0

build_install() { # label
	./autogen.sh >/dev/null 2>&1 &&
	./configure --prefix=/usr/local --with-libintl-prefix=/usr/local \
	    --enable-debug >$out/configure-$1.log 2>&1 &&
	gmake -j$ncpu >$out/build-$1.log 2>&1 &&
	gmake install >$out/install-$1.log 2>&1 || { tail -40 $out/build-$1.log; return 1; }
	kldstat -n zfs >/dev/null 2>&1 && kldunload zfs
	kldstat -n openzfs >/dev/null 2>&1 && kldunload openzfs
	kldload /boot/modules/openzfs.ko || return 1
	sysctl -n vfs.zfs.version.module
	chmod 755 /usr/local/share/zfs
}
zts() { # label tag
	sudo -u zts -i env PATH=/usr/local/sbin:/usr/local/bin:/sbin:/bin:/usr/sbin:/usr/bin \
	    /usr/local/share/zfs/zfs-tests.sh -vx -s 2G -T $2 > $out/zts-$1.log 2>&1
	rc=$?
	grep -E '^Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-$1.log | tee $out/zts-$1-summary.txt
	sed -n '/^Results Summary/,$p' $out/zts-$1.log
	grep -B2 -A12 'log_fail\|mode is' $out/zts-$1.log | head -80
	return $rc
}

# Every commit builds.
: > $out/series.txt
for c in $(git rev-list --reverse $BASE..$TIP); do
	git checkout -q $c
	s=$(git log -1 --format='%h %s')
	if ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local \
	    --enable-debug >/dev/null 2>&1 &&
	    gmake -j$ncpu >$out/series-$(git log -1 --format=%h).log 2>&1; then
		echo "OK   $s" >> $out/series.txt
	else
		echo "FAIL $s" >> $out/series.txt; fail=1
	fi
done
cat $out/series.txt
[ $fail = 0 ] || exit 1

# Warnings at the highest level the module build takes, base and tip.
files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
for r in base tip; do
	rev=$BASE; [ $r = tip ] && rev=$TIP
	w=/var/tmp/w-$r
	git worktree add -q --detach $w $rev
	(cd $w && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --with-config=kernel >/dev/null 2>&1 &&
	    gmake -C module gitrev >/dev/null 2>&1;
	    make -C module -f Makefile.bsd -j$ncpu WITH_DEBUG=true WERROR= \
	    "CWARNEXTRA+=-Wextra -Wall" >$out/wx-$r.log 2>&1) || { tail -40 $out/wx-$r.log; exit 1; }
	grep -c -- '-Wextra' $out/wx-$r.log || exit 1
	grep 'warning:' $out/wx-$r.log | sed -e "s|$w/||" -e 's|^\.\./||' \
	    -e 's/:[0-9]*:[0-9]*:/:/' | sed -E 's|^.*/?(module/)|\1|' |
	    grep -E "($files):" | sort -u > $out/wx-$r.txt
	grep -c 'warning:' $out/wx-$r.log
done
wc -l $out/wx-base.txt $out/wx-tip.txt
comm -13 $out/wx-base.txt $out/wx-tip.txt | tee $out/wx-new.txt
[ -s $out/wx-new.txt ] && fail=1

# Base, with the tip's tests: the new tests must fail.
git checkout -q $BASE
git checkout $TIP -- tests
build_install base || exit 1
if zts base nfsv4; then echo "UNEXPECTED: new tests pass on base"; fail=1; fi
git checkout -q -f $BASE; git clean -qfd tests

# The first commit alone.
git checkout -q $(git rev-list --reverse $BASE..$TIP | head -1)
build_install first || exit 1
zts first nfsv4 || true

# Tip: all of ZTS -T acl.
git checkout -q $TIP
build_install tip || exit 1
zts tip acl || fail=1

# Review follow-up, not part of the change: chmod with
# aclmode=passthrough and a named entry for the owner, and a setuid
# file chowned with a mode change, read back after a remount.
truncate -s 256m /var/tmp/r.img
zpool create -O mountpoint=/r r /var/tmp/r.img
zfs create -o aclmode=passthrough -o acltype=nfsv4 r/p
cd /r/p
touch f; chmod 444 f
setfacl -a 0 user:root:write_data/append_data::allow f
chmod 444 f
echo "review-chmod after-chmod $(stat -f %Lp f)"
cd /; zfs unmount r/p; zfs mount r/p
echo "review-chmod after-remount $(stat -f %Lp /r/p/f)"
touch /r/p/g; chmod 4444 /r/p/g
setfacl -a 0 user:2999:write_data/append_data::allow /r/p/g
echo "review-suid before $(stat -f %Lp /r/p/g)"
chown 2999 /r/p/g
echo "review-suid after-chown $(stat -f %Lp /r/p/g)"
zfs unmount r/p; zfs mount r/p
echo "review-suid after-remount $(stat -f %Lp /r/p/g)"
zpool destroy r; rm -f /var/tmp/r.img
tar -C /var/tmp -czf $out/zts-results.tgz test_results || true
exit $fail
