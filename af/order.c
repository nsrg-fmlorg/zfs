#define ZFSACL_INHERIT_FLAGS (ACE_FILE_INHERIT_ACE | \
			      ACE_DIRECTORY_INHERIT_ACE | \
			      ACE_NO_PROPAGATE_INHERIT_ACE | \
			      ACE_INHERIT_ONLY_ACE)

#define ZFSACL_WHO_FLAGS (ACE_OWNER | \
			  ACE_GROUP | \
			  ACE_EVERYONE | \
			  ACE_IDENTIFIER_GROUP)

/* What zfsacl_restore_order() has to know about the file and the share */
struct zfsacl_order {
	uid_t uid;
	gid_t gid;
	bool simple;	/* nfs4:mode = simple */
};

/* Is it an ACE for files that are created in the directory? */
static bool zfsacl_is_inheritable(const ace_t *ace)
{
	return (ace->a_flags & (ACE_FILE_INHERIT_ACE |
				ACE_DIRECTORY_INHERIT_ACE)) != 0;
}

/*
 * Do two ACEs apply to the same users, and are both inherited or not? Samba
 * uses owner@ for an ACE that names the owner, so take them as the same.
 * With "nfs4:mode = simple" it does not if new files inherit the ACE, as
 * owner@ is the owner of the new file there.
 */
static bool zfsacl_same_who(const struct zfsacl_order *order,
			    const ace_t *a,
			    const ace_t *b)
{
	const unsigned int special = ACE_OWNER | ACE_GROUP | ACE_EVERYONE;
	const ace_t *ace[2] = {a, b};
	unsigned int inherit[2];
	unsigned int kind[2];
	uid_t id[2] = {0, 0};
	size_t i;

	for (i = 0; i < 2; i++) {
		inherit[i] = ace[i]->a_flags & ACE_INHERITED_ACE;
		if (zfsacl_is_inheritable(ace[i])) {
			inherit[i] |= ace[i]->a_flags & ZFSACL_INHERIT_FLAGS;
		}

		kind[i] = ace[i]->a_flags & special;
		if (kind[i] == 0) {
			kind[i] = ace[i]->a_flags & ACE_IDENTIFIER_GROUP;
			id[i] = ace[i]->a_who;
		} else if (order->simple && zfsacl_is_inheritable(ace[i])) {
			continue;
		} else if (kind[i] == ACE_OWNER) {
			kind[i] = 0;
			id[i] = order->uid;
		} else if (kind[i] == ACE_GROUP) {
			kind[i] = ACE_IDENTIFIER_GROUP;
			id[i] = order->gid;
		}
	}

	return inherit[0] == inherit[1] && kind[0] == kind[1] &&
	       id[0] == id[1];
}

/* Do two ACEs for the same users both name them, or both not? */
static bool zfsacl_same_form(const ace_t *a, const ace_t *b)
{
	return ((a->a_flags ^ b->a_flags) & (ACE_OWNER | ACE_GROUP)) == 0;
}

/*
 * The access that the ACEs of the same type and for the same users as "ace"
 * have together. If the new ACL "acebuf" has owner@ as well as an ACE that
 * names the owner, they are not the same.
 */
static uint32_t zfsacl_sum_mask(const struct zfsacl_order *order,
				const ace_t *list,
				int nlist,
				const ace_t *ace,
				const ace_t *acebuf,
				int naces)
{
	uint32_t mask = 0;
	bool same = false;
	bool other = false;
	int i;

	for (i = 0; i < naces; i++) {
		if (acebuf[i].a_type != ace->a_type ||
		    !zfsacl_same_who(order, &acebuf[i], ace))
		{
			continue;
		}
		if (zfsacl_same_form(&acebuf[i], ace)) {
			same = true;
		} else {
			other = true;
		}
	}

	for (i = 0; i < nlist; i++) {
		if (list[i].a_type != ace->a_type ||
		    !zfsacl_same_who(order, &list[i], ace))
		{
			continue;
		}
		if (same && other && !zfsacl_same_form(&list[i], ace)) {
			continue;
		}
		mask |= list[i].a_access_mask;
	}

	return mask;
}

/*
 * If the client replaced owner@ or group@ by a name, use the name. If it is
 * the other way round, keep the name, as the client cannot tell them apart.
 * Where new files inherit the ACE the two differ, so follow the client.
 */
static void zfsacl_use_name(const struct zfsacl_order *order,
			    ace_t *ace,
			    const ace_t *acebuf,
			    int naces)
{
	const ace_t *other = NULL;
	int i;

	for (i = 0; i < naces; i++) {
		if (acebuf[i].a_type != ace->a_type ||
		    !zfsacl_same_who(order, &acebuf[i], ace))
		{
			continue;
		}
		if (zfsacl_same_form(&acebuf[i], ace)) {
			return;
		}
		other = &acebuf[i];
	}
	if (other == NULL) {
		return;
	}
	if ((other->a_flags & (ACE_OWNER | ACE_GROUP)) == 0 ||
	    zfsacl_is_inheritable(ace))
	{
		ace->a_who = other->a_who;
		ace->a_flags &= ~ZFSACL_WHO_FLAGS;
		ace->a_flags |= other->a_flags & ZFSACL_WHO_FLAGS;
	}
}

/* Are some of the ACEs inherited, and are others not? */
static void zfsacl_find_inherited(const ace_t *acebuf,
				  int naces,
				  bool *inherited,
				  bool *explicit)
{
	int i;

	*inherited = false;
	*explicit = false;
	for (i = 0; i < naces; i++) {
		if (acebuf[i].a_access_mask == 0) {
			/* zfsacl:block_special adds an inherited one */
			continue;
		}
		if ((acebuf[i].a_flags & ACE_INHERITED_ACE) != 0) {
			*inherited = true;
		} else {
			*explicit = true;
		}
	}
}

/*
 * The client's ACL has no inherited ACEs any more. Did it turn them into
 * others, and not remove them? It did if all they say is still there, and if
 * the ACEs that were not inherited do not say all of it as well. If more is
 * denied to the same users, the client has added a DENY ACE, and that has to
 * come first.
 */
static bool zfsacl_all_converted(const struct zfsacl_order *order,
				 const ace_t *cur,
				 int ncur,
				 const ace_t *acebuf,
				 int naces)
{
	ace_t converted;
	uint32_t inherited;
	uint32_t before;
	uint32_t after;
	bool more = false;
	int i;

	for (i = 0; i < ncur; i++) {
		if ((cur[i].a_flags & ACE_INHERITED_ACE) == 0) {
			continue;
		}
		inherited = zfsacl_sum_mask(order, cur, ncur, &cur[i], NULL, 0);
		converted = cur[i];
		converted.a_flags &= ~ACE_INHERITED_ACE;
		before = zfsacl_sum_mask(order, cur, ncur, &converted, NULL, 0);
		after = zfsacl_sum_mask(
			order, acebuf, naces, &converted, NULL, 0);
		if ((cur[i].a_access_mask & ~after) != 0) {
			return false;
		}
		if (cur[i].a_type == ACE_ACCESS_DENIED_ACE_TYPE &&
		    (after & ~(before | inherited)) != 0)
		{
			return false;
		}
		if ((cur[i].a_access_mask & ~before) != 0) {
			more = true;
		}
	}

	return more;
}

/*
 * Copy the current ACL the way the client sees it. With "nfs4:mode = simple"
 * an owner@ or group@ ACE that new files inherit becomes two ACEs, one for
 * the file itself and one for the new files. If the client turned inherited
 * ACEs into others, or an ACL without any into an inherited one, do the
 * same. "out" must have room for 2 * ncur ACEs, "convert" is scratch space
 * for as many flags.
 */
static int zfsacl_view_aces(const struct zfsacl_order *order,
			    const ace_t *cur,
			    int ncur,
			    const ace_t *acebuf,
			    int naces,
			    uint32_t *convert,
			    ace_t *out)
{
	bool inherited;
	bool explicit;
	bool cur_inherited;
	bool unused;
	bool all;
	ace_t changed;
	int i;
	int n = 0;

	for (i = 0; i < ncur; i++) {
		out[n++] = cur[i];
		if (order->simple &&
		    (cur[i].a_flags & (ACE_OWNER | ACE_GROUP)) != 0 &&
		    (cur[i].a_flags & ACE_INHERIT_ONLY_ACE) == 0 &&
		    zfsacl_is_inheritable(&cur[i]))
		{
			out[n - 1].a_flags &= ~(ACE_FILE_INHERIT_ACE |
						ACE_DIRECTORY_INHERIT_ACE);
			out[n] = cur[i];
			out[n++].a_flags |= ACE_INHERIT_ONLY_ACE;
		}
	}

	zfsacl_find_inherited(acebuf, naces, &inherited, &explicit);
	zfsacl_find_inherited(cur, ncur, &cur_inherited, &unused);
	if (inherited && (explicit || cur_inherited)) {
		return n;
	}
	all = !inherited &&
	      zfsacl_all_converted(order, out, n, acebuf, naces);
	for (i = 0; i < n; i++) {
		convert[i] = 0;
		changed = out[i];
		changed.a_flags ^= ACE_INHERITED_ACE;
		if (inherited != ((changed.a_flags & ACE_INHERITED_ACE) != 0)) {
			continue;
		}
		/*
		 * If there are both, the client may have removed the inherited
		 * one, and what it allowed is not to come back.
		 */
		if (all || changed.a_type == ACE_ACCESS_DENIED_ACE_TYPE ||
		    zfsacl_sum_mask(order, out, n, &changed, NULL, 0) == 0)
		{
			convert[i] = ACE_INHERITED_ACE;
		}
	}
	for (i = 0; i < n; i++) {
		out[i].a_flags ^= convert[i];
	}

	return n;
}

/*
 * The number of ACEs before the inherited ones, or -1 if there are others
 * after those.
 */
static int zfsacl_count_explicit(const ace_t *acebuf, int naces)
{
	int first = naces;
	int i;

	for (i = 0; i < naces; i++) {
		if ((acebuf[i].a_flags & ACE_INHERITED_ACE) != 0) {
			first = MIN(first, i);
		} else if (first < naces) {
			return -1;
		}
	}

	return first;
}

/*
 * Order the ACEs of "acebuf" for zfsacl_restore_order(). "keep" is scratch
 * space for ncur masks. Returns the number of ACEs in "out".
 */
static int zfsacl_order_aces(const struct zfsacl_order *order,
			     const ace_t *cur,
			     int ncur,
			     const ace_t *acebuf,
			     int naces,
			     uint32_t *keep,
			     ace_t *out)
{
	uint32_t pending = 0;
	uint32_t mask;
	bool allowed = false;
	bool moved = false;
	int start;
	int end;
	int i;
	int n = 0;

	/* What is still denied */
	for (i = 0; i < ncur; i++) {
		keep[i] = 0;
		if (cur[i].a_type == ACE_ACCESS_DENIED_ACE_TYPE) {
			mask = zfsacl_sum_mask(
				order, acebuf, naces, &cur[i], acebuf, naces);
			keep[i] = cur[i].a_access_mask & mask;
			/* The first of several is the one that counts */
			mask = zfsacl_sum_mask(
				order, cur, i, &cur[i], acebuf, naces);
			keep[i] &= ~mask;
		}
	}

	/* What is still allowed before that */
	for (i = ncur - 1; i >= 0; i--) {
		if (cur[i].a_type == ACE_ACCESS_DENIED_ACE_TYPE) {
			pending |= keep[i];
		} else if (cur[i].a_type == ACE_ACCESS_ALLOWED_ACE_TYPE) {
			mask = zfsacl_sum_mask(
				order, acebuf, naces, &cur[i], acebuf, naces);
			keep[i] = cur[i].a_access_mask & pending & mask;
			moved |= keep[i] != 0;
		}
	}

	for (i = 0; i < naces; i++) {
		if (acebuf[i].a_type == ACE_ACCESS_ALLOWED_ACE_TYPE) {
			allowed = true;
		} else if (allowed) {
			moved = true;
		}
	}
	if (!moved) {
		/* The order makes no difference */
		memcpy(out, acebuf, (size_t)naces * sizeof(ace_t));
		return naces;
	}

	/* DENY ACEs that are new, or new in part */
	for (i = 0; i < naces; i++) {
		if (acebuf[i].a_type != ACE_ACCESS_DENIED_ACE_TYPE) {
			continue;
		}
		mask = zfsacl_sum_mask(
			order, cur, ncur, &acebuf[i], acebuf, naces);
		if ((acebuf[i].a_access_mask & ~mask) != 0) {
			out[n] = acebuf[i];
			out[n++].a_access_mask &= ~mask;
		}
	}

	/* The order of the current ACL, up to its last DENY ACE */
	start = n;
	for (i = 0; i < ncur; i++) {
		if (keep[i] != 0) {
			out[n] = cur[i];
			out[n].a_access_mask = keep[i];
			zfsacl_use_name(order, &out[n++], acebuf, naces);
		}
	}
	end = n;

	/* The other ALLOW ACEs. One without access may be there to block. */
	for (i = 0; i < naces; i++) {
		if (acebuf[i].a_type != ACE_ACCESS_ALLOWED_ACE_TYPE) {
			continue;
		}
		mask = zfsacl_sum_mask(order,
				       out + start,
				       end - start,
				       &acebuf[i],
				       acebuf,
				       naces);
		if (acebuf[i].a_access_mask == 0 ||
		    (acebuf[i].a_access_mask & ~mask) != 0)
		{
			out[n++] = acebuf[i];
		}
	}

	return n;
}

/*
 * Clients put the DENY ACEs first when they write an ACL back, and the
 * inherited ACEs last, whatever the order was. ZFS uses other orders. For
 * mode 0604 there is an ALLOW ACE for owner@ before the DENY ACE for group@,
 * as the owner is usually a member of the group, and moving the DENY ACE to
 * the front locks the owner out.
 *
 * Put the DENY ACEs that the file already has back to where they are in
 * "cur", the current ACL. To do so, repeat before each of them what the ACL
 * allows there, as far as the new ACL "acebuf" still allows it to the same
 * users. DENY ACEs that the client adds come first.
 *
 * Inherited ACEs stay behind the others if the current ACL has them there.
 * After a chmod it may not, and a DENY ACE that was inherited must not end
 * up behind the new ALLOW ACE for everyone@.
 *
 * Returns the number of ACEs in "_out", 0 if the client did not sort the ACL
 * and it is to be stored as it is, or -1.
 */
static int zfsacl_restore_order(const struct zfsacl_order *order,
				TALLOC_CTX *mem_ctx,
				const ace_t *cur,
				int ncur,
				const ace_t *acebuf,
				int naces,
				ace_t **_out)
{
	ace_t *view = NULL;
	ace_t *out = NULL;
	uint32_t *keep = NULL;
	int nexplicit;
	int cur_explicit;
	int n;
	int i;

	nexplicit = zfsacl_count_explicit(acebuf, naces);
	if (nexplicit == -1) {
		return 0;
	}
	for (i = 0; i < naces; i++) {
		if (acebuf[i].a_type != ACE_ACCESS_DENIED_ACE_TYPE &&
		    acebuf[i].a_type != ACE_ACCESS_ALLOWED_ACE_TYPE)
		{
			return 0;
		}
		if (i != 0 && i != nexplicit &&
		    acebuf[i].a_type == ACE_ACCESS_DENIED_ACE_TYPE &&
		    acebuf[i - 1].a_type == ACE_ACCESS_ALLOWED_ACE_TYPE)
		{
			return 0;
		}
	}

	view = talloc_array(mem_ctx, ace_t, 2 * (size_t)ncur);
	keep = talloc_array(mem_ctx, uint32_t, 2 * (size_t)ncur);
	out = talloc_array(mem_ctx, ace_t, 2 * (size_t)ncur + (size_t)naces);
	if (view == NULL || keep == NULL || out == NULL) {
		TALLOC_FREE(view);
		TALLOC_FREE(keep);
		TALLOC_FREE(out);
		errno = ENOMEM;
		return -1;
	}

	ncur = zfsacl_view_aces(
		order, cur, ncur, acebuf, naces, keep, view);
	cur_explicit = zfsacl_count_explicit(view, ncur);
	if (cur_explicit == -1) {
		cur_explicit = ncur;
		nexplicit = naces;
	}
	n = zfsacl_order_aces(
		order, view, cur_explicit, acebuf, nexplicit, keep, out);
	n += zfsacl_order_aces(order,
			       view + cur_explicit,
			       ncur - cur_explicit,
			       acebuf + nexplicit,
			       naces - nexplicit,
			       keep,
			       out + n);
	TALLOC_FREE(view);
	TALLOC_FREE(keep);

	*_out = out;
	return n;
}
