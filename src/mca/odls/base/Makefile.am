#
# Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
#                         University Research and Technology
#                         Corporation.  All rights reserved.
# Copyright (c) 2004-2005 The University of Tennessee and The University
#                         of Tennessee Research Foundation.  All rights
#                         reserved.
# Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
#                         University of Stuttgart.  All rights reserved.
# Copyright (c) 2004-2005 The Regents of the University of California.
#                         All rights reserved.
# Copyright (c) 2012-2013 Los Alamos National Security, LLC.
#                         All rights reserved
# Copyright (c) 2019      Intel, Inc.  All rights reserved.
# Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
# Copyright (c) 2022-2025 Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#

EXTRA_DIST += \
        base/help-prte-odls-base.txt

headers += \
        base/base.h \
        base/prte_run_group.h

libprtemca_odls_la_SOURCES += \
        base/odls_base_frame.c \
        base/odls_base_select.c \
        base/odls_base_default_fns.c \
        base/odls_base_bind.c \
        base/odls_base_cred.c \
        base/odls_base_group.c

# What a child of a job running under another group executes in place of
# its application - see base/odls_base_group.c, which looks for it in
# $(libexecdir)/prte. It may use nothing but the C library, and automake
# adds configure's LIBS - PMIx, libevent, hwloc - to every link in this
# Makefile, so they are emptied here. The library loses nothing by that:
# a convenience library is not linked.
LIBS =
prtelibexecdir = $(libexecdir)/prte
prtelibexec_PROGRAMS = prte_run_group
prte_run_group_SOURCES = \
        base/prte_run_group.c \
        base/prte_run_group.h \
        odls_child_err.h
