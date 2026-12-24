#!/bin/sh
# Load the modules of this build, or with "check", make sure they still are the
# ones in use.  The runner's kernel has a zfs module of its own, which udev or
# modprobe may load before ours.
if [ "$1" = load ]; then
	./scripts/zfs.sh -u
	for m in zfs spl; do
		! [ -d /sys/module/$m ] || rmmod $m || exit 1
	done
	./scripts/zfs.sh || exit 1
fi
for m in zfs spl; do
	built=$(modinfo -F srcversion "$(find module -name $m.ko | head -1)")
	used=$(cat /sys/module/$m/srcversion)
	echo "$m: built $built, in use $used, version $(cat /sys/module/$m/version)"
	[ -n "$built" ] && [ "$built" = "$used" ] || { echo "WRONG MODULE"; exit 1; }
done
[ -e /sys/module/zfs/parameters/zfs_cold_retry_secs ] || { echo "NOT OURS"; exit 1; }
modinfo -n zfs 2>/dev/null | sed 's/^/modprobe would take: /'
