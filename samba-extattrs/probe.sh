#!/bin/sh
#
# probe.sh HERE: run as root in a FreeBSD VM with the base system's ZFS.
#
# (1) For every Windows file right, an ACE carrying that one bit is
#     written over SMB with smbcacls, then read back three ways: ZFS's
#     NFSv4 ACL through getfacl, the on-disk ACE through zdb, and the
#     SD Windows sees through smbcacls.
# (2) bob is given full control with one right denied ahead of it, and
#     tries to read and write an EA and an alternate data stream over
#     SMB, and an extattr locally.
#
HERE=$1
OUT=/var/tmp/out
mkdir -p $OUT
P=$OUT/probe.txt
: > $P
PW=Pw-12345
export ASSUME_ALWAYS_YES=YES
say() { echo "$*" >> $P; }
run() {
	id=$1; shift
	o=$("$@" 2>&1); rc=$?
	say "## $id rc=$rc"
	printf '%s\n' "$o" | sed 's/^/    /' >> $P
}
smb() { u=$1; shift; smbclient //127.0.0.1/z -U "$u%$PW" -m SMB3 -c "$*"; }
cacls() { u=$1; shift; smbcacls //127.0.0.1/z -U "$u%$PW" "$@"; }

sp=$(pkg search -q '^samba4[0-9]*-' | sort -V | tail -1)
pkg install -y $sp >/dev/null || exit 1
{ freebsd-version -k; echo "$sp"; zfs version; smbd -V; } | tee -a $P

# smbprotocol from packages, in the flavour Samba's python is
pv=$(ls /usr/local/bin/python3.* | grep -v config | sed 's,.*python3\.,,' | sort -n | tail -1)
pkg install -y py3$pv-smbprotocol >> $P 2>&1
PY=/usr/local/bin/python3.$pv
$PY -c 'import smbprotocol; print("smbprotocol", smbprotocol.__version__)' >> $P 2>&1
pw groupadd alice -g 2001; pw useradd alice -u 2001 -g alice -m -s /bin/sh
pw groupadd bob -g 2002; pw useradd bob -u 2002 -g bob -m -s /bin/sh

truncate -s 512m /var/tmp/pool.img
zpool create tank /var/tmp/pool.img
zfs create -o acltype=nfsv4 -o aclinherit=passthrough -o aclmode=passthrough \
    -o xattr=sa -o mountpoint=/s tank/s
zfs get -H acltype,aclinherit,aclmode,xattr tank/s >> $P
chmod 0777 /s
mkdir -p $OUT/smblog
CONF=/usr/local/etc/smb4.conf
cat > $CONF <<EOC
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
	ea support = yes
	vfs objects = zfsacl streams_xattr
	zfsacl:acesort = dontcare
EOC
for u in alice bob; do
	printf '%s\n%s\n' $PW $PW | smbpasswd -c $CONF -a -s $u >> $P 2>&1
done
smbd -D -s $CONF
sleep 3
pgrep -lx smbd | head -1 >> $P
say "# smb.conf"; sed 's/^/    /' $CONF >> $P

ALICE=S-1-22-1-2001
BOB=S-1-22-1-2002

say
say "# ==== (1) one bit at a time"
for b in 0x00000001 0x00000002 0x00000004 0x00000008 0x00000010 \
    0x00000020 0x00000040 0x00000080 0x00000100 \
    0x00010000 0x00020000 0x00040000 0x00080000 0x00100000 \
    0x00200000 0x00400000 0x00800000 0x01000000; do
	for t in ALLOWED DENIED; do
		f=b$b-$t
		echo x > /s/$f; chown alice /s/$f
		run "set $f" cacls alice $f --set \
		    "ACL:$ALICE:ALLOWED/0x0/FULL,ACL:$BOB:$t/0x0/$b"
		run "getfacl $f" getfacl -n /s/$f
		run "smbcacls $f" cacls alice $f --numeric
	done
done

say
say "# ==== (2) EA and ADS with one right denied"
# Each file gets an EA and a stream written by alice first, then the
# ACL: alice full, bob DENY <bit> then bob ALLOW full.
for d in none 0x00000008 0x00000010 0x00000001 0x00000002 0x00000004 \
    0x00000080 0x00000100; do
	f=e$d
	echo data > /s/$f; chown alice /s/$f
	cacls alice $f --set "ACL:$ALICE:ALLOWED/0x0/FULL,ACL:$BOB:ALLOWED/0x0/FULL" >/dev/null 2>&1
	run "seed-ea $f" smb alice "setea $f e1 v1"
	run "seed-ads $f" smb alice "put /etc/hosts $f:ads1"
	if [ $d = none ]; then
		acl="ACL:$ALICE:ALLOWED/0x0/FULL,ACL:$BOB:ALLOWED/0x0/FULL"
	else
		acl="ACL:$BOB:DENIED/0x0/$d,ACL:$ALICE:ALLOWED/0x0/FULL,ACL:$BOB:ALLOWED/0x0/FULL"
	fi
	run "set $f" cacls alice $f --set "$acl"
	run "getfacl $f" getfacl -n /s/$f
	run "smbcacls $f" cacls bob $f --numeric
	say "# -- bob, deny $d"
	run "bob geteas $f" smb bob "geteas $f"
	run "bob setea $f" smb bob "setea $f e2 v2"
	run "bob allinfo $f" smb bob "allinfo $f"
	run "bob get-ads $f" smb bob "get $f:ads1 /dev/stdout"
	run "bob put-ads $f" smb bob "put /etc/hosts $f:ads2"
	# exact masks: READ_DATA or WRITE_DATA, with SYNCHRONIZE as
	# Windows sends it, and nothing else
	run "bob read-ads 0x100001 $f" $PY $HERE/open_rw.py bob $PW z "$f:ads1" 0x100001 r
	run "bob write-ads 0x100002 $f" $PY $HERE/open_rw.py bob $PW z "$f:ads1" 0x100002 w
	run "bob read-data 0x100001 $f" $PY $HERE/open_rw.py bob $PW z "$f" 0x100001 r
	run "bob write-data 0x100002 $f" $PY $HERE/open_rw.py bob $PW z "$f" 0x100002 w
	run "bob read-ads 0x8 $f" $PY $HERE/open_rw.py bob $PW z "$f:ads1" 0x100008 r
	run "bob write-ads 0x10 $f" $PY $HERE/open_rw.py bob $PW z "$f:ads1" 0x100010 w
	run "local bob lsextattr $f" su -m bob -c "lsextattr user /s/$f"
	run "local bob getextattr $f" su -m bob -c "getextattr -q user DosStream.ads1:\\\$DATA /s/$f | head -c 40"
	run "local bob setextattr $f" su -m bob -c "setextattr user zz 1 /s/$f"
	run "after lsextattr $f" lsextattr user /s/$f
	run "after ea values $f" sh -c "for a in e1 e2; do getextattr -q user \$a /s/$f; done"
done
# What smbd asked the ACL for: the access masks in its open path.
grep -h -o -E 'fname=e[^ ]* dos_attrs=0x[0-9a-f]* access_mask=0x[0-9a-f]*' \
    $OUT/smblog/log.* | sort | uniq -c > $OUT/smblog-summary.txt
say
say "# end"
cat $P
