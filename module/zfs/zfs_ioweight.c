// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Copyright (c) 2026, Showta Ishizaki <zakinko@snowrabbit.org>
 */

#include <sys/zfs_context.h>
#include <sys/zfs_ioweight.h>

/*
 * Sharing a pool in proportion to the ioweight property.
 *
 * The dataset the property is set on makes a group together with the
 * descendants that inherit it from there, so that creating many of them doesn't
 * get anybody a bigger share. Whatever has no weight set, on itself or on an
 * ancestor, is in group 0 with the default weight, and so are the pool's own
 * metadata. Groups are flat: a group within the datasets of another one
 * competes with it like any other.
 *
 * There are two places where groups compete:
 *
 * - The queues of the disks, for synchronous and speculative reads and for
 *   synchronous writes (the intent log), see vdev_queue.c. That needs a queue,
 *   so with weights in use the disks that otherwise go without one have it too.
 *
 * - The write throttle, see dmu_tx_delay(). Asynchronous writes all have to be
 *   on disk by the end of the transaction group, whatever the order, so
 *   ordering them would make no difference to anybody. What a group gets to
 *   write is decided when its transactions are let in.
 *
 * In both, a group alone on the pool gets all of it. Weights say nothing about
 * how much that is; see zfs_iolimit.c for limits.
 *
 * This file keeps track of who is in which group. Datasets join when their
 * objset is opened and when the property changes, and leave when it is evicted.
 */

typedef struct zfs_ioweight_member {
	avl_node_t	im_node;
	uint64_t	im_objset;
	const void	*im_owner;
	uint8_t		im_group;
} zfs_ioweight_member_t;

static int
ioweight_member_compare(const void *x1, const void *x2)
{
	const zfs_ioweight_member_t *m1 = x1;
	const zfs_ioweight_member_t *m2 = x2;

	return (TREE_CMP(m1->im_objset, m2->im_objset));
}

void
zfs_ioweight_init(zfs_ioweight_t *ziw)
{
	rw_init(&ziw->ziw_lock, NULL, RW_DEFAULT, NULL);
	avl_create(&ziw->ziw_members, ioweight_member_compare,
	    sizeof (zfs_ioweight_member_t),
	    offsetof(zfs_ioweight_member_t, im_node));
	for (int g = 0; g < ZFS_IOWEIGHT_GROUPS; g++)
		ziw->ziw_groups[g].ig_weight = ZFS_IOWEIGHT_DEFAULT;
}

void
zfs_ioweight_fini(zfs_ioweight_t *ziw)
{
	ASSERT0(ziw->ziw_active);
	avl_destroy(&ziw->ziw_members);
	rw_destroy(&ziw->ziw_lock);
}

/*
 * Find or make the group of the given name, which is taken over and set to NULL
 * if it is needed. Those that don't get one because there are too many share
 * group 0.
 */
static uint8_t
ioweight_group_hold(zfs_ioweight_t *ziw, char **namep)
{
	int unused = 0;

	ASSERT(RW_WRITE_HELD(&ziw->ziw_lock));

	for (int g = 1; g < ZFS_IOWEIGHT_GROUPS; g++) {
		zfs_ioweight_group_t *ig = &ziw->ziw_groups[g];

		if (ig->ig_name == NULL) {
			if (unused == 0)
				unused = g;
		} else if (strcmp(ig->ig_name, *namep) == 0) {
			ig->ig_refs++;
			return (g);
		}
	}

	if (unused != 0) {
		ziw->ziw_groups[unused].ig_name = *namep;
		*namep = NULL;
		ziw->ziw_groups[unused].ig_refs = 1;
	} else {
		zfs_dbgmsg("no more than %d datasets can have an ioweight, "
		    "%s goes without", ZFS_IOWEIGHT_GROUPS - 1, *namep);
	}

	return (unused);
}

static void
ioweight_group_rele(zfs_ioweight_t *ziw, uint8_t group)
{
	zfs_ioweight_group_t *ig = &ziw->ziw_groups[group];

	ASSERT(RW_WRITE_HELD(&ziw->ziw_lock));

	if (group == 0)
		return;

	ASSERT3U(ig->ig_refs, >, 0);
	if (--ig->ig_refs == 0) {
		kmem_strfree(ig->ig_name);
		ig->ig_name = NULL;
		atomic_store_64(&ig->ig_weight, ZFS_IOWEIGHT_DEFAULT);
	}
}

/*
 * Put the objset into the group of the dataset called name, and out of the one
 * it was in. The weight comes from disk or a stream, so don't rely on it.
 *
 * I/Os need the lock to get into a queue, and freeing memory may take I/Os, so
 * don't allocate with the lock held.
 */
void
zfs_ioweight_join(zfs_ioweight_t *ziw, uint64_t objset, const void *owner,
    const char *name, uint64_t weight)
{
	zfs_ioweight_member_t *im, *new, search;
	char *newname = kmem_strdup(name);
	uint8_t old;

	new = kmem_zalloc(sizeof (*new), KM_SLEEP);
	weight = MIN(MAX(weight, ZFS_IOWEIGHT_MIN), ZFS_IOWEIGHT_MAX);

	rw_enter(&ziw->ziw_lock, RW_WRITER);
	search.im_objset = objset;
	im = avl_find(&ziw->ziw_members, &search, NULL);
	if (im == NULL) {
		im = new;
		new = NULL;
		im->im_objset = objset;
		avl_add(&ziw->ziw_members, im);
		atomic_inc_64(&ziw->ziw_active);
	}
	im->im_owner = owner;

	old = im->im_group;
	im->im_group = ioweight_group_hold(ziw, &newname);
	if (im->im_group != 0) {
		atomic_store_64(&ziw->ziw_groups[im->im_group].ig_weight,
		    weight);
	}
	ioweight_group_rele(ziw, old);
	rw_exit(&ziw->ziw_lock);

	if (new != NULL)
		kmem_free(new, sizeof (*new));
	if (newname != NULL)
		kmem_strfree(newname);
}

/*
 * The objset is not weighted any more, or going away. In the latter case
 * another instance of it may have joined already, which then stays.
 */
void
zfs_ioweight_leave(zfs_ioweight_t *ziw, uint64_t objset, const void *owner)
{
	zfs_ioweight_member_t *im, search;

	if (!zfs_ioweight_active(ziw))
		return;

	rw_enter(&ziw->ziw_lock, RW_WRITER);
	search.im_objset = objset;
	im = avl_find(&ziw->ziw_members, &search, NULL);
	if (im != NULL && im->im_owner == owner) {
		avl_remove(&ziw->ziw_members, im);
		atomic_dec_64(&ziw->ziw_active);
		ioweight_group_rele(ziw, im->im_group);
		kmem_free(im, sizeof (*im));
	}
	rw_exit(&ziw->ziw_lock);
}

uint8_t
zfs_ioweight_lookup(zfs_ioweight_t *ziw, uint64_t objset)
{
	zfs_ioweight_member_t *im, search;
	uint8_t group = 0;

	if (!zfs_ioweight_active(ziw))
		return (0);

	search.im_objset = objset;
	rw_enter(&ziw->ziw_lock, RW_READER);
	im = avl_find(&ziw->ziw_members, &search, NULL);
	if (im != NULL)
		group = im->im_group;
	rw_exit(&ziw->ziw_lock);

	return (group);
}

uint64_t
zfs_ioweight_get(zfs_ioweight_t *ziw, uint8_t group)
{
	ASSERT3U(group, <, ZFS_IOWEIGHT_GROUPS);

	return (atomic_load_64(&ziw->ziw_groups[group].ig_weight));
}
