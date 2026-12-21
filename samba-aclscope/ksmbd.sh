#!/bin/sh
#
# ksmbd.sh OUT: run as root on Linux after probe.sh, with the same
# datasets, users and files.  Stop smbd, serve /s with ksmbd (the
# Linux kernel's SMB server) and repeat the comparisons that matter.
#
OUT=$1
PW=Pw-12345
P=$OUT/ksmbd.txt
: > $P
say() { echo "$*" >> $P; }
run() {
	id=$1; shift
	desc=$1; shift
	o=$("$@" 2>&1); rc=$?
	say "## $id rc=$rc  $desc"
	printf '%s\n' "$o" | sed 's/^/    /' >> $P
}
asuser() { u=$1; shift; su -s /bin/sh $u -c "$*"; }
smb() { u=$1; share=$2; shift 2; smbclient //127.0.0.1/$share -U "$u%$PW" -m SMB3 -c "$*"; }
cacls() { u=$1; share=$2; shift 2; smbcacls //127.0.0.1/$share -U "$u%$PW" "$@"; }
st() { stat -c '%Y %A %U' "$1"; }

pkill -x smbd; sleep 2
apt-get install -y -qq ksmbd-tools >/dev/null 2>&1 || { say "no ksmbd-tools"; exit 0; }
modprobe ksmbd || { say "no ksmbd module"; exit 0; }
uname -r >> $P
modinfo ksmbd 2>/dev/null | grep -E '^(version|filename)' >> $P
ksmbd.control -V >> $P 2>&1
mkdir -p /etc/ksmbd
cat > /etc/ksmbd/ksmbd.conf <<EOC
[global]
	workgroup = TEST
	server min protocol = SMB2_10
[kt]
	path = /var/tmp/kt
	read only = no
[kz]
	path = /s
	read only = no
[kx]
	path = /s
	read only = no
	acl xattr = yes
EOC
for u in alice bob carol; do ksmbd.adduser -a $u -p $PW >> $P 2>&1; done
mkdir -p /var/tmp/kt; echo ctl > /var/tmp/kt/c; chmod -R a+rwX /var/tmp/kt
ksmbd.mountd >> $P 2>&1 || { say "mountd failed"; exit 0; }
sleep 3

ksmbd.control -d all >> $P 2>&1
run "control-ksmbd alice kt" "a share off ZFS" smb alice kt "get c /dev/stdout"
run "control-ksmbd-smb2 alice kt" "" smbclient //127.0.0.1/kt -U "alice%$PW" -m SMB2 -c "get c /dev/stdout"
say "# ---- reading and listing"
for u in alice bob carol; do
	run "read-ksmbd $u d1/f" "" smb $u kz "get d1/f /dev/stdout"
done
run "read-ksmbd alice d1/k" "mode 0000" smb alice kz "get d1/k /dev/stdout"
run "write-ksmbd bob d1/f" "bob has rl" smb bob kz "put /etc/hosts d1/f"
run "sd-ksmbd alice d1/f" "no stored NT ACL: made from the mode" cacls alice kz d1/f --numeric
run "sd-ksmbd alice d1" "" cacls alice kz d1 --numeric

say "# ---- times where the mode refuses"
run "stat-before d1/p" "" st /s/d1/p
run "utimes-ksmbd alice d1/p" "" smb alice kz "utimes d1/p -1 -1 03:04:05-06:07:08 -1"
run "stat-after d1/p" "" st /s/d1/p

say "# ---- (3) a Windows ACL change on a file, kz (no acl xattr)"
run "stat-before d1/f" "" st /s/d1/f
run "setacl-ksmbd alice kz d1/f" "drop bob's read" cacls alice kz d1/f --set \
    'ACL:S-1-1-0:ALLOWED/0x0/0x00120080'
run "stat-after d1/f" "the SD turned into a mode?" st /s/d1/f
run "acl d1/f" "" nfs4_getfacl /s/d1/f
run "read-local alice d1/f" "" asuser alice "cat /s/d1/f"
run "read-local bob d1/f" "" asuser bob "cat /s/d1/f"
chmod 0644 /s/d1/f

say "# ---- (1) kx: ksmbd judges by its own stored NT ACL"
run "setacl-ksmbd alice kx d1/f deny bob" "" cacls alice kx d1/f --set \
    'ACL:S-1-22-1-2001:ALLOWED/0x0/FULL,ACL:S-1-22-1-2003:ALLOWED/0x0/FULL'
run "xattrs d1/f" "" getfattr -d -m - /s/d1/f
run "stat d1/f" "" st /s/d1/f
chmod 0644 /s/d1/f
run "read-local bob d1/f" "the directory gives bob r" asuser bob "cat /s/d1/f"
run "read-ksmbd bob kx d1/f" "" smb bob kx "get d1/f /dev/stdout"
run "read-local carol d1/f" "the directory gives carol l only" asuser carol "cat /s/d1/f"
run "read-ksmbd carol kx d1/f" "" smb carol kx "get d1/f /dev/stdout"
run "sd-ksmbd bob kx d1/f" "" cacls alice kx d1/f --numeric

say "# mountd log"
journalctl --no-pager -o cat 2>/dev/null | grep -i ksmbd | grep -v 'ksmbd: ' | tail -40 | sed "s/^/    /" >> $P
say "# kernel log"
dmesg | grep -i ksmbd | tail -60 | sed "s/^/    /" >> $P
say "# end"
ksmbd.control -s >/dev/null 2>&1
exit 0
