set -ex
W=$1
uname -a; df -h / ; mount
fetch -q -o /root/src.txz https://download.freebsd.org/releases/amd64/15.2-RELEASE/src.txz
sha256 /root/src.txz
cc -Wall -Werror -O2 -o /root/t $W/af/t.c
tar -C / -xf /root/src.txz usr/src/sys
rm /root/src.txz
ln -sfn /usr/src/sys /sys
cd /usr/src && patch -C -p1 < $W/af/ufs.diff && patch -p1 < $W/af/ufs.diff
cd sys/amd64/conf
printf 'include GENERIC\nident KEEPDENY\noptions INVARIANTS\noptions INVARIANT_SUPPORT\n' > KEEPDENY
config KEEPDENY
cd ../compile/KEEPDENY
make -j$(sysctl -n hw.ncpu) kernel MODULES_OVERRIDE= > /root/build.log 2>&1 || { grep -aE "error:|Error code" /root/build.log; exit 1; }
grep -E '(acl_nfs4|ufs_vnops).*(warning|error):' /root/build.log || echo "no warnings in the changed files"
cp /boot/kernel/kernel /boot/kernel/kernel.stock
cp kernel /boot/kernel/kernel
sync
