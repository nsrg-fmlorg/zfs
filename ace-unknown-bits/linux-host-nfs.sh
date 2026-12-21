#!/bin/sh
# Linux NFSv4.1 client on the runner against the FreeBSD nfsd in the VM,
# through an ssh tunnel to port 2049.  system.nfs4_acl goes to the
# server's SETATTR as the raw XDR the program wrote.
set -x
gcc -Wall -o lx_ace ace-unknown-bits/lx_ace.c || exit 1
ssh -f -N -o ExitOnForwardFailure=yes -L 12049:127.0.0.1:2049 freebsd || exit 1
sudo mkdir -p /mnt/n
# The tunnel reaches nfsd from sshd's unprivileged port; rc.d/nfsd sets
# vfs.nfsd.nfs_privport back to 1 when it starts.
ssh freebsd 'sysctl vfs.nfsd.nfs_privport=0'
if ! sudo mount -t nfs4 -o vers=4.1,port=12049,proto=tcp 127.0.0.1:/t/fs /mnt/n; then
	ssh freebsd 'cat /etc/exports; showmount -e 127.0.0.1; sysctl vfs.nfsd; tail -30 /var/log/messages'
	exit 1
fi
sudo tcpdump -i lo -s 0 -w $PWD/nfs.pcap tcp port 12049 > /dev/null 2>&1 &
sleep 2
for m in 0 0x00200000 0x00400000 0x00800000 0x00E00000 0x01000000; do
	f=/mnt/n/lnx-$m; sudo touch $f
	sudo ./lx_ace nfs set $f $m
	sudo ./lx_ace nfs get $f
done
sudo umount /mnt/n
sleep 2; sudo pkill -x tcpdump; sleep 1
# The status of each SETATTR, as the server sent it.
sudo tshark -r $PWD/nfs.pcap -d tcp.port==12049,rpc -O nfs -V > nfs-decode.txt 2>&1
grep -n -i -E 'setattr|status|mask' nfs-decode.txt | head -200
