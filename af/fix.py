p='fs/namei.c'
s=open(p).read()
o='''	/* Do we have ACL's? */
	if (IS_POSIXACL(inode) && (mode & S_IRWXG)) {
'''
n='''	/*
	 * Do we have ACL's?
	 *
	 * The group bits are the mask of the ACL.  If they are all clear,
	 * nobody it names has any access, but only the ACL can tell who that
	 * is, and keep them from what others are allowed.
	 */
	if (IS_POSIXACL(inode) && (mode & (S_IRWXG | S_IRWXO))) {
'''
assert s.count(o)==1
open(p,'w').write(s.replace(o,n))
