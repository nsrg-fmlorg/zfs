dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # 6.6 API change
dnl # freeze_super() and thaw_super() take the kind of holder.
dnl #
dnl # 6.17 API change
dnl # Both also take the owner of an exclusive freeze.
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_FREEZE_SUPER], [
	ZFS_LINUX_TEST_SRC([freeze_super_owner], [
		#include <linux/fs.h>
	],[
		struct super_block *sb = NULL;
		int error __attribute__ ((unused));

		error = freeze_super(sb, FREEZE_HOLDER_KERNEL, NULL);
		error = thaw_super(sb, FREEZE_HOLDER_KERNEL, NULL);
	])

	ZFS_LINUX_TEST_SRC([freeze_super_holder], [
		#include <linux/fs.h>
	],[
		struct super_block *sb = NULL;
		int error __attribute__ ((unused));

		error = freeze_super(sb, FREEZE_HOLDER_KERNEL);
		error = thaw_super(sb, FREEZE_HOLDER_KERNEL);
	])
])

AC_DEFUN([ZFS_AC_KERNEL_FREEZE_SUPER], [
	AC_MSG_CHECKING([whether freeze_super() takes holder and owner])
	ZFS_LINUX_TEST_RESULT([freeze_super_owner], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_FREEZE_SUPER_OWNER, 1,
		    [freeze_super() takes a holder and an owner])
	],[
		AC_MSG_RESULT(no)

		AC_MSG_CHECKING([whether freeze_super() takes holder])
		ZFS_LINUX_TEST_RESULT([freeze_super_holder], [
			AC_MSG_RESULT(yes)
			AC_DEFINE(HAVE_FREEZE_SUPER_HOLDER, 1,
			    [freeze_super() takes a holder])
		],[
			AC_MSG_RESULT(no)
		])
	])
])
