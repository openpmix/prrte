# -*- shell-script -*-
#
# Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
#                         University Research and Technology
#                         Corporation.  All rights reserved.
# Copyright (c) 2004-2005 The University of Tennessee and The University
#                         of Tennessee Research Foundation.  All rights
#                         reserved.
# Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
#                         University of Stuttgart.  All rights reserved.
# Copyright (c) 2004-2005 The Regents of the University of California.
#                         All rights reserved.
# Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
# Copyright (c) 2016      Los Alamos National Security, LLC. All rights
#                         reserved.
# Copyright (c) 2017-2019 Intel, Inc.  All rights reserved.
# Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
# Copyright (c) 2022      Amazon.com, Inc. or its affiliates.
#                         All Rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#

# PRTE_SETUP_PBS
# --------------------------------------------------------
# Decide, once, whether PBS support is being built, and find what it
# needs. --with-pbs asks for both halves of it: ras/pbs, which reads the
# job's allocation, and plm/tm, which starts the daemons as tasks of the
# job. The first needs nothing of PBS's to build. The second runs a helper
# program that calls PBS's TM API, so it needs tm.h and libpbs.
#
# Sets prte_check_pbs_happy, and prte_pbs_CPPFLAGS, prte_pbs_LDFLAGS and
# prte_pbs_LIBS for the helper. Everything that needs the answer gets it
# through PRTE_CHECK_PBS, which requires this, so the components that ask
# - ras/pbs and plm/tm - may be configured in either order.
AC_DEFUN([PRTE_SETUP_PBS],[
    AC_ARG_WITH([pbs],
           [AS_HELP_STRING([--with-pbs(=DIR)],
                           [Build PBS support (default: no), optionally adding DIR/include, DIR/lib, and DIR/lib64 to the search path for tm.h and libpbs. Only PRRTE's TM helper program links libpbs])])
    AC_ARG_WITH([pbs-libdir],
           [AS_HELP_STRING([--with-pbs-libdir=DIR],
                           [Search for libpbs in DIR])])

    AS_IF([test -z "$with_pbs" || test "$with_pbs" = "no"],
          [prte_check_pbs_happy="no"
           prte_pbs_SUMMARY="no"],
          [ # PBS supports only linux
            case $host in
            *-linux*)
                    ;;
            *)
                    AC_MSG_WARN([PBS support was requested, but we are not on])
                    AC_MSG_WARN([a supported environment (linux). PBS support])
                    AC_MSG_WARN([therefore cannot be built. Please correct and])
                    AC_MSG_WARN([try again.])
                    AC_MSG_ERROR([Cannot continue])
                    ;;
            esac

            # Name libpbs alone: it brings its own crypto and zlib, and
            # naming them here would link the helper against whichever
            # libcrypto the build's search path finds first, beside
            # libpbs's.
            OAC_CHECK_PACKAGE([pbs],
                              [prte_pbs],
                              [tm.h],
                              [pbs],
                              [tm_init],
                              [prte_check_pbs_happy="yes"],
                              [prte_check_pbs_happy="no"])

            # Without the library plm/tm cannot be built, and the daemons
            # would be launched with ssh: PBS would neither account for
            # them nor clean them up, and nothing would say so.
            # --enable-testbuild-launchers builds without it by design.
            AS_IF([test "$prte_check_pbs_happy" = "no" &&
                   test "$prte_testbuild_launchers" != "1"],
                  [AC_MSG_WARN([PBS support was requested (--with-pbs), but PBS's tm.h])
                   AC_MSG_WARN([and libpbs were not found. PRRTE needs them to start its])
                   AC_MSG_WARN([daemons as tasks of a PBS job. Name the directory PBS is])
                   AC_MSG_WARN([installed in with --with-pbs=DIR and, if libpbs is not in])
                   AC_MSG_WARN([its lib or lib64, the one it is in with])
                   AC_MSG_WARN([--with-pbs-libdir=DIR.])
                   AC_MSG_ERROR([Cannot continue])])])

    PRTE_SUMMARY_ADD([Resource Managers], [PBS], [], [${prte_pbs_SUMMARY}])
])

# PRTE_CHECK_PBS(prefix, [action-if-found], [action-if-not-found])
# --------------------------------------------------------
AC_DEFUN([PRTE_CHECK_PBS],[
    AC_REQUIRE([PRTE_SETUP_PBS])

    AS_IF([test "$prte_check_pbs_happy" = "yes"],
          [$1_CPPFLAGS="$prte_pbs_CPPFLAGS"
           $1_LDFLAGS="$prte_pbs_LDFLAGS"
           $1_LIBS="$prte_pbs_LIBS"
           $2],
          [$3])
])
