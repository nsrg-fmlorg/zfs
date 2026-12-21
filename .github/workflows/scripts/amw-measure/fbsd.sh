#!/bin/sh
# A1-A4 on FreeBSD's own ZFS.  Run as root inside the VM.
set -u
PATH=/usr/local/sbin:/usr/local/bin:$PATH; export PATH
D=/var/tmp/m; mkdir -p $D
cc -Wall -o $D/setacl $(dirname $0)/fbsd_setacl.c || exit 1
S=$D/setacl
uname -a; freebsd-version -ku; zfs version
truncate -s 512m $D/vdev
zpool create -O mountpoint=/t t $D/vdev || exit 1
m() { printf '%-28s %s\n' "$1" "$(stat -f %Sp "$2")"; }
acl() { getfacl -q "$1" | sed 's/^/    /'; }

# Attributes every entry below carries, so only rwpx differ.
B=aRcs

echo "== A1: mode from an ACL, write bit"
zfs create -o aclmode=passthrough t/a1
cd /t/a1
for c in \
    "w-only owner@:rw${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow" \
    "wp     owner@:rwp${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow" \
    "p-only owner@:rp${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow" \
    "e-w    owner@:r${B}::allow,group@:r${B}::allow,everyone@:rw${B}::allow" \
    "deny-p owner@:p::deny,owner@:rwp${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow" \
    "named-owner user:root:rwp${B}::allow,owner@:r${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow" \
    "named-ogroup group:wheel:rwp${B}::allow,owner@:r${B}::allow,group@:r${B}::allow,everyone@:r${B}::allow"; do
	set -- $c
	touch $1; $S $1 "$2" || continue
	m "$1" $1; acl $1
done
# What actually happens: can the owner append, can it write?
echo x > w-only 2>/dev/null && echo "w-only: truncate+write ok" || echo "w-only: write refused"
echo x >> w-only 2>/dev/null && echo "w-only: append ok" || echo "w-only: append refused"

echo "== A2: aclinherit=passthrough(-x), owner@/group@/everyone@ inheritable"
for ai in passthrough passthrough-x restricted; do
	zfs create -o aclinherit=$ai -o aclmode=passthrough t/a2-$ai
	d=/t/a2-$ai/d; mkdir $d
	$S $d "owner@:rwxpDdaARWcCos:fd:allow,group@:rwxpaRcs:fd:allow,everyone@:rxaRcs:fd:allow"
	(cd $d; umask 077; touch f0600; mkdir d0700; umask 022; touch f0644)
	for f in f0600 d0700 f0644; do m "$ai $f (umask)" $d/$f; done
	acl $d/f0600
done

echo "== A2b: default aclmode and aclinherit, owner@/group@/everyone@ inheritable"
for am in discard groupmask; do
	zfs create -o aclmode=$am t/a2b-$am
	zfs get -H -o property,value aclmode,aclinherit t/a2b-$am
	d=/t/a2b-$am/d; mkdir $d
	$S $d "owner@:rwxpDdaARWcCos:fd:allow,group@:rwxpaRcs:fd:allow,everyone@:rxaRcs:fd:allow"
	(cd $d; umask 077; touch f0600; mkdir d0700)
	for f in f0600 d0700; do m "$am $f (umask 077)" $d/$f; done
	acl $d/f0600
done

echo "== A3: aclmode=restricted, an inherited named ACE"
for am in restricted discard groupmask passthrough; do
	zfs create -o aclmode=$am t/a3-$am
	d=/t/a3-$am/d; mkdir $d; chgrp wheel $d
	$S $d "owner@:rwxpDdaARWcCos::allow,group@:rxaRcs::allow,everyone@:rxaRcs::allow,group:operator:rwxpaRcs:fd:allow"
	(cd $d; umask 077; touch f0600; mkdir d0700)
	for f in f0600 d0700; do m "$am $f (umask 077)" $d/$f; done
	acl $d/f0600
done

echo "== A4: chmod with a named ALLOW entry"
for am in passthrough groupmask discard restricted; do
	zfs create -o aclmode=$am t/a4-$am
	f=/t/a4-$am/f; touch $f
	$S $f "group:operator:rwp${B}::allow,owner@:rwp${B}aWCo::allow,group@:r${B}::allow,everyone@:r${B}::allow"
	chmod 600 $f; echo "$am chmod 600 rc $?"
	m "$am after chmod 600" $f; acl $f
done
cd /; zpool destroy t
