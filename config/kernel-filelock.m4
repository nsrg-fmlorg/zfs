dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # 6.3 API change
dnl # locking support functions (eg generic_setlease) were moved out of
dnl # linux/fs.h to linux/filelock.h
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_FILELOCK_HEADER], [
	ZFS_LINUX_TEST_SRC([filelock_header], [
		#include <linux/fs.h>
		#include <linux/filelock.h>
	], [])
])

AC_DEFUN([ZFS_AC_KERNEL_FILELOCK_HEADER], [
	AC_MSG_CHECKING([for standalone filelock header])
	ZFS_LINUX_TEST_RESULT([filelock_header], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_FILELOCK_HEADER, 1, [linux/filelock.h exists])
	], [
		AC_MSG_RESULT(no)
	])
])


dnl #
dnl # 6.9 API change
dnl # struct file_lock keeps its type in a file_lock_core, read with
dnl # lock_is_write() and lock_is_unlock().
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_FILELOCK_LOCK_IS_WRITE], [
	ZFS_LINUX_TEST_SRC([filelock_lock_is_write], [
		#include <linux/fs.h>
		#include <linux/filelock.h>
	], [
		struct file_lock *fl = NULL;
		bool w __attribute__ ((unused));

		w = lock_is_write(fl) || lock_is_unlock(fl);
	])
])

AC_DEFUN([ZFS_AC_KERNEL_FILELOCK_LOCK_IS_WRITE], [
	AC_MSG_CHECKING([whether lock_is_write() exists])
	ZFS_LINUX_TEST_RESULT([filelock_lock_is_write], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_LOCK_IS_WRITE, 1, [lock_is_write() exists])
	], [
		AC_MSG_RESULT(no)
	])
])
