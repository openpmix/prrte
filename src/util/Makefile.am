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
# Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
# Copyright (c) 2013      NVIDIA Corporation.  All rights reserved.
# Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
# Copyright (c) 2016      Los Alamos National Security, LLC. All rights
#                         reserved.
# Copyright (c) 2016      Research Organization for Information Science
#                         and Technology (RIST). All rights reserved.
# Copyright (c) 2016-2017 IBM Corporation. All rights reserved.
# Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
# Copyright (c) 2023      Jeffrey M. Squyres.  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#

SUBDIRS = hostfile rankfile

noinst_LTLIBRARIES = libprrteutil.la

AM_CPPFLAGS = $(LTDLINCL)

include $(top_srcdir)/Makefile.prte-rules

EXTRA_DIST = \
        dash_host/help-dash-host.txt \
        hostfile/help-hostfile.txt \
        help-prte-util.txt \
        prte-convert-help.py


# Source code files

headers = \
        attr.h \
        prte_cmd_line.h \
        daemon_init.h \
        dash_host/dash_host.h \
        error_strings.h \
        error.h \
        name_fns.h \
        nidmap.h \
        prte_bootstrap.h \
        prte_child.h \
        prte_dvm_key.h \
        prte_hmac.h \
        prte_poly1305.h \
        prte_json_scan.h \
        prte_json_window.h \
        prte_config_file.h \
        prte_output_file.h \
        proc_info.h \
        prte_show_help.h \
        session_dir.h \
        stacktrace.h \
        sys_limits.h \
        textfile.h

sources = \
        attr.c \
        daemon_init.c \
        dash_host/dash_host.c \
        error_strings.c \
        error.c \
        name_fns.c \
        nidmap.c \
        prte_bootstrap.c \
        prte_child.c \
        prte_dvm_key.c \
        prte_hmac.c \
        prte_poly1305.c \
        prte_cmd_line.c \
        prte_json_scan.c \
        prte_json_window.c \
        prte_config_file.c \
        prte_output_file.c \
        proc_info.c \
        prte_show_help.c \
        session_dir.c \
        stacktrace.c \
        sys_limits.c \
        textfile.c \
        prte_show_help_content.c

libprrteutil_la_SOURCES = $(headers) $(sources)

libprrteutil_la_LIBADD = \
        hostfile/libprrteutilhostfile.la \
        rankfile/libprrteutilrankfile.la
libprrteutil_la_DEPENDENCIES = \
        hostfile/libprrteutilhostfile.la \
        rankfile/libprrteutilrankfile.la

# The generator slurps every help-*.txt in the tree, so the prerequisite
# list would be the tree; run it unconditionally instead. It rewrites
# the output only when the content differs, so an unchanged tree leaves
# the timestamp alone and nothing recompiles. A tarball ships the
# generated file, so only a developer tree needs to rebuild it - and only
# a developer tree may delete it on "make clean"; leaving it alone also
# keeps it out of a VPATH build directory, which matters because distclean
# would not remove it there.
if PRTE_DEVEL_BUILD
prte_show_help_deps = FORCE
else
prte_show_help_deps = prte-convert-help.py
endif

prte_show_help_content.c: $(prte_show_help_deps)

if PRTE_PICKY_COMPILERS
	$(PRTE_V_GEN) $(PYTHON) $(abs_srcdir)/prte-convert-help.py \
		--root $(abs_top_srcdir) \
		--out prte_show_help_content.c \
		--cppflags="$(CPPFLAGS)" \
		--purge
else
	$(PRTE_V_GEN) $(PYTHON) $(abs_srcdir)/prte-convert-help.py \
		--root $(abs_top_srcdir) \
		--out prte_show_help_content.c
endif


FORCE:


# Cross-check the tool help files against the schizo option tables. The
# generation rule above performs the same check, but outside a developer
# build it depends only on the converter script, so editing a help file or
# an option table does not re-run it - hook the check into "make check" as
# well, where it runs every time.
check-local:
	$(PYTHON) $(abs_srcdir)/prte-convert-help.py \
		--root $(abs_top_srcdir) \
		--cppflags="$(CPPFLAGS)" \
		--check-only

MAINTAINERCLEANFILES = \
	prte_show_help_content.c
if PRTE_DEVEL_BUILD
CLEANFILES += prte_show_help_content.c
endif
