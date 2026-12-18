#!/usr/bin/env python3
#
# classify.py diff.csv out.csv
# Give each row of diff.csv the rule that explains it.  A row no rule
# claims is written with cause "?" so that it shows.
#
# Sources: OpenAFS master f9d7557da (2026-12-17), src/viced/afsfileprocs.c
# (Check_PermissionRights 1040-1200, HandleLocking 1980-2034),
# src/afs/VNOPS/afs_vnop_access.c, src/afs/VNOPS/afs_vnop_attrs.c.
#
import csv
import sys

FILEOPS = {"stat", "read", "write", "append", "exec", "truncate",
           "utimes_now", "utimes_set", "chmod", "setuid", "setgid",
           "chown", "chgrp", "flock_sh", "flock_ex", "fcntl_rd",
           "fcntl_wr", "link_same", "link_cross", "rename_same",
           "rename_cross", "unlink"}
LOCKS = {"flock_sh", "flock_ex", "fcntl_rd", "fcntl_wr"}

RULES = {
    "status-needs-r": (
        "ZFS",
        "AFS は file の status を取るのに r 権 (または持ち主で i) を要る。l だけでは stat も"
        "できず、status を要る操作 (open、chmod、chown、utimes、link、rename、unlink) が"
        "全部 EACCES。ZFS は写しの表で l に file の read_attributes を与えている",
        "afsfileprocs.c 1046-1061 (CHK_FETCHSTATUS)"),
    "admin-not-root": (
        "台の前提",
        "system:administrators も cache manager では mode の持ち主ビットで削られる。ZFS 側の"
        "admin は root で、特権で通る",
        "afs_vnop_access.c 171-179 (fileModeMap)"),
    "lock-rights": (
        "ZFS (未実装)",
        "lock は k か w (読み)、w (書き)、持ち主で i ならどちらも。ZFS は lock を権利で見ない",
        "afsfileprocs.c 1995-2010 (HandleLocking)"),
    "write-needs-chunk-read": (
        "ZFS",
        "持ち主でない人の部分書きは cache manager が chunk を FetchData で読み、fileserver が"
        "0400/0100 を要る。mode 0244 で w を持つ bob が書けない",
        "afsfileprocs.c 1076-1089"),
    "owner-times": (
        "ZFS",
        "時刻の変更は status store で、file は w 権が要る。持ち主でも同じ。ZFS は持ち主に"
        "時刻の変更を許す",
        "afsfileprocs.c 1183-1192"),
    "times-errno": (
        "ZFS",
        "持ち主でない人の時刻の指定: AFS は w が無ければ EACCES、ZFS は EPERM",
        "afsfileprocs.c 1183-1192"),
    "utimes-now-mode": (
        "ZFS",
        "utimes(NULL) は持ち主でない人に書き込みの検査 (Linux VFS の MAY_WRITE) が入り、"
        "cache manager が mode の 0200 で削る。ZFS は write_attributes だけを見る",
        "afs_vnop_access.c 171-179、Linux fs/attr.c (utimes の MAY_WRITE)"),
    "setid-errno": (
        "ZFS",
        "set-id を付けられない時、AFS は EACCES、ZFS は EPERM",
        "afsfileprocs.c 1134-1146"),
    "owner-insert-bypass": (
        "ZFS (2026-12-12 の決まりで外したもの)",
        "持ち主で i 権を持つ file の status store は保護の検査を飛ばす。chmod も set-id も"
        "通る (set-id の検査もこの経路には無い)",
        "afsfileprocs.c 1098-1112"),
    "setacl-errno": (
        "ZFS",
        "a 権の無い ACL の変更: AFS は EACCES、ZFS は EPERM",
        "afsfileprocs.c 1119-1123"),
    "link-order": (
        "ZFS",
        "別 directory への hard link: AFS は権利の検査が先で EACCES、ZFS は EXDEV が先",
        "afsfileprocs.c 4406-4409 (SAFSS_Link)"),
    "protected-hardlinks": (
        "周り (AFS 側の Linux VFS)",
        "Linux の fs.protected_hardlinks=1 が、持ち主でなく読み書きできない file への link を"
        "EPERM にする。AFS の判定ではない",
        "Linux fs/namei.c may_linkat"),
    "delete-needs-d": (
        "ZFS",
        "消す (unlink、rmdir、rename の元) には d 権が要る。ZFS は directory の write_data と"
        "execute があれば delete_child 無しで消させる (zfs_zaccess_delete の POSIX 互換)",
        "afsfileprocs.c 3408, 3741, 4715 (CheckWriteMode の PRSFS_DELETE)、zfs_acl.c zfs_zaccess_delete"),
    "exec-owner-insert": (
        "台の前提 (shell)",
        "持ち主で i (r 無し) の 0755 の script: 両方とも execve は通り、shell が script を"
        "開けずに終わる。終了コードが Debian の dash は 2、FreeBSD の sh は 126 (開けない"
        "ときは 126、無いときは 127)",
        "FreeBSD bin/sh/input.c setinputfile()"),
}


def classify(x):
    s, r, op, a, z = x["subject"], x["rights"], x["op"], x["afs"], x["zfs"]
    m = int(x["mode"], 8)
    owner = s == "alice"
    if s == "admin":
        return "admin-not-root"
    if op == "link_same" or op == "link_cross":
        if a == "EPERM":
            return "protected-hardlinks"
    if op in FILEOPS and "r" not in r and not (owner and "i" in r):
        return "status-needs-r"
    if op in LOCKS:
        return "lock-rights"
    if op in ("write", "append") and not owner and not (m & 0o400):
        return "write-needs-chunk-read"
    if op in ("utimes_now", "utimes_set") and owner and "w" not in r:
        return "owner-times"
    if op == "utimes_set" and not owner:
        return "times-errno"
    if op == "utimes_now" and not owner:
        return "utimes-now-mode"
    if op in ("setuid", "setgid", "chmod") and owner and "i" in r and a == "OK":
        return "owner-insert-bypass"
    if op in ("setuid", "setgid"):
        return "setid-errno"
    if op == "setacl":
        return "setacl-errno"
    if op == "link_cross":
        return "link-order"
    if op in ("unlink", "rmdir", "rename_same", "rename_cross") and "d" not in r:
        return "delete-needs-d"
    if op == "exec" and owner and "i" in r:
        return "exec-owner-insert"
    return "?"


rows = list(csv.DictReader(open(sys.argv[1])))
cols = list(rows[0].keys()) + ["cause", "where", "explanation", "source"]
with open(sys.argv[2], "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(cols)
    for x in rows:
        c = classify(x)
        where, why, src = RULES.get(c, ("?", "?", "?"))
        w.writerow(list(x.values()) + [c, where, why, src])
