# Inside the guest, as root.
set -e
echo "== kernel $(uname -r) $1"
mount -t tmpfs t /mnt; cd /mnt
mkdir ext4 xfs tmp nfs
truncate -s 300M e x
mkfs.ext4 -qF e; mkfs.xfs -q x
mount -o loop e ext4; mount -o loop x xfs; mount -t tmpfs t tmp
chmod 755 . ext4 xfs tmp
mkdir -p /run/lock /run/rpcbind; mount -t tmpfs v /var/lib/nfs; mkdir -p /var/lib/nfs/rpc_pipefs /var/lib/nfs/v4recovery /var/lib/nfs/nfsdcltrack /var/lib/nfs/sm
touch /var/lib/nfs/etab /var/lib/nfs/rmtab
mount -t nfsd nfsd /proc/fs/nfsd
ip link set lo up
rpcbind -w || true
exportfs -i -o rw,no_root_squash,insecure,fsid=0 127.0.0.1:/mnt/ext4
rpc.mountd --no-nfs-version 3 -N 3 || rpc.mountd
rpc.nfsd -N 3 4
mount -t nfs4 -o noac,vers=4.2 127.0.0.1:/ nfs
python3 $2/t.py /mnt/ext4 /mnt/xfs /mnt/tmp /mnt/ext4=/mnt/nfs
# The first run of this test, once more: test(1) and accounts nobody knows.
touch nfs/q; chown 3101:3201 nfs/q; chmod 640 nfs/q
nfs4_setfacl -a 'A::3103:r' nfs/q; nfs4_setfacl -a 'D::3102:rwx' nfs/q
for m in 640 644 604 666; do chmod $m nfs/q
for d in ext4 nfs; do printf '%s %s 3102: test %s cat %s\n' $m $d $(setpriv --reuid 3102 --regid 3300 --clear-groups test -r $d/q && echo r || echo -) $(setpriv --reuid 3102 --regid 3300 --clear-groups cat $d/q 2>/dev/null && echo r || echo -); done; done
getfacl -cn ext4/q
echo '-- mode 604: what NFS shows, and what one gets'
chmod 604 nfs/q; nfs4_getfacl nfs/q
for d in ext4 nfs; do echo "$d 3102 $(setpriv --reuid 3102 --regid 3300 --clear-groups cat $d/q 2>/dev/null && echo 'can read' || echo refused)"; done
dmesg | grep -iE 'BUG|WARNING|Oops' || echo dmesg clean
