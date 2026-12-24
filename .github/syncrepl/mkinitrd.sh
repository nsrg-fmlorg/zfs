#!/bin/sh
# Build an initramfs with busybox, zfs and the test program.
# usage: mkinitrd.sh kernel-release output
set -eu
rel=$1
out=$2
here=$(cd "$(dirname "$0")" && pwd)
root=$(mktemp -d)

mkdir -p "$root"/bin "$root"/sbin "$root"/proc "$root"/sys "$root"/dev \
    "$root"/etc "$root"/run "$root"/tmp "$root"/lib/modules

cp /usr/bin/busybox "$root/bin/busybox"
# Not into sbin, where the real commands go.
for a in $("$root/bin/busybox" --list); do
	[ "$a" = busybox ] || ln -s busybox "$root/bin/$a"
done

add_bin() {
	cp -L "$1" "$root/sbin/$(basename "$1")"
	ldd "$1" | grep -o '/[^ ]*' | while read -r l; do
		mkdir -p "$root$(dirname "$l")"
		cp -Ln "$l" "$root$l" 2>/dev/null || true
	done
}
for p in zfs zpool zdb pkill pidof od ping setsid sleep dd sha256sum blkdiscard socat; do
	add_bin "$(command -v $p)"
done
printf '#!/bin/sh\nexec zfs syncrepl serve tank/vol\n' >"$root/bin/serve"
chmod 755 "$root/bin/serve"
for p in syncrepl_io syncrepl_frame; do
	add_bin /usr/share/zfs/zfs-tests/bin/$p
done

for m in virtio_blk virtio_net spl zfs; do
	modprobe -S "$rel" --show-depends $m 2>/dev/null |
	    awk '$1 == "insmod" { print $2 }'
done | awk '!seen[$0]++' >"$root/etc/modules"
while read -r m; do
	n=$(basename "$m")
	case $m in
	*.zst) zstd -dqf "$m" -o "$root/lib/modules/${n%.zst}"; n=${n%.zst} ;;
	*) cp "$m" "$root/lib/modules/$n" ;;
	esac
	strip --strip-debug "$root/lib/modules/$n"
	echo "/lib/modules/$n"
done <"$root/etc/modules" >"$root/etc/insmod"

# pthread_exit() loads this when it runs.
cp -L /lib/x86_64-linux-gnu/libgcc_s.so.1 "$root/lib/x86_64-linux-gnu/"

cp "$here/init" "$root/init"
chmod 755 "$root/init"
(cd "$root" && find . | cpio -o -H newc --quiet | gzip -1) >"$out"
rm -rf "$root"
ls -l "$out"
