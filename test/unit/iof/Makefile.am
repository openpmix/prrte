# $COPYRIGHT$
# Additional copyrights may follow
# $HEADER$

AM_CPPFLAGS = \
    -I$(top_srcdir)/src \
    -I$(top_srcdir)/include \
    -I$(top_srcdir)

check_PROGRAMS = test_iof

test_iof_SOURCES = \
    test_iof.c

test_iof_LDADD = $(top_builddir)/src/libprrte.la

# the component receive handlers are tested only where both components
# are linked into libprrte; as run-time loaded plugins they are not there
# to call
if MCA_BUILD_prte_iof_hnp_DSO
test_iof_CPPFLAGS = $(AM_CPPFLAGS) -DPRTE_TEST_IOF_COMPONENTS=0
else
if MCA_BUILD_prte_iof_prted_DSO
test_iof_CPPFLAGS = $(AM_CPPFLAGS) -DPRTE_TEST_IOF_COMPONENTS=0
else
test_iof_CPPFLAGS = $(AM_CPPFLAGS) -DPRTE_TEST_IOF_COMPONENTS=1
endif
endif

TESTS = test_iof

# Run against the components in this build tree, not just an installed
# one: without this a --enable-mca-dso build has no components to find
# and every component-dependent case skips.
AM_TESTS_ENVIRONMENT = \
    PRTE_MCA_mca_base_component_path=@PRTE_COMPONENT_BUILD_PATH@; \
    export PRTE_MCA_mca_base_component_path;
