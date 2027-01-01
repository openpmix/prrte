# $COPYRIGHT$
# Additional copyrights may follow
# $HEADER$

AM_CPPFLAGS = \
    -I$(top_srcdir)/src \
    -I$(top_srcdir)/include \
    -I$(top_srcdir) \
    -DPRTE_TEST_TOPO_DIR=\"$(top_srcdir)/test/topologies\"

check_PROGRAMS = test_odls

test_odls_SOURCES = \
    test_odls.c

test_odls_CPPFLAGS = $(AM_CPPFLAGS) \
    -DRUN_GROUP_HELPER=\"$(abs_top_builddir)/src/mca/odls/prte_run_group\"

test_odls_LDADD = $(top_builddir)/src/libprrte.la

TESTS = test_odls

# Run against the components in this build tree, not just an installed
# one: without this a --enable-mca-dso build has no components to find
# and every component-dependent case skips.
AM_TESTS_ENVIRONMENT = \
    PRTE_MCA_mca_base_component_path=@PRTE_COMPONENT_BUILD_PATH@; \
    export PRTE_MCA_mca_base_component_path;
