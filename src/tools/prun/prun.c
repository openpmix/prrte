/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2021 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2007-2009 Sun Microsystems, Inc. All rights reserved.
 * Copyright (c) 2007-2017 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      Geoffroy Vallee. All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2021      Amazon.com, Inc. or its affiliates.  All Rights
 *                         reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "src/include/constants.h"
#include "src/include/version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_STRINGS_H
#    include <strings.h>
#endif /* HAVE_STRINGS_H */
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_PARAM_H
#    include <sys/param.h>
#endif
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif /* HAVE_SYS_TYPES_H */
#ifdef HAVE_SYS_WAIT_H
#    include <sys/wait.h>
#endif /* HAVE_SYS_WAIT_H */
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif /* HAVE_SYS_TIME_H */
#include <fcntl.h>
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_POLL_H
#    include <poll.h>
#endif

#include "src/event/event-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/prteinstalldirs/prteinstalldirs.h"
#include "src/pmix/pmix-internal.h"
#include "src/threads/pmix_mutex.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_basename.h"
#include "src/util/prte_cmd_line.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/prte_output_file.h"

#include "src/class/pmix_pointer_array.h"
#include "src/runtime/prte_progress_threads.h"

#include "prun.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/base/base.h"
#include "src/mca/schizo/base/base.h"
#include "src/mca/state/state.h"
#include "src/prted/prted.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"

int prun(int argc, char *argv[])
{
    int rc = 1;
    char **pargv;
    int pargc;
    prte_schizo_base_module_t *schizo;
    char hostname[PRTE_PATH_MAX];
    char *personality;
    pmix_cli_result_t results;
    pmix_cli_item_t *opt;
    FILE *fp;
    char *mypidfile = NULL;
    struct stat mypidstat;
    char *param;
    char *app = NULL;

    /* init the globals */
    prte_tool_basename = pmix_basename(argv[0]);
    prte_tool_actual = "prun";
    pargc = argc;
    /* a plain copy: stripping quotes here reached the application's own
     * arguments too - 'echo "a b"' arrived as 'echo "a b' - and the shell
     * that ran us has already removed every quote the user did not mean.
     * prte and prterun stopped stripping for the same reason. */
    pargv = PMIx_Argv_copy(argv);
    gethostname(hostname, sizeof(hostname));

    /* every failure from here to the end of setup exits with 1: a PRRTE
     * error code is negative, and main() can only hand the shell the low
     * eight bits of whatever it returns */

    /* because we have to use the schizo framework and init our hostname
     * prior to parsing the incoming argv for cmd line options, do a hacky
     * search to support passing of impacted options (e.g., verbosity for schizo).
     *
     * This MUST precede prte_init_minimum(): that is where
     * prte_register_params() runs, and an MCA variable evaluates its
     * environment only on its first registration - so a "--prtemca" value
     * pushed into the environment after it has run is simply never seen.
     * prte and prted order it this way for the same reason.
     *
     * The --tune files go first, so a param given explicitly on the
     * cmd line overrides the one in a file. */
    rc = prte_schizo_base_parse_tune(pargc, 0, pargv);
    if (PRTE_SUCCESS != rc) {
        return 1;
    }
    rc = prte_schizo_base_parse_prte(pargc, 0, pargv, NULL);
    if (PRTE_SUCCESS != rc) {
        return 1;
    }
    rc = prte_schizo_base_parse_pmix(pargc, 0, pargv, NULL);
    if (PRTE_SUCCESS != rc) {
        return 1;
    }

    rc = prte_init_minimum();
    if (PRTE_SUCCESS != rc) {
        return 1;
    }

    /* init the tiny part of PRTE we use - if that fails we have no
     * output system and no install dirs, so there is nothing to be
     * gained by pressing on into the schizo framework */
    rc = prte_init_util(PRTE_PROC_TYPE_NONE);
    if (PRTE_SUCCESS != rc) {
        return 1;
    }

    /* setup an event base */
    rc = prte_event_base_open();
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "Unable to initialize event library\n");
        exit(1);
    }

    /* open the SCHIZO framework */
    rc = pmix_mca_base_framework_open(&prte_schizo_base_framework,
                                      PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        return 1;
    }

    if (PRTE_SUCCESS != (rc = prte_schizo_base_select())) {
        PRTE_ERROR_LOG(rc);
        return 1;
    }

    /* normalize deprecated option spellings and look for any personality
     * specification */
    personality = prte_schizo_base_normalize_argv(pargv);

    /* detect if we are running as a proxy and select the active
     * schizo module for this tool */
    schizo = prte_schizo_base_detect_proxy(personality);
    if (NULL == schizo) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-schizo-base.txt", "no-proxy", true, prte_tool_basename, personality);
        return 1;
    }
    if (NULL == personality) {
        personality = schizo->name;
    }

    // check for bozo case
    if (1 == argc) {
        // prun cannot run without arguments
        char *str;
        param = prte_util_make_version_string("all", PRTE_MAJOR_VERSION, PRTE_MINOR_VERSION,
                                              PRTE_RELEASE_VERSION, PRTE_GREEK_VERSION, NULL);
        str = pmix_show_help_string("help-prun.txt", "usage", false,
                                    prte_tool_basename, "PRRTE",
                                    param,
                                    prte_tool_basename,
                                    "Report bugs to: https://github.com/openpmix/prrte");
        if (NULL != str) {
            printf("%s\n", str);
            fflush(stdout);
            free(str);
        }
        exit(1);
    }

    /* parse the input argv to get values, including everyone's MCA params */
    PMIX_CONSTRUCT(&results, pmix_cli_result_t);
    // check for special case of executable immediately following tool
    if ('-' != pargv[1][0]) {
        results.tail = PMIx_Argv_copy(&pargv[1]);
    } else {
        rc = schizo->parse_cli(pargv, &results, PMIX_CLI_WARN);
        if (PRTE_SUCCESS != rc) {
            PMIX_DESTRUCT(&results);
            if (PRTE_OPERATION_SUCCEEDED == rc) {
                return PRTE_SUCCESS;
            }
            if (PRTE_ERR_SILENT != rc) {
                fprintf(stderr, "%s: command line error (%s)\n", prte_tool_basename, prte_strerror(rc));
            }
            /* a PRRTE error code is negative, and would reach the shell as
             * a meaningless 8-bit remainder */
            return 1;
        }
    }

    /* check if we are running as root - if we are, then only allow
     * us to proceed if the allow-run-as-root flag was given. Otherwise,
     * exit with a giant warning message
     */
    if (0 == geteuid()) {
        schizo->allow_run_as_root(&results); // will exit us if not allowed
    }

    // check for an appfile
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_APPFILE);
    if (NULL != opt) {
        // the file supplies every app - refuse one named here as well
        if (PRTE_SUCCESS != prte_check_appfile_tail(results.tail)) {
            app = PMIx_Argv_join(results.tail, ' ');
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "appfile-with-app", true,
                           opt->values[0], (NULL == app) ? "" : app);
            free(app);
            PRTE_UPDATE_EXIT_STATUS(1);
            goto DONE;
        }
        // parse the file and add its context to the argv array
        rc = prte_load_appfile(opt->values[0], &pargv);
        if (PRTE_SUCCESS != rc) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "appfile-failure", true, opt->values[0]);
            PRTE_UPDATE_EXIT_STATUS(1);
            goto DONE;
        }
        pargc = PMIx_Argv_count(pargv);
    }

    /* what later app segments say of the job as a whole */
    rc = prte_collect_job_options(schizo, pargv, &results);
    if (PRTE_SUCCESS != rc) {
        PRTE_UPDATE_EXIT_STATUS(1);
        goto DONE;
    }

    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_REPORT_PID);
    if (NULL != opt) {
        /* if the string is a "-", then output to stdout */
        if (0 == strcmp(opt->values[0], "-")) {
            fprintf(stdout, "%lu\n", (unsigned long) getpid());
        } else if (0 == strcmp(opt->values[0], "+")) {
            /* output to stderr */
            fprintf(stderr, "%lu\n", (unsigned long) getpid());
        } else {
            char *leftover;
            int outpipe;
            /* See if it is an integer pipe.  It has to start with a digit
             * to be one: strtol accepts leading whitespace and a sign and
             * returns 0 for a string with no digits at all, so an empty
             * --report-pid value would write our pid onto file descriptor
             * 0 and then close our own stdin. */
            leftover = NULL;
            outpipe = strtol(opt->values[0], &leftover, 10);
            if (isdigit((unsigned char) opt->values[0][0]) &&
                (NULL == leftover || 0 == strlen(leftover))) {
                /* stitch together the var names and URI */
                pmix_asprintf(&leftover, "%lu", (unsigned long) getpid());
                /* output to the pipe */
                pmix_fd_write(outpipe, strlen(leftover) + 1, leftover);
                free(leftover);
                close(outpipe);
            } else {
                /* must be a file */
                fp = prte_output_file_open(opt->values[0], 0666, &mypidstat);
                if (NULL == fp) {
                    pmix_output(0, "Impossible to open the file %s in write mode: %s\n",
                                opt->values[0], strerror(errno));
                    PRTE_UPDATE_EXIT_STATUS(1);
                    goto DONE;
                }
                /* output my PID */
                fprintf(fp, "%lu\n", (unsigned long) getpid());
                fclose(fp);
                mypidfile = strdup(opt->values[0]);
            }
        }
    }

    // open the ess framework so it can init the signal forwarding
    // list - we don't actually need the components.  prun_common()
    // closes it, because it has to be closed before PMIx_tool_finalize
    // unloads our components with its own; see the note there.
    rc = pmix_mca_base_framework_open(&prte_ess_base_framework,
                                      PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PRTE_UPDATE_EXIT_STATUS(1);
        goto DONE;
    }

    /* that was the last framework we open. Go no further if one of our
     * parameters was given a value it cannot have - it has been reported */
    if (PMIX_SUCCESS != pmix_mca_base_var_check_settings("prte")) {
        PRTE_UPDATE_EXIT_STATUS(1);
        goto DONE;
    }

    rc = prun_common(&results, schizo, pargc, pargv);
    /* reflect the job's outcome in our exit status */
    PRTE_UPDATE_EXIT_STATUS(rc);

DONE:
    // cleanup and leave.  The ess framework is NOT closed here: a path that
    // reached prun_common() has had it closed there, and every other path to
    // this label either never opened it or never got as far as PMIx.
    if (NULL != mypidfile) {
        /* only if it is still the file we wrote */
        prte_output_file_remove(mypidfile, &mypidstat);
    }

    exit(prte_exit_status);
}
