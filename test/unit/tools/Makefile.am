# $COPYRIGHT$
# Additional copyrights may follow
# $HEADER$

AM_CPPFLAGS = \
    -I$(top_srcdir)/src \
    -I$(top_srcdir)/include \
    -I$(top_srcdir)

check_PROGRAMS = test_tools

test_tools_SOURCES = \
    test_tools.c

test_tools_LDADD = $(top_builddir)/src/libprrte.la

TESTS = test_tools check_bad_setting.py
dist_check_SCRIPTS = check_bad_setting.py

TEST_EXTENSIONS = .py
PY_LOG_COMPILER = $(PYTHON)

# check_bad_setting.py runs the tools of this build tree
AM_TESTS_ENVIRONMENT = \
    PRTE_MCA_mca_base_component_path=@PRTE_COMPONENT_BUILD_PATH@; \
    export PRTE_MCA_mca_base_component_path; \
    PRTE_BUILT_TOOLS=$(abs_top_builddir)/src/tools; \
    export PRTE_BUILT_TOOLS;
