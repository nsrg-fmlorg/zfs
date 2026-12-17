#!/bin/bash
# Export an aclscope=directory file system from the runner's own nfsd
# and mount it back through the kernel's client.  Check what the
# FreeBSD CI checks from its Linux client, and count where nfsd's
# NFSD_MAY_OWNER_OVERRIDE lets the owner of a file past the ACL.
# usage: aclscope-linux-nfs.sh <zfs tree, modules loaded> <outdir>
set -u
Z=$1
out=$2
mkdir -p $out
exec > >(tee $out/nfs.txt) 2>&1
PATH=$Z:$PATH
uname -r
groupadd -g 5000 nfsg 2>/dev/null
for u in 1 2 3; do useradd -M -u 500$u -g 5000 nu$u 2>/dev/null; done

B=/var/tmp/aclnfs
mkdir -p $B
truncate -s 1G $B/img
zpool create -f -O acltype=nfsv4 -O aclinherit=passthrough -O xattr=sa \
    -m $B/tank tank $B/img || { echo "FAIL: pool"; exit 1; }
zfs create -o aclscope=directory tank/afs
chmod 0777 $B/tank/afs
S=$B/tank/afs
d=$S/d
mkdir $d
chmod 0700 $d
nfs4_setfacl -s A::OWNER@:rwaDdxtTnNcCoy $d
# nu1 and nu3 read and write, nu2 only looks up (DIRRW and FILERW of
# the ZTS, as NFSv4 letters)
for u in 5001 5003; do
	nfs4_setfacl -a A:fdi:$u:rwadtTnNcy $d
	nfs4_setfacl -a A:d:$u:rwxaDtncy $d
done
nfs4_setfacl -a A:fdi:5002:tncy $d
nfs4_setfacl -a A:d:5002:xtncy $d
echo hello > $d/f
chown 5001:5000 $d/f
echo "== server: the directory and the file"
nfs4_getfacl $d
nfs4_getfacl $d/f
ls -ln $d

for p in /sys/module/nfsd/parameters/nfs4_disable_idmapping \
    /sys/module/nfs/parameters/nfs4_disable_idmapping; do
	[ -e $p ] && echo Y > $p
done
opts=rw,sync,no_root_squash,no_subtree_check
cat > /etc/exports << EOX
$B/tank 127.0.0.1($opts,fsid=0,crossmnt)
$S 127.0.0.1($opts,fsid=1)
EOX
systemctl restart nfs-server
exportfs -ra
exportfs -v
M=/mnt/afs
mkdir -p $M
mnt() {
	umount $M 2>/dev/null
	mount -t nfs -o nolock,$1 127.0.0.1:$2 $M ||
	    { echo "FAIL: mount $1"; exit 1; }
	grep " $M " /proc/mounts
}
mnt vers=4.2 /afs
f=$M/d/f
as() { u=$1; shift; setpriv --reuid $u --regid 5000 --clear-groups "$@"; }
ck() { w=$1; what=$2; shift 2; "$@" > /dev/null 2>&1; rc=$?
	if { [ $w = ok ] && [ $rc = 0 ]; } || { [ $w = no ] && [ $rc != 0 ]; }
	then echo "PASS: $what (rc=$rc)"; else echo "FAIL: $what (rc=$rc)"; fi; }

echo "== ACL and mode as the client sees them"
ls -ln $f
nfs4_getfacl $f
as 5001 nfs4_getfacl $f
nfs4_getfacl $M/d
# nfsd hands out NFSv4 ACLs only where the kernel has the NFSv4 ACL
# inode operations; without them the client gets NFS4ERR_ATTRNOTSUPP.
if ! nfs4_getfacl $f 2>&1 | grep -q "not supported"; then
	ck no "the file's ACL shows no OWNER@ or GROUP@" \
	    sh -c "nfs4_getfacl $f | grep -E 'OWNER@|GROUP@'"
else
	echo "SKIP: this nfsd does not carry NFSv4 ACLs"
fi

echo "== chmod from the client"
before=$(nfs4_getfacl $d; nfs4_getfacl $d/f)
ck ok "owner nu1 chmod 000 with write_attributes" as 5001 chmod 000 $f
echo "mode on the server: $(stat -c %a $d/f)"
ck no "owner nu1 cannot read after chmod 000" as 5001 cat $f
ck no "nu3 cannot read after chmod 000" as 5003 cat $f
ck ok "nu3, not the owner, chmod 644 with write_attributes" as 5003 chmod 644 $f
ck no "nu2, without write_attributes, chmod 600" as 5002 chmod 600 $f
ck no "owner nu1 chmod 4755 (set-id needs privilege)" as 5001 chmod 4755 $f
ck no "owner nu1 chgrp (privileged only)" as 5001 chgrp 0 $f
echo "mode on the server: $(stat -c %a $d/f)"
after=$(nfs4_getfacl $d; nfs4_getfacl $d/f)
if [ "$before" = "$after" ]; then
	echo "PASS: no ACL changed through the chmods"
else
	echo "FAIL: an ACL changed"; echo "$before"; echo "$after"
fi
chmod 777 $d/f
ck no "nu2 cannot read after root chmod 777" as 5002 cat $f
chmod 644 $d/f

echo "== nfs4_setfacl on a file from the client"
ck no "owner nu1 nfs4_setfacl on the file" as 5001 nfs4_setfacl -a A::5002:r $f
nfs4_setfacl -a A::5002:r $f; echo "root nfs4_setfacl on the file rc=$?"

echo "== a directory ACL change, timed from the client"
mkdir -p /run/dl; chmod 1777 /run/dl
# watch <test|cat> <want rc> <server command>: seconds until nu2's answer
# changes, from one long-lived process, or never within 120 seconds
watch() {
	rm -f /run/dl/t
	as 5002 bash -c 'f=$1; how=$2; want=$3; t=$4
		if [ $how = test ]; then test -r $f; else cat $f >/dev/null 2>&1; fi
		end=$((SECONDS + 120))
		while [ $SECONDS -lt $end ]; do
			if [ $how = test ]; then test -r $f; else cat $f >/dev/null 2>&1; fi
			[ $? -eq $want ] && { date +%s.%N > $t; exit 0; }
			sleep 0.05
		done' _ $f $1 $2 /run/dl/t &
	pid=$!
	sleep 2
	eval "$3"
	t0=$(date +%s.%N)
	wait $pid
	if [ -s /run/dl/t ]; then echo "$(cat /run/dl/t) - $t0" | bc; else echo never; fi
}
for how in test cat; do
	echo "grant $how seconds: $(watch $how 0 "nfs4_setfacl -a A:fdi:5002:r $d")"
	echo "revoke $how seconds: $(watch $how 1 "nfs4_setfacl -x A:fdi:5002:r $d")"
done

echo "== rename and hard links across directories from the client"
e=$S/e
mkdir $e; chmod 0700 $e
nfs4_setfacl -s A::OWNER@:rwaDdxtTnNcCoy $e
nfs4_setfacl -a A:fdi:5002:rtncy $e
nfs4_setfacl -a A:d:5002:xtncy $e
nfs4_setfacl -a A:d:5001:wxatncy $e
ck no "nu2 cannot read d/f before the rename" as 5002 cat $f
ck ok "nu1 mv d/f e/f" as 5001 mv $f $M/e/f
ck ok "nu2 reads e/f right after" as 5002 cat $M/e/f
as 5001 sh -c ": > $M/d/g"
ln $M/d/g $M/e/g 2> $out/ln.err; echo "cross-dir ln rc=$? $(cat $out/ln.err)"
ck ok "same-dir ln" ln $M/d/g $M/d/g2

echo "== a drop box: nu2 may insert only"
x=$S/x
mkdir $x; chmod 0700 $x
nfs4_setfacl -s A::OWNER@:rwaDdxtTnNcCoy $x
nfs4_setfacl -a A:d:5002:waxtncy $x
nfs4_setfacl -a A:fdi:5002:tncy $x
ck ok "nu2 puts a file in the drop box" as 5002 sh -c "echo mine > $M/x/m"
ck no "nu2 cannot read it back" as 5002 cat $M/x/m
ck no "nu2 cannot write it again" as 5002 sh -c "echo more >> $M/x/m"

# Linux nfsd lets the owner of a file through without asking the file
# system where the caller passes NFSD_MAY_OWNER_OVERRIDE: the NFSv3
# READ, WRITE and COMMIT paths and a newly created file's open.  The
# kernel client asks ACCESS at open, so open a file while the ACL
# allows it, take the right away, and go on through the same open file
# with O_DIRECT, so every read and write goes to the server.
cat > /run/dl/ov.py << 'EOX'
import mmap, os, sys, time
path, how, go = sys.argv[1], sys.argv[2], sys.argv[3]
fl = (os.O_RDONLY if how == 'read' else os.O_WRONLY) | os.O_DIRECT
fd = os.open(path, fl)
buf = mmap.mmap(-1, 4096)
while not os.path.exists(go):
    time.sleep(0.1)
try:
    if how == 'read':
        os.preadv(fd, [buf], 0)
    else:
        os.pwritev(fd, [buf], 0)
    print('ok')
except OSError as e:
    print(e.strerror)
EOX
ov() {
	ver=$1 who=$2 how=$3
	g=$S/ov; rm -rf $g; mkdir $g; chmod 0700 $g
	nfs4_setfacl -s A::OWNER@:rwaDdxtTnNcCoy $g
	nfs4_setfacl -a A:d:5001:xtncy $g
	nfs4_setfacl -a A:d:5003:xtncy $g
	nfs4_setfacl -a A:fdi:5001:rwatncy $g
	nfs4_setfacl -a A:fdi:5003:rwatncy $g
	dd if=/dev/zero of=$g/f bs=4096 count=1 2> /dev/null
	chown 5001:5000 $g/f
	rm -f /run/dl/go
	as $who python3 /run/dl/ov.py $M/ov/f $how /run/dl/go > /run/dl/ovr &
	pid=$!
	sleep 2
	nfs4_setfacl -x A:fdi:$who:rwatncy $g
	touch /run/dl/go
	wait $pid
	echo "owner-override $ver uid=$who $how after revoke: $(cat /run/dl/ovr)"
}
for v in "vers=3 $B/tank/afs" "vers=4.2 /afs"; do
	set -- $v
	mnt $1 $2
	for how in read write; do
		ov $1 5001 $how		# the owner
		ov $1 5003 $how		# not the owner
	done
done
echo "== the AFS rights over NFSv4"
A=$Z/tests/zfs-tests/tests/functional/acl/aclscope
k=$S/k
mkdir $k; chmod 0700 $k
nfs4_setfacl -s A::OWNER@:rwaDdxtTnNcCoy $k
nfs4_setfacl -a A:d:5002:xtncy $k
nfs4_setfacl -a A:d:5003:xtncy $k
nfs4_setfacl -a A:fdi:5003:rtncy $k
python3 $A/aclscope_nfs4acl.py add $k 5002 raRcs+kABCDEFGH fdi
python3 $A/aclscope_nfs4acl.py show $k
echo hello > $k/f; chown 5001:5000 $k/f; chmod 0600 $k/f
python3 $A/aclscope_nfs4acl.py show $k/f
for u in 5002 5003; do
	as $u python3 $A/aclscope_lock.py r fcntl $k/f
	echo "server uid $u read lock rc=$?"
done
mnt vers=4.2 /afs
seen=0
for p in $M/k $M/k/f; do
	ms=$(python3 $A/aclscope_nfs4acl.py mask $p 2>&1)
	echo "$p: $ms"
	for m in $ms; do
		case $m in 0x*) (( m & 0x3c00f800 )) && seen=1 ;; esac
	done
done
[ $seen = 0 ] && echo "PASS: no AFS right reached the client" ||
    echo "FAIL: an AFS right reached the client"
python3 $A/aclscope_nfs4acl.py add $M/k 5003 r+k fdi
echo "client setattr with k rc=$?"
python3 $A/aclscope_nfs4acl.py show $k | grep 5003
for u in 5002 5003; do
	for how in fcntl flock; do
		as $u python3 $A/aclscope_lock.py r $how $M/k/f
		echo "client uid $u read lock $how rc=$?"
	done
done

umount $M
echo "PASS: nfs done"
