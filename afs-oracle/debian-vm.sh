#!/bin/sh
#
# Boot a Debian 13 cloud image under KVM on the runner, copy this
# directory in, and run afs-cell.sh in it as root.  Debian 13 builds
# the OpenAFS cache manager for its own kernel (6.12) with DKMS; the
# runner's kernel is newer than OpenAFS 1.8 supports.
#
set -ex
D=$RUNNER_TEMP/deb
OUT=${OUT:-$PWD/out}
mkdir -p $D $OUT
sudo apt-get update -qq
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq \
    qemu-system-x86 qemu-utils cloud-image-utils >/dev/null
sudo chmod 666 /dev/kvm
curl -sSfL -o $D/base.qcow2 \
    https://cloud.debian.org/images/cloud/trixie/latest/debian-13-generic-amd64.qcow2
qemu-img create -q -f qcow2 -b $D/base.qcow2 -F qcow2 $D/disk.qcow2 12G
ssh-keygen -q -t ed25519 -N '' -f $D/key
cat > $D/user-data <<EOT
#cloud-config
users:
  - name: debian
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - $(cat $D/key.pub)
EOT
printf 'instance-id: afs1\nlocal-hostname: afs1\n' > $D/meta-data
cloud-localds $D/seed.iso $D/user-data $D/meta-data
qemu-system-x86_64 -enable-kvm -cpu host -m 4096 -smp 4 -display none \
    -daemonize -pidfile $D/qemu.pid -serial file:$D/serial.log \
    -drive file=$D/disk.qcow2,if=virtio -drive file=$D/seed.iso,if=virtio,format=raw \
    -nic user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:2222-:22
SSH="ssh -q -i $D/key -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null debian@127.0.0.1"
i=0
until $SSH true 2>/dev/null; do
	i=$((i + 1)); [ $i -lt 60 ] || { tail -40 $D/serial.log; exit 1; }
	sleep 5
done
$SSH 'cloud-init status --wait >/dev/null; uname -a'
tar -C "$(dirname "$0")" -cf - . | $SSH 'mkdir -p /var/tmp/ao && chmod 755 /var/tmp/ao && tar -C /var/tmp/ao -xf -'
rc=0
$SSH 'sudo OUT=/var/tmp/out sh /var/tmp/ao/afs-cell.sh' || rc=$?
$SSH 'sudo tar -C /var/tmp/out -cf - .' | tar -C $OUT -xf - || true
exit $rc
