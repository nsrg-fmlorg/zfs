#!/bin/sh
# Streams for the Linux side, made with REV.  Whoever is not alice may
# pass through d but not read what is in it; the mode of f lets all read.
set -ux
v=$1 rev=$2 out=/var/tmp/out; mkdir -p $out
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake ksh libtool pkgconf python3 >/dev/null
rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz "https://download.freebsd.org/releases/amd64/$rel/src.txz" && tar -C / -xf /var/tmp/src.txz usr/src/sys
git config --global --add safe.directory '*'; git checkout -q $rev
{ ./autogen.sh && ./configure --prefix=/usr/local --with-libintl-prefix=/usr/local --enable-debug && gmake -j$(sysctl -n hw.ncpu) && gmake install; } >$out/build.log 2>&1 || { tail -40 $out/build.log; exit 1; }
kldstat -qn zfs && kldunload zfs; kldload /boot/modules/openzfs.ko || exit 1
export PATH=/usr/local/sbin:/usr/local/bin:$PATH; ldconfig -m /usr/local/lib
truncate -s 256m /var/tmp/s.img; zpool create -O mountpoint=/s s /var/tmp/s.img || exit 1
pw useradd alice -u 2101; pw useradd bob -u 2102
zfs create -o aclscope=directory s/dir; zfs create s/dir/child; zfs create s/file
for m in /s/dir /s/dir/child; do
	mkdir $m/d; echo secret > $m/d/f; chmod 644 $m/d/f
	setfacl -b $m/d; setfacl -a 0 user:2101:rx:fd:allow,everyone@:x::allow $m/d; setfacl -x everyone@:r-----a-R-c--s:-------:allow $m/d 2>/dev/null
	setfacl -m everyone@:x::allow $m/d; chmod 711 $m/d; getfacl $m/d $m/d/f
	for u in alice bob; do su -m $u -c "cat $m/d/f" >/dev/null 2>&1; echo "freebsd $v $m $u read rc $?"; done
done | tee $out/access-$v.txt
echo x > /s/file/f
zfs snapshot -r s@a
for p in "" -p; do for fs in dir dir/child file; do zfs send $p s/$fs@a > $out/$v-$(echo $fs | tr / -)$p.zs || exit 1; done; done
zfs send -R s/dir@a > $out/$v-dir-R.zs
for f in $out/$v-*.zs; do echo "$(basename $f) $(zstream dump $f | grep -m1 features)"; done | tee $out/features-$v.txt
zpool export s
