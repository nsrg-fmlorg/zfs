dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # zcoldd needs libcurl 7.75 or newer, which can sign requests for S3.
dnl #
AC_DEFUN([ZFS_AC_CONFIG_USER_ZCOLDD], [
	AC_MSG_CHECKING([for libcurl >= 7.75 for zcoldd])
	ZCOLDD_LIBS=
	ZCOLDD_CFLAGS=
	have_zcoldd=no

	if curl-config --protocols 2>/dev/null | grep -q HTTPS &&
	    test "$(printf "%u" "0x$(curl-config --vernum)")" -ge "$(printf "%u" "0x074b00")"; then
		have_zcoldd=yes
		ZCOLDD_LIBS="$(curl-config --libs)"
		ZCOLDD_CFLAGS="$(curl-config --cflags)"
	fi
	AC_MSG_RESULT([$have_zcoldd])

	AC_SUBST([ZCOLDD_LIBS])
	AC_SUBST([ZCOLDD_CFLAGS])
	AM_CONDITIONAL([BUILD_ZCOLDD], [test "x$have_zcoldd" = xyes])
])
