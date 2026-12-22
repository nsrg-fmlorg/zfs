import sys
p = sys.argv[1]
s = open(p).read()
a = """			zfs_copy_fuid_2_ace(ZTOZSB(zp), aclp, cr,
			    vsecp->vsa_aclentp, !(mask & VSA_ACE_ALLTYPES));
"""
b = "\t\t\t{\n" + a + """			print_hex_dump(KERN_INFO, "tnv get: ", DUMP_PREFIX_OFFSET,
			    16, 4, vsecp->vsa_aclentp, aclsz + 32, false);
			printk(KERN_INFO "tnv get: aclsz %zu count %d\\n", aclsz, count);
			}
"""
assert s.count(a) == 1
s = s.replace(a, b)
a = """	aclnode = zfs_acl_node_alloc(aclcnt * sizeof (zfs_object_ace_t));
"""
b = a + """	print_hex_dump(KERN_INFO, "tnv set: ", DUMP_PREFIX_OFFSET, 16, 4,
	    vsecp->vsa_aclentp, vsecp->vsa_aclentsz + 32, false);
	printk(KERN_INFO "tnv set: aclentsz %zu count %d\\n",
	    (size_t)vsecp->vsa_aclentsz, aclcnt);
"""
assert s.count(a) == 1
s = s.replace(a, b)
open(p, "w").write(s)
