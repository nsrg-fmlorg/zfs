#!/usr/bin/env python3
# mut.py NAME: take one guard out of the tree; mut.py: list "name test"
import re, sys
W = 'module/zfs/zfs_worm.c'; D = 'module/zfs/dsl_worm.c'
L = 'module/zfs/dsl_worm_log.c'
def fn(name, stmt):
    def f(s):
        n, c = re.subn(r'(^%s\([^{;]*?\)\n\{\n)' % name,
            lambda m: m.group(1) + '\t' + stmt + '\n', s, flags=re.M)
        assert c == 1, name
        return n
    return f
def sub(a, b):
    def f(s):
        assert s.count(a) == 1, a
        return s.replace(a, b)
    return f
r0 = 'if (B_TRUE) return (0);'
M = {
 'open': (W, fn('zfs_worm_check_open', r0), 'worm_open'),
 'remove': (W, fn('zfs_worm_check_expired', r0), 'worm_modify'),
 'rename': (W, fn('zfs_worm_check_rename_source', r0), 'worm_rename'),
 'held': (W, fn('zfs_worm_held', 'if (B_TRUE) return (B_FALSE);'), 'worm_hold'),
 'props': (W, fn('zfs_worm_prop_allowed', 'if (B_TRUE) return (B_TRUE);'), 'worm_props'),
 'destroy': (D, fn('dsl_worm_destroy_check', r0), 'worm_dataset'),
 'rollback': (D, fn('dsl_worm_rollback_check', r0), 'worm_dataset'),
 'checkpoint': (D, fn('dsl_worm_checkpoint_rewind_check', r0), 'worm_checkpoint'),
 'recvwrite': (D, fn('dsl_worm_recv_write_check', r0), 'worm_recv'),
 'recvverify': (D, fn('dsl_worm_recv_verify', r0), 'worm_event'),
 'recvend': (D, fn('dsl_worm_recv_end_check', r0), 'worm_recv'),
 'replace': (D, fn('dsl_worm_replace_check', r0), 'worm_recv'),
 'appended': (D, fn('dsl_worm_recv_verify_appended', r0), 'worm_append'),
 'changed': (D, fn('dsl_worm_changed', 'if (B_TRUE) return (B_FALSE);'), 'worm_append'),
 'least': (D, fn('dsl_worm_recv_least', '*least = 0; if (B_TRUE) return (0);'), 'worm_event'),
 'lock': (D, fn('dsl_worm_lock_destroy_check', r0), 'worm_lock'),
 'logfull': (L, fn('dsl_worm_log_check', r0), 'worm_log'),
 'cloneclock': (D, fn('dsl_worm_clone_sync', 'if (B_TRUE) return;'), 'worm_clock'),
 'recvclock': (D, sub('	dsl_worm_delta_raise(ds->ds_dir, delta, tx);\n\n	if (dsl_worm_ds_state_get(newds', '	(void) delta;\n\n	if (dsl_worm_ds_state_get(newds'), 'worm_send'),
 'exportclock': (D, sub('spa_worm_clock_sync(spa, force, tx);', '(void) force; spa_worm_clock_sync(spa, B_FALSE, tx);'), 'worm_clock'),
 'mmap': ('module/os/linux/zfs/zpl_file.c', lambda s: sub('	mapping_allow_writable(mapping);\n', '')(sub('err = mapping_deny_writable(mapping);', 'err = 0;')(s)), 'worm_open'),
 'setattr': ('module/os/linux/zfs/zfs_vnops_os.c', sub('	if (zfs_worm_frozen(zp)) {\n		err = zfs_worm_refuse(', '	if (B_FALSE) {\n		err = zfs_worm_refuse('), 'worm_modify'),
 'linktime': ('module/os/linux/zfs/zpl_inode.c', sub('	if (!zfs_worm_frozen(ITOZ(ip)))\n', ''), 'worm_modify'),
 'write': ('module/zfs/zfs_vnops.c', sub('	if (zfs_worm_frozen(zp) &&\n	    !(zfs_worm_append_only', '	if (B_FALSE &&\n	    !(zfs_worm_append_only'), 'worm_open'),
}
if len(sys.argv) < 2:
    for k, v in M.items(): print(k, v[2])
else:
    p, f, t = M[sys.argv[1]]
    s = open(p).read(); n = f(s); assert n != s
    open(p, 'w').write(n)
