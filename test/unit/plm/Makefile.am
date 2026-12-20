# $COPYRIGHT$
# Additional copyrights may follow
# $HEADER$

AM_CPPFLAGS = \
    -I$(top_srcdir)/src \
    -I$(top_srcdir)/include \
    -I$(top_srcdir)

check_PROGRAMS = test_plm

test_plm_SOURCES = \
    test_plm.c

test_plm_LDADD = $(top_builddir)/src/libprrte.la

# plm/ssh's own functions are tested only where it is linked into
# libprrte, as test/unit/filem does for filem/raw
if MCA_BUILD_prte_plm_ssh_DSO
test_plm_CPPFLAGS = $(AM_CPPFLAGS) -DPRTE_TEST_PLM_SSH=0
else
test_plm_CPPFLAGS = $(AM_CPPFLAGS) -DPRTE_TEST_PLM_SSH=1
endif

TESTS = test_plm

# Run against the components in this build tree, not just an installed
# one: without this a --enable-mca-dso build has no components to find
# and every component-dependent case skips.
AM_TESTS_ENVIRONMENT = \
    PRTE_MCA_mca_base_component_path=@PRTE_COMPONENT_BUILD_PATH@; \
    export PRTE_MCA_mca_base_component_path;
