# ed.py TREE ORDER.C [move|order|all]: vfs_zfsacl puts the DENY ACEs back
import sys
t,o,w=sys.argv[1:4]
p=t+'/source3/modules/vfs_zfsacl.c'; s=open(p).read()
def r(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a); s=s.replace(a,b)
H='/* call-back function processing the NT acl -> ZFS acl using NFSv4 conv. */\n'
if w in('move','all'):
    i=s.index('static int fget_zfsacl('); j=s.index('\n}\n\n',i)+4; f=s[i:j]; s=s[:i]+s[j:]; assert f.count('	return naces;\n}\n')==1; r(H,f+H)
if w in('order','all'):
    r(H,open(o).read()+'\n'+H)
    r('''	*outbuf = acebuf;
	return naces;
''','''	*outbuf = acebuf;
	return rv;
''')
    r('	bool zfsacl_block_special;\n','	bool zfsacl_block_special;\n	bool zfsacl_restore_order;\n')
    r('				"zfsacl", "block_special", true);\n','				"zfsacl", "block_special", true);\n\n	config->zfsacl_restore_order = lp_parm_bool(SNUM(handle->conn),\n				"zfsacl", "restore_order", false);\n')
    r('''	SMB_ASSERT(i == naces);

''','''	SMB_ASSERT(i == naces);

	if (config->zfsacl_restore_order) {
		struct zfsacl_order order;
		ace_t *cur = NULL;
		ace_t *ordered = NULL;
		int ncur;
		int n;

		ncur = fget_zfsacl(mem_ctx, fsp, &cur);
		if (ncur == -1) {
			return false;
		}
		order = (struct zfsacl_order) {
			.uid = fsp->fsp_name->st.st_ex_uid,
			.gid = fsp->fsp_name->st.st_ex_gid,
			.simple = config->nfs4_params.mode == e_simple,
		};
		n = zfsacl_restore_order(
			&order, mem_ctx, cur, ncur, acebuf, naces, &ordered);
		if (n == -1) {
			return false;
		}
		if (n > 0) {
			acebuf = ordered;
			naces = n;
		}
	}

''')
    m=t+'/docs-xml/manpages/vfs_zfsacl.8.xml'; x=open(m).read()
    a='''		<varlistentry>
		<term>zfsacl:map_dacl_protected = [yes|no]</term>
'''
    assert x.count(a)==1
    open(m,'w').write(x.replace(a,'''		<varlistentry>
		<term>zfsacl:restore_order = [yes|no]</term>
		<listitem>
		<para>Clients put the entries that deny access first when they
		write an ACL back, but ZFS also uses ACLs with another order.
		For the mode 0604 it lets the owner in before it denies access
		to the group, and once a client has written the ACL back, the
		owner is locked out as a member of the group.</para>
		<para>If enabled, entries that deny access and are in the
		current ACL of the file are put back to their place in it, so
		that a change to one entry does not change the access of other
		users. An entry that denies access and that the client adds
		comes first, but entries that a file inherits still come after
		the others if they do so in the current ACL. If they do not, as
		after a chmod, an entry that allows access and that the client
		adds comes after all that deny it. If the current
		ACL already has an entry that denies the same access to the
		same user or group, it cannot be told from one that the client
		adds, and stays in its place.</para>
		<itemizedlist>
		<listitem><para><command>yes</command></para></listitem>
		<listitem><para><command>no (default)</command></para></listitem>
		</itemizedlist>
		</listitem>
		</varlistentry>

'''+a))
open(p,'w').write(s)
