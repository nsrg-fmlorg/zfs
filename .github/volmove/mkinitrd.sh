#!/bin/sh
# An initramfs with busybox and what it takes to mount the root of the host.
# usage: mkinitrd.sh kernel-release output
set -eu
rel=$1
out=$2
here=$(cd "$(dirname "$0")" && pwd)
root=$(mktemp -d)
mkdir -p "$root/bin" "$root/proc" "$root/sys" "$root/dev" "$root/etc" \
    "$root/lib/modules"
cp /usr/bin/busybox "$root/bin/busybox"
for a in $("$root/bin/busybox" --list); do
	[ "$a" = busybox ] || ln -s busybox "$root/bin/$a"
done
for m in virtio_pci virtio_blk virtio_net 9pnet_virtio 9p overlay; do
	modprobe -S "$rel" --show-depends $m |
	    awk '$1 == "insmod" { print $2 }'
done | awk '!seen[$0]++' >"$root/etc/modules"
while read -r m; do
	n=$(basename "$m")
	case $m in
	*.zst) n=${n%.zst}; zstd -dqf "$m" -o "$root/lib/modules/$n" ;;
	*) cp "$m" "$root/lib/modules/$n" ;;
	esac
	echo "/lib/modules/$n"
done <"$root/etc/modules" >"$root/etc/insmod"
cp "$here/init" "$root/init"
chmod 755 "$root/init"
(cd "$root" && find . | cpio -o -H newc --quiet | gzip -1) >"$out"
rm -rf "$root"
