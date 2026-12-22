# ef122cff60fe with the whole mask of an inherited DENY kept at creation,
# not only the permissions that have no mode bit.
p='module/os/freebsd/zfs/zfs_acl.c'; s=open(p).read()
a='access_mask & ~OGE_CLEAR'
assert s.count(a)==2, s.count(a)
open(p,'w').write(s.replace(a,'access_mask'))
