"""Adds system.nfs4_acl_stored_xdr on top of openzfs#16967, for stored.py."""
import re
def sub(f, *p):
    s = open(f).read()
    for a, b in p:
        assert s.count(a) == 1, (f, a, s.count(a))
        s = s.replace(a, b)
    open(f, 'w').write(s)
sub('include/os/linux/spl/sys/acl.h',
    ('#define	ACL_IS_DIR					0x20000\n',
     '#define	ACL_IS_DIR					0x20000\n#define	ACL_LIMITED					0x40000\n#define	VSA_ACE_STORED					0x0100\n'))
f = 'module/os/linux/zfs/zfs_acl.c'
s = open(f).read()
i = s.index('\nzfs_getacl_impl('); j = s.index('\n}\n', i); g = s[i:j]
a = 'error = zfs_acl_node_read(zp, B_FALSE, &aclp, B_FALSE);'
assert g.count(a) == 1
g = g.replace(a, 'if (vsecp->vsa_mask & VSA_ACE_STORED)\n\t\t\terror = zfs_acl_node_read_stored(zp, &aclp);\n\t\telse\n\t\t\t' + a)
a = '\t\tvsecp->vsa_aclflags = 0;\n'
assert g.count(a) == 1
g = g.replace(a, a + '\t\tif ((vsecp->vsa_mask & VSA_ACE_STORED) &&\n\t\t    (zp->z_pflags & ZFS_ACL_LIMITED))\n\t\t\tvsecp->vsa_aclflags |= ACL_LIMITED;\n')
k = g.rindex('\treturn (0);')
g = g[:k] + '\tif (vsecp->vsa_mask & VSA_ACE_STORED)\n\t\tzfs_acl_free(aclp);\n' + g[k:]
s = s[:i] + g + s[j:]
i = s.index('\nzfs_vsec_2_aclp('); j = s.index('\n}\n', i); g = s[i:j]
k = g.rindex('\t*zaclp = aclp;')
g = g[:k] + '\tif ((vsecp->vsa_mask & VSA_ACE_STORED) &&\n\t    (vsecp->vsa_aclflags & ACL_LIMITED))\n\t\taclp->z_hints |= ZFS_ACL_LIMITED;\n\n' + g[k:]
s = s[:i] + g + s[j:]
i = s.index('\nzfs_setacl_impl('); j = s.index('\n}\n', i); g = s[i:j]
a = '\tzp->z_acl_cached = aclp;\n'
assert g.count(a) == 1
g = g.replace(a, '\tif (zp->z_pflags & ZFS_ACL_LIMITED)\n\t\tzfs_acl_free(aclp);\n\telse\n\t' + a)
s = s[:i] + g + s[j:]
open(f, 'w').write(s)
f = 'module/os/linux/zfs/zpl_xattr.c'
s = open(f).read()
i = s.index('static int\n__zpl_xattr_nfs41acl_get('); j = s.index('ZPL_XATTR_SET_WRAPPER(zpl_xattr_nfs41acl_set);\n') + len('ZPL_XATTR_SET_WRAPPER(zpl_xattr_nfs41acl_set);\n')
c = s[i:j].replace('nfs41acl_get', 'nfs41stored_get').replace('nfs41acl_set', 'nfs41stored_set').replace('nfs4acl_get_out', 'stored_get_out')
n = c.count('VSA_ACE_ACLFLAGS')
assert n == 2 and c.count('vsa_mask = VSA_ACECNT;') == 1
c = c.replace('VSA_ACE_ACLFLAGS', 'VSA_ACE_ACLFLAGS | VSA_ACE_STORED').replace('vsa_mask = VSA_ACECNT;', 'vsa_mask = VSA_ACECNT | VSA_ACE_STORED;')
h = 'xattr_handler_t zpl_xattr_nfs41acl_handler =\n'
s = s[:j] + '\n#define	NFS41STORED_XATTR	"system.nfs4_acl_stored_xdr"\n' + c + '''
static xattr_handler_t zpl_xattr_nfs41stored_handler =
{
	.name	= NFS41STORED_XATTR,
	.get	= zpl_xattr_nfs41stored_get,
	.set	= zpl_xattr_nfs41stored_set,
};
''' + s[j:]
a = '\t&zpl_xattr_nfs41acl_handler,\n'
assert s.count(a) == 1
s = s.replace(a, a + '\t&zpl_xattr_nfs41stored_handler,\n')
open(f, 'w').write(s)
