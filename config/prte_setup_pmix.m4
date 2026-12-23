# -*- shell-script ; indent-tabs-mode:nil -*-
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
# Copyright (c) 2011-2014 Los Alamos National Security, LLC. All rights
#                         reserved.
# Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
# Copyright (c) 2014-2019 Research Organization for Information Science
#                         and Technology (RIST).  All rights reserved.
# Copyright (c) 2016      IBM Corporation.  All rights reserved.
# Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
# Copyright (c) 2021-2022 Amazon.com, Inc. or its affiliates.
#                         All Rights reserved.
# Copyright (c) 2023      Jeffrey M. Squyres.  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#

dnl $1 is the base cap name (i.e., what comes after "PMIX_CAP_")
dnl $2 is the action if happy
dnl $3 is the action if not happy
AC_DEFUN([PRTE_CHECK_PMIX_CAP],[

    AC_PREPROC_IFELSE(
        [AC_LANG_PROGRAM([#include <pmix_version.h>],
                         [#if !defined(PMIX_CAPABILITIES)
                          #error This PMIx does not have any capability flags
                          #endif
                          #if !defined(PMIX_CAP_$1)
                          #error This PMIx does not have the PMIX_CAP_$1 capability flag
                          #endif
                         ]
                        )
        ],
        [$2],
        [$3])

])

AC_DEFUN([PRTE_CHECK_PMIX],[

    PRTE_VAR_SCOPE_PUSH([prte_external_pmix_save_CPPFLAGS prte_pmix_support found_pmixcc])

    AC_ARG_WITH([pmix],
                [AS_HELP_STRING([--with-pmix(=DIR)],
                                [Where to find PMIx support, optionally adding DIR to the search path])])
    AC_ARG_WITH([pmix-libdir],
                [AS_HELP_STRING([--with-pmix-libdir=DIR],
                                [Look for libpmix in the given directory DIR, DIR/lib or DIR/lib64])])
    AC_ARG_WITH([pmix-extra-libs],
                [AS_HELP_STRING([--with-pmix-extra-libs=LIBS],
                                [Add LIBS as dependencies of pmix])])
    AC_ARG_ENABLE([pmix-lib-checks],
                  [AS_HELP_STRING([--disable-pmix-lib-checks],
                                  [If --disable-pmix-lib-checks is specified, configure will assume that -lpmix is available])])

    prte_pmix_support=1

    if test "$with_pmix" = "no"; then
        AC_MSG_WARN([PRTE requires PMIx support using])
        AC_MSG_WARN([an external copy that you supply.])
        AC_MSG_ERROR([Cannot continue])
    fi

    AS_IF([test "$with_pmix_extra_libs" = "yes" -o "$with_pmix_extra_libs" = "no"],
	  [AC_MSG_ERROR([--with-pmix-extra-libs requires an argument other than yes or no])])

    AS_IF([test "$enable_pmix_lib_checks" != "no"],
          [dnl Need to explicitly enable wrapper compiler to get the dependent libraries
           dnl when pkg-config is not available.
           pmix_USE_WRAPPER_COMPILER=1
           OAC_CHECK_PACKAGE([pmix],
                             [prte_pmix],
                             [pmix.h],
                             [pmix $with_pmix_extra_libs],
                             [PMIx_Init],
                             [],
                             [prte_pmix_support=0])],
          [PRTE_FLAGS_APPEND_UNIQ([PRTE_FINAL_LIBS], [$with_pmix_extra_libs])])

    AS_IF([test $prte_pmix_support -eq 0],
          [AC_MSG_WARN([PRRTE requires PMIx support using an external copy that you supply.])
           AC_MSG_ERROR([Cannot continue.])])

    prte_external_pmix_save_CPPFLAGS=$CPPFLAGS
    PRTE_FLAGS_PREPEND_UNIQ(CPPFLAGS, $prte_pmix_CPPFLAGS)

    # if the version file exists, then we need to parse it to find
    # the actual release series
    # NOTE: We have already read PRRTE's VERSION file, so we can use
    # $pmix_min_version.
    prte_pmix_min_num_version=PRTE_PMIX_NUMERIC_MIN_VERSION
    prte_pmix_min_version=PRTE_PMIX_MIN_VERSION
    prte_pmix_max_version=PRTE_PMIX_MAX_VERSION
    AC_MSG_CHECKING([version at or above v$prte_pmix_min_version])
    AC_PREPROC_IFELSE([AC_LANG_PROGRAM([
                                        #include <pmix_version.h>
                                        #if (PMIX_NUMERIC_VERSION < $prte_pmix_min_num_version)
                                        #error "not version $prte_pmix_min_num_version or above"
                                        #endif
                                       ], [])],
                      [AC_MSG_RESULT([yes])],
                      [AC_MSG_RESULT(no)
                       AC_MSG_WARN([PRRTE requires PMIx v$prte_pmix_min_num_version or above.])
                       AC_MSG_ERROR([Please select a supported version and configure again])])

    # NOTE: We have already read PRRTE's VERSION file, so we can use
    # $pmix_max_version.
    prte_pmix_max_num_version=PRTE_PMIX_NUMERIC_MAX_VERSION
    prte_pmix_max_version=PRTE_PMIX_MAX_VERSION
    AC_MSG_CHECKING([version below v$prte_pmix_max_version])
    AC_PREPROC_IFELSE([AC_LANG_PROGRAM([
                                        #include <pmix_version.h>
                                        #if !(PMIX_NUMERIC_VERSION < $prte_pmix_max_num_version)
                                        #error "not below version $prte_pmix_max_num_version"
                                        #endif
                                       ], [])],
                      [AC_MSG_RESULT([yes])],
                      [AC_MSG_RESULT(no)
                       AC_MSG_WARN([PRRTE requires PMIx be below v$prte_pmix_max_num_version.])
                       AC_MSG_ERROR([Please select a supported version and configure again])])

    AC_CHECK_HEADER([src/util/pmix_argv.h], [],
                    [AC_MSG_ERROR([Could not find PMIx devel headers.  Can not continue.])])

    # restore the global flags
    CPPFLAGS=$prte_external_pmix_save_CPPFLAGS

    PRTE_FLAGS_APPEND_UNIQ(PRTE_FINAL_CPPFLAGS, $prte_pmix_CPPFLAGS)
    PRTE_FLAGS_APPEND_UNIQ(PRTE_FINAL_LDFLAGS, $prte_pmix_LDFLAGS)
    PRTE_FLAGS_APPEND_UNIQ(PRTE_FINAL_LIBS, $prte_pmix_LIBS)

    AC_DEFINE_UNQUOTED([PRTE_PMIX_MINIMUM_VERSION],
                       [$prte_pmix_min_num_version],
                       [Minimum supported PMIx version])

    AC_DEFINE_UNQUOTED([PRTE_PMIX_MIN_VERSION_STRING],
                       ["$prte_pmix_min_version"],
                       [Minimum supported PMIx version])

    AC_DEFINE_UNQUOTED([PRTE_PMIX_MAX_VERSION_STRING],
                       ["$prte_pmix_max_version"],
                       [Maximum supported PMIx version])

    found_pmixcc=0
    PMIXCC_PATH="pmixcc"
    AS_IF([test -n "${with_pmix}"],
          [PMIXCC_PATH="${with_pmix}/bin/$PMIXCC_PATH"])
    PRTE_LOG_COMMAND([pmixcc_showme_results=`$PMIXCC_PATH --showme:version 2>&1`], [found_pmixcc=1])
    PRTE_LOG_MSG([pmixcc version: $pmixcc_showme_results])
    AS_IF([test $found_pmixcc -eq 0],
          [AC_MSG_WARN([Could not find $PMIXCC_PATH])
           PMIXCC_PATH=])
    AM_CONDITIONAL([PRTE_HAVE_PMIXCC], [test $found_pmixcc -eq 1])
    AC_SUBST([PMIXCC_PATH])

    # Check for any needed capabilities from the PMIx we found.
    #
    # Note: if the PMIx we found does not define capability flags,
    # then it definitely does not have the capability flags we're
    # looking for.

    prte_external_pmix_save_CPPFLAGS=$CPPFLAGS
    prte_external_pmix_save_LDFLAGS=$LDFLAGS
    prte_external_pmix_save_LIBS=$LIBS

    PRTE_FLAGS_APPEND_UNIQ(CPPFLAGS, $PRTE_FINAL_CPPFLAGS)
    PRTE_FLAGS_APPEND_UNIQ(LDFLAGS, $PRTE_FINAL_LDFLAGS)
    PRTE_FLAGS_APPEND_UNIQ(LIBS, $PRTE_FINAL_LIBS)

    AC_MSG_CHECKING([for functional form of GET_NUMBER macro])
    PRTE_CHECK_PMIX_CAP([GET_NUMBER_FN],
                        [AC_MSG_RESULT([yes])
                         prte_get_number_macro=1],
                        [AC_MSG_RESULT([no])
                         prte_get_number_macro=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_GET_NUMBER_FN],
                       [$prte_get_number_macro],
                       [Whether or not PMIx has the GET_NUMBER FN])

    AC_MSG_CHECKING([for support of stop progress thread API])
    PRTE_CHECK_PMIX_CAP([STOP_PRGTHRD],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_stop_progress_thread=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_stop_progress_thread=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_STOP_PRGTHRD],
                       [$prte_pmix_stop_progress_thread],
                       [Whether or not PMIx supports the stop progress thread API])

    AC_MSG_CHECKING([for support of version 2 server upcalls])
    PRTE_CHECK_PMIX_CAP([UPCALLS2],
                        [AC_MSG_RESULT([yes])
                         prte_server2_upcalls=1],
                        [AC_MSG_RESULT([no])
                         prte_server2_upcalls=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_SERVER2_UPCALLS],
                       [$prte_server2_upcalls],
                       [Whether or not PMIx supports server2 upcalls])

    AC_MSG_CHECKING([for in-memory show-help content compatibility])
    PRTE_CHECK_PMIX_CAP([INMEMHELP],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([Your PMIx version either does not have])
                         AC_MSG_WARN([the capabilities feature or does not])
                         AC_MSG_WARN([include the PMIX_CAP_INMEMHELP capability flag.])
                         AC_MSG_WARN([This PRRTE version requires that support])
                         AC_MSG_WARN([in order to build. Please point us to a])
                         AC_MSG_WARN([PMIx installation with the required capability.])
                         AC_MSG_ERROR([Cannot continue.])])

    AC_MSG_CHECKING([whether to build DPP (process set operations)])
    prte_have_dpp=0
    AS_IF([test "$enable_dpp" = "yes"],
          [PRTE_CHECK_PMIX_CAP([PSETOP],
                               [AC_MSG_RESULT([yes])
                                prte_have_dpp=1],
                               [AC_MSG_RESULT([no])
                                AC_MSG_WARN([DPP was requested (--enable-dpp), but this PMIx])
                                AC_MSG_WARN([does not have the PMIX_CAP_PSETOP capability.])
                                AC_MSG_ERROR([Cannot continue.])])],
          [AC_MSG_RESULT([no])])
    AC_DEFINE_UNQUOTED([PRTE_HAVE_DPP], [$prte_have_dpp],
                       [Whether DPP (operations on process sets) is built])

    AC_MSG_CHECKING([for PMIx regex2 API support])
    PRTE_CHECK_PMIX_CAP([REGEX2],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_have_regex2=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_have_regex2=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_HAVE_REGEX2],
                       [$prte_pmix_have_regex2],
                       [Whether or not PMIx supports the PMIx_generate_regex2 API])

    AC_MSG_CHECKING([for PMIx group fault-tolerance support])
    PRTE_CHECK_PMIX_CAP([GROUP_FT],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_have_group_ft=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_have_group_ft=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_HAVE_GROUP_FT],
                       [$prte_pmix_have_group_ft],
                       [Whether PMIx supports the group fault-tolerance feature set, including the PMIX_GROUP_CANCEL host operation])

    # --dvm-user passes PMIX_SERVER_UID, which a PMIx without it cannot
    # honor: there the option is still accepted on the command line, and
    # refused with an error saying why
    AC_MSG_CHECKING([for PMIx support of naming the server's user])
    PRTE_CHECK_PMIX_CAP([SERVER_UID],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_have_server_uid=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_have_server_uid=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_HAVE_SERVER_UID],
                       [$prte_pmix_have_server_uid],
                       [Whether PMIx supports PMIX_SERVER_UID, the user a tool requires its server to run as])

    # the scheduler the DVM connects to is held to the scheduler rule - root,
    # the DVM's user, prte_pmix_scheduler_uids - where PMIX_SERVER_UID takes
    # a list of uids; a PMIx without that applies its own server rule
    AC_MSG_CHECKING([for PMIx support of naming several server users])
    PRTE_CHECK_PMIX_CAP([SERVER_UID_LIST],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_have_server_uid_list=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_have_server_uid_list=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_HAVE_SERVER_UID_LIST],
                       [$prte_pmix_have_server_uid_list],
                       [Whether PMIX_SERVER_UID takes a comma-separated list of uids])

    # Who may act on a job or a session is decided from the requester's
    # identity, which PMIx names on every up-call, and by PMIx's own access
    # rule - so both are required. Every PMIx release at or above the
    # minimum version has them; a pre-release that passes the version
    # check may not.
    AC_MSG_CHECKING([for PMIx requester identity on up-calls])
    PRTE_CHECK_PMIX_CAP([REQUESTER_ID],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_ERROR([PRRTE requires a PMIx that names the requester of every up-call (PMIX_CAP_REQUESTER_ID). Please use a PMIx release of at least version $prte_pmix_min_version.])])

    # A request the DVM relays to a scheduler or data server carries the
    # PMIX_USERID and PMIX_GRPID of the user who made it, and the server it
    # goes to keeps them only if its PMIx does: an earlier one would take
    # every such request as the DVM's own.
    AC_MSG_CHECKING([for PMIx relayed requester identity])
    PRTE_CHECK_PMIX_CAP([RELAYED_ID],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_ERROR([PRRTE requires a PMIx that keeps the identity a relayed request carries (PMIX_CAP_RELAYED_ID). Please use a PMIx release of at least version $prte_pmix_min_version.])])

    AC_MSG_CHECKING([for PMIx_server_dmodex_request2])
    PRTE_CHECK_PMIX_CAP([DMODEX_REQUEST2],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_have_dmodex_request2=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_have_dmodex_request2=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_HAVE_DMODEX_REQUEST2],
                       [$prte_pmix_have_dmodex_request2],
                       [Whether PMIx provides PMIx_server_dmodex_request2, which checks the requester a direct-modex request is made for])

    AC_MSG_CHECKING([for PMIx access check])
    PRTE_CHECK_PMIX_CAP([ACCESS_CHECK],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_ERROR([PRRTE requires a PMIx that provides its access check (PMIX_CAP_ACCESS_CHECK). Please use a PMIx release of at least version $prte_pmix_min_version.])])

    AC_MSG_CHECKING([for PMIx command-line qualifier value support])
    PRTE_CHECK_PMIX_CAP([CLI_QUAL_VALUE],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([PRRTE requires pmix_cli_qualifier_value(), which this])
                         AC_MSG_WARN([PMIx does not provide. It reads the value of a command])
                         AC_MSG_WARN([line qualifier - the text after its '=' - which cannot])
                         AC_MSG_WARN([be done correctly outside PMIx, as the option matcher])
                         AC_MSG_WARN([accepts any unambiguous prefix of a qualifier's name.])
                         AC_MSG_ERROR([Please update PMIx and configure again])])

    AC_MSG_CHECKING([for PMIx command-line shortcut support])
    PRTE_CHECK_PMIX_CAP([CLI_SHORTCUTS],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([PRRTE requires pmix_cmd_line_apply_shortcuts(), which])
                         AC_MSG_WARN([this PMIx does not provide. It applies the options that])
                         AC_MSG_WARN([are shorthand for MCA parameters, refusing one that])
                         AC_MSG_WARN([conflicts with another setting of its parameter.])
                         AC_MSG_ERROR([Please update PMIx and configure again])])

    dnl The daemon hands PMIx its server module with PMIx_server_init2,
    dnl naming the size of the structure it was compiled with, so that a
    dnl library newer than our headers never reads past the end of it.
    AC_MSG_CHECKING([for PMIx_server_init2])
    PRTE_CHECK_PMIX_CAP([SERVER_MODULE_SIZE],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([PRRTE requires PMIx_server_init2(), which this PMIx])
                         AC_MSG_WARN([does not provide. It tells the library the size of])
                         AC_MSG_WARN([the server module PRRTE was compiled with, so the])
                         AC_MSG_WARN([library reads no further than that.])
                         AC_MSG_ERROR([Please update PMIx and configure again])])

    AC_MSG_CHECKING([for PMIx node-resource attributes])
    PRTE_CHECK_PMIX_CAP([NODE_RESOURCES],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([PRRTE requires the PMIx attributes that describe a node])
                         AC_MSG_WARN([below the whole node: PMIX_AVAIL_CPUSET, PMIX_TOPOLOGY_INFO])
                         AC_MSG_WARN([and PMIX_TOPOLOGY_DIFF in the answer to an allocation])
                         AC_MSG_WARN([query, and PMIX_ALLOC_NODE_RESOURCES in a grant. This])
                         AC_MSG_WARN([PMIx does not provide them.])
                         AC_MSG_ERROR([Please update PMIx and configure again])])

    dnl Every PRRTE framework states the interface version its components
    dnl are built against, and it does so through PMIx's machinery: the
    dnl framework declaration expands to PMIX_MCA_BASE_FRAMEWORK_DECLARE_FULL
    dnl and each component stamps PMIX_MCA_BASE_VERSION_2_1_0.  There is
    dnl nothing to fall back to - the version fields live in PMIx's framework
    dnl struct, and PMIx's component-open is what compares them - so this is
    dnl a requirement rather than a feature to switch off.
    dnl
    dnl Ask here because the failure otherwise lands nowhere near its cause:
    dnl against an older PMIx the numbers reach a macro that has no room for
    dnl them, and the build stops with "expected ')' before numeric constant"
    dnl pointing at a #define in whichever framework header compiled first.
    AC_MSG_CHECKING([for PMIx versioned framework declaration])
    PRTE_CHECK_PMIX_CAP([MCA_FW_VERSION],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([PRRTE states each framework's interface version through])
                         AC_MSG_WARN([PMIX_MCA_BASE_FRAMEWORK_DECLARE_FULL and the])
                         AC_MSG_WARN([PMIX_MCA_BASE_VERSION_2_1_0 component stamp, which this])
                         AC_MSG_WARN([PMIx does not provide. Those version fields live in])
                         AC_MSG_WARN([PMIx's framework struct and PMIx compares them when it])
                         AC_MSG_WARN([opens a component, so there is nothing PRRTE can supply])
                         AC_MSG_WARN([in their place.])
                         AC_MSG_ERROR([Please update PMIx and configure again])])

    dnl "--map-by device=<class>" places processes against the devices in a
    dnl node's topology, which means first knowing what devices it has.  PMIx
    dnl owns that answer: it already reports devices to applications through
    dnl PMIX_DEVICE_DISTANCES, and a second enumerator here would let PRRTE
    dnl and PMIx disagree about the same device's name - which is exactly the
    dnl string an application correlates its assignment against.  So there is
    dnl no local fallback to select: without the enumerator the directive
    dnl cannot be honored at all.
    AC_MSG_CHECKING([for PMIx device enumeration support])
    PRTE_CHECK_PMIX_CAP([DEVICE_ENUM],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([PRRTE requires pmix_hwloc_get_devices(), which this])
                         AC_MSG_WARN([PMIx does not provide. It lists the devices in a])
                         AC_MSG_WARN([topology, which is what "--map-by device=" maps])
                         AC_MSG_WARN([against. PRRTE deliberately does not carry its own])
                         AC_MSG_WARN([copy: the device names it hands to a process have to])
                         AC_MSG_WARN([be the ones PMIx reports to that same process.])
                         AC_MSG_ERROR([Please update PMIx and configure again])])

    dnl The values of --map-by, --bind-to, --output and their fellows are
    dnl words from a fixed vocabulary, and a word may be abbreviated - so an
    dnl abbreviation that fits two of them has to be refused, which only a
    dnl matcher that sees the whole vocabulary at once can do.  That matcher
    dnl is PMIx's, beside the rest of the command-line machinery; a copy
    dnl here would be a second answer to "what did the user type?".
    AC_MSG_CHECKING([for PMIx command-line vocabulary matching])
    PRTE_CHECK_PMIX_CAP([CLI_MATCH],
                        [AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([PRRTE requires pmix_cli_match(), which this PMIx])
                         AC_MSG_WARN([does not provide. It matches a command-line word])
                         AC_MSG_WARN([against every word an option accepts at once, which])
                         AC_MSG_WARN([is what lets an ambiguous abbreviation be refused])
                         AC_MSG_WARN([rather than settled by whichever word is tested first.])
                         AC_MSG_ERROR([Please update PMIx and configure again])])

    dnl The "pattern" qualifier on "--output file=NAME" hands the naming of
    dnl the output files to the user.  Expanding the pattern is PMIx's job -
    dnl PMIx owns the IOF sinks and is the only place that knows the rank and
    dnl namespace at the moment a file is opened - so without those helpers
    dnl PRRTE has nothing to hand the request to, and says so rather than
    dnl accepting a qualifier it cannot honor.
    AC_MSG_CHECKING([for PMIx output-file pattern support])
    PRTE_CHECK_PMIX_CAP([IOF_FILE_PATTERN],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_iof_file_pattern=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_iof_file_pattern=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_IOF_FILE_PATTERN],
                       [$prte_pmix_iof_file_pattern],
                       [Whether PMIx can expand an output-file name pattern])

    dnl The environment directives (--set-env, --prepend-env, --append-env,
    dnl --unset-env, -x) edit each other, so the order the user gave them in
    dnl is the value the process ends up with.  Recovering that order from a
    dnl parse result requires PMIx to have recorded where each value was
    dnl given: the result groups every occurrence of an option onto that
    dnl option's single instance, so an option repeated after another has
    dnl intervened cannot be placed from the grouped view alone.  Without the
    dnl stamps we fall back to that view, which is right for every command
    dnl line that does not interleave repeats.
    AC_MSG_CHECKING([for PMIx command-line occurrence order])
    PRTE_CHECK_PMIX_CAP([CLI_ORDER],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_cli_order=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_cli_order=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_CLI_ORDER],
                       [$prte_pmix_cli_order],
                       [Whether PMIx records where each command line option occurred])

    dnl A tool can attach to any daemon, not just the DVM master, and the
    dnl output of the job it launches has to reach it there.  The master is
    dnl the only process that sees all of a job's output, so it relays a
    dnl copy to the daemon hosting the tool - but that daemon must hand the
    dnl copy to its PMIx server WITHOUT emitting it, since the daemon that
    dnl actually hosts those processes has already written whatever the
    dnl output directives called for.  Two servers writing one --output file
    dnl is the failure that guards against.  PMIx has to be able to be told
    dnl that per delivery; without it we cannot relay safely and a tool on a
    dnl non-master daemon sees only the output of processes its own daemon
    dnl happens to host.
    AC_MSG_CHECKING([for PMIx per-delivery IOF local-output control])
    PRTE_CHECK_PMIX_CAP([IOF_DELIVER_LOCAL],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_iof_deliver_local=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_iof_deliver_local=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_IOF_DELIVER_LOCAL],
                       [$prte_pmix_iof_deliver_local],
                       [Whether PMIx honors PMIX_IOF_LOCAL_OUTPUT on an IOF delivery])

    dnl A daemon retires each of its clients with the PMIx server as the
    dnl client terminates. Against a PMIx that does not take a deregistered
    dnl client out of its job's collectives, doing that before the server has
    dnl read the client's closed socket would leave the rank an expected
    dnl participant for good - so without the capability the daemon leaves
    dnl it to the socket close, as it always did.
    AC_MSG_CHECKING([whether PMIx deregistration takes a client out of collectives])
    PRTE_CHECK_PMIX_CAP([DEREG_DEPARTS],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_dereg_departs=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_dereg_departs=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_DEREG_DEPARTS],
                       [$prte_pmix_dereg_departs],
                       [Whether PMIx_server_deregister_client takes the rank out of its job's collectives])

    dnl PMIX_SERVER_RNDZ_DEFER: a server told it shares its node with another
    dnl server of its namespace leaves the rendezvous files by namespace and
    dnl session to that one. The HNP needs it when ras_base_launch_orted_on_hn
    dnl puts a daemon beside it; without it that daemon cannot start there,
    dnl finding the names held.
    AC_MSG_CHECKING([for PMIx rendezvous-file deferral])
    PRTE_CHECK_PMIX_CAP([RNDZ_DEFER],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_rndz_defer=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_rndz_defer=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_RNDZ_DEFER],
                       [$prte_pmix_rndz_defer],
                       [Whether PMIx_server_init takes PMIX_SERVER_RNDZ_DEFER])

    dnl PMIx_server_register_nspace takes PMIX_NSPACE_UPDATE set true as an
    dnl update to a namespace it already holds. Without the capability, an
    dnl update is made by passing a negative nlocalprocs.
    AC_MSG_CHECKING([for PMIx namespace update attribute])
    PRTE_CHECK_PMIX_CAP([NSPACE_UPDATE],
                        [AC_MSG_RESULT([yes])
                         prte_pmix_nspace_update=1],
                        [AC_MSG_RESULT([no])
                         prte_pmix_nspace_update=0])
    AC_DEFINE_UNQUOTED([PRTE_PMIX_NSPACE_UPDATE],
                       [$prte_pmix_nspace_update],
                       [Whether PMIx_server_register_nspace takes PMIX_NSPACE_UPDATE to mark an update])

    AC_MSG_CHECKING([for LTO compatibility])
    PRTE_CHECK_PMIX_CAP([LTO],
                        [PRTE_PMIX_LTO_CAPABILITY=1
                         AC_MSG_RESULT([yes])],
                        [AC_MSG_RESULT([no])
                         AC_MSG_WARN([Your PMIx version either does not have])
                         AC_MSG_WARN([the capabilities feature or does not])
                         AC_MSG_WARN([include the PMIX_CAP_LTO capability flag])
                         AC_MSG_WARN([This build will not be compatible with the])
                         AC_MSG_WARN([LTO optimizer. All LTO-related flags will])
                         AC_MSG_WARN([be removed from the build])
                         PRTE_PMIX_LTO_CAPABILITY=0])

    AC_DEFINE_UNQUOTED([PRTE_PMIX_LTO_CAPABILITY],
                       [$PRTE_PMIX_LTO_CAPABILITY],
                       [Whether or not PMIx has the LTO capability flag set])

    dnl The elastic-DVM completion contract directs two PMIx events at the
    dnl process that requested a DVM size change: PMIX_DVM_IS_READY on success
    dnl and PMIX_ERR_DVM_MOD on failure.  These are plain #define'd status
    dnl codes, not behavioral capability flags, so probe for the symbols
    dnl themselves rather than a PMIX_CAP_* flag.  A PMIx that defines neither
    dnl leaves the completion notification compiled out (see
    dnl docs/plans/elastic_dvm/).
    AC_MSG_CHECKING([for PMIx DVM modification event codes])
    AC_PREPROC_IFELSE(
        [AC_LANG_PROGRAM([[#include <pmix.h>
#if !defined(PMIX_DVM_IS_READY) || !defined(PMIX_ERR_DVM_MOD)
#error DVM modification event codes not present
#endif
]], [[]])],
        [AC_MSG_RESULT([yes])
         AC_DEFINE([PRTE_HAVE_DVM_MOD_EVENTS], [1],
                   [Whether PMIx defines the DVM modification event codes])],
        [AC_MSG_RESULT([no])
         AC_DEFINE([PRTE_HAVE_DVM_MOD_EVENTS], [0],
                   [Whether PMIx defines the DVM modification event codes])])

    # restore the global flags
    CPPFLAGS=$prte_external_pmix_save_CPPFLAGS
    LDFLAGS=$prte_external_pmix_save_LDFLAGS
    LIBS=$prte_external_pmix_save_LIBS

    PRTE_SUMMARY_ADD([Required Packages], [PMIx], [], [$prte_pmix_SUMMARY])

    PRTE_VAR_SCOPE_POP
])
