# Linux as it is: ext4, locally and behind nfsd.  What chmod leaves of a DENY.
set -e
apt-get -qq install -y nfs-kernel-server nfs4-acl-tools acl > /dev/null 2>&1
uname -r
# Real accounts: mountd looks up the groups itself (manage-gids).
for g in 2201 2202 2300; do groupadd -g $g g$g; done
mk() { useradd -M -u $1 -g 2300 ${2:+-G $2} u$1; }
mk 2101; mk 2102; mk 2103 g2201; mk 2104 g2202; mk 2105; mk 2106 g2201,g2202; mk 2107 g2201
truncate -s 256M /root/i; mkfs.ext4 -q /root/i; mkdir -p /exp /nfs
mount -o loop /root/i /exp; chmod 755 /exp
echo '/exp *(rw,no_root_squash,insecure,fsid=0)' > /etc/exports
systemctl restart nfs-kernel-server; exportfs -ra
mount -t nfs4 -o noac,vers=4.2 localhost:/ /nfs
ps ax | grep [m]ountd; grep -s manage /etc/nfs.conf /etc/nfs.conf.d/* || true
cat > /root/a.py <<'PY'
import os,sys
f,u=sys.argv[1],int(sys.argv[2])
import pwd
n=pwd.getpwuid(u).pw_name
os.initgroups(n,2300); os.setresgid(2300,2300,2300); os.setresuid(u,u,u)
r=''
for c,fl in (('r',os.O_RDONLY),('w',os.O_WRONLY)):
    try: os.close(os.open(f,fl)); r+=c
    except PermissionError: r+='-'
print(r)
PY
o() { python3 /root/a.py $1 $2; }
row() { for d in /exp /nfs; do printf '%-10s %s  2101 owner %s  2102 denied %s  2103 member %s  2104 in 2202 %s  2105 other %s  2106 both %s  2107 member %s\n' "$1" $d $(for u in 2101 2102 2103 2104 2105 2106 2107; do o $d/$2 $u; done); done; }
one() {
	echo "=== DENY $1"
	touch /nfs/$2; chown 2101:2201 /nfs/$2; chmod 666 /nfs/$2
	nfs4_setfacl -a "$1" /nfs/$2
	echo '-- stored'; getfacl -cnp /exp/$2; echo '-- over NFS'; nfs4_getfacl /nfs/$2
	row before $2
	for m in 640 644 664 666 604 606 600 666; do chmod $m /nfs/$2; row $(stat -c %a /nfs/$2) $2; done
	echo '-- stored'; getfacl -cnp /exp/$2; echo '-- over NFS'; nfs4_getfacl /nfs/$2
}
one 'D::2102:rwx' f1
one 'D::2107:rwx' f2
one 'D:g:2202:rwx' f3
