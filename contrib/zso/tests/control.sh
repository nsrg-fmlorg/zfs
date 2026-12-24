#!/bin/bash
# The same rollback with a ZFS that does not have our changes: nobody tells
# the holder of a lease or delegation.
HERE=$(cd "$(dirname "$0")" && pwd)
T=${T:-/var/tmp/zso}/control; mkdir -p "$T"; cd "$T" || exit 1
P=zsoctl; trap 'zpool destroy -f $P' EXIT
echo "module $(cat /sys/module/zfs/version), $(zfs version | xargs)"
truncate -s 256M a; zpool create -O mountpoint="$T/m" $P "$T/a"
for kind in lease deleg; do
	rm -f ready; echo old > m/f; zfs snapshot $P@$kind; echo new > m/f
	python3 "$HERE/t.py" lease m/f ready $kind > out & W=$!
	while [ ! -e ready ]; do sleep 0.1; done
	zfs rollback $P@$kind; echo "$kind: the file is '$(cat m/f)' again"
	wait $W; echo "$kind: $(cat out)"
done
