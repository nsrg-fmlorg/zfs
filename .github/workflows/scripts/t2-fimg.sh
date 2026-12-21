#!/bin/sh
# openzfs/zfs#20348 follow-up: on FreeBSD 15.2, set the ACLs with the
# base ZFS (pool fb, mode computed without the change) and with the
# first change (pool ff) and with both changes (pool fv), check the owner's access here,
# and leave both pool images for the Linux job to import.
set -ux
V1=$1 V2=$2
out=/var/tmp/fu-out
mkdir -p $out
export ASSUME_ALWAYS_YES=YES MAKE=gmake
pkg install -y autoconf automake autotools gettext-runtime git gmake \
    libtool pkgconf python3 zstd >/dev/null
pw groupadd g -g 3000; pw useradd u1 -u 2001 -g 3000 -m
cc -Wall -o /var/tmp/setacl .github/workflows/scripts/fu-fbsd-setacl.c || exit 1
S=/var/tmp/setacl
B=aRcs
uname -a; freebsd-version -ku

mkpool() { # pool bindir
	p=$1 Z=$2
	$Z/zfs version
	truncate -s 256m $out/$p.img
	$Z/zpool create -O mountpoint=/$p $p $out/$p.img || exit 1
	# n: acltype=nfsv4 set locally, so it travels with the pool.
	# d: the FreeBSD default, inherited.
	$Z/zfs create -o acltype=nfsv4 $p/n || exit 1
	$Z/zfs create $p/d || exit 1
	chmod 755 /$p
	for ds in n d; do
		cd /$p/$ds || exit 1
		touch f fn fp; mkdir dd dn dp
		chown 2001:3000 f fn fp dd dn dp
		# f, dd: trivial, owner@ without append_data
		# fn, dn: the same with one named entry, so not trivial
		# fp, dp: owner@ with append_data too (control)
		$S f  "owner@:rw${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow"
		$S fn "user:2999:r${B}::allow,owner@:rw${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow"
		$S fp "owner@:rwp${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow"
		$S dd "owner@:rwx${B}::allow,group@:rx${B}::allow,everyone@:rx${B}::allow"
		$S dn "user:2999:r${B}::allow,owner@:rwx${B}::allow,group@:rx${B}::allow,everyone@:rx${B}::allow"
		$S dp "owner@:rwxp${B}::allow,group@:rx${B}::allow,everyone@:rx${B}::allow"
	done
	$Z/zpool sync $p
	for ds in n d; do
		echo "== $p/$ds acltype=$($Z/zfs get -H -o value acltype $p/$ds)"
		for o in f fn fp dd dn dp; do
			x=/$p/$ds/$o
			fl=$($Z/zdb -dddd $p/$ds $(stat -f %i $x) | awk '$1=="pflags"{print $2}')
			echo "$p/$ds/$o $(stat -f %Sp $x) pflags=$fl"
			ls -ld $x | awk '{print "    ls: " $1}'
			getfacl -q $x | sed 's/^/    /'
		done
		# The owner's access on FreeBSD, on copies so the image
		# keeps the ACLs as set.
		for o in f fn fp; do
			x=/$p/$ds/$o
			su -m u1 -c "echo x 1<> $x" 2>/dev/null && r=ok || r=refused
			echo "fbsd u1 open-rw $p/$ds/$o: $r"
		done
		for o in dd dn dp; do
			x=/$p/$ds/$o
			su -m u1 -c "touch $x/new-fbsd" 2>/dev/null && r=ok || r=refused
			echo "fbsd u1 create $p/$ds/$o/new-fbsd: $r"
			rm -f $x/new-fbsd
		done
	done
	cd /
	$Z/zpool export $p || exit 1
}

# 1. The base ZFS, without the change.
kldload -n zfs
mkpool fb /sbin 2>&1 | tee $out/fb.txt

rel=$(freebsd-version -k | sed 's/-p[0-9]*$//')
fetch -q -o /var/tmp/src.txz \
    "https://download.freebsd.org/releases/amd64/$rel/src.txz"
tar -C / -xf /var/tmp/src.txz usr/src/sys
rm -f /var/tmp/src.txz
git config --global --add safe.directory '*'
loaded=zfs
for x in ff:$V1 fv:$V2; do
	p=${x%%:*} rev=${x#*:}
	git checkout -q -f $rev || exit 1
	git clean -qfdx -e .github
	./autogen.sh >/dev/null 2>&1 &&
	./configure --prefix=/usr/local --with-libintl-prefix=/usr/local \
	    --enable-debug >$out/configure-$p.log 2>&1 &&
	gmake -j$(sysctl -n hw.ncpu) >$out/build-$p.log 2>&1 &&
	gmake install >$out/install-$p.log 2>&1 || { tail -40 $out/build-$p.log; exit 1; }
	kldunload $loaded || exit 1
	kldload /boot/modules/openzfs.ko || exit 1
	loaded=openzfs
	echo "##### $p $(git log -1 --format='%h %s') $(sysctl -n vfs.zfs.version.module)"
	mkpool $p /usr/local/sbin 2>&1 | tee $out/$p.txt
done
# chown on an object whose mode was computed by the base ZFS, with
# both changes loaded: zfs_acl_chown_setattr() recomputes the mode.
mkdir -p /var/tmp/chk
cp $out/fb.img /var/tmp/chk/fb.img
Z=/usr/local/sbin
$Z/zpool import -d /var/tmp/chk fb || exit 1
for o in f dd; do
	x=/fb/n/$o
	echo "chown-check $o before $(stat -f %Sp $x) $(stat -f %u $x)"
	chown 2002 $x
	echo "chown-check $o after-chown $(stat -f %Sp $x) $(stat -f %u $x)"
done
$Z/zpool export fb; $Z/zpool import -d /var/tmp/chk fb || exit 1
for o in f dd; do
	echo "chown-check $o after-reimport $(stat -f %Sp /fb/n/$o) $(stat -f %u /fb/n/$o)"
done
$Z/zpool export fb; rm -rf /var/tmp/chk
kldunload openzfs
for p in fb ff fv; do zstd -q --rm $out/$p.img || exit 1; done
ls -l $out
