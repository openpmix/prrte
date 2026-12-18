# $COPYRIGHT$
# Additional copyrights may follow
# $HEADER$

AM_CPPFLAGS = \
    -I$(top_srcdir)/src \
    -I$(top_srcdir)/include \
    -I$(top_srcdir)

check_PROGRAMS = test_filem

test_filem_SOURCES = \
    test_filem.c

test_filem_LDADD = $(top_builddir)/src/libprrte.la

# filem/raw's receive side is tested only where it is linked into
# libprrte; as a run-time loaded plugin it is not there to call
if MCA_BUILD_prte_filem_raw_DSO
test_filem_CPPFLAGS = $(AM_CPPFLAGS) -DPRTE_TEST_FILEM_RAW=0
else
test_filem_CPPFLAGS = $(AM_CPPFLAGS) -DPRTE_TEST_FILEM_RAW=1
endif

TESTS = test_filem

# Run against the components in this build tree, not just an installed
# one: without this a --enable-mca-dso build has no components to find
# and every component-dependent case skips.
AM_TESTS_ENVIRONMENT = \
    PRTE_MCA_mca_base_component_path=@PRTE_COMPONENT_BUILD_PATH@; \
    export PRTE_MCA_mca_base_component_path;
