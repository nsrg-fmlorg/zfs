import sys
p=sys.argv[1]; s=open(p).read()
def sub(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a); s=s.replace(a,b)
sub("""/* call-back function processing the NT acl -> ZFS acl using NFSv4 conv. */
""","""static int fget_zfsacl(TALLOC_CTX *mem_ctx,
		       struct files_struct *fsp,
		       ace_t **outbuf);

/*
 * For a mode that gives others more than the group, like 0604, ZFS makes an
 * ACL with a DENY ACE for group@, and an ALLOW ACE for owner@ before it, as
 * the owner is usually a member of the group. Clients put all DENY ACEs
 * first when they write an ACL back, and then the DENY ACE for group@ keeps
 * the owner out as well.
 *
 * Give the owner back what the current ACL allows before it gets to that
 * DENY ACE. All other DENY ACEs still come first. acebuf must have room for
 * one more ACE. Returns the number of ACEs.
 */
static int zfsacl_owner_before_group(struct files_struct *fsp,
				     ace_t *acebuf,
				     int naces)
{
	const uint32_t special = ACE_OWNER|ACE_GROUP|ACE_EVERYONE;
	ace_t *cur = NULL;
	ace_t group_deny;
	uint32_t allowed = 0;
	uint32_t keep = 0;
	int i, ncur, last, group = -1;

	/* The DENY ACE for group@ among the DENY ACEs at the start */
	for (last = 0; last < naces; last++) {
		if (acebuf[last].a_type != ACE_ACCESS_DENIED_ACE_TYPE) {
			break;
		}
		if ((acebuf[last].a_flags & special) == ACE_GROUP &&
		    !(acebuf[last].a_flags & ACE_INHERIT_ONLY_ACE)) {
			if (group != -1) {
				return naces;
			}
			group = last;
		}
	}
	if (group == -1) {
		return naces;
	}
	group_deny = acebuf[group];

	/* What the client still wants the owner to have */
	for (i = last; i < naces; i++) {
		if (acebuf[i].a_type == ACE_ACCESS_ALLOWED_ACE_TYPE &&
		    (acebuf[i].a_flags & special) == ACE_OWNER &&
		    !(acebuf[i].a_flags & ACE_INHERIT_ONLY_ACE)) {
			allowed |= acebuf[i].a_access_mask;
		}
	}
	allowed &= group_deny.a_access_mask;
	if (allowed == 0) {
		return naces;
	}

	ncur = fget_zfsacl(talloc_tos(), fsp, &cur);
	for (i = 0; i < ncur; i++) {
		if (cur[i].a_flags & ACE_INHERIT_ONLY_ACE) {
			continue;
		}
		if (cur[i].a_type == ACE_ACCESS_ALLOWED_ACE_TYPE &&
		    (cur[i].a_flags & special) == ACE_OWNER) {
			keep |= cur[i].a_access_mask & allowed;
		}
		if (cur[i].a_type == ACE_ACCESS_DENIED_ACE_TYPE &&
		    (cur[i].a_flags & special) == ACE_GROUP) {
			break;
		}
	}
	/* No DENY ACE for group@ so far: the client added it on purpose. */
	if (i >= ncur) {
		keep = 0;
	}
	TALLOC_FREE(cur);
	if (keep == 0) {
		return naces;
	}

	/* [other DENY ACEs] [owner@ ALLOW] [group@ DENY] [the rest] */
	memmove(&acebuf[last + 1],
		&acebuf[last],
		(naces - last) * sizeof(ace_t));
	memmove(&acebuf[group],
		&acebuf[group + 1],
		(last - group - 1) * sizeof(ace_t));
	acebuf[last - 1] = (ace_t) {
		.a_type = ACE_ACCESS_ALLOWED_ACE_TYPE,
		.a_flags = ACE_OWNER,
		.a_access_mask = keep,
		.a_who = (uid_t)-1,
	};
	acebuf[last] = group_deny;

	return naces + 1;
}

/* call-back function processing the NT acl -> ZFS acl using NFSv4 conv. */
""")
sub("	/* allocate the field of ZFS aces */\n","	/* allocate the field of ZFS aces, and one zfsacl_owner_before_group() may add */\n")
sub("	acebuf = (ace_t *) talloc_size(mem_ctx, sizeof(ace_t)*naces);\n	if(acebuf == NULL) {","	acebuf = (ace_t *) talloc_size(mem_ctx, sizeof(ace_t)*(naces + 1));\n	if(acebuf == NULL) {")
sub("	SMB_ASSERT(i == naces);\n","	SMB_ASSERT(i == naces);\n\n	naces = zfsacl_owner_before_group(fsp, acebuf, naces);\n")
s=s.replace("	/* allocate the field of ZFS aces, and one zfsacl_owner_before_group() may add */\n","	/*\n	 * allocate the field of ZFS aces, with room for the one that\n	 * zfsacl_owner_before_group() may add\n	 */\n")
open(p,'w').write(s)
