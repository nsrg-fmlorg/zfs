#!/bin/sh
# Build every commit of the series, compare warnings with -Wextra in the
# module files the series touches against the base, then install the
# tip and run ZTS -T acl (with acl/nfsv4/nfsacl_001 from the series).
set -ux
BASE=$1 TIP=$2 SKIP_SERIES=${3:-0}
# not /var/tmp/out: ZTS user_run writes its own file there
out=/var/tmp/pr16967-out
mkdir -p $out
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake \
    ksh libtool pkgconf python3 sudo fio rsync bash coreutils >/dev/null
# setuptools for the python3 that pkg installed (configure asks python3)
pkg install -y $(python3 -c 'import sys; print("py%d%d-setuptools" % sys.version_info[:2])') >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz \
    "https://download.freebsd.org/releases/amd64/$rel/src.txz"
tar -C / -xf /var/tmp/src.txz usr/src/sys
rm -f /var/tmp/src.txz
git config --global --add safe.directory '*'
ncpu=$(sysctl -n hw.ncpu)
fail=0
: > $out/series.txt
series=$(git rev-list --reverse $BASE..$TIP)
[ "$SKIP_SERIES" = 1 ] && series=""
for c in $series; do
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

files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
extra="-Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers"
for r in base tip; do
	rev=$BASE; [ $r = tip ] && rev=$TIP
	w=/var/tmp/w-$r
	git worktree add -q --detach $w $rev
	(cd $w && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --with-config=kernel >/dev/null 2>&1 &&
	    gmake -C module gitrev >/dev/null 2>&1;
	    make -C module -f Makefile.bsd -j$ncpu WITH_DEBUG=true WERROR= \
	    "CWARNEXTRA+=$extra" >$out/wx-$r.log 2>&1) || { tail -40 $out/wx-$r.log; exit 1; }
	ls -l $w/module/openzfs.ko || { tail -40 $out/wx-$r.log; exit 1; }
	grep -c -- '-Wextra' $out/wx-$r.log || exit 1
	grep 'warning:' $out/wx-$r.log | sed -e "s|$w/||" -e 's|^\.\./||' \
	    -e 's/:[0-9]*:[0-9]*:/:/' | sed -E 's|^.*/?(module/)|\1|' |
	    grep -E "($files):" | sort -u > $out/wx-$r.txt
	grep -c 'warning:' $out/wx-$r.log
done
wc -l $out/wx-base.txt $out/wx-tip.txt
comm -13 $out/wx-base.txt $out/wx-tip.txt | tee $out/wx-new.txt

git checkout -q $TIP
if [ "$SKIP_SERIES" = 1 ]; then
	./autogen.sh >/dev/null 2>&1 &&
	    ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local \
	    --enable-debug >$out/configure.log 2>&1 &&
	    gmake -j$ncpu >$out/build-tip.log 2>&1 || { tail -40 $out/build-tip.log; exit 1; }
fi
gmake install >$out/install.log 2>&1 || { tail -40 $out/install.log; exit 1; }
python3 -c "import libzfsacl, zfsacltests; print(libzfsacl.__file__)" > $out/python-import.txt 2>&1 || true
kldstat -n zfs && kldunload zfs || true
kldload /boot/modules/openzfs.ko
sysctl -n vfs.zfs.version.module
pw useradd zts -m -s /bin/sh || true
echo 'zts ALL=(ALL) NOPASSWD: ALL' > /usr/local/etc/sudoers.d/zts
chmod 755 /usr/local/share/zfs
sudo -u zts -i env PATH=/usr/local/sbin:/usr/local/bin:/sbin:/bin:/usr/sbin:/usr/bin \
    /usr/local/share/zfs/zfs-tests.sh -vx -s 2G -T acl > $out/zts.log 2>&1 || fail=1
grep -E '^Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts.log | tee $out/zts-summary.txt
sed -n '/^Results Summary/,$p' $out/zts.log
tar -C /var/tmp -czf $out/zts-results.tgz test_results || true
exit $fail
