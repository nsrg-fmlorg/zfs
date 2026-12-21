#!/bin/sh
#
# probe.sh OS OUT HERE: run as root after zfs and samba are installed.
# Make datasets with aclscope=directory, share them with Samba, and do
# the same operation once locally as the user and once over SMB as
# the user, so the two answers sit side by side in $OUT/probe.txt.
#
OS=$1
OUT=$2
HERE=$3
PW=Pw-12345
ZFS=/usr/local/sbin/zfs
ZPOOL=/usr/local/sbin/zpool
PY=${PY:-python3}
P=$OUT/probe.txt
: > $P

say() { echo "$*" >> $P; }
# run ID DESC cmd...: the command's output and exit status, indented
run() {
	id=$1; shift
	desc=$1; shift
	o=$("$@" 2>&1); rc=$?
	say "## $id rc=$rc  $desc"
	printf '%s\n' "$o" | sed 's/^/    /' >> $P
}
asuser() {
	u=$1; shift
	if [ $OS = freebsd ]; then su -m $u -c "$*"; else su -s /bin/sh $u -c "$*"; fi
}
smb() {
	u=$1; share=$2; shift 2
	smbclient //127.0.0.1/$share -U "$u%$PW" -m SMB3 -c "$*"
}
cacls() {
	u=$1; share=$2; shift 2
	smbcacls //127.0.0.1/$share -U "$u%$PW" "$@"
}
mtime() {
	if [ $OS = freebsd ]; then stat -f '%m %Sp' "$1"; else stat -c '%Y %A' "$1"; fi
}
getacl() {
	if [ $OS = freebsd ]; then getfacl "$1"; else nfs4_getfacl "$1"; fi
}
# setacl PATH 'WHO PERMS FLAGS' ...  WHO is owner@ group@ everyone@
# u:NAME g:NAME; PERMS in FreeBSD's letters; FLAGS from f d i, or -.
setacl() {
	p=$1; shift
	if [ $OS = freebsd ]; then
		setfacl -b "$p"
		t=$(getfacl -q "$p" | grep -c -e ':allow' -e ':deny')
		n=$#
		# Insert at 0 in reverse, so the entries end up in order
		# ahead of the trivial ones, which are then taken off.
		for e in "$@"; do echo "$e"; done | tail -r |
		while read who perms fl; do
			[ "$fl" = - ] && fl=
			case $who in
			u:*) who="user:${who#u:}" ;;
			g:*) who="group:${who#g:}" ;;
			esac
			setfacl -a 0 "$who:$perms:$fl:allow" "$p"
		done
		j=0
		while [ $j -lt $t ]; do setfacl -x $n "$p"; j=$((j + 1)); done
	else
		f=$OUT/acl.$$
		: > $f
		for e in "$@"; do
			set -- $e
			who=$1; perms=$2; fl=$3
			[ "$fl" = - ] && fl=
			case $who in
			owner@) w=OWNER@ ;;
			group@) w=GROUP@; fl="${fl}g" ;;
			everyone@) w=EVERYONE@ ;;
			u:*) w=$(id -u ${who#u:}) ;;
			g:*) w=$(getent group ${who#g:} | cut -d: -f3); fl="${fl}g" ;;
			esac
			perms=$(echo $perms | tr 'rwpxDdaARWcCos' 'rwaxDdtTnNcCoy')
			echo "A:$fl:$w:$perms" >> $f
		done
		nfs4_setfacl -S $f "$p"
		rm -f $f
	fi
}

# AFS rights as NFSv4 ACEs, the table of DESIGN.md 3 (2026-12-11).
LDIR=rxaRcs			# l on the directory
# Files carry synchronize too: Windows opens with SYNCHRONIZE, and
# the first run on Linux refused every open for want of it (FreeBSD
# reported it without being asked).
LFILE=acs			# l on its files
RFILE=rxaRcs			# r
FULL=rwpxDdaARWcCos

uname -a >> $P
smbd -V >> $P 2>&1
$ZFS version >> $P 2>&1

#
# Users.  bob alone is in grp.
#
if [ $OS = freebsd ]; then
	pw groupadd grp -g 3000
	for u in alice:2001 bob:2002 carol:2003; do
		pw groupadd ${u%:*} -g ${u#*:}
		pw useradd ${u%:*} -u ${u#*:} -g ${u%:*} -m -s /bin/sh
	done
	pw groupmod grp -m bob
else
	groupadd -g 3000 grp
	for u in alice:2001 bob:2002 carol:2003; do
		groupadd -g ${u#*:} ${u%:*}
		useradd -u ${u#*:} -g ${u%:*} -m -s /bin/sh ${u%:*}
	done
	usermod -aG grp bob
fi

#
# Pool and datasets.  tank/s is aclscope=directory from the start;
# tank/f starts as aclscope=file and is switched later.
#
truncate -s 1g /var/tmp/pool.img
$ZPOOL create tank /var/tmp/pool.img
$ZFS create -o acltype=nfsv4 -o aclinherit=passthrough -o aclmode=passthrough \
    -o aclscope=directory -o mountpoint=/s tank/s
$ZFS create -o acltype=nfsv4 -o aclinherit=passthrough -o aclmode=passthrough \
    -o aclscope=file -o mountpoint=/f tank/f
$ZFS get -H acltype,aclinherit,aclmode,aclscope tank/s tank/f >> $P

setacl /s "everyone@ $LDIR d" "everyone@ $LFILE fdi"
setacl /f "everyone@ $LDIR d" "everyone@ $LFILE fdi"

# d1: alice rlidwa, bob rl, carol l
mkdir /s/d1
setacl /s/d1 \
    "u:alice ${LDIR}wpDC d" "u:alice ${RFILE}dwpAW fdi" \
    "u:bob $LDIR d" "u:bob $RFILE fdi" \
    "u:carol $LDIR d" "u:carol $LFILE fdi"
echo one > /s/d1/f; chown alice /s/d1/f; chmod 0644 /s/d1/f
echo two > /s/d1/k; chown alice /s/d1/k; chmod 0000 /s/d1/k
# p: root's, mode 0444; alice has w through the directory, so the SD
# says she may write while the mode's owner bits refuse everyone.
echo seven > /s/d1/p; chmod 0444 /s/d1/p
# q: carol's own file; the directory gives carol l only.
echo eight > /s/d1/q; chown carol /s/d1/q; chmod 0644 /s/d1/q

# d2: as a Windows "CREATOR OWNER: Full control" gives it, owner@ with
# fdi; alice, the owner of g, has r and nothing else.
mkdir /s/d2
setacl /s/d2 "everyone@ $LDIR d" "everyone@ $LFILE fdi" \
    "owner@ $FULL fdi" "u:alice $RFILE fdi"
echo three > /s/d2/g; chown alice /s/d2/g; chmod 0644 /s/d2/g

# d4: alice may change the directory's ACL (a), for the SMB side
mkdir /s/d4
setacl /s/d4 "everyone@ $LDIR d" "everyone@ $LFILE fdi" \
    "u:alice ${LDIR}wpDCo d" "u:alice $FULL fdi"

# d3a: the directory gives bob nothing on files, h's own ACL gives r.
# d3b: the directory gives bob r, h2's own ACL gives him nothing.
mkdir /f/d3a /f/d3b
setacl /f/d3a "everyone@ $LDIR d" "everyone@ $LFILE fdi"
setacl /f/d3b "everyone@ $LDIR d" "everyone@ $LFILE fdi" "u:bob $RFILE fdi"
echo four > /f/d3a/h; chmod 0644 /f/d3a/h
setacl /f/d3a/h "u:bob $RFILE -" "owner@ rwpaARWcCos -"
echo five > /f/d3b/h2; chmod 0600 /f/d3b/h2

#
# Samba.  z is the plain share, zi adds "inherit acls", zd adds
# "dos filemode".  On FreeBSD vfs_zfsacl reads the ACL through
# acl_get_fd_np(); on Linux nfs4acl_xattr reads system.nfs4_acl, the
# XDR form the Linux side of the branch gives.
#
if [ $OS = freebsd ]; then
	CONF=/usr/local/etc/smb4.conf
	VFS="vfs objects = zfsacl
	zfsacl:acesort = dontcare"
else
	CONF=/etc/samba/smb.conf
	VFS="vfs objects = nfs4acl_xattr
	nfs4acl_xattr:encoding = nfs
	nfs4acl_xattr:xattr_name = system.nfs4_acl
	nfs4acl_xattr:nfs4_id_numeric = yes
	nfs4acl_xattr:version = 40
	nfs4acl_xattr:validate_mode = no"
fi
mkdir -p $OUT/smblog
cat > $CONF <<EOF
[global]
	workgroup = TEST
	server role = standalone server
	map to guest = never
	disable netbios = yes
	smb ports = 445
	server min protocol = SMB2
	log file = $OUT/smblog/log.%m
	log level = 10
	max log size = 0
[z]
	path = /s
	read only = no
	$VFS
	nfs4:mode = simple
	nfs4:acedup = merge
[zi]
	path = /s
	read only = no
	$VFS
	inherit acls = yes
[zd]
	path = /s
	read only = no
	$VFS
	dos filemode = yes
[f]
	path = /f
	read only = no
	$VFS
EOF
# The passwords after smb.conf: without one smbpasswd has nowhere to
# write on FreeBSD, and every logon fails.
for u in alice bob carol; do
	printf '%s\n%s\n' $PW $PW | smbpasswd -c $CONF -a -s $u >> $P 2>&1
done
smbd -D -s $CONF
sleep 3
# The fourth run on Linux found no smbd listening; say why if so.
if ! pgrep -x smbd >/dev/null; then
	say "# smbd did not start"
	testparm -s $CONF 2>&1 | tail -5 | sed 's/^/    /' >> $P
	timeout 10 smbd -F -S -s $CONF -d 3 2>&1 | tail -30 | sed 's/^/    /' >> $P
	smbd -D -s $CONF; sleep 3
fi
pgrep -lx smbd | head -2 >> $P
say "# smb.conf"; sed 's/^/    /' $CONF >> $P

say
say "# ---- before: ZFS's own view of the files"
for x in /s/d1 /s/d1/f /s/d1/k /s/d2 /s/d2/g /s/d4; do
	run "acl $x" "" getacl $x
done

say
say "# ---- (1) listing and reading: local vs SMB"
for u in alice bob carol; do
	run "ls-local $u d1" "" asuser $u "ls -l /s/d1"
	run "ls-smb $u d1" "" smb $u z "ls d1/*"
	run "read-local $u d1/f" "" asuser $u "cat /s/d1/f"
	run "read-smb $u d1/f" "" smb $u z "get d1/f /dev/stdout"
done
run "write-local bob d1/f" "bob has rl" asuser bob "echo x >> /s/d1/f"
run "write-smb bob d1/f" "" smb bob z "put /etc/hosts d1/f"
run "read-local alice d1/k" "mode 0000, alice has r" asuser alice "cat /s/d1/k"
run "read-smb alice d1/k" "" smb alice z "get d1/k /dev/stdout"
run "allinfo-smb alice d1/k" "maximal access smbd reports" smb alice z "allinfo d1/k"

say
say "# ---- (2) what Windows sees"
for x in d1 d1/f d1/k d2 d2/g; do
	run "sd-smb alice $x" "" cacls alice z $x --numeric
done

say
say "# ---- owner@ (CREATOR OWNER) and the root fallbacks in smbd"
run "mtime-before d2/g" "" mtime /s/d2/g
run "touch-local alice d2/g" "owner, r only" asuser alice "touch -m -t 200102030405 /s/d2/g"
run "mtime-after-local d2/g" "" mtime /s/d2/g
run "write-local alice d2/g" "" asuser alice "echo x >> /s/d2/g"
run "write-smb alice d2/g" "" smb alice z "put /etc/hosts d2/g"
run "utimes-smb alice d2/g" "dos filetimes = yes (default)" \
    smb alice z "utimes d2/g -1 -1 01:02:03-04:05:06 -1"
run "mtime-after-smb d2/g" "" mtime /s/d2/g
run "chmod-local alice d2/g" "" asuser alice "chmod 0444 /s/d2/g"
run "setmode-smb alice zd d2/g" "dos filemode = yes" smb alice zd "setmode d2/g +r"
run "mode-after-setmode d2/g" "" mtime /s/d2/g
run "setmode-smb alice z d2/g +h" "store dos attributes" smb alice z "setmode d2/g +h"
if [ $OS = freebsd ]; then
	run "dosattrib d2/g" "" getextattr -x user DOSATTRIB /s/d2/g
else
	run "dosattrib d2/g" "" getfattr -d -m - /s/d2/g
fi
run "setxattr-local alice d2/g" "" asuser alice \
    "$( [ $OS = freebsd ] && echo 'setextattr user zz 1 /s/d2/g' || echo 'setfattr -n user.zz -v 1 /s/d2/g')"

say
say "# ---- root fallbacks where the SD grants write and the mode refuses"
run "stat-before d1/p" "" mtime /s/d1/p
run "touch-local alice d1/p" "explicit time, w by ACL, mode 0444" asuser alice "touch -m -t 200102030405 /s/d1/p"
run "write-local alice d1/p" "" asuser alice "echo x >> /s/d1/p"
run "write-smb alice d1/p" "" smb alice z "put /etc/hosts d1/p"
run "utimes-smb alice d1/p" "" smb alice z "utimes d1/p -1 -1 02:03:04-05:06:07 -1"
run "stat-after-utimes d1/p" "" mtime /s/d1/p
run "setmode-smb alice z d1/p +h" "DOSATTRIB" smb alice z "setmode d1/p +h"
run "setmode-smb alice zd d1/p -r" "dos filemode = yes" smb alice zd "setmode d1/p -r"
run "stat-after-setmode d1/p" "" mtime /s/d1/p
if [ $OS = freebsd ]; then
	run "dosattrib d1/p" "" getextattr -x user DOSATTRIB /s/d1/p
	run "setxattr-local alice d1/p" "" asuser alice "setextattr user zz 1 /s/d1/p"
else
	run "dosattrib d1/p" "" getfattr -d -m - /s/d1/p
	run "setxattr-local alice d1/p" "" asuser alice "setfattr -n user.zz -v 1 /s/d1/p"
fi
run "chmod-local alice d1/p" "" asuser alice "chmod 0644 /s/d1/p"
run "allinfo-smb alice d1/p" "" smb alice z "allinfo d1/p"

say
say "# ---- owner's implicit READ_CONTROL and WRITE_DAC"
run "acl d1/q" "carol owns q, has l" getacl /s/d1/q
run "getacl-local carol d1/q" "" asuser carol "$( [ $OS = freebsd ] && echo getfacl || echo nfs4_getfacl) /s/d1/q"
run "sd-smb carol d1/q" "READ_CONTROL" cacls carol z d1/q --numeric
run "setacl-smb carol d1/q" "WRITE_DAC" cacls carol z d1/q --add 'ACL:S-1-1-0:ALLOWED/0x0/READ'
run "setacl-smb carol d1/q dacl only" "WRITE_DAC alone, no WRITE_OWNER" \
    cacls carol z d1/q --set-security-info=0x4 --add 'ACL:S-1-1-0:ALLOWED/0x0/READ'
run "sd-smb bob d1/q" "not the owner" cacls bob z d1/q --numeric
run "setacl-smb alice z d1/f again" "" cacls alice z d1/f --add 'ACL:S-1-1-0:ALLOWED/0x0/READ'

say
say "# ---- (3) changing a file's ACL from Windows"
run "setacl-smb alice d1/f" "alice is the owner" \
    cacls alice z d1/f --add 'ACL:S-1-22-1-2002:ALLOWED/0x0/FULL'
run "setacl-smb alice d2/g" "owner, implicit WRITE_DAC in Samba" \
    cacls alice z d2/g --add 'ACL:S-1-22-1-2003:ALLOWED/0x0/READ'
run "setacl-local alice d2/g" "" asuser alice \
    "$( [ $OS = freebsd ] && echo 'setfacl -m user:carol:r::allow /s/d2/g' || echo 'nfs4_setfacl -a A::2003:r /s/d2/g')"
run "chown-smb alice d1/f" "" cacls alice z d1/f --chown S-1-22-1-2002
run "put-new-smb alice zi d4/n1" "inherit acls = yes" smb alice zi "put /etc/hosts d4/n1"
run "put-new-smb alice z d4/n0" "" smb alice z "put /etc/hosts d4/n0"
run "acl d4/n1" "" getacl /s/d4/n1
run "setacl-smb alice d4 file n0" "alice has full via directory" cacls alice z d4/n0 --add 'ACL:S-1-1-0:ALLOWED/0x0/READ'
run "acl d4/n0 after" "" getacl /s/d4/n0
grep -h -i -e inherit_new_acl -e 'set_nt_acl\|SETACL' $OUT/smblog/log.* 2>/dev/null | tail -20 | sed 's/^/    /' >> $P
run "create-with-sd alice" "SMB2 CREATE with an SD (SecD)" \
    $PY $HERE/create_sd.py alice $PW z d4/n2
run "ls d4" "" ls -l /s/d4

say
say "# ---- (4) inheritance written from Windows"
run "setdir-smb alice d4" "OI|CI for alice and bob, CREATOR OWNER, this-folder-only for carol" \
    cacls alice z d4 --set \
    'ACL:S-1-22-1-2001:ALLOWED/0x3/FULL,ACL:S-1-22-1-2002:ALLOWED/0x3/READ,ACL:S-1-3-0:ALLOWED/0xb/FULL,ACL:S-1-22-1-2003:ALLOWED/0x0/READ,ACL:S-1-1-0:ALLOWED/0x0/0x001200a9'
run "acl-after d4" "ZFS's view" getacl /s/d4
run "sd-after d4" "Windows' view" cacls alice z d4 --numeric
echo six > /s/d4/m; chown bob /s/d4/m; chmod 0644 /s/d4/m
run "acl d4/m" "" getacl /s/d4/m
run "sd-smb bob d4/m" "" cacls bob z d4/m --numeric
run "read-local bob d4/m" "OI READ" asuser bob "cat /s/d4/m"
run "write-local bob d4/m" "owner, CREATOR OWNER full" asuser bob "echo x >> /s/d4/m"
run "write-smb bob d4/m" "" smb bob z "put /etc/hosts d4/m"
run "read-local carol d4/m" "this folder only READ" asuser carol "cat /s/d4/m"
run "read-smb carol d4/m" "" smb carol z "get d4/m /dev/stdout"
run "mkdir-smb alice z d4/sz" "" smb alice z "mkdir d4/sz"
run "mkdir-smb alice zi d4/si" "inherit acls = yes" smb alice zi "mkdir d4/si"
run "acl d4/sz" "" getacl /s/d4/sz
run "acl d4/si" "" getacl /s/d4/si

say
say "# ---- (1') a file's own ACL left from aclscope=file"
for x in d3a/h d3b/h2; do
	run "before-local bob $x" "aclscope=file" asuser bob "cat /f/$x"
	run "before-smb bob $x" "" smb bob f "get $x /dev/stdout"
done
$ZFS set aclscope=directory tank/f
run "aclscope tank/f" "" $ZFS get -H aclscope tank/f
for x in d3a/h d3b/h2; do
	run "acl /f/$x" "" getacl /f/$x
	run "after-local bob $x" "aclscope=directory" asuser bob "cat /f/$x"
	run "after-smb bob $x" "" smb bob f "get $x /dev/stdout"
	run "sd-smb bob $x" "" cacls bob f $x --numeric
done
$ZFS umount tank/f && $ZFS mount tank/f
for x in d3a/h d3b/h2; do
	run "remount-local bob $x" "after umount/mount" asuser bob "cat /f/$x"
	run "remount-smb bob $x" "" smb bob f "get $x /dev/stdout"
done

say
say "# end"
exit 0
