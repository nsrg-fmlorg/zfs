#!/usr/bin/env python3
# Add zfs_syncrepl_debug, which breaks replication on purpose:
#   1	queue only what the ZIL writes, when it writes it
#   2	do not wait for the peer
#   4	a slow link
import sys


def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        if s.count(a) != 1:
            sys.exit("%s: %d of %r" % (path, s.count(a), a[:60]))
        s = s.replace(a, b)
    open(path, "w").write(s)


sub("module/zfs/zfs_syncrepl.c", [
    ("static uint64_t zfs_syncrepl_queue_max",
     "uint_t zfs_syncrepl_debug = 0;\nstatic uint64_t zfs_syncrepl_queue_max"),
    ("	while (zr->zr_wait && zr->zr_acked < seq",
     "	if (zfs_syncrepl_debug & 2)\n		seq = 0;\n"
     "	while (zr->zr_wait && zr->zr_acked < seq"),
    ("		seq = itx->itx_lr.lrc_seq;\n",
     "		if (zfs_syncrepl_debug & 4)\n"
     "			delay(MAX(hz / 200, 1));\n"
     "		seq = itx->itx_lr.lrc_seq;\n"),
    ("ZFS_MODULE_PARAM(zfs, zfs_, syncrepl_queue_max",
     "ZFS_MODULE_PARAM(zfs, zfs_, syncrepl_debug, UINT, ZMOD_RW,\n"
     "	\"Break synchronous replication\");\n\n"
     "ZFS_MODULE_PARAM(zfs, zfs_, syncrepl_queue_max"),
])
sub("module/zfs/zil.c", [
    ("	zil_repl_assign(zilog, itx, itx->itx_lr.lrc_txg);",
     "	if (!(zfs_syncrepl_debug & 1))\n"
     "		zil_repl_assign(zilog, itx, itx->itx_lr.lrc_txg);"),
    ("	reclen = lr->lrc_reclen;\n	ASSERT3U(reclen, >=, sizeof (lr_t));\n"
     "	ASSERT3U(reclen, <=, zil_max_log_data",
     "	if (zfs_syncrepl_debug & 1)\n"
     "		zil_repl_assign(zilog, itx, lr->lrc_txg);\n"
     "	reclen = lr->lrc_reclen;\n	ASSERT3U(reclen, >=, sizeof (lr_t));\n"
     "	ASSERT3U(reclen, <=, zil_max_log_data"),
    ("	int err = zil_commit_local(zilog, foid, flags);\n",
     "	int err = zil_commit_local(zilog, foid, flags);\n\n"
     "	if (zfs_syncrepl_debug & 1)\n"
     "		seq = zil_repl_commit_start(zilog);\n"),
])
sub("include/sys/zfs_syncrepl.h", [
    ("extern void zil_repl_init(", "extern uint_t zfs_syncrepl_debug;\n"
     "extern void zil_repl_init("),
])
