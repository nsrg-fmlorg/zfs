#!/bin/ksh -p
# SPDX-License-Identifier: CDDL-1.0
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# https://opensource.org/license/CDDL-1.0.
#

#
# Copyright (c) 2026 by Showta Ishizaki
#
. $STF_SUITE/tests/functional/acl/aclscope/aclscope.kshlib

#
# DESCRIPTION:
#	On Linux under aclscope=directory: the times need the write right,
#	"now" too; a user namespace that maps the owner gives the owner
#	nothing; FS_IOC_FSSETXATTR follows the rule chattr does; changing
#	the flags of a file that a rollback removed
#	fails cleanly; an NFSv4 ACL entry with bits above the 16 that ZFS
#	keeps is refused.
#
# STRATEGY:
#	Set up each case as root and check it as staff1 (the owner of
#	the file) or staff2.
#

verify_runnable "global"

if ! is_linux; then
	log_unsupported "Linux only"
fi

restrict=
function cleanup
{
	[[ -n $restrict ]] && \
	    sysctl -qw kernel.apparmor_restrict_unprivileged_userns=$restrict
	snapexists $TESTPOOL/$TESTFS@aclscope && \
	    destroy_snapshot $TESTPOOL/$TESTFS@aclscope
	aclscope_cleanup
}

log_assert "aclscope=directory on Linux: times, user namespaces, rollback"
log_onexit cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
log_must eval "echo one > $f"
log_must chown $ZFS_ACL_STAFF1 $f
log_must chmod 0644 $f

# The times are a status: "now" needs the write right as well.
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILER
aclscope_mustnot user_run $ZFS_ACL_STAFF2 touch -m $f
aclscope_mustnot user_run $ZFS_ACL_STAFF2 touch -a $f
aclscope_mustnot user_run $ZFS_ACL_STAFF2 touch $f
aclscope_mustnot user_run $ZFS_ACL_STAFF2 touch -d @0 $f
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILERW
log_must user_run $ZFS_ACL_STAFF2 touch -m $f
log_must user_run $ZFS_ACL_STAFF2 touch -d @0 $f

# A user namespace that maps the owner to root gives it nothing.
restrict=$(sysctl -n kernel.apparmor_restrict_unprivileged_userns \
    2>/dev/null)
[[ -n $restrict ]] && \
    log_must sysctl -qw kernel.apparmor_restrict_unprivileged_userns=0
aclscope_dir $d $ZFS_ACL_STAFF1 x c
log_must user_run $ZFS_ACL_STAFF1 unshare -U -r true
aclscope_mustnot user_run $ZFS_ACL_STAFF1 cat $f
aclscope_mustnot user_run $ZFS_ACL_STAFF1 unshare -U -r cat $f
aclscope_mustnot user_run $ZFS_ACL_STAFF1 unshare -U -r chmod 0600 $f
aclscope_mustnot user_run $ZFS_ACL_STAFF1 unshare -U -r rm $f
if [[ ! -f $f ]]; then
	aclscope_soft_fail "the owner removed $f in its own namespace"
	log_must eval "echo one > $f"
	log_must chown $ZFS_ACL_STAFF1 $f
	log_must chmod 0644 $f
fi

# FS_IOC_FSSETXATTR sets the flags under the same rule as chattr: the
# owner with read but without write may not.
aclscope_dir $d $ZFS_ACL_STAFF1 x $FILER
xattrpy=$TEST_BASE_DIR/aclscope_fsxattr.py
cat > $xattrpy <<'PY'
import fcntl, os, struct, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
buf = bytearray(fcntl.ioctl(fd, 0x801c581f, bytes(28)))	# FS_IOC_FSGETXATTR
x = struct.unpack_from("I", buf)[0] | 0x80			# FS_XFLAG_NODUMP
struct.pack_into("I", buf, 0, x)
try:
	fcntl.ioctl(fd, 0x401c5820, bytes(buf))			# FS_IOC_FSSETXATTR
except OSError as e:
	print("error", e.errno)
	sys.exit(1)
print("set")
PY
log_must chmod 0644 $xattrpy
aclscope_mustnot user_run $ZFS_ACL_STAFF1 "$(aclscope_nodump on $f)"
aclscope_mustnot user_run $ZFS_ACL_STAFF1 python3 $xattrpy $f
aclscope_mustnot aclscope_has_nodump $f
rm -f $xattrpy

# A file a rollback removed, still open: setting its flags fails, and
# does not take the kernel down.
log_must zfs snapshot $TESTPOOL/$TESTFS@aclscope
log_must eval "echo two > $d/new"
out=$(python3 -c '
import fcntl, os, struct, subprocess, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
subprocess.run(["zfs", "rollback", sys.argv[2]], check=True)
try:
	# FS_IOC_SETFLAGS, FS_NODUMP_FL
	fcntl.ioctl(fd, 0x40086602, struct.pack("l", 0x40))
except OSError as e:
	print("error", e.errno)
	sys.exit(0)
print("set")' $d/new $TESTPOOL/$TESTFS@aclscope)
log_note "flags on a rolled-back file: $out"
[[ $out == error* ]] || aclscope_soft_fail "flags set on a file a rollback removed"
log_must destroy_snapshot $TESTPOOL/$TESTFS@aclscope

# An ACL entry whose type or flags need more than 16 bits is refused,
# not cut down to the 16 that fit.
function setacl_raw
{
	python3 -c '
import os, struct, sys
t, fl = int(sys.argv[2], 0), int(sys.argv[3], 0)
v = struct.pack(">IIIII", 1, t, fl, 0x1, 9) + b"EVERYONE@\0\0\0"
try:
	os.setxattr(sys.argv[1], "system.nfs4_acl", v)
except OSError as e:
	print("error", e.errno)
	sys.exit(1)
print("OK")' "$@"
}
out=$(setacl_raw $d 0 0)
[[ $out == OK ]] || aclscope_soft_fail "a plain entry is refused: $out"
out=$(setacl_raw $d 0x10000 0)
log_note "type 0x10000: $out"
[[ $out == OK ]] && aclscope_soft_fail "an entry of type 0x10000 is taken as type 0"
out=$(setacl_raw $d 0 0x10000)
log_note "flags 0x10000: $out"
[[ $out == OK ]] && aclscope_soft_fail "an entry with flags 0x10000 is taken as 0"

aclscope_soft_done
log_pass "aclscope=directory on Linux: times, user namespaces, rollback"
