#!/bin/sh
# each commit builds; the unit test; -Wextra on the touched file, base against tip
set -u
BASE=d90569e95e19be34c7e4b8b7d18b7cd0025ac330 S=/var/tmp/s out=/var/tmp/out W=/var/tmp/w; mkdir -p $out
export ASSUME_ALWAYS_YES=yes PATH=$PATH:/usr/local/bin:/usr/local/sbin PYTHONHASHSEED=1 WAF_MAKE=1 CPPFLAGS=-I/usr/local/include LDFLAGS=-L/usr/local/lib
pkg install -y git-lite python3 perl5 p5-Parse-Yapp p5-JSON bison flex pkgconf popt gnutls libtasn1 readline libsunacl gmake libxml2 cmocka libarchive > $out/pkg.log 2>&1 || exit 1
mkdir -p $W/samba && cd $W/samba && git init -q . && git remote add origin https://github.com/samba-team/samba.git && git fetch -q --depth 1 origin $BASE && git checkout -q --detach FETCH_HEAD || exit 1
git config user.name ci; git config user.email ci@localhost
rc=0
waf="python3 buildtools/bin/waf"
conf() { $waf configure --enable-debug $1 --without-ad-dc --without-ldb-lmdb --disable-python --without-pam --without-ads --without-ldap --without-winbind --without-json --without-systemd --disable-cups --disable-avahi --without-quotas --without-gettext --with-shared-modules=vfs_zfsacl --with-modulesdir=$W/samba/bin/modules --bundled-libraries='ALL,!cmocka,!popt' > $out/conf$1.log 2>&1; }
conf --enable-selftest || { tail -20 $out/conf--enable-selftest.log; exit 1; }
warn() {
	rm -f bin/default/source3/modules/vfs_zfsacl.*.o
	$waf build -v --targets=vfs_zfsacl > $out/v-$1.log 2>&1
	grep -a -m1 "runner .*vfs_zfsacl[.]c'" $out/v-$1.log > $out/cmd-$1.txt
	python3 - $out/cmd-$1.txt > $out/cc.sh <<'P'
import re,sys,shlex
l=re.sub(r'\x1b\[[0-9;]*m','',open(sys.argv[1]).read())
m=re.search(r"runner (\[.*\])",l)
c=eval(m.group(1)) if m else shlex.split(l[l.index('/usr/bin/'):])
c=[x for x in c if x!='-Werror']
print('cd bin/default && '+shlex.join(c)+' -Wextra -Wshadow -Wconversion -Wsign-compare -Wunused')
P
	[ -s $out/cmd-$1.txt ] || { echo no compile command; rc=1; }
	sh $out/cc.sh > $out/w-$1.log 2>&1; echo "extra warnings run $1 rc $?"
	grep -E 'vfs_zfsacl.c:[0-9]+:[0-9]+: warning' $out/w-$1.log | sed -E 's/:[0-9]+:[0-9]+:/:/' | sort | uniq -c > $out/w-$1.txt; wc -l $out/w-$1.txt
}
$waf build --targets=vfs_zfsacl -j$(sysctl -n hw.ncpu) > $out/b0.log 2>&1 || { tail -20 $out/b0.log; exit 1; }
warn base
for i in 1 2 3 4 5; do
	git am -q $S/000$i-*.patch || exit 1
	t=vfs_zfsacl,test_nfs4_acls
	$waf build --targets=$t -j$(sysctl -n hw.ncpu) > $out/b$i.log 2>&1; r=$?; echo "commit $i build rc $r"; [ $r = 0 ] || { rc=1; tail -20 $out/b$i.log; }
	grep -E -A6 '(vfs_zfsacl|nfs4_acls).*warning' $out/b$i.log
done
warn tip
mkdir -p $W/u; printf "[global]\nprivate dir = $W/u\nlock directory = $W/u\nstate directory = $W/u\ncache directory = $W/u\n" > $out/smb.conf
bin/test_nfs4_acls $out/smb.conf > $out/unit.txt 2>&1; r=$?; echo "unit test rc $r"; cat $out/unit.txt; [ $r = 0 ] || rc=1
diff $out/w-base.txt $out/w-tip.txt
git log --format='%h %an %s' -5
exit $rc
