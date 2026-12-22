# p16967.py DIR: openzfs/zfs#16967 splits zfs_setacl(), so the hunk with the
# call of zfs_acl_undo_sort() has another place there.
import glob, os, sys
d = sys.argv[1]
rej = [os.path.join(r, f) for r, _, fs in os.walk(d) for f in fs if f.endswith('.rej')]
p = d + '/module/os/linux/zfs/zfs_acl.c'
if rej:
    t = open(rej[0]).read()
    if rej != [p + '.rej'] or t.count('\n@@ ') + t.startswith('@@ ') != 1 or 'zfs_acl_undo_sort(zp, aclp)' not in t:
        sys.exit('other hunks failed: %s\n%s' % (rej, t))
    os.unlink(rej[0])
    s = open(p).read()
    i = s.index('\nzfs_setacl_impl(znode_t *zp')
    j = s.index('\ntop:\n', i)
    assert s.index('\n}\n', i) > j
    s = s[:j] + '\n	if (zfsvfs->z_acl_mode == ZFS_ACL_FULL)\n		zfs_acl_undo_sort(zp, aclp);' + s[j:]
    open(p, 'w').write(s)
