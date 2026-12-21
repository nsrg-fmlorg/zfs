#!/bin/sh
# zdbscan.sh pool dataset label: read every L0 block of the dataset's
# meta-dnode with zdb -R, decompressed, and look for everyone@ ACEs.
pool=$1 ds=$2 label=$3 out=${4:-.}
zdb -ddddd "$ds" 0 > "$out/zdb-mdn-$label.txt" 2>&1
awk '/ L0 / && /DVA\[0\]=</ {
	match($0, /DVA\[0\]=<[^>]*>/); d = substr($0, RSTART + 8, RLENGTH - 9)
	split(d, v, ":")
	match($0, /size=[0-9a-fA-F]+L\/[0-9a-fA-F]+P/)
	s = substr($0, RSTART + 5, RLENGTH - 5); sub(/L\//, "/", s); sub(/P$/, "", s)
	print v[1] ":" v[2] ":" s
}' "$out/zdb-mdn-$label.txt" | sort -u | while read -r spec; do
	zdb -R "$pool" "$spec:dr" > "$out/blk.bin" 2>/dev/null
	./findace "$out/blk.bin" "$label $spec"
done
