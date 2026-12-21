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
 * Copyright (c) 2011, Lawrence Livermore National Security, LLC.
 *
 * Extended attributes (xattr) on Solaris are implemented as files
 * which exist in a hidden xattr directory.  These extended attributes
 * can be accessed using the attropen() system call which opens
 * the extended attribute.  It can then be manipulated just like
 * a standard file descriptor.  This has a couple advantages such
 * as practically no size limit on the file, and the extended
 * attributes permissions may differ from those of the parent file.
 * This interface is really quite clever, but it's also completely
 * different than what is supported on Linux.  It also comes with a
 * steep performance penalty when accessing small xattrs because they
 * are not stored with the parent file.
 *
 * Under Linux extended attributes are manipulated by the system
 * calls getxattr(2), setxattr(2), and listxattr(2).  They consider
 * extended attributes to be name/value pairs where the name is a
 * NULL terminated string.  The name must also include one of the
 * following namespace prefixes:
 *
 *   user     - No restrictions and is available to user applications.
 *   trusted  - Restricted to kernel and root (CAP_SYS_ADMIN) use.
 *   system   - Used for access control lists (system.nfs4_acl, etc).
 *   security - Used by SELinux to store a files security context.
 *
 * The value under Linux to limited to 65536 bytes of binary data.
 * In practice, individual xattrs tend to be much smaller than this
 * and are typically less than 100 bytes.  A good example of this
 * are the security.selinux xattrs which are less than 100 bytes and
 * exist for every file when xattr labeling is enabled.
 *
 * The Linux xattr implementation has been written to take advantage of
 * this typical usage.  When the dataset property 'xattr=sa' is set,
 * then xattrs will be preferentially stored as System Attributes (SA).
 * This allows tiny xattrs (~100 bytes) to be stored with the dnode and
 * up to 64k of xattrs to be stored in the spill block.  If additional
 * xattr space is required, which is unlikely under Linux, they will
 * be stored using the traditional directory approach.
 *
 * This optimization results in roughly a 3x performance improvement
 * when accessing xattrs because it avoids the need to perform a seek
 * for every xattr value.  When multiple xattrs are stored per-file
 * the performance improvements are even greater because all of the
 * xattrs stored in the spill block will be cached.
 *
 * However, by default SA based xattrs are disabled in the Linux port
 * to maximize compatibility with other implementations.  If you do
 * enable SA based xattrs then they will not be visible on platforms
 * which do not support this feature.
 *
 * NOTE: One additional consequence of the xattr directory implementation
 * is that when an extended attribute is manipulated an inode is created.
 * This inode will exist in the Linux inode cache but there will be no
 * associated entry in the dentry cache which references it.  This is
 * safe but it may result in some confusion.  Enabling SA based xattrs
 * largely avoids the issue except in the overflow case.
 */

#include <sys/zfs_znode.h>
#include <sys/zfs_vfsops.h>
#include <sys/zfs_vnops.h>
#include <sys/zfs_acl_impl.h>
#include <sys/xvattr.h>
#include <sys/zap.h>
#include <sys/vfs.h>
#include <sys/zpl.h>
#include <linux/vfs_compat.h>

#define	NFS41ACL_XATTR		"system.nfs4_acl_xdr"
#ifdef HAVE_IOPS_NFS4_ACL
#include <linux/nfs4_acl.h>
#endif

#define	NFS4ACL_XATTR		"system.nfs4_acl"

enum xattr_permission {
	XAPERM_DENY,
	XAPERM_ALLOW,
	XAPERM_COMPAT,
};

typedef struct xattr_filldir {
	size_t size;
	size_t offset;
	char *buf;
	struct dentry *dentry;
} xattr_filldir_t;

static enum xattr_permission zpl_xattr_permission(xattr_filldir_t *,
    const char *, int);

static int zfs_xattr_compat = 0;

/*
 * Determine is a given xattr name should be visible and if so copy it
 * in to the provided buffer (xf->buf).
 */
static int
zpl_xattr_filldir(xattr_filldir_t *xf, const char *name, int name_len)
{
	enum xattr_permission perm;

	/* Check permissions using the per-namespace list xattr handler. */
	perm = zpl_xattr_permission(xf, name, name_len);
	if (perm == XAPERM_DENY)
		return (0);

	/* Prefix the name with "user." if it does not have a namespace. */
	if (perm == XAPERM_COMPAT) {
		if (xf->buf) {
			if (xf->offset + XATTR_USER_PREFIX_LEN + 1 > xf->size)
				return (-ERANGE);

			memcpy(xf->buf + xf->offset, XATTR_USER_PREFIX,
			    XATTR_USER_PREFIX_LEN);
			xf->buf[xf->offset + XATTR_USER_PREFIX_LEN] = '\0';
		}

		xf->offset += XATTR_USER_PREFIX_LEN;
	}

	/* When xf->buf is NULL only calculate the required size. */
	if (xf->buf) {
		if (xf->offset + name_len + 1 > xf->size)
			return (-ERANGE);

		memcpy(xf->buf + xf->offset, name, name_len);
		xf->buf[xf->offset + name_len] = '\0';
	}

	xf->offset += (name_len + 1);

	return (0);
}

/*
 * Read as many directory entry names as will fit in to the provided buffer,
 * or when no buffer is provided calculate the required buffer size.
 */
static int
zpl_xattr_readdir(struct inode *dxip, xattr_filldir_t *xf)
{
	zap_cursor_t zc;
	zap_attribute_t	*zap = zap_attribute_alloc();
	int error;

	zap_cursor_init(&zc, ITOZSB(dxip)->z_os, ITOZ(dxip)->z_id);

	while ((error = -zap_cursor_retrieve(&zc, zap)) == 0) {

		if (zap->za_integer_length != 8 || zap->za_num_integers != 1) {
			error = -ENXIO;
			break;
		}

		error = zpl_xattr_filldir(xf, zap->za_name,
		    strlen(zap->za_name));
		if (error)
			break;

		zap_cursor_advance(&zc);
	}

	zap_cursor_fini(&zc);
	zap_attribute_free(zap);

	if (error == -ENOENT)
		error = 0;

	return (error);
}

static ssize_t
zpl_xattr_list_dir(xattr_filldir_t *xf, cred_t *cr)
{
	struct inode *ip = xf->dentry->d_inode;
	struct inode *dxip = NULL;
	znode_t *dxzp;
	int error;

	/* Lookup the xattr directory */
	error = -zfs_lookup(ITOZ(ip), NULL, &dxzp, LOOKUP_XATTR,
	    cr, NULL, NULL);
	if (error) {
		if (error == -ENOENT)
			error = 0;

		return (error);
	}

	dxip = ZTOI(dxzp);
	error = zpl_xattr_readdir(dxip, xf);
	iput(dxip);

	return (error);
}

static ssize_t
zpl_xattr_list_sa(xattr_filldir_t *xf)
{
	znode_t *zp = ITOZ(xf->dentry->d_inode);
	nvpair_t *nvp = NULL;
	int error = 0;

	mutex_enter(&zp->z_lock);
	if (zp->z_xattr_cached == NULL)
		error = -zfs_sa_get_xattr(zp);
	mutex_exit(&zp->z_lock);

	if (error)
		return (error);

	ASSERT(zp->z_xattr_cached);

	while ((nvp = nvlist_next_nvpair(zp->z_xattr_cached, nvp)) != NULL) {
		ASSERT3U(nvpair_type(nvp), ==, DATA_TYPE_BYTE_ARRAY);

		error = zpl_xattr_filldir(xf, nvpair_name(nvp),
		    strlen(nvpair_name(nvp)));
		if (error)
			return (error);
	}

	return (0);
}

ssize_t
zpl_xattr_list(struct dentry *dentry, char *buffer, size_t buffer_size)
{
	znode_t *zp = ITOZ(dentry->d_inode);
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	xattr_filldir_t xf = { buffer_size, 0, buffer, dentry };
	cred_t *cr = CRED();
	fstrans_cookie_t cookie;
	int error = 0;

	crhold(cr);
	cookie = spl_fstrans_mark();
	if ((error = zpl_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		goto out1;
	rw_enter(&zp->z_xattr_lock, RW_READER);

	if ((zfsvfs->z_acl_type == ZFS_ACLTYPE_NFSV4) &&
	    ((zp->z_pflags & ZFS_ACL_TRIVIAL) == 0)) {
		error = zpl_xattr_filldir(&xf, NFS41ACL_XATTR,
		    sizeof (NFS41ACL_XATTR) - 1);
		if (error)
			goto out;
		error = zpl_xattr_filldir(&xf, NFS4ACL_XATTR,
		    sizeof (NFS4ACL_XATTR) - 1);
		if (error)
			goto out;
	}

	if (zfsvfs->z_use_sa && zp->z_is_sa) {
		error = zpl_xattr_list_sa(&xf);
		if (error)
			goto out;
	}

	error = zpl_xattr_list_dir(&xf, cr);
	if (error)
		goto out;

	error = xf.offset;
out:

	rw_exit(&zp->z_xattr_lock);
	zpl_exit(zfsvfs, FTAG);
out1:
	spl_fstrans_unmark(cookie);
	crfree(cr);

	return (error);
}

static int
zpl_xattr_get_dir(struct inode *ip, const char *name, void *value,
    size_t size, cred_t *cr)
{
	fstrans_cookie_t cookie;
	struct inode *xip = NULL;
	znode_t *dxzp = NULL;
	znode_t *xzp = NULL;
	int error;

	/* Lookup the xattr directory */
	error = -zfs_lookup(ITOZ(ip), NULL, &dxzp, LOOKUP_XATTR,
	    cr, NULL, NULL);
	if (error)
		goto out;

	/* Lookup a specific xattr name in the directory */
	error = -zfs_lookup(dxzp, (char *)name, &xzp, 0, cr, NULL, NULL);
	if (error)
		goto out;

	xip = ZTOI(xzp);
	if (!size) {
		error = i_size_read(xip);
		goto out;
	}

	if (size < i_size_read(xip)) {
		error = -ERANGE;
		goto out;
	}

	struct iovec iov;
	iov.iov_base = (void *)value;
	iov.iov_len = size;

	zfs_uio_t uio;
	zfs_uio_iovec_init(&uio, &iov, 1, 0, UIO_SYSSPACE, size, 0);

	cookie = spl_fstrans_mark();
	error = -zfs_read(ITOZ(xip), &uio, 0, cr);
	spl_fstrans_unmark(cookie);

	if (error == 0)
		error = size - zfs_uio_resid(&uio);
out:
	if (xzp)
		zrele(xzp);

	if (dxzp)
		zrele(dxzp);

	return (error);
}

static int
zpl_xattr_get_sa(struct inode *ip, const char *name, void *value, size_t size)
{
	znode_t *zp = ITOZ(ip);
	uchar_t *nv_value;
	uint_t nv_size;
	int error = 0;

	ASSERT(RW_LOCK_HELD(&zp->z_xattr_lock));

	mutex_enter(&zp->z_lock);
	if (zp->z_xattr_cached == NULL)
		error = -zfs_sa_get_xattr(zp);
	mutex_exit(&zp->z_lock);

	if (error)
		return (error);

	ASSERT(zp->z_xattr_cached);
	error = -nvlist_lookup_byte_array(zp->z_xattr_cached, name,
	    &nv_value, &nv_size);
	if (error)
		return (error);

	if (size == 0 || value == NULL)
		return (nv_size);

	if (size < nv_size)
		return (-ERANGE);

	memcpy(value, nv_value, nv_size);

	return (nv_size);
}

static int
__zpl_xattr_get(struct inode *ip, const char *name, void *value, size_t size,
    cred_t *cr)
{
	znode_t *zp = ITOZ(ip);
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	int error;

	ASSERT(RW_LOCK_HELD(&zp->z_xattr_lock));

	if (zfsvfs->z_use_sa && zp->z_is_sa) {
		error = zpl_xattr_get_sa(ip, name, value, size);
		if (error != -ENOENT)
			goto out;
	}

	/* Known to have no xattr directory; skip the directory lookup. */
	if (zp->z_xattr_dir_absent) {
		error = -ENOENT;
		goto out;
	}

	error = zpl_xattr_get_dir(ip, name, value, size, cr);
out:
	if (error == -ENOENT)
		error = -ENODATA;

	return (error);
}

#define	XATTR_NOENT	0x0
#define	XATTR_IN_SA	0x1
#define	XATTR_IN_DIR	0x2
/* check where the xattr resides */
static int
__zpl_xattr_where(struct inode *ip, const char *name, int *where, cred_t *cr)
{
	znode_t *zp = ITOZ(ip);
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	int error;

	ASSERT(where);
	ASSERT(RW_LOCK_HELD(&zp->z_xattr_lock));

	*where = XATTR_NOENT;
	if (zfsvfs->z_use_sa && zp->z_is_sa) {
		error = zpl_xattr_get_sa(ip, name, NULL, 0);
		if (error >= 0)
			*where |= XATTR_IN_SA;
		else if (error != -ENOENT)
			return (error);
	}

	error = zpl_xattr_get_dir(ip, name, NULL, 0, cr);
	if (error >= 0)
		*where |= XATTR_IN_DIR;
	else if (error != -ENOENT)
		return (error);

	if (*where == (XATTR_IN_SA|XATTR_IN_DIR))
		cmn_err(CE_WARN, "ZFS: inode %p has xattr \"%s\""
		    " in both SA and dir", ip, name);
	if (*where == XATTR_NOENT)
		error = -ENODATA;
	else
		error = 0;
	return (error);
}

static int
zpl_xattr_get(struct inode *ip, const char *name, void *value, size_t size)
{
	znode_t *zp = ITOZ(ip);
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	cred_t *cr = CRED();
	fstrans_cookie_t cookie;
	int error;

	crhold(cr);
	cookie = spl_fstrans_mark();
	if ((error = zpl_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		goto out;
	rw_enter(&zp->z_xattr_lock, RW_READER);
	error = __zpl_xattr_get(ip, name, value, size, cr);
	rw_exit(&zp->z_xattr_lock);
	zpl_exit(zfsvfs, FTAG);
out:
	spl_fstrans_unmark(cookie);
	crfree(cr);

	return (error);
}

/*
 * Is the mode that goes with this inode's POSIX access ACL written to the
 * intent log?  zpl_set_posix_acl_mode() logs it only where changes to
 * xattrs kept as system attributes are logged, and only for a trivial
 * native ACL.  Whatever else puts an ACL change into the log ahead of
 * that mode, or together with it, follows the same answer.  Where the
 * answer is no, a commit writes what it always has.  (Every xattr file is
 * written with copied records either way, see zpl_xattr_set_dir(): that
 * settles what a record holds, not which commit writes it.)
 */
static boolean_t
zpl_acl_mode_logged(struct inode *ip)
{
	return ((ITOZ(ip)->z_pflags & ZFS_ACL_TRIVIAL) != 0 &&
	    zfs_sa_xattr_log_enabled(ITOZSB(ip)->z_os));
}

/*
 * Write the contents of an xattr file, as zfs_write_simple() does, with
 * log records that hold the data from the start.
 */
static int
zpl_xattr_write(znode_t *xzp, const void *value, size_t size)
{
	fstrans_cookie_t cookie;
	struct iovec iov;
	zfs_uio_t uio;
	int error;

	iov.iov_base = (void *)value;
	iov.iov_len = size;
	zfs_uio_iovec_init(&uio, &iov, 1, 0, UIO_SYSSPACE, size, 0);
	uio.uio_extflg |= UIO_LOG_COPIED;

	cookie = spl_fstrans_mark();
	error = zfs_write(xzp, &uio, 0, kcred);
	spl_fstrans_unmark(cookie);

	if (error == 0 && zfs_uio_resid(&uio) != 0)
		error = SET_ERROR(EIO);

	return (-error);
}

static int
zpl_xattr_set_dir(struct inode *ip, const char *name, const void *value,
    size_t size, int flags, cred_t *cr)
{
	znode_t *dxzp = NULL;
	znode_t *xzp = NULL;
	vattr_t *vap = NULL;
	int lookup_flags, error;
	const int xattr_mode = S_IFREG | 0644;

	/*
	 * Lookup the xattr directory.  When we're adding an entry pass
	 * CREATE_XATTR_DIR to ensure the xattr directory is created.
	 * When removing an entry this flag is not passed to avoid
	 * unnecessarily creating a new xattr directory.
	 */
	lookup_flags = LOOKUP_XATTR;
	if (value != NULL)
		lookup_flags |= CREATE_XATTR_DIR;

	error = -zfs_lookup(ITOZ(ip), NULL, &dxzp, lookup_flags,
	    cr, NULL, NULL);
	if (error)
		goto out;

	/* Lookup a specific xattr name in the directory */
	error = -zfs_lookup(dxzp, (char *)name, &xzp, 0, cr, NULL, NULL);
	if (error && (error != -ENOENT))
		goto out;

	error = 0;

	/* Remove a specific name xattr when value is set to NULL. */
	if (value == NULL) {
		if (xzp) {
			/*
			 * Every commit writes this removal, but only a commit
			 * of the inode writes its mode.  Write the inode's
			 * pending records first, so that a commit for another
			 * file cannot leave the ACL's mask, or an earlier
			 * chmod(2), as the owning group's permissions.  Only
			 * where the mode that replaces the mask is logged.
			 */
			if (strcmp(name, XATTR_NAME_POSIX_ACL_ACCESS) == 0 &&
			    zpl_acl_mode_logged(ip)) {
				zil_async_to_sync(ITOZSB(ip)->z_log,
				    ITOZ(ip)->z_id);
			}
			error = -zfs_remove(dxzp, (char *)name, cr, 0);
		}

		goto out;
	}

	/* Lookup failed create a new xattr. */
	if (xzp == NULL) {
		vap = kmem_zalloc(sizeof (vattr_t), KM_SLEEP);
		vap->va_mode = xattr_mode;
		vap->va_mask = ATTR_MODE;
		vap->va_uid = crgetuid(cr);
		vap->va_gid = crgetgid(cr);

		error = -zfs_create(dxzp, (char *)name, vap, 0, 0644, &xzp,
		    cr, ATTR_NOACLCHECK, NULL);
		if (error)
			goto out;
	}

	ASSERT(xzp != NULL);

	/*
	 * Every commit writes the xattr file's records (below).  Where the
	 * mode that goes with an access ACL is logged, write the owner's
	 * pending records ahead of an access or default ACL's: a commit for
	 * another file cannot then leave the ACL without an earlier chown(2),
	 * or a new directory's default ACL without its creation.
	 */
	if (zpl_acl_mode_logged(ip) &&
	    (strcmp(name, XATTR_NAME_POSIX_ACL_ACCESS) == 0 ||
	    strcmp(name, XATTR_NAME_POSIX_ACL_DEFAULT) == 0))
		zil_async_to_sync(ITOZSB(ip)->z_log, ITOZ(ip)->z_id);

	/*
	 * A write's log record takes its data when a commit writes it, with
	 * the length the write had.  A record that still waits for one
	 * would take the bytes of the value that replaces it, and replay it
	 * cut short, or an ACL whole and ahead of a chown(2) made in
	 * between.  So the records hold their data from the start.  The
	 * file is still emptied and then written, a long value in several
	 * records: a crash in between leaves a length that no value has,
	 * which for an ACL cannot be read, and not parts of two values.
	 */
	error = -zfs_freesp(xzp, 0, 0, xattr_mode, TRUE);
	if (error == 0)
		error = zpl_xattr_write(xzp, value, size);

	/*
	 * Only the owner is fsync()ed, which commits only its own async
	 * itxs.  Move the truncate and the write to the sync list once both
	 * are logged: as sync itxs, a commit for another file could write
	 * the truncate before the write is logged.
	 */
	zil_async_to_sync(ZTOZSB(xzp)->z_log, xzp->z_id);
out:
	if (error == 0) {
		zpl_inode_set_ctime_to_ts(ip, current_time(ip));
		atomic_inc_64(&ITOZ(ip)->z_seq);
		zfs_mark_inode_dirty(ip);
	}

	if (vap)
		kmem_free(vap, sizeof (vattr_t));

	if (xzp)
		zrele(xzp);

	if (dxzp)
		zrele(dxzp);

	if (error == -ENOENT)
		error = -ENODATA;

	ASSERT3S(error, <=, 0);

	return (error);
}

static int
zpl_xattr_set_sa(struct inode *ip, const char *name, const void *value,
    size_t size, int flags, cred_t *cr)
{
	znode_t *zp = ITOZ(ip);
	nvlist_t *nvl;
	size_t sa_size;
	int error = 0;

	mutex_enter(&zp->z_lock);
	if (zp->z_xattr_cached == NULL)
		error = -zfs_sa_get_xattr(zp);
	mutex_exit(&zp->z_lock);

	if (error)
		return (error);

	ASSERT(zp->z_xattr_cached);
	nvl = zp->z_xattr_cached;

	if (value == NULL) {
		error = -nvlist_remove(nvl, name, DATA_TYPE_BYTE_ARRAY);
		/*
		 * Not a system attribute: remove it from the xattr
		 * directory.  The system attributes have not changed, so
		 * there is nothing to write or to log for them.  A logged
		 * removal of a name they do not hold cannot be replayed.
		 */
		if (error == -ENOENT) {
			return (zpl_xattr_set_dir(ip, name, NULL, 0, flags,
			    cr));
		}
	} else {
		/* Limited to 32k to keep nvpair memory allocations small */
		if (size > DXATTR_MAX_ENTRY_SIZE)
			return (-EFBIG);

		/* Prevent the DXATTR SA from consuming the entire SA region */
		error = -nvlist_size(nvl, &sa_size, NV_ENCODE_XDR);
		if (error)
			return (error);

		if (sa_size > DXATTR_MAX_SA_SIZE)
			return (-EFBIG);

		error = -nvlist_add_byte_array(nvl, name,
		    (uchar_t *)value, size);
	}

	/*
	 * Update the SA for additions, modifications, and removals. On
	 * error drop the inconsistent cached version of the nvlist, it
	 * will be reconstructed from the ARC when next accessed.
	 */
	if (error == 0)
		error = -zfs_sa_set_xattr(zp, name, value, size);

	if (error) {
		nvlist_free(nvl);
		zp->z_xattr_cached = NULL;
	}

	ASSERT3S(error, <=, 0);

	return (error);
}

static int
zpl_xattr_set(struct inode *ip, const char *name, const void *value,
    size_t size, int flags)
{
	znode_t *zp = ITOZ(ip);
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	cred_t *cr = CRED();
	fstrans_cookie_t cookie;
	int where;
	int error;

	crhold(cr);
	cookie = spl_fstrans_mark();
	if ((error = zpl_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		goto out1;
	rw_enter(&zp->z_xattr_lock, RW_WRITER);

	/*
	 * Before setting the xattr check to see if it already exists.
	 * This is done to ensure the following optional flags are honored.
	 *
	 *   XATTR_CREATE: fail if xattr already exists
	 *   XATTR_REPLACE: fail if xattr does not exist
	 *
	 * We also want to know if it resides in sa or dir, so we can make
	 * sure we don't end up with duplicate in both places.
	 */
	error = __zpl_xattr_where(ip, name, &where, cr);
	if (error < 0) {
		if (error != -ENODATA)
			goto out;
		if (flags & XATTR_REPLACE)
			goto out;

		/* The xattr to be removed already doesn't exist */
		error = 0;
		if (value == NULL)
			goto out;
	} else {
		error = -EEXIST;
		if (flags & XATTR_CREATE)
			goto out;
	}

	/* Preferentially store the xattr as a SA for better performance */
	if (zfsvfs->z_use_sa && zp->z_is_sa &&
	    (zfsvfs->z_xattr_sa || (value == NULL && where & XATTR_IN_SA))) {
		error = zpl_xattr_set_sa(ip, name, value, size, flags, cr);
		if (error == 0) {
			/*
			 * Successfully put into SA, we need to clear the one
			 * in dir.
			 */
			if (where & XATTR_IN_DIR)
				zpl_xattr_set_dir(ip, name, NULL, 0, 0, cr);
			goto out;
		}
	}

	error = zpl_xattr_set_dir(ip, name, value, size, flags, cr);
	/*
	 * Successfully put into dir, we need to clear the one in SA.
	 */
	if (error == 0 && (where & XATTR_IN_SA))
		zpl_xattr_set_sa(ip, name, NULL, 0, 0, cr);
out:
	rw_exit(&zp->z_xattr_lock);
	zpl_exit(zfsvfs, FTAG);
out1:
	spl_fstrans_unmark(cookie);
	crfree(cr);
	ASSERT3S(error, <=, 0);

	return (error);
}

/*
 * Extended user attributes
 *
 * "Extended user attributes may be assigned to files and directories for
 * storing arbitrary additional information such as the mime type,
 * character set or encoding of a file.  The access permissions for user
 * attributes are defined by the file permission bits: read permission
 * is required to retrieve the attribute value, and writer permission is
 * required to change it.
 *
 * The file permission bits of regular files and directories are
 * interpreted differently from the file permission bits of special
 * files and symbolic links.  For regular files and directories the file
 * permission bits define access to the file's contents, while for
 * device special files they define access to the device described by
 * the special file.  The file permissions of symbolic links are not
 * used in access checks.  These differences would allow users to
 * consume filesystem resources in a way not controllable by disk quotas
 * for group or world writable special files and directories.
 *
 * For this reason, extended user attributes are allowed only for
 * regular files and directories, and access to extended user attributes
 * is restricted to the owner and to users with appropriate capabilities
 * for directories with the sticky bit set (see the chmod(1) manual page
 * for an explanation of the sticky bit)." - xattr(7)
 *
 * ZFS allows extended user attributes to be disabled administratively
 * by setting the 'xattr=off' property on the dataset.
 */

/*
 * Concatenate prefix + name into a NUL-terminated stack buffer.
 * Linux fs/xattr.c (import_xattr_name) caps the full xattr name at
 * XATTR_NAME_MAX before any handler runs, so XATTR_NAME_MAX + 1
 * bytes always fit.
 */
static inline void
zpl_xattr_join_name(char *buf, size_t buflen, const char *prefix,
    size_t prefix_len, const char *name, size_t name_len)
{
	ASSERT3U(prefix_len + name_len + 1, <=, buflen);

	memcpy(buf, prefix, prefix_len);
	memcpy(buf + prefix_len, name, name_len);
	buf[prefix_len + name_len] = '\0';
}

static int
__zpl_xattr_user_list(struct inode *ip, char *list, size_t list_size,
    const char *name, size_t name_len)
{
	return (ITOZSB(ip)->z_flags & ZSB_XATTR);
}
ZPL_XATTR_LIST_WRAPPER(zpl_xattr_user_list);

static int
__zpl_xattr_user_get(struct inode *ip, const char *name,
    void *value, size_t size)
{
	int error;
	/* xattr_resolve_name will do this for us if this is defined */
	if (ZFS_XA_NS_PREFIX_FORBIDDEN(name))
		return (-EINVAL);
	if (!(ITOZSB(ip)->z_flags & ZSB_XATTR))
		return (-EOPNOTSUPP);

	/*
	 * Try to look up the name with the namespace prefix first for
	 * compatibility with xattrs from this platform.  If that fails,
	 * try again without the namespace prefix for compatibility with
	 * other platforms.
	 */
	char xattr_name[XATTR_NAME_MAX + 1];

	zpl_xattr_join_name(xattr_name, sizeof (xattr_name),
	    XATTR_USER_PREFIX, XATTR_USER_PREFIX_LEN,
	    name, strlen(name));

	error = zpl_xattr_get(ip, xattr_name, value, size);
	if (error == -ENODATA)
		error = zpl_xattr_get(ip, name, value, size);

	return (error);
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_user_get);

static int
__zpl_xattr_user_set(const zidmap_t *idmap,
    struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	(void) idmap;
	int error = 0;
	/* xattr_resolve_name will do this for us if this is defined */
	if (ZFS_XA_NS_PREFIX_FORBIDDEN(name))
		return (-EINVAL);
	if (!(ITOZSB(ip)->z_flags & ZSB_XATTR))
		return (-EOPNOTSUPP);

	/*
	 * Remove alternate compat version of the xattr so we only set the
	 * version specified by the zfs_xattr_compat tunable.
	 *
	 * The following flags must be handled correctly:
	 *
	 *   XATTR_CREATE: fail if xattr already exists
	 *   XATTR_REPLACE: fail if xattr does not exist
	 */
	char prefixed_name[XATTR_NAME_MAX + 1];
	const char *clear_name, *set_name;

	zpl_xattr_join_name(prefixed_name, sizeof (prefixed_name),
	    XATTR_USER_PREFIX, XATTR_USER_PREFIX_LEN,
	    name, strlen(name));

	if (zfs_xattr_compat) {
		clear_name = prefixed_name;
		set_name = name;
	} else {
		clear_name = name;
		set_name = prefixed_name;
	}
	/*
	 * Clear the old value with the alternative name format, if it exists.
	 */
	error = zpl_xattr_set(ip, clear_name, NULL, 0, flags);
	/*
	 * XATTR_CREATE was specified and we failed to clear the xattr
	 * because it already exists.  Stop here.
	 */
	if (error == -EEXIST)
		return (error);
	/*
	 * If XATTR_REPLACE was specified and we succeeded to clear
	 * an xattr, we don't need to replace anything when setting
	 * the new value.  If we failed with -ENODATA that's fine,
	 * there was nothing to be cleared and we can ignore the error.
	 */
	if (error == 0)
		flags &= ~XATTR_REPLACE;
	/*
	 * Set the new value with the configured name format.
	 */
	return (zpl_xattr_set(ip, set_name, value, size, flags));
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_user_set);

static xattr_handler_t zpl_xattr_user_handler =
{
	.prefix	= XATTR_USER_PREFIX,
	.list	= zpl_xattr_user_list,
	.get	= zpl_xattr_user_get,
	.set	= zpl_xattr_user_set,
};

/*
 * Trusted extended attributes
 *
 * "Trusted extended attributes are visible and accessible only to
 * processes that have the CAP_SYS_ADMIN capability.  Attributes in this
 * class are used to implement mechanisms in user space (i.e., outside
 * the kernel) which keep information in extended attributes to which
 * ordinary processes should not have access." - xattr(7)
 */
static int
__zpl_xattr_trusted_list(struct inode *ip, char *list, size_t list_size,
    const char *name, size_t name_len)
{
	return (capable(CAP_SYS_ADMIN));
}
ZPL_XATTR_LIST_WRAPPER(zpl_xattr_trusted_list);

static int
__zpl_xattr_trusted_get(struct inode *ip, const char *name,
    void *value, size_t size)
{
	char xattr_name[XATTR_NAME_MAX + 1];

	if (!capable(CAP_SYS_ADMIN))
		return (-EACCES);

	zpl_xattr_join_name(xattr_name, sizeof (xattr_name),
	    XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN,
	    name, strlen(name));

	return (zpl_xattr_get(ip, xattr_name, value, size));
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_trusted_get);

static int
__zpl_xattr_trusted_set(const zidmap_t *idmap,
    struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	(void) idmap;
	char xattr_name[XATTR_NAME_MAX + 1];

	if (!capable(CAP_SYS_ADMIN))
		return (-EACCES);

	zpl_xattr_join_name(xattr_name, sizeof (xattr_name),
	    XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN,
	    name, strlen(name));

	return (zpl_xattr_set(ip, xattr_name, value, size, flags));
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_trusted_set);

static xattr_handler_t zpl_xattr_trusted_handler = {
	.prefix	= XATTR_TRUSTED_PREFIX,
	.list	= zpl_xattr_trusted_list,
	.get	= zpl_xattr_trusted_get,
	.set	= zpl_xattr_trusted_set,
};

/*
 * Extended security attributes
 *
 * "The security attribute namespace is used by kernel security modules,
 * such as Security Enhanced Linux, and also to implement file
 * capabilities (see capabilities(7)).  Read and write access
 * permissions to security attributes depend on the policy implemented
 * for each security attribute by the security module.  When no security
 * module is loaded, all processes have read access to extended security
 * attributes, and write access is limited to processes that have the
 * CAP_SYS_ADMIN capability." - xattr(7)
 */
static int
__zpl_xattr_security_list(struct inode *ip, char *list, size_t list_size,
    const char *name, size_t name_len)
{
	return (1);
}
ZPL_XATTR_LIST_WRAPPER(zpl_xattr_security_list);

static int
__zpl_xattr_security_get(struct inode *ip, const char *name,
    void *value, size_t size)
{
	char xattr_name[XATTR_NAME_MAX + 1];

	zpl_xattr_join_name(xattr_name, sizeof (xattr_name),
	    XATTR_SECURITY_PREFIX, XATTR_SECURITY_PREFIX_LEN,
	    name, strlen(name));

	return (zpl_xattr_get(ip, xattr_name, value, size));
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_security_get);

static int
__zpl_xattr_security_set(const zidmap_t *idmap,
    struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	(void) idmap;
	char xattr_name[XATTR_NAME_MAX + 1];

	zpl_xattr_join_name(xattr_name, sizeof (xattr_name),
	    XATTR_SECURITY_PREFIX, XATTR_SECURITY_PREFIX_LEN,
	    name, strlen(name));

	return (zpl_xattr_set(ip, xattr_name, value, size, flags));
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_security_set);

static int
zpl_xattr_security_init_impl(struct inode *ip, const struct xattr *xattrs,
    void *fs_info)
{
	const struct xattr *xattr;
	int error = 0;

	for (xattr = xattrs; xattr->name != NULL; xattr++) {
		error = __zpl_xattr_security_set(NULL, ip,
		    xattr->name, xattr->value, xattr->value_len, 0);

		if (error < 0)
			break;
	}

	return (error);
}

int
zpl_xattr_security_init(struct inode *ip, struct inode *dip,
    const struct qstr *qstr)
{
	return security_inode_init_security(ip, dip, qstr,
	    &zpl_xattr_security_init_impl, NULL);
}

/*
 * Security xattr namespace handlers.
 */
static xattr_handler_t zpl_xattr_security_handler = {
	.prefix	= XATTR_SECURITY_PREFIX,
	.list	= zpl_xattr_security_list,
	.get	= zpl_xattr_security_get,
	.set	= zpl_xattr_security_set,
};

/*
 * Extended system attributes
 *
 * "Extended system attributes are used by the kernel to store system
 * objects such as Access Control Lists.  Read and write access permissions
 * to system attributes depend on the policy implemented for each system
 * attribute implemented by filesystems in the kernel." - xattr(7)
 */
#ifdef CONFIG_FS_POSIX_ACL
/*
 * Give an inode the mode that goes with its POSIX access ACL.
 *
 * With a trivial native ACL the change goes through zfs_setattr(), which
 * rebuilds the native ACL for the new mode.  Two things about a chmod(2)
 * do not apply:
 *
 * - Its set-id policy (ATTR_NOSETIDCHECK).  The caller was allowed to set
 *   the ACL, and only the permission bits of the mode come from it.  The
 *   other bits are sampled from i_mode here, just before zfs_setattr(),
 *   not when the ACL's mode was worked out: a write by another user that
 *   completed before the sample has cleared the set-id bits there.  One
 *   that overlaps it can still have its clear undone.
 *
 * - Its log record (ATTR_NOZIL), unless changes to xattrs kept as system
 *   attributes are logged.  Otherwise replay finds an ACL kept that way as
 *   it last reached the disk, with its mode.  One kept in the xattr
 *   directory is handled alike, as before, though its contents are logged.
 *
 * A native ACL is not trivial only if another platform set it, or set
 * inheritable ACEs on a parent directory: zfs_setattr() would discard or
 * refuse such an ACL (aclmode).  For those inodes, as always, the mode
 * alone is updated, and the update is not logged.
 */
static int
zpl_set_posix_acl_mode(struct inode *ip, umode_t mode, const zidmap_t *idmap)
{
	znode_t *zp = ITOZ(ip);
	vattr_t vap = { 0 };
	cred_t *cr = CRED();
	fstrans_cookie_t cookie;
	int flags = ATTR_NOSETIDCHECK;
	int error;

	mode = (ip->i_mode & ~S_IRWXUGO) | (mode & S_IRWXUGO);

	if (!(zp->z_pflags & ZFS_ACL_TRIVIAL)) {
		zp->z_mode = ip->i_mode = mode;
		zpl_inode_set_ctime_to_ts(ip, current_time(ip));
		atomic_inc_64(&zp->z_seq);
		zfs_mark_inode_dirty(ip);
		return (0);
	}

	if (!zpl_acl_mode_logged(ip))
		flags |= ATTR_NOZIL;

	vap.va_mask = ATTR_MODE;
	vap.va_mode = mode;
	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_setattr_idmap(zp, &vap, flags, cr, idmap);
	spl_fstrans_unmark(cookie);
	crfree(cr);

	return (error);
}

int
zpl_set_posix_acl(struct inode *ip, struct posix_acl *acl, int type,
    const zidmap_t *idmap)
{
	const char *name;
	char *value = NULL;
	char *old = NULL;
	boolean_t chmod;
	umode_t mode = ip->i_mode;
	int error = 0;
	int oldsize = 0;
	size_t size = 0;

	if (S_ISLNK(ip->i_mode))
		return (-EOPNOTSUPP);

	switch (type) {
	case ACL_TYPE_ACCESS:
		name = XATTR_NAME_POSIX_ACL_ACCESS;
		if (acl) {
			error = posix_acl_equiv_mode(acl, &mode);
			if (error < 0)
				return (error);
			if (error == 0)
				acl = NULL;
		}
		break;

	case ACL_TYPE_DEFAULT:
		name = XATTR_NAME_POSIX_ACL_DEFAULT;
		if (!S_ISDIR(ip->i_mode))
			return (acl ? -EACCES : 0);
		break;

	default:
		return (-EINVAL);
	}

	/*
	 * The mode and the ACL are separate changes and separate log
	 * records.  A mode that comes with an ACL is set after the ACL is
	 * stored, and a mode that replaces one is set before the ACL is
	 * removed, so that the log never has the ACL's mask as group
	 * permissions ahead of the ACL, or behind its removal.  An ACL
	 * brings permission bits only.
	 */
	chmod = ((mode ^ ip->i_mode) & S_IRWXUGO) != 0;
	if (acl == NULL && chmod) {
		error = zpl_set_posix_acl_mode(ip, mode, idmap);
		if (error)
			return (error);
	}

	/*
	 * Setting the mode after the ACL can still fail, on a file made
	 * immutable meanwhile for instance.  Keep what is stored now, to
	 * put it back then.
	 */
	if (acl && chmod) {
		oldsize = zpl_xattr_get(ip, name, NULL, 0);
		if (oldsize > 0) {
			old = kmem_alloc(oldsize, KM_SLEEP);
			error = zpl_xattr_get(ip, name, old, oldsize);
			if (error != oldsize) {
				kmem_free(old, oldsize);
				return (error < 0 ? error : -EIO);
			}
		} else if (oldsize != -ENODATA && oldsize != 0) {
			return (oldsize);
		} else {
			oldsize = 0;
		}
	}

	if (acl) {
		size = posix_acl_xattr_size(acl->a_count);
		value = kmem_alloc(size, KM_SLEEP);

		error = zpl_acl_to_xattr(acl, value, size);
		if (error < 0) {
			kmem_free(value, size);
			if (old)
				kmem_free(old, oldsize);
			return (error);
		}
	}

	error = zpl_xattr_set(ip, name, value, size, 0);
	if (value)
		kmem_free(value, size);
	if (error) {
		/*
		 * The change may have reached the xattr all the same, or
		 * in part.  Have the next reader fetch what is stored.
		 */
		forget_cached_acl(ip, type);
		if (old)
			kmem_free(old, oldsize);
		return (error);
	}

	if (acl)
		set_cached_acl(ip, type, acl);
	else
		forget_cached_acl(ip, type);

	if (acl && chmod) {
		error = zpl_set_posix_acl_mode(ip, mode, idmap);
		if (error) {
			/*
			 * Put back the ACL that was stored, or none, so
			 * that the mode and the ACL are as they were.
			 * The log then has the new ACL and what replaces
			 * it, in that order, and no mode.  If this fails
			 * as well, the new ACL stays without its mode;
			 * or, with xattr=dir and an earlier ACL, one that
			 * was emptied and not written, and cannot be read.
			 */
			(void) zpl_xattr_set(ip, name, old, oldsize, 0);
			forget_cached_acl(ip, type);
		}
	}
	if (old)
		kmem_free(old, oldsize);

	return (error);
}

struct posix_acl *
zpl_get_posix_acl(struct inode *ip, int type)
{
	struct posix_acl *acl;
	void *value = NULL;
	const char *name;

	switch (type) {
	case ACL_TYPE_ACCESS:
		name = XATTR_NAME_POSIX_ACL_ACCESS;
		break;
	case ACL_TYPE_DEFAULT:
		name = XATTR_NAME_POSIX_ACL_DEFAULT;
		break;
	default:
		return (ERR_PTR(-EINVAL));
	}

	int size = zpl_xattr_get(ip, name, NULL, 0);
	if (size > 0) {
		value = kmem_alloc(size, KM_SLEEP);
		size = zpl_xattr_get(ip, name, value, size);
	}

	if (size > 0) {
		acl = zpl_acl_from_xattr(value, size);
	} else if (size == -ENODATA || size == -ENOSYS) {
		acl = NULL;
	} else {
		acl = ERR_PTR(-EIO);
	}

	if (size > 0)
		kmem_free(value, size);

	return (acl);
}

/*
 * Apply the umask or the parent's default ACL to an inode that has been
 * created with the requested mode.  Every create used to work this way;
 * zpl_prepare_acl() explains when one still does.  The mode change is not
 * logged.
 */
static int
zpl_init_acl(struct inode *ip, struct inode *dir, const zidmap_t *idmap)
{
	struct posix_acl *acl = NULL;
	int error = 0;

	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (0);

	if (!S_ISLNK(ip->i_mode)) {
		acl = zpl_get_posix_acl(dir, ACL_TYPE_DEFAULT);
		if (IS_ERR(acl))
			return (PTR_ERR(acl));
		if (!acl) {
			ITOZ(ip)->z_mode = (ip->i_mode &= ~current_umask());
			zpl_inode_set_ctime_to_ts(ip, current_time(ip));
			atomic_inc_64(&ITOZ(ip)->z_seq);
			zfs_mark_inode_dirty(ip);
			return (0);
		}
	}

	if (acl) {
		umode_t mode;

		if (S_ISDIR(ip->i_mode)) {
			error = zpl_set_posix_acl(ip, acl, ACL_TYPE_DEFAULT,
			    idmap);
			if (error)
				goto out;
		}

		mode = ip->i_mode;
		error = __posix_acl_create(&acl, GFP_KERNEL, &mode);
		if (error >= 0) {
			ip->i_mode = ITOZ(ip)->z_mode = mode;
			atomic_inc_64(&ITOZ(ip)->z_seq);
			zfs_mark_inode_dirty(ip);
			if (error > 0) {
				error = zpl_set_posix_acl(ip, acl,
				    ACL_TYPE_ACCESS, idmap);
			}
		}
	}
out:
	zpl_posix_acl_release(acl);

	return (error);
}

/*
 * Work out, before an inode is created, the mode that the umask or the
 * parent's default ACL gives it, so that it is created and logged with
 * that mode.  zpl_apply_acl() stores the ACLs once the inode exists.
 *
 * Inheritable NFSv4 ACEs on the directory, which only another platform
 * can have set, are combined with whatever mode the inode is created
 * with.  Such a directory keeps the order that has always applied to it:
 * the inode is created with the requested mode, and zpl_apply_acl() calls
 * zpl_init_acl().
 */
int
zpl_prepare_acl(struct inode *dir, umode_t *mode, zpl_acl_init_t *init)
{
	int error;

	if (ITOZSB(dir)->z_acl_type != ZFS_ACLTYPE_POSIX || S_ISLNK(*mode))
		return (0);

	if (ITOZ(dir)->z_pflags & ZFS_INHERIT_ACE) {
		init->after_create = B_TRUE;
		return (0);
	}

	init->default_acl = zpl_get_posix_acl(dir, ACL_TYPE_DEFAULT);
	if (IS_ERR(init->default_acl)) {
		error = PTR_ERR(init->default_acl);
		init->default_acl = NULL;
		return (error);
	}

	if (!init->default_acl) {
		*mode &= ~current_umask();
		return (0);
	}

	/*
	 * __posix_acl_create() replaces the ACL it is given with a copy
	 * that it has fitted to the mode.  Only a directory keeps the
	 * default ACL as well.
	 */
	if (S_ISDIR(*mode)) {
		init->access_acl = posix_acl_dup(init->default_acl);
	} else {
		init->access_acl = init->default_acl;
		init->default_acl = NULL;
	}
	error = __posix_acl_create(&init->access_acl, GFP_KERNEL, mode);
	if (error < 0) {
		zpl_release_acl(init);
		return (error);
	}
	if (error == 0) {
		zpl_posix_acl_release(init->access_acl);
		init->access_acl = NULL;
	}

	return (0);
}

int
zpl_apply_acl(struct inode *ip, struct inode *dir,
    const zpl_acl_init_t *init, const zidmap_t *idmap)
{
	int error;

	if (init->after_create)
		return (zpl_init_acl(ip, dir, idmap));

	if (init->default_acl) {
		error = zpl_set_posix_acl(ip, init->default_acl,
		    ACL_TYPE_DEFAULT, idmap);
		if (error)
			return (error);
	}
	if (init->access_acl) {
		error = zpl_set_posix_acl(ip, init->access_acl,
		    ACL_TYPE_ACCESS, idmap);
		if (error)
			return (error);
	}

	/*
	 * Every commit writes the create, with the mode these ACLs give.
	 * Where replay of later ACL changes is supported, see
	 * zpl_acl_mode_logged(), have every commit write the ACLs' records
	 * too, so that a commit of the parent cannot leave the inode with
	 * that mode and without its ACLs.  Whatever else the inode has
	 * pending goes with them.
	 */
	if ((init->default_acl || init->access_acl) &&
	    zpl_acl_mode_logged(ip))
		zil_async_to_sync(ITOZSB(ip)->z_log, ITOZ(ip)->z_id);

	return (0);
}

void
zpl_release_acl(zpl_acl_init_t *init)
{
	zpl_posix_acl_release(init->default_acl);
	zpl_posix_acl_release(init->access_acl);
	init->default_acl = NULL;
	init->access_acl = NULL;
}

int
zpl_chmod_acl(struct inode *ip, const zidmap_t *idmap)
{
	struct posix_acl *acl;
	int error;

	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (0);

	if (S_ISLNK(ip->i_mode))
		return (-EOPNOTSUPP);

	acl = zpl_get_posix_acl(ip, ACL_TYPE_ACCESS);
	if (IS_ERR(acl) || !acl)
		return (PTR_ERR(acl));

	error = __posix_acl_chmod(&acl, GFP_KERNEL, ip->i_mode);
	if (!error)
		error = zpl_set_posix_acl(ip, acl, ACL_TYPE_ACCESS, idmap);

	zpl_posix_acl_release(acl);

	return (error);
}

static int
__zpl_xattr_acl_list_access(struct inode *ip, char *list, size_t list_size,
    const char *name, size_t name_len)
{
	char *xattr_name = XATTR_NAME_POSIX_ACL_ACCESS;
	size_t xattr_size = sizeof (XATTR_NAME_POSIX_ACL_ACCESS);

	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (0);

	if (list && xattr_size <= list_size)
		memcpy(list, xattr_name, xattr_size);

	return (xattr_size);
}
ZPL_XATTR_LIST_WRAPPER(zpl_xattr_acl_list_access);

static int
__zpl_xattr_acl_list_default(struct inode *ip, char *list, size_t list_size,
    const char *name, size_t name_len)
{
	char *xattr_name = XATTR_NAME_POSIX_ACL_DEFAULT;
	size_t xattr_size = sizeof (XATTR_NAME_POSIX_ACL_DEFAULT);

	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (0);

	if (list && xattr_size <= list_size)
		memcpy(list, xattr_name, xattr_size);

	return (xattr_size);
}
ZPL_XATTR_LIST_WRAPPER(zpl_xattr_acl_list_default);

static int
__zpl_xattr_acl_get_access(struct inode *ip, const char *name,
    void *buffer, size_t size)
{
	struct posix_acl *acl;
	int type = ACL_TYPE_ACCESS;
	int error;
	/* xattr_resolve_name will do this for us if this is defined */
	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (-EOPNOTSUPP);

	acl = zpl_get_posix_acl(ip, type);
	if (IS_ERR(acl))
		return (PTR_ERR(acl));
	if (acl == NULL)
		return (-ENODATA);

	error = zpl_acl_to_xattr(acl, buffer, size);
	zpl_posix_acl_release(acl);

	return (error);
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_acl_get_access);

static int
__zpl_xattr_acl_get_default(struct inode *ip, const char *name,
    void *buffer, size_t size)
{
	struct posix_acl *acl;
	int type = ACL_TYPE_DEFAULT;
	int error;
	/* xattr_resolve_name will do this for us if this is defined */
	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (-EOPNOTSUPP);

	acl = zpl_get_posix_acl(ip, type);
	if (IS_ERR(acl))
		return (PTR_ERR(acl));
	if (acl == NULL)
		return (-ENODATA);

	error = zpl_acl_to_xattr(acl, buffer, size);
	zpl_posix_acl_release(acl);

	return (error);
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_acl_get_default);

static int
__zpl_xattr_acl_set_access(const zidmap_t *idmap,
    struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	struct posix_acl *acl;
	int type = ACL_TYPE_ACCESS;
	int error = 0;
	/* xattr_resolve_name will do this for us if this is defined */
	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (-EOPNOTSUPP);

	if (!zpl_inode_owner_or_capable(idmap, ip))
		return (-EPERM);

	if (value) {
		acl = zpl_acl_from_xattr(value, size);
		if (IS_ERR(acl))
			return (PTR_ERR(acl));
		else if (acl) {
			error = posix_acl_valid(ip->i_sb->s_user_ns, acl);
			if (error) {
				zpl_posix_acl_release(acl);
				return (error);
			}
		}
	} else {
		acl = NULL;
	}
	error = zpl_set_posix_acl(ip, acl, type, idmap);
	zpl_posix_acl_release(acl);

	return (error);
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_acl_set_access);

static int
__zpl_xattr_acl_set_default(const zidmap_t *idmap,
    struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	struct posix_acl *acl;
	int type = ACL_TYPE_DEFAULT;
	int error = 0;
	/* xattr_resolve_name will do this for us if this is defined */
	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_POSIX)
		return (-EOPNOTSUPP);

	if (!zpl_inode_owner_or_capable(idmap, ip))
		return (-EPERM);

	if (value) {
		acl = zpl_acl_from_xattr(value, size);
		if (IS_ERR(acl))
			return (PTR_ERR(acl));
		else if (acl) {
			error = posix_acl_valid(ip->i_sb->s_user_ns, acl);
			if (error) {
				zpl_posix_acl_release(acl);
				return (error);
			}
		}
	} else {
		acl = NULL;
	}

	error = zpl_set_posix_acl(ip, acl, type, idmap);
	zpl_posix_acl_release(acl);

	return (error);
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_acl_set_default);

/*
 * ACL access xattr namespace handlers.
 *
 * Use .name instead of .prefix when available. xattr_resolve_name will match
 * whole name and reject anything that has .name only as prefix.
 */
static xattr_handler_t zpl_xattr_acl_access_handler = {
	.name	= XATTR_NAME_POSIX_ACL_ACCESS,
	.list	= zpl_xattr_acl_list_access,
	.get	= zpl_xattr_acl_get_access,
	.set	= zpl_xattr_acl_set_access,
	.flags	= ACL_TYPE_ACCESS,
};

/*
 * ACL default xattr namespace handlers.
 *
 * Use .name instead of .prefix. xattr_resolve_name will match whole name and
 * reject anything that has .name only as prefix.
 */
static xattr_handler_t zpl_xattr_acl_default_handler = {
	.name	= XATTR_NAME_POSIX_ACL_DEFAULT,
	.list	= zpl_xattr_acl_list_default,
	.get	= zpl_xattr_acl_get_default,
	.set	= zpl_xattr_acl_set_default,
	.flags	= ACL_TYPE_DEFAULT,
};

#endif /* CONFIG_FS_POSIX_ACL */

#define	ACEI4_SPECIAL_WHO	1
#define	ACE4_SPECIAL_OWNER	1
#define	ACE4_SPECIAL_GROUP	2
#define	ACE4_SPECIAL_EVERYONE	3
#define	NFS41ACL_MAX_ACES	MAX_ACL_ENTRIES
#define	NFS41_FLAGS		(ACE_DIRECTORY_INHERIT_ACE| \
				ACE_FILE_INHERIT_ACE| \
				ACE_NO_PROPAGATE_INHERIT_ACE| \
				ACE_INHERIT_ONLY_ACE| \
				ACE_INHERITED_ACE| \
				ACE_IDENTIFIER_GROUP)

/*
 * Macros for sanity checks related to XDR and ACL buffer sizes
 */
#define	ACE4ELEM		5
#define	ACE4SIZE		(ACE4ELEM * sizeof (u32))
#define	XDRBASE			(2 * sizeof (u32))

#define	ACES_TO_XDRSIZE(x)	(XDRBASE + ((x) * ACE4SIZE))
#define	XDRSIZE_TO_ACES(x)	(((x) - XDRBASE) / ACE4SIZE)
#define	XDRSIZE_IS_VALID(x)	(((x) >= XDRBASE) && \
				((((x) - XDRBASE) % ACE4SIZE) == 0))

static int
__zpl_xattr_nfs41acl_list(struct inode *ip, char *list, size_t list_size,
    const char *name, size_t name_len)
{
	char *xattr_name = NFS41ACL_XATTR;
	size_t xattr_size = sizeof (NFS41ACL_XATTR);

	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_NFSV4)
		return (0);

	if (list && xattr_size <= list_size)
		memcpy(list, xattr_name, xattr_size);

	return (xattr_size);
}
ZPL_XATTR_LIST_WRAPPER(zpl_xattr_nfs41acl_list);

static int
acep_to_nfsace4i(const ace_t *acep, u32 *xattrbuf)
{
	u32 who = 0, iflag = 0;

	switch (acep->a_flags & ACE_TYPE_FLAGS) {
	case ACE_OWNER:
		iflag = ACEI4_SPECIAL_WHO;
		who = ACE4_SPECIAL_OWNER;
		break;

	case ACE_GROUP|ACE_IDENTIFIER_GROUP:
		iflag = ACEI4_SPECIAL_WHO;
		who = ACE4_SPECIAL_GROUP;
		break;

	case ACE_EVERYONE:
		iflag = ACEI4_SPECIAL_WHO;
		who = ACE4_SPECIAL_EVERYONE;
		break;

	case ACE_IDENTIFIER_GROUP:
	case 0:
		who = acep->a_who;
		break;

	default:
		dprintf("Unknown ACE_TYPE_FLAG 0x%08x\n",
		    acep->a_flags & ACE_TYPE_FLAGS);
		return (-EINVAL);
	}

	*xattrbuf++ = htonl(acep->a_type);
	*xattrbuf++ = htonl(acep->a_flags & NFS41_FLAGS);
	*xattrbuf++ = htonl(iflag);
	*xattrbuf++ = htonl(acep->a_access_mask);
	*xattrbuf++ = htonl(who);

	return (0);
}

static int
zfsacl_to_nfsacl41i(const vsecattr_t vsecp, u32 *xattrbuf)
{
	int i, error = 0;
	ace_t *acep = NULL;

	*xattrbuf++ = htonl(vsecp.vsa_aclflags);
	*xattrbuf++ = htonl(vsecp.vsa_aclcnt);

	for (i = 0; i < vsecp.vsa_aclcnt; i++, xattrbuf += ACE4ELEM) {
		acep = vsecp.vsa_aclentp + (i * sizeof (ace_t));

		error = acep_to_nfsace4i(acep, xattrbuf);
		if (error)
			break;
	}

	return (error);
}

static int
nfsace4i_to_acep(const u32 *xattrbuf, ace_t *acep)
{
	u32 iflag, id;

	acep->a_type = ntohl(*(xattrbuf++));
	acep->a_flags = ntohl(*(xattrbuf++)) & NFS41_FLAGS;
	iflag = ntohl(*(xattrbuf++));
	acep->a_access_mask = ntohl(*(xattrbuf++));
	id = ntohl(*(xattrbuf++));

	if (iflag & ACEI4_SPECIAL_WHO) {
		switch (id) {
		case ACE4_SPECIAL_OWNER:
			acep->a_flags |= ACE_OWNER;
			acep->a_who = -1;
			break;

		case ACE4_SPECIAL_GROUP:
			acep->a_flags |= (ACE_GROUP | ACE_IDENTIFIER_GROUP);
			acep->a_who = -1;
			break;

		case ACE4_SPECIAL_EVERYONE:
			acep->a_flags |= ACE_EVERYONE;
			acep->a_who = -1;
			break;

		default:
			dprintf("Unknown id 0x%08x\n", id);
			return (-EINVAL);
		}
	} else {
		acep->a_who = id;
	}

	return (0);
}

static int
nfsacl41i_to_zfsacl(const u32 *xattrbuf, size_t bufsz, vsecattr_t *vsecp)
{
	int error;
	int i;

	vsecp->vsa_aclflags = ntohl(*(xattrbuf++));
	vsecp->vsa_aclcnt = ntohl(*(xattrbuf++));
	bufsz -= (2 * sizeof (u32));
	vsecp->vsa_aclentsz = vsecp->vsa_aclcnt * sizeof (ace_t);

	if (bufsz != (vsecp->vsa_aclcnt * ACE4SIZE)) {
		dprintf("Embedded ACL count [%d] is not equal to "
		    "what can fit in provided buffer size: %zu\n",
		    vsecp->vsa_aclcnt, bufsz);
		return (-ERANGE);
	}

	vsecp->vsa_aclentp = kmem_alloc(vsecp->vsa_aclentsz, KM_SLEEP);

	for (i = 0; i < vsecp->vsa_aclcnt; i++, xattrbuf += ACE4ELEM) {
		ace_t *acep = vsecp->vsa_aclentp + (i * sizeof (ace_t));

		error = nfsace4i_to_acep(xattrbuf, acep);
		if (error) {
			kmem_free(vsecp->vsa_aclentp, vsecp->vsa_aclentsz);
			return (error);
		}
	}

	return (0);
}

static int
__zpl_xattr_nfs41acl_get(struct inode *ip, const char *name,
    void *buffer, size_t size)
{
	vsecattr_t vsecp = {0};
	cred_t *cr = CRED();
	int ret, fl;
	size_t xdr_size;

	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_NFSV4)
		return (-EOPNOTSUPP);

	if (size == 0) {
		/*
		 * API user may send 0 size so that we
		 * return size of buffer needed for ACL.
		 */
		crhold(cr);
		vsecp.vsa_mask = VSA_ACECNT;
		ret = -zfs_getsecattr(ITOZ(ip), &vsecp, ATTR_NOACLCHECK, cr);
		if (ret) {
			return (ret);
		}
		crfree(cr);
		ret = ACES_TO_XDRSIZE(vsecp.vsa_aclcnt);
		return (ret);
	}

	vsecp.vsa_mask = VSA_ACE_ALLTYPES | VSA_ACECNT | VSA_ACE |
	    VSA_ACE_ACLFLAGS;

	crhold(cr);
	fl = capable(CAP_DAC_OVERRIDE) ? ATTR_NOACLCHECK : 0;
	ret = -zfs_getsecattr(ITOZ(ip), &vsecp, fl, cr);
	crfree(cr);

	if (ret)
		return (ret);

	if (vsecp.vsa_aclcnt == 0) {
		ret = -ENODATA;
		goto nfs4acl_get_out;
	}

	xdr_size = ACES_TO_XDRSIZE(vsecp.vsa_aclcnt);
	if (xdr_size > size) {
		ret = -ERANGE;
		goto nfs4acl_get_out;
	}

	ret = zfsacl_to_nfsacl41i(vsecp, (u32 *)buffer);
	if (ret == 0)
		ret = xdr_size;

nfs4acl_get_out:
	kmem_free(vsecp.vsa_aclentp, vsecp.vsa_aclentsz);

	return (ret);
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_nfs41acl_get);

static int
__zpl_xattr_nfs41acl_set(zidmap_t *mnt_ns,
    struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	(void) mnt_ns;
	cred_t *cr = CRED();
	int error, fl, naces;
	vsecattr_t vsecp = { .vsa_mask = (VSA_ACE | VSA_ACE_ACLFLAGS) };

	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_NFSV4)
		return (-EOPNOTSUPP);

	if (value == NULL && size == 0) {
		crhold(cr);
		error = zfs_stripacl(ITOZ(ip), cr);
		crfree(cr);
		return (error);
	}

	/* xdr data is 4-byte aligned */
	if (((ulong_t)value % 4) != 0) {
		return (-EINVAL);
	}

	naces = XDRSIZE_TO_ACES(size);
	if (naces > NFS41ACL_MAX_ACES) {
		return (-E2BIG);
	}

	if (!XDRSIZE_IS_VALID(size)) {
		return (-EINVAL);
	}

	error = nfsacl41i_to_zfsacl((u32 *)value, size, &vsecp);
	if (error)
		return (error);

	crhold(cr);
	fl = capable(CAP_DAC_OVERRIDE) ? ATTR_NOACLCHECK : 0;
	error = -zfs_setsecattr(ITOZ(ip), &vsecp, fl, cr);
	crfree(cr);

	kmem_free(vsecp.vsa_aclentp, vsecp.vsa_aclentsz);
	return (error);
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_nfs41acl_set);

/*
 * ACL access xattr namespace handlers.
 *
 * Use .name instead of .prefix when available. xattr_resolve_name will match
 * whole name and reject anything that has .name only as prefix.
 */
xattr_handler_t zpl_xattr_nfs41acl_handler =
{
	.name	= NFS41ACL_XATTR,
	.list	= zpl_xattr_nfs41acl_list,
	.get	= zpl_xattr_nfs41acl_get,
	.set	= zpl_xattr_nfs41acl_set,
};

/*
 * system.nfs4_acl is the name and the format the NFS client gives the same
 * ACL (an XDR array of nfsace4, RFC 8881 section 6.2.1), so nfs4_getfacl(1)
 * and nfs4_setfacl(1) work on both.  The type, flag and mask values of ace_t
 * are those of nfsace4 (6.2.1.1, 6.2.1.3, 6.2.1.4), less the retention bits
 * ZFS has no place for.  There is no idmapper here: who is OWNER@, GROUP@,
 * EVERYONE@ or a number in the caller's user namespace; the other special
 * identifiers of 6.2.1.5 cannot be stored.  A mount's idmapping
 * does not reach the get handler, so ids read on an idmapped mount are those
 * of the file system, and setting is refused rather than storing the wrong
 * id.
 */
#define	NFS4ACL_FLAGS		0xff
#define	NFS4ACL_WHO_MAX		16

#ifndef HAVE_IOPS_NFS4_ACL
static int
__zpl_xattr_nfs4acl_list(struct inode *ip, char *list, size_t list_size,
    const char *name, size_t name_len)
{
	(void) list, (void) list_size, (void) name, (void) name_len;
	return (ITOZSB(ip)->z_acl_type == ZFS_ACLTYPE_NFSV4);
}
ZPL_XATTR_LIST_WRAPPER(zpl_xattr_nfs4acl_list);

static int
nfs4acl_who(const ace_t *ace, char *who)
{
	switch (ace->a_flags & ACE_TYPE_FLAGS) {
	case ACE_OWNER:
		return (scnprintf(who, NFS4ACL_WHO_MAX, "OWNER@"));
	case ACE_GROUP | ACE_IDENTIFIER_GROUP:
		return (scnprintf(who, NFS4ACL_WHO_MAX, "GROUP@"));
	case ACE_EVERYONE:
		return (scnprintf(who, NFS4ACL_WHO_MAX, "EVERYONE@"));
	case ACE_IDENTIFIER_GROUP:
		return (scnprintf(who, NFS4ACL_WHO_MAX, "%u",
		    from_kgid_munged(current_user_ns(),
		    SGID_TO_KGID(ace->a_who))));
	case 0:
		return (scnprintf(who, NFS4ACL_WHO_MAX, "%u",
		    from_kuid_munged(current_user_ns(),
		    SUID_TO_KUID(ace->a_who))));
	default:
		return (-EINVAL);
	}
}

#endif /* !HAVE_IOPS_NFS4_ACL */

/* RFC 8881 6.2.1.5: ACE4_IDENTIFIER_GROUP is zero on special identifiers. */
static uint32_t
nfs4acl_flags(const ace_t *ace)
{
	uint32_t flags = ace->a_flags & NFS4ACL_FLAGS;

	if (ace->a_flags & (ACE_OWNER | ACE_GROUP | ACE_EVERYONE))
		flags &= ~ACE_IDENTIFIER_GROUP;
	return (flags);
}

#ifndef HAVE_IOPS_NFS4_ACL
static void
nfs4acl_put(char **p, uint32_t val)
{
	__be32 be = cpu_to_be32(val);

	memcpy(*p, &be, sizeof (be));
	*p += sizeof (be);
}

static uint32_t
nfs4acl_get(const char **p)
{
	__be32 be;

	memcpy(&be, *p, sizeof (be));
	*p += sizeof (be);
	return (be32_to_cpu(be));
}

static int
__zpl_xattr_nfs4acl_get(struct inode *ip, const char *name, void *buffer,
    size_t size)
{
	vsecattr_t vsec = {
		.vsa_mask = VSA_ACE | VSA_ACECNT | VSA_ACE_ALLTYPES
	};
	char who[NFS4ACL_WHO_MAX];
	fstrans_cookie_t cookie;
	cred_t *cr = CRED();
	const ace_t *aces;
	size_t len = 4;
	char *p = buffer;
	int error, n;

	if (strcmp(name, "") != 0)
		return (-EINVAL);
	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_NFSV4)
		return (-EOPNOTSUPP);

	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_getsecattr(ITOZ(ip), &vsec, 0, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	if (error != 0)
		return (error);

	aces = vsec.vsa_aclentp;
	for (int i = 0; i < vsec.vsa_aclcnt; i++) {
		if ((n = nfs4acl_who(&aces[i], who)) < 0) {
			error = n;
			goto out;
		}
		len += 4 * sizeof (uint32_t) + roundup(n, 4);
	}

	if (size == 0) {
		error = len;
		goto out;
	}
	if (len > size) {
		error = -ERANGE;
		goto out;
	}

	nfs4acl_put(&p, vsec.vsa_aclcnt);
	for (int i = 0; i < vsec.vsa_aclcnt; i++) {
		n = nfs4acl_who(&aces[i], who);
		nfs4acl_put(&p, aces[i].a_type);
		nfs4acl_put(&p, nfs4acl_flags(&aces[i]));
		nfs4acl_put(&p, aces[i].a_access_mask);
		nfs4acl_put(&p, n);
		memset(p, 0, roundup(n, 4));
		memcpy(p, who, n);
		p += roundup(n, 4);
	}
	error = len;
out:
	kmem_free(vsec.vsa_aclentp, vsec.vsa_aclentsz);
	return (error);
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_nfs4acl_get);

static int
nfs4acl_parse_who(const char *who, uint32_t len, ace_t *ace)
{
	char num[NFS4ACL_WHO_MAX];
	uint32_t id;

	if (len == 6 && memcmp(who, "OWNER@", 6) == 0) {
		ace->a_flags = (ace->a_flags & ~ACE_IDENTIFIER_GROUP) |
		    ACE_OWNER;
		ace->a_who = -1;
		return (0);
	}
	if (len == 6 && memcmp(who, "GROUP@", 6) == 0) {
		ace->a_flags |= ACE_GROUP | ACE_IDENTIFIER_GROUP;
		ace->a_who = -1;
		return (0);
	}
	if (len == 9 && memcmp(who, "EVERYONE@", 9) == 0) {
		ace->a_flags = (ace->a_flags & ~ACE_IDENTIFIER_GROUP) |
		    ACE_EVERYONE;
		ace->a_who = -1;
		return (0);
	}

	if (len == 0 || len >= sizeof (num))
		return (-EINVAL);
	memcpy(num, who, len);
	num[len] = '\0';
	if (kstrtou32(num, 10, &id) != 0)
		return (-EINVAL);

	if (ace->a_flags & ACE_IDENTIFIER_GROUP) {
		kgid_t gid = make_kgid(current_user_ns(), id);

		if (!gid_valid(gid))
			return (-EINVAL);
		ace->a_who = KGID_TO_SGID(gid);
	} else {
		kuid_t uid = make_kuid(current_user_ns(), id);

		if (!uid_valid(uid))
			return (-EINVAL);
		ace->a_who = KUID_TO_SUID(uid);
	}
	return (0);
}

static int
nfs4acl_parse(const char *p, size_t size, ace_t *aces, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		uint32_t type, flags, len, pad;
		int error;

		if (size < 4 * sizeof (uint32_t))
			return (-EINVAL);
		/*
		 * a_type and a_flags are 16 bits; check the 32 the client
		 * sent before they are cut down.
		 */
		type = nfs4acl_get(&p);
		flags = nfs4acl_get(&p);
		aces[i].a_access_mask = nfs4acl_get(&p);
		len = nfs4acl_get(&p);
		size -= 4 * sizeof (uint32_t);

		if (type > ACE_SYSTEM_ALARM_ACE_TYPE ||
		    (flags & ~NFS4ACL_FLAGS) != 0 ||
		    (aces[i].a_access_mask & ~ACE_ALL_PERMS) != 0 ||
		    len >= NFS4ACL_WHO_MAX)
			return (-EINVAL);
		aces[i].a_type = type;
		aces[i].a_flags = flags;
		pad = roundup(len, 4);
		if (size < pad)
			return (-EINVAL);
		if ((error = nfs4acl_parse_who(p, len, &aces[i])) != 0)
			return (error);
		p += pad;
		size -= pad;
	}
	return (size == 0 ? 0 : -EINVAL);
}

static int
__zpl_xattr_nfs4acl_set(zidmap_t *idmap, struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	(void) flags;
	vsecattr_t vsec = { .vsa_mask = VSA_ACE };
	fstrans_cookie_t cookie;
	cred_t *cr = CRED();
	const char *p = value;
	uint32_t count;
	int error;

	if (strcmp(name, "") != 0)
		return (-EINVAL);
	if (ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_NFSV4 || value == NULL ||
	    idmap != zfs_init_idmap)
		return (-EOPNOTSUPP);
	if (size < sizeof (uint32_t))
		return (-EINVAL);

	count = nfs4acl_get(&p);
	if (count == 0)
		return (-EINVAL);
	if (count > MAX_ACL_ENTRIES)
		return (-E2BIG);

	vsec.vsa_aclcnt = count;
	vsec.vsa_aclentsz = count * sizeof (ace_t);
	vsec.vsa_aclentp = kmem_zalloc(vsec.vsa_aclentsz, KM_SLEEP);

	error = nfs4acl_parse(p, size - sizeof (uint32_t), vsec.vsa_aclentp,
	    count);
	if (error == 0) {
		crhold(cr);
		cookie = spl_fstrans_mark();
		error = -zfs_setsecattr(ITOZ(ip), &vsec, 0, cr);
		spl_fstrans_unmark(cookie);
		crfree(cr);
	}

	kmem_free(vsec.vsa_aclentp, vsec.vsa_aclentsz);
	return (error);
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_nfs4acl_set);

#else
struct nfs4_acl *
zpl_get_nfs4_acl(struct dentry *dentry, enum nfs4_acl_type type)
{
	vsecattr_t vsec = {
		.vsa_mask = VSA_ACE | VSA_ACECNT | VSA_ACE_ALLTYPES
	};
	struct inode *ip = d_inode(dentry);
	fstrans_cookie_t cookie;
	struct nfs4_acl *acl;
	cred_t *cr = CRED();
	const ace_t *aces;
	int error;

	if (type != NFS4ACL_ACL || ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_NFSV4)
		return (ERR_PTR(-EOPNOTSUPP));

	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_getsecattr(ITOZ(ip), &vsec, 0, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	if (error != 0)
		return (ERR_PTR(error));

	/* The caller frees this with kfree(), so not kmem_alloc(). */
	acl = kzalloc(struct_size(acl, aces, vsec.vsa_aclcnt), GFP_KERNEL);
	if (acl == NULL) {
		acl = ERR_PTR(-ENOMEM);
		goto out;
	}
	acl->naces = vsec.vsa_aclcnt;
	aces = vsec.vsa_aclentp;
	for (int i = 0; i < vsec.vsa_aclcnt; i++) {
		struct nfs4_ace *ace = &acl->aces[i];

		ace->type = aces[i].a_type;
		ace->flag = nfs4acl_flags(&aces[i]);
		ace->access_mask = aces[i].a_access_mask;
		switch (aces[i].a_flags & ACE_TYPE_FLAGS) {
		case ACE_OWNER:
			ace->whotype = NFS4_ACL_WHO_OWNER;
			break;
		case ACE_GROUP | ACE_IDENTIFIER_GROUP:
			ace->whotype = NFS4_ACL_WHO_GROUP;
			break;
		case ACE_EVERYONE:
			ace->whotype = NFS4_ACL_WHO_EVERYONE;
			break;
		case ACE_IDENTIFIER_GROUP:
			ace->whotype = NFS4_ACL_WHO_NAMED;
			ace->who_gid = SGID_TO_KGID(aces[i].a_who);
			break;
		case 0:
			ace->whotype = NFS4_ACL_WHO_NAMED;
			ace->who_uid = SUID_TO_KUID(aces[i].a_who);
			break;
		default:
			kfree(acl);
			acl = ERR_PTR(-EINVAL);
			goto out;
		}
	}
out:
	kmem_free(vsec.vsa_aclentp, vsec.vsa_aclentsz);
	return (acl);
}

int
zpl_set_nfs4_acl(struct dentry *dentry, enum nfs4_acl_type type,
    const struct nfs4_acl *acl)
{
	vsecattr_t vsec = { .vsa_mask = VSA_ACE };
	struct inode *ip = d_inode(dentry);
	fstrans_cookie_t cookie;
	cred_t *cr = CRED();
	ace_t *aces;
	int error = 0;

	if (type != NFS4ACL_ACL || ITOZSB(ip)->z_acl_type != ZFS_ACLTYPE_NFSV4)
		return (-EOPNOTSUPP);
	if (acl->naces == 0)
		return (-EINVAL);
	if (acl->naces > MAX_ACL_ENTRIES)
		return (-E2BIG);

	vsec.vsa_aclcnt = acl->naces;
	vsec.vsa_aclentsz = acl->naces * sizeof (ace_t);
	vsec.vsa_aclentp = aces = kmem_zalloc(vsec.vsa_aclentsz, KM_SLEEP);

	for (int i = 0; i < acl->naces && error == 0; i++) {
		const struct nfs4_ace *ace = &acl->aces[i];

		aces[i].a_type = ace->type;
		aces[i].a_flags = ace->flag;
		aces[i].a_access_mask = ace->access_mask;
		aces[i].a_who = -1;
		if (ace->type > ACE_SYSTEM_ALARM_ACE_TYPE ||
		    (ace->flag & ~NFS4ACL_FLAGS) != 0 ||
		    (ace->access_mask & ~ACE_ALL_PERMS) != 0) {
			error = -EINVAL;
			break;
		}
		switch (ace->whotype) {
		case NFS4_ACL_WHO_OWNER:
			aces[i].a_flags |= ACE_OWNER;
			break;
		case NFS4_ACL_WHO_GROUP:
			aces[i].a_flags |= ACE_GROUP | ACE_IDENTIFIER_GROUP;
			break;
		case NFS4_ACL_WHO_EVERYONE:
			aces[i].a_flags |= ACE_EVERYONE;
			break;
		case NFS4_ACL_WHO_NAMED:
			if (ace->flag & ACE_IDENTIFIER_GROUP)
				aces[i].a_who = KGID_TO_SGID(ace->who_gid);
			else
				aces[i].a_who = KUID_TO_SUID(ace->who_uid);
			break;
		default:
			/* An ACE on disk names a number. */
			error = -EINVAL;
			break;
		}
	}
	if (error == 0) {
		crhold(cr);
		cookie = spl_fstrans_mark();
		error = -zfs_setsecattr(ITOZ(ip), &vsec, 0, cr);
		spl_fstrans_unmark(cookie);
		crfree(cr);
	}

	kmem_free(vsec.vsa_aclentp, vsec.vsa_aclentsz);
	return (error);
}
#endif /* HAVE_IOPS_NFS4_ACL */

#ifndef HAVE_IOPS_NFS4_ACL
static xattr_handler_t zpl_xattr_nfs4acl_handler = {
	.name	= NFS4ACL_XATTR,
	.list	= zpl_xattr_nfs4acl_list,
	.get	= zpl_xattr_nfs4acl_get,
	.set	= zpl_xattr_nfs4acl_set,
};
#endif

/*
 * system.zfs.afs_lock: the lock right k of a directory under
 * aclscope=directory, as text; see zfs_afslock_read().  It is not
 * listed, and the rights that set the directory's ACL set it.  The ids
 * are those of the initial user namespace, so other namespaces may not
 * use it (init_user_ns itself is exported to GPL modules only).
 */
#define	ZPL_AFSLOCK_XATTR	XATTR_SYSTEM_PREFIX ZFS_AFSLOCK_XATTR

static int
__zpl_xattr_afslock_get(struct inode *ip, const char *name, void *buffer,
    size_t size)
{
	fstrans_cookie_t cookie;
	cred_t *cr = CRED();
	char *buf;
	size_t len;
	int error;

	if (strcmp(name, "") != 0)
		return (-EINVAL);
	if (current_user_ns()->level != 0)
		return (-EOPNOTSUPP);

	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_afslock_get(ITOZ(ip), &buf, &len, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	if (error != 0)
		return (error);
	if (len == 0)
		return (-ENODATA);
	if (size != 0 && len > size)
		error = -ERANGE;
	else if (size != 0)
		memcpy(buffer, buf, len);
	kmem_free(buf, len);
	return (error != 0 ? error : len);
}
ZPL_XATTR_GET_WRAPPER(zpl_xattr_afslock_get);

static int
__zpl_xattr_afslock_set(zidmap_t *idmap, struct inode *ip, const char *name,
    const void *value, size_t size, int flags)
{
	(void) flags;
	fstrans_cookie_t cookie;
	cred_t *cr = CRED();
	int error;

	if (strcmp(name, "") != 0)
		return (-EINVAL);
	if (idmap != zfs_init_idmap || current_user_ns()->level != 0)
		return (-EOPNOTSUPP);
	if (value == NULL)
		size = 0;

	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_afslock_set(ITOZ(ip), value, size, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	return (error);
}
ZPL_XATTR_SET_WRAPPER(zpl_xattr_afslock_set);

static xattr_handler_t zpl_xattr_afslock_handler = {
	.name	= ZPL_AFSLOCK_XATTR,
	.get	= zpl_xattr_afslock_get,
	.set	= zpl_xattr_afslock_set,
};

xattr_handler_t *zpl_xattr_handlers[] = {
	&zpl_xattr_security_handler,
	&zpl_xattr_trusted_handler,
	&zpl_xattr_user_handler,
#ifdef CONFIG_FS_POSIX_ACL
	&zpl_xattr_acl_access_handler,
	&zpl_xattr_acl_default_handler,
#endif /* CONFIG_FS_POSIX_ACL */
	&zpl_xattr_nfs41acl_handler,
#ifndef HAVE_IOPS_NFS4_ACL
	&zpl_xattr_nfs4acl_handler,
#endif
	&zpl_xattr_afslock_handler,
	NULL
};

static const struct xattr_handler *
zpl_xattr_handler(const char *name)
{
	if (strncmp(name, XATTR_USER_PREFIX,
	    XATTR_USER_PREFIX_LEN) == 0)
		return (&zpl_xattr_user_handler);

	if (strncmp(name, XATTR_TRUSTED_PREFIX,
	    XATTR_TRUSTED_PREFIX_LEN) == 0)
		return (&zpl_xattr_trusted_handler);

	if (strncmp(name, XATTR_SECURITY_PREFIX,
	    XATTR_SECURITY_PREFIX_LEN) == 0)
		return (&zpl_xattr_security_handler);

#ifdef CONFIG_FS_POSIX_ACL
	if (strncmp(name, XATTR_NAME_POSIX_ACL_ACCESS,
	    sizeof (XATTR_NAME_POSIX_ACL_ACCESS)) == 0)
		return (&zpl_xattr_acl_access_handler);

	if (strncmp(name, XATTR_NAME_POSIX_ACL_DEFAULT,
	    sizeof (XATTR_NAME_POSIX_ACL_DEFAULT)) == 0)
		return (&zpl_xattr_acl_default_handler);
#endif /* CONFIG_FS_POSIX_ACL */

	if (strncmp(name, NFS41ACL_XATTR,
	    sizeof (NFS41ACL_XATTR)) == 0)
		return (&zpl_xattr_nfs41acl_handler);
#ifndef HAVE_IOPS_NFS4_ACL
	if (strcmp(name, NFS4ACL_XATTR) == 0)
		return (&zpl_xattr_nfs4acl_handler);
#endif

	if (strcmp(name, ZPL_AFSLOCK_XATTR) == 0)
		return (&zpl_xattr_afslock_handler);

	return (NULL);
}

static enum xattr_permission
zpl_xattr_permission(xattr_filldir_t *xf, const char *name, int name_len)
{
	const struct xattr_handler *handler;
	struct dentry *d __maybe_unused = xf->dentry;
	enum xattr_permission perm = XAPERM_ALLOW;

	handler = zpl_xattr_handler(name);
	if (handler == NULL) {
		/* Do not expose FreeBSD system namespace xattrs. */
		if (ZFS_XA_NS_PREFIX_MATCH(FREEBSD, name))
			return (XAPERM_DENY);
		/*
		 * Anything that doesn't match a known namespace gets put in the
		 * user namespace for compatibility with other platforms.
		 */
		perm = XAPERM_COMPAT;
		handler = &zpl_xattr_user_handler;
	}

	if (handler->list) {
		if (!handler->list(d))
			return (XAPERM_DENY);
	}

	return (perm);
}

#ifdef CONFIG_FS_POSIX_ACL

struct acl_rel_struct {
	struct acl_rel_struct *next;
	struct posix_acl *acl;
	clock_t time;
};

#define	ACL_REL_GRACE	(60*HZ)
#define	ACL_REL_WINDOW	(1*HZ)
#define	ACL_REL_SCHED	(ACL_REL_GRACE+ACL_REL_WINDOW)

/*
 * Lockless multi-producer single-consumer fifo list.
 * Nodes are added to tail and removed from head. Tail pointer is our
 * synchronization point. It always points to the next pointer of the last
 * node, or head if list is empty.
 */
static struct acl_rel_struct *acl_rel_head = NULL;
static struct acl_rel_struct **acl_rel_tail = &acl_rel_head;

static void
zpl_posix_acl_free(void *arg)
{
	struct acl_rel_struct *freelist = NULL;
	struct acl_rel_struct *a;
	clock_t new_time;
	boolean_t refire = B_FALSE;

	ASSERT3P(acl_rel_head, !=, NULL);
	while (acl_rel_head) {
		a = acl_rel_head;
		if (ddi_get_lbolt() - a->time >= ACL_REL_GRACE) {
			/*
			 * If a is the last node we need to reset tail, but we
			 * need to use cmpxchg to make sure it is still the
			 * last node.
			 */
			if (acl_rel_tail == &a->next) {
				acl_rel_head = NULL;
				if (cmpxchg(&acl_rel_tail, &a->next,
				    &acl_rel_head) == &a->next) {
					ASSERT0P(a->next);
					a->next = freelist;
					freelist = a;
					break;
				}
			}
			/*
			 * a is not last node, make sure next pointer is set
			 * by the adder and advance the head.
			 */
			while (READ_ONCE(a->next) == NULL)
				cpu_relax();
			acl_rel_head = a->next;
			a->next = freelist;
			freelist = a;
		} else {
			/*
			 * a is still in grace period. We are responsible to
			 * reschedule the free task, since adder will only do
			 * so if list is empty.
			 */
			new_time = a->time + ACL_REL_SCHED;
			refire = B_TRUE;
			break;
		}
	}

	if (refire)
		taskq_dispatch_delay(system_delay_taskq, zpl_posix_acl_free,
		    NULL, TQ_SLEEP, new_time);

	while (freelist) {
		a = freelist;
		freelist = a->next;
		kfree(a->acl);
		kmem_free(a, sizeof (struct acl_rel_struct));
	}
}

void
zpl_posix_acl_release_impl(struct posix_acl *acl)
{
	struct acl_rel_struct *a, **prev;

	a = kmem_alloc(sizeof (struct acl_rel_struct), KM_SLEEP);
	a->next = NULL;
	a->acl = acl;
	a->time = ddi_get_lbolt();
	/* atomically points tail to us and get the previous tail */
	prev = xchg(&acl_rel_tail, &a->next);
	ASSERT0P(*prev);
	*prev = a;
	/* if it was empty before, schedule the free task */
	if (prev == &acl_rel_head)
		taskq_dispatch_delay(system_delay_taskq, zpl_posix_acl_free,
		    NULL, TQ_SLEEP, ddi_get_lbolt() + ACL_REL_SCHED);
}
#endif

ZFS_MODULE_PARAM(zfs, zfs_, xattr_compat, INT, ZMOD_RW,
	"Use legacy ZFS xattr naming for writing new user namespace xattrs");
