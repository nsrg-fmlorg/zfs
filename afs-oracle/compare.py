#!/usr/bin/env python3
#
# compare.py afs.json zfs.json OUTDIR
# Writes table.csv (every row, both results) and diff.csv (rows where
# they differ).  Rows whose rights carry k or A-H are marked, since this
# ZFS has no bits for them yet.
#
import csv
import json
import sys

KEY = ("subject", "owner", "rights", "mode", "op")
a = {tuple(r[k] for k in KEY): r for r in json.load(open(sys.argv[1]))["rows"]}
z = {tuple(r[k] for k in KEY): r for r in json.load(open(sys.argv[2]))["rows"]}
out = sys.argv[3]
cols = list(KEY) + ["afs", "afs_after_flush", "zfs", "same", "note",
                    "caller_access"]
LOCKS = {"flock_sh", "flock_ex", "fcntl_rd", "fcntl_wr"}
n = d = 0
with open(out + "/table.csv", "w", newline="") as t, \
        open(out + "/diff.csv", "w", newline="") as f:
    wt, wf = csv.writer(t), csv.writer(f)
    wt.writerow(cols)
    wf.writerow(cols)
    for k in sorted(set(a) | set(z)):
        ra, rz = a.get(k, {}), z.get(k, {})
        note = []
        if set(k[2]) & set("kABCDEFGH"):
            note.append("k/A-H not in zfs")
        if ra.get("after_flush") not in (None, ra.get("result")):
            note.append("afs changed after flush")
        same = ra.get("result") == rz.get("result")
        row = list(k) + [ra.get("result"), ra.get("after_flush", ""),
                         rz.get("result"), same, ";".join(note),
                         ra.get("caller_access", "")]
        wt.writerow(row)
        n += 1
        if not same:
            wf.writerow(row)
            d += 1
print("rows %d differ %d" % (n, d))
