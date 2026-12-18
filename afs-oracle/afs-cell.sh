#!/bin/sh
#
# Run as root inside a Debian 13 VM.  Builds a one-machine OpenAFS cell
# test.afs (MIT KDC, ptserver, vlserver, fileserver on /vicepa) and the
# cache manager from Debian's packages, makes the users probe.py uses,
# and runs probe.py against /afs/test.afs/oracle.
#
set -ex
CELL=test.afs
REALM=TEST.AFS
KT=/var/tmp/kt
OUT=${OUT:-/var/tmp/out}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p $KT $OUT

export DEBIAN_FRONTEND=noninteractive
echo "openafs-client openafs-client/thiscell string $CELL" | debconf-set-selections
echo "openafs-client openafs-client/cachesize string 100000" | debconf-set-selections
echo "krb5-config krb5-config/default_realm string $REALM" | debconf-set-selections
apt-get update -qq
apt-get install -y -qq linux-headers-$(uname -r) openafs-modules-dkms \
    openafs-client openafs-krb5 openafs-fileserver openafs-dbserver \
    krb5-kdc krb5-admin-server krb5-user python3 sudo >/dev/null
dpkg -l 'openafs-*' | grep ^ii | tee $OUT/versions.txt
uname -a | tee -a $OUT/versions.txt

IP=$(hostname -I | awk '{print $1}')
echo "$IP afs1.$CELL afs1" >> /etc/hosts

cat > /etc/krb5.conf <<EOF
[libdefaults]
	default_realm = $REALM
	dns_lookup_kdc = false
	dns_lookup_realm = false
[realms]
	$REALM = {
		kdc = 127.0.0.1
	}
[domain_realm]
	$CELL = $REALM
EOF
set +x; kdb5_util create -s -r $REALM -P "$(head -c 24 /dev/urandom | base64)" >/dev/null; set -x
systemctl restart krb5-kdc
groupadd -g 3000 grp
for u in admin alice bob carol; do
	case $u in admin) id=2000;; alice) id=2001;; bob) id=2002;; carol) id=2003;; esac
	useradd -m -u $id -g 3000 $u 2>/dev/null || useradd -m -u $id $u
	kadmin.local -q "addprinc -randkey $u" >/dev/null
	kadmin.local -q "ktadd -k $KT/$u.keytab $u" >/dev/null
	chown $u $KT/$u.keytab; chmod 400 $KT/$u.keytab
done
# Only bob is a member of grp in AFS; the unix group is just a gid.
chmod 1777 $KT
kadmin.local -q "addprinc -randkey afs/$CELL" >/dev/null

S=/etc/openafs/server
mkdir -p $S
echo $CELL > $S/ThisCell
printf '>%s\n%s #afs1.%s\n' $CELL $IP $CELL > $S/CellServDB
cp $S/ThisCell $S/CellServDB /etc/openafs/
kadmin.local -q "ktadd -k $S/rxkad.keytab afs/$CELL" >/dev/null
echo admin > $S/UserList
akeyconvert -all

mkdir -p /vicepa
touch /vicepa/AlwaysAttach
systemctl restart openafs-fileserver
sleep 3
bos create localhost ptserver simple /usr/lib/openafs/ptserver -localauth
bos create localhost vlserver simple /usr/lib/openafs/vlserver -localauth
set +x
i=0
until udebug localhost 7002 | grep -q 'Recovery state 1f' &&
    udebug localhost 7003 | grep -q 'Recovery state 1f'; do
	i=$((i + 1)); [ $i -lt 90 ] || exit 1; sleep 2
done
set -x
bos create localhost fs fs -cmd /usr/lib/openafs/fileserver \
    -cmd /usr/lib/openafs/volserver -cmd /usr/lib/openafs/salvager -localauth
i=0
until vos listaddrs -localauth 2>/dev/null | grep -q .; do
	i=$((i + 1)); [ $i -lt 90 ] || exit 1; sleep 2
done
# volserver answers some seconds after the fileserver registers
i=0
until vos listpart localhost -localauth 2>/dev/null | grep -q /vicepa; do
	i=$((i + 1)); [ $i -lt 90 ] || { bos status localhost -long -localauth; exit 1; }
	sleep 2
done
pts createuser admin -id 2000 -localauth
pts adduser admin system:administrators -localauth
pts createuser alice -id 2001 -localauth
pts createuser bob -id 2002 -localauth
pts createuser carol -id 2003 -localauth
pts creategroup grp -owner system:administrators -localauth
pts adduser bob grp -localauth
pts membership grp -localauth
vos create localhost a root.afs -localauth
vos create localhost a root.cell -localauth
vos create localhost a oracle -maxquota 0 -localauth

systemctl restart openafs-client
sleep 3
ls -ld /afs/$CELL  # root.cell is admins-only until its ACL is set below
PAG=$(command -v pagsh.openafs || command -v pagsh)
sudo -u admin env KRB5CCNAME=FILE:$KT/cc.admin $PAG -c "
	set -e
	kinit -k -t $KT/admin.keytab admin@$REALM; aklog -c $CELL -k $REALM
	tokens
	fs setacl /afs/.$CELL system:anyuser l
	fs mkmount /afs/.$CELL/oracle oracle
	fs setacl /afs/.$CELL/oracle system:anyuser l system:administrators all alice all
	fs listacl /afs/.$CELL/oracle
	ls -ld /afs/.$CELL/oracle"
vos release root.cell -localauth 2>/dev/null || true

python3 $HERE/probe.py drive --backend afs --root /afs/.$CELL/oracle \
    --kt $KT --out $OUT/afs.json
tail -n 100 /var/log/openafs/FileLog > $OUT/FileLog.tail 2>/dev/null || true
