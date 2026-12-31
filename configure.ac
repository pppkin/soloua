# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

# Autoconf-only build setup: generates configure and config.h.in without
# automake or libtool, so in-tree artifacts remain ./soloua, libsoloua.so.* /
# *.dylib, and libsoloua.a.

AC_PREREQ([2.69])
AC_INIT([soloua],
        m4_esyscmd_s([sed -n 's/^#define SOLOUA_VERSION "\(.*\)"/\1/p' libsoloua.h]),
        [])
AC_CONFIG_SRCDIR([engine.c])
AC_CONFIG_HEADERS([config.h])

# Base language and warning flags are always applied; CFLAGS holds the
# optimization level and stays overridable without dropping -std=c99 or
# the warning set.
BASE_CFLAGS="-std=c99 -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow"
: "${CFLAGS=-O2}"

AC_ARG_ENABLE([native],
  [AS_HELP_STRING([--enable-native],
     [optimize for the build machine CPU (-march=native)])],
  [], [enable_native=no])

AC_USE_SYSTEM_EXTENSIONS
AC_PROG_CC
AC_CHECK_TOOL([AR], [ar])
AS_IF([test -z "$AR"], [AR=ar])
AC_PROG_RANLIB
AC_PATH_PROG([INSTALL], [install])
AS_IF([test -z "$INSTALL"],
      [AC_MSG_ERROR([install is required])])

AC_PATH_TOOL([PKG_CONFIG], [pkg-config])
AS_IF([test -z "$PKG_CONFIG"],
      [AC_MSG_ERROR([pkg-config is required])])

# Homebrew readline is keg-only on macOS; add its .pc directory if needed.
AS_IF([! "$PKG_CONFIG" --exists readline 2>/dev/null], [
  AC_PATH_PROG([BREW], [brew])
  AS_IF([test -n "$BREW"], [
    readline_prefix=`"$BREW" --prefix readline 2>/dev/null || true`
    AS_IF([test -n "$readline_prefix" && test -f "$readline_prefix/lib/pkgconfig/readline.pc"], [
      PKG_CONFIG_PATH="$readline_prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
      export PKG_CONFIG_PATH
    ])
  ])
])

AC_MSG_CHECKING([for required pkg-config packages])
pkg_missing=
for spec in 'libcurl>=7.16.2' 'json-c>=0.13' 'luajit>=2.1.0' 'readline'; do
  case "$spec" in
    *'>='*)
      pkg=${spec%%>=*}
      min=${spec#*>=}
      "$PKG_CONFIG" --atleast-version="$min" "$pkg" || pkg_missing="$pkg_missing $spec"
      ;;
    *)
      "$PKG_CONFIG" --exists "$spec" || pkg_missing="$pkg_missing $spec"
      ;;
  esac
done
AS_IF([test -n "$pkg_missing"], [
  AC_MSG_RESULT([no])
  AC_MSG_ERROR([missing required pkg-config packages:$pkg_missing])
])
AC_MSG_RESULT([yes])

PKG_CFLAGS=`"$PKG_CONFIG" --cflags libcurl json-c luajit readline`
ENGINE_PKG_LIBS=`"$PKG_CONFIG" --libs libcurl json-c luajit`
READLINE_LIBS=`"$PKG_CONFIG" --libs readline`

AC_CHECK_HEADERS([unistd.h sys/stat.h sys/wait.h sys/socket.h sys/utsname.h sys/ioctl.h spawn.h poll.h dirent.h],
  [],
  [AC_MSG_ERROR([required POSIX header $ac_header not found])])
AC_CHECK_FUNCS([getcwd getline mkstemps nanosleep posix_spawn realpath strcasecmp strdup strndup],
  [],
  [AC_MSG_ERROR([required function $ac_func not found])])

AC_SEARCH_LIBS([dlopen], [dl],
  [AS_CASE([$ac_cv_search_dlopen],
     ["none required"], [PLUGIN_LIBS=],
     [PLUGIN_LIBS="$ac_cv_search_dlopen"])],
  [AC_MSG_ERROR([dlopen is required])])

AC_MSG_CHECKING([whether $CC accepts -fPIC and -fvisibility=hidden])
save_CFLAGS=$CFLAGS
CFLAGS="$BASE_CFLAGS $CFLAGS -fPIC -fvisibility=hidden"
AC_COMPILE_IFELSE([AC_LANG_PROGRAM([], [])],
  [AC_MSG_RESULT([yes])],
  [AC_MSG_RESULT([no])
   AC_MSG_ERROR([a C compiler supporting -fPIC and -fvisibility=hidden (GCC or Clang) is required])])
CFLAGS=$save_CFLAGS
LIB_FLAGS="-fPIC -fvisibility=hidden"

AS_IF([test "x$enable_native" = xyes], [
  AC_MSG_CHECKING([whether $CC accepts -march=native])
  save_CFLAGS=$CFLAGS
  CFLAGS="$CFLAGS -march=native"
  AC_COMPILE_IFELSE([AC_LANG_PROGRAM([], [])],
    [AC_MSG_RESULT([yes])],
    [AC_MSG_RESULT([no])
     CFLAGS=$save_CFLAGS
     AC_MSG_ERROR([-march=native is not supported by $CC])])
])

# Host OS comes from the compiler's target triple so cross compilers pick the
# right library names and linker flags; uname is only a fallback.
AC_MSG_CHECKING([host operating system])
host_os=`$CC -dumpmachine 2>/dev/null | tr 'A-Z' 'a-z'`
AS_IF([test -z "$host_os"], [host_os=`uname -s 2>/dev/null | tr 'A-Z' 'a-z'`])
AC_MSG_RESULT([$host_os])

LIB_MAJOR=0
AS_CASE([$host_os],
  [*darwin*], [
    LIB_SO="libsoloua.$PACKAGE_VERSION.dylib"
    LIB_SO_MAJOR="libsoloua.$LIB_MAJOR.dylib"
    LIB_SO_LINK="libsoloua.dylib"
    SHLIB_LDFLAGS="-dynamiclib -install_name @rpath/$LIB_SO_MAJOR -compatibility_version $LIB_MAJOR.0.0 -current_version $PACKAGE_VERSION"
    RPATH="-Wl,-rpath,@loader_path -Wl,-rpath,@loader_path/../lib"
  ],
  [*linux*|*bsd*|*dragonfly*], [
    LIB_SO="libsoloua.so.$PACKAGE_VERSION"
    LIB_SO_MAJOR="libsoloua.so.$LIB_MAJOR"
    LIB_SO_LINK="libsoloua.so"
    SHLIB_LDFLAGS="-shared -Wl,-soname,$LIB_SO_MAJOR"
    RPATH="-Wl,-rpath,'\$\$ORIGIN:\$\$ORIGIN/../lib'"
  ],
  [AC_MSG_ERROR([unsupported host OS: $host_os])])

AC_SUBST([INSTALL])
AC_SUBST([BASE_CFLAGS])
AC_SUBST([LIB_FLAGS])
AC_SUBST([PKG_CFLAGS])
AC_SUBST([ENGINE_PKG_LIBS])
AC_SUBST([READLINE_LIBS])
AC_SUBST([PLUGIN_LIBS])
AC_SUBST([LIB_SO])
AC_SUBST([LIB_SO_MAJOR])
AC_SUBST([LIB_SO_LINK])
AC_SUBST([SHLIB_LDFLAGS])
AC_SUBST([RPATH])
AC_SUBST([bindir])
AC_SUBST([libdir])
AC_SUBST([includedir])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT
