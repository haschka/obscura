AC_PREREQ([2.69])
AC_INIT([obscura], [0.1], [https://github.com/haschka/obscura/issues], [obscura], [https://github.com/haschka/obscura])
AC_CONFIG_SRCDIR([src/main.c])
AC_CONFIG_AUX_DIR([build-aux])
AM_INIT_AUTOMAKE([1.13 foreign subdir-objects -Wall dist-xz no-dist-gzip])
AM_SILENT_RULES([yes])

AC_PROG_CC
PKG_PROG_PKG_CONFIG
AC_SEARCH_LIBS([sqrt], [m])
AC_SEARCH_LIBS([pthread_create], [pthread], [], [AC_MSG_ERROR([POSIX threads are required])])
PKG_CHECK_MODULES([DEPS], [x11 xi cairo cairo-pdf pangocairo >= 1.44 libjpeg gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT
