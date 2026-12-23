# smbd with nfs4acl_xattr; run as root in the samba tree
B=$PWD/bin; T=/srv/live; mkdir -p $T/p $T/n $T/log $T/s; chmod 700 $T/p; chmod 777 $T/s; CF=$T/smb.conf
groupadd -g 3100 proj; useradd -u 3200 -g proj m1; for u in 1 2 3; do useradd -u 320$u o$u; done
cat > $CF <<C
[global]
 workgroup = W
 server role = standalone server
 log file = $T/log/log.%m
 lock directory = $T
 state directory = $T
 cache directory = $T
 pid directory = $T
 private dir = $T/p
 ncalrpc dir = $T/n
 interfaces = 127.0.0.1
 bind interfaces only = yes
 smb ports = 445
 disable netbios = yes
 load printers = no
 rpc start on demand helpers = no
 path = $T/s
 read only = no
 vfs objects = nfs4acl_xattr xattr_tdb
 xattr_tdb:file = $T/x.tdb
[simple]
 nfs4:restore_order = yes
[special]
 nfs4:mode = special
 nfs4:restore_order = yes
[xdr]
 nfs4acl_xattr:encoding = xdr
 nfs4:restore_order = yes
[dontcare]
 nfs4:acedup = dontcare
 nfs4:restore_order = yes
[off]
C
printf 'pw12345\npw12345\n' | $B/smbpasswd -c $CF -s -a m1 || exit 1
$B/smbd -s $CF -D; sleep 3
rc=0
for s in simple special xdr dontcare off; do for i in 1 2; do PYTHONPATH=$B/python python3 af-live.py $CF $s 400 $i > $T/$s-$i.txt 2>&1 || rc=1 & done; done; wait
tail -n 4 $T/*.txt; grep -hi 'panic\|INTERNAL ERROR' $T/log/* | head
exit $rc
