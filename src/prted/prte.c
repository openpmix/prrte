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
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2023      Jeffrey M. Squyres.  All rights reserved.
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
#include <limits.h>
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
#include "src/util/daemon_init.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_getcwd.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/session_dir.h"

#include "src/class/pmix_pointer_array.h"
#include "src/runtime/prte_progress_threads.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/base/base.h"
#include "src/mca/odls/base/base.h"
#include "src/mca/odls/odls.h"
#include "src/mca/plm/plm.h"
#include "src/mca/rmaps/base/base.h"
#include "src/rml/rml.h"
#include "src/mca/schizo/base/base.h"
#include "src/mca/state/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/runtime/runtime.h"
#include "src/util/prte_dvm_key.h"
#include "src/util/prte_output_file.h"

#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/prted/prted.h"
#include "include/prte.h"

typedef struct {
    prte_pmix_lock_t lock;
    pmix_status_t status;
    pmix_info_t *info;
    size_t ninfo;
} mylock_t;

/* A forwarded signal's job-control request.  PMIx borrows the target and
 * directive arrays for the life of the operation, so they cannot be the
 * caller's stack - see signal_forward_callback(). */
typedef struct {
    pmix_proc_t proc;
    pmix_info_t info;
} prte_sigfwd_t;

static pmix_nspace_t spawnednspace;
static pmix_proc_t myproc;
static bool signals_set = false;
static bool forcibly_die = false;
static prte_event_t term_handler;
static prte_event_t epipe_handler;
static int term_pipe[2];
static pmix_mutex_t prun_abort_inprogress_lock = PMIX_MUTEX_STATIC_INIT;
static prte_event_t *forward_signals_events = NULL;
static char *mypidfile = NULL;
static struct stat mypidstat;
static bool verbose = false;
static bool want_prefix_by_default = (bool) PRTE_WANT_PRTE_PREFIX_BY_DEFAULT;
static void abort_signal_callback(int signal);
static void clean_abort(int fd, short flags, void *arg);
static void signal_forward_callback(int fd, short args, void *cbdata);
static void epipe_signal_callback(int fd, short args, void *cbdata);
static int prep_singleton(const char *name);
static int report_pid(pmix_cli_result_t *results);
static void remove_pidfile(void);
static bool keepalive = false;

/* The options that are shorthand for MCA parameters (see
 * pmix_cmd_line_apply_shortcuts). --scheduler names the scheduler to
 * attach to in the forms dsched's --controller names a controller */
static const pmix_cli_shortcut_t prte_shortcuts[] = {
    {PRTE_CLI_SYSTEM_SERVER, NULL, PRTE_CLI_PRTEMCA, "PRTE_MCA_", "pmix_system_server", "1"},
    {PRTE_CLI_SCHEDULER, "pid:", PRTE_CLI_PRTEMCA, "PRTE_MCA_", "ras_pmix_server_pid", NULL},
    {PRTE_CLI_SCHEDULER, "uri:", PRTE_CLI_PRTEMCA, "PRTE_MCA_", "ras_pmix_uri", NULL},
    {PRTE_CLI_SCHEDULER, "ns:", PRTE_CLI_PRTEMCA, "PRTE_MCA_", "ras_pmix_nspace", NULL},
    {PRTE_CLI_SCHEDULER, "system", PRTE_CLI_PRTEMCA, "PRTE_MCA_", "ras_pmix_system_scheduler", "1"},
    {PRTE_CLI_LAUNCH_AGENT, NULL, PRTE_CLI_PRTEMCA, "PRTE_MCA_", "prte_launch_agent", NULL},
    {PRTE_CLI_MAX_VM_SIZE, NULL, PRTE_CLI_PRTEMCA, "PRTE_MCA_", "prte_max_vm_size", NULL},
    {NULL, NULL, NULL, NULL, NULL, NULL}
};

/* NOTE: these callbacks execute on the PMIx progress thread. They
 * therefore capture their arguments and shift the wakeup onto our
 * event base - the waiters below drive prte_event_base while
 * polling the lock, so a wakeup signaled directly from the PMIx
 * thread could be missed while the loop is parked in the backend */
static void opcbfunc(pmix_status_t status, void *cbdata)
{
    prte_pmix_lock_t *lock = (prte_pmix_lock_t *) cbdata;

    prte_pmix_shifted_wakeup(lock, status, NULL);
}

static void spcbfunc(pmix_status_t status, char nspace[], void *cbdata)
{
    prte_pmix_lock_t *lock = (prte_pmix_lock_t *) cbdata;
    char *msg = NULL;

    if (PMIX_SUCCESS == status) {
        msg = strdup(nspace);
    }
    prte_pmix_shifted_wakeup(lock, status, msg);
}

static void parent_died_fn(size_t evhdlr_registration_id, pmix_status_t status,
                           const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                           pmix_info_t results[], size_t nresults,
                           pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    prte_pmix_server_req_t *cd;
    PRTE_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, info, ninfo, results, nresults);

    // allow the pmix event base to continue
    cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);

    // shift this into our event base
    cd = PMIX_NEW(prte_pmix_server_req_t);
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, clean_abort, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
}

static void evhandler_reg_callbk(pmix_status_t status, size_t evhandler_ref, void *cbdata)
{
    mylock_t *lock = (mylock_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(evhandler_ref);

    /* executes on the PMIx progress thread - record the status in
     * the embedded lock and shift the wakeup onto our event base */
    prte_pmix_shifted_wakeup(&lock->lock, status, NULL);
}


static int wait_pipe[2];

static int wait_dvm(pid_t pid)
{
    char reply;
    int rc;
    int status;

    close(wait_pipe[1]);
    do {
        rc = read(wait_pipe[0], &reply, 1);
    } while (0 > rc && EINTR == errno);

    if (1 == rc && 'K' == reply) {
        return 0;
    } else if (0 == rc) {
        waitpid(pid, &status, 0);
        if (WIFEXITED(status)) {
            return WEXITSTATUS(status);
        }
    }
    return 255;
}

static void setup_sighandler(int signal, prte_event_t *ev, prte_event_cbfunc_t cbfunc)
{
    prte_event_signal_set(prte_event_base, ev, signal, cbfunc, ev);
    prte_event_signal_add(ev, NULL);
}

static void shutdown_callback(int fd, short flags, void *arg)
{
    prte_timer_t *tm = (prte_timer_t *) arg;
    PRTE_HIDE_UNUSED_PARAMS(fd, flags);

    if (NULL != tm) {
        /* release the timer */
        PMIX_RELEASE(tm);
    }

    /* if we were ordered to abort, do so */
    pmix_output(0, "%s is executing clean abnormal termination",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
    /* do -not- call finalize as this will send a message to the HNP
     * indicating clean termination! Instead, just forcibly cleanup
     * the local session_dir tree and exit
     */
    prte_odls.kill_local_procs(NULL);
    // mark that we are finalizing so the session directory will cleanup
    prte_finalizing = true;
#if PRTE_PMIX_STOP_PRGTHRD
    PMIx_Progress_thread_stop(NULL, 0);
#endif
    prte_job_session_dir_finalize(NULL);
    PMIx_server_finalize();
    exit(PRTE_ERROR_DEFAULT_EXIT_CODE);
}


/* Strip any trailing path separators from an in-place prefix string.  A value
 * consisting solely of separators normalizes to a single separator.
 *
 * NOTE: this must not be done with strncpy(param, PRTE_PATH_SEP,
 * sizeof(param) - 1) at the call site, as the code here once did four times
 * over: `param` is a char*, so sizeof yields the size of the *pointer*, and
 * strncpy then NUL-pads out to that many bytes - overrunning the heap for any
 * prefix shorter than a pointer.  "--prefix /" (a two-byte allocation) was
 * enough to corrupt the heap.  The loop below also has to guard len before
 * indexing param[len - 1]; an empty prefix string used to read off the front
 * of the allocation.
 */
void prte_strip_trailing_pathsep(char *param)
{
    size_t len;

    if (NULL == param) {
        return;
    }
    len = strlen(param);
    if (0 == len) {
        /* nothing to strip - and no room to write a separator into */
        return;
    }
    while (0 < len && 0 == strcmp(PRTE_PATH_SEP, &param[len - 1])) {
        param[len - 1] = '\0';
        --len;
    }
    if (0 == len) {
        /* it was nothing but separators, so the prefix is a single
         * separator.  The original string held at least one character,
         * so the buffer has room for this. */
        param[0] = PRTE_PATH_SEP[0];
        param[1] = '\0';
    }
}

/* Split a singleton identifier of the form "<nspace>.<rank>" into its parts.
 * Returns PRTE_SUCCESS and fills nspace/rank on success.  The value arrives
 * straight off the command line, so a missing "." must be reported rather
 * than dereferenced - strrchr returns NULL and "prte --singleton foo" used
 * to segfault on the spot.
 */
int prte_parse_singleton_id(const char *name, pmix_nspace_t nspace, pmix_rank_t *rank)
{
    char *ptr, *p1, *end;
    unsigned long rk;

    if (NULL == name || NULL == rank) {
        return PRTE_ERR_BAD_PARAM;
    }
    ptr = strdup(name);
    if (NULL == ptr) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    p1 = strrchr(ptr, '.');
    if (NULL == p1 || p1 == ptr || '\0' == p1[1]) {
        /* no rank suffix, or an empty nspace/rank */
        free(ptr);
        return PRTE_ERR_BAD_PARAM;
    }
    *p1 = '\0';
    ++p1;
    errno = 0;
    rk = strtoul(p1, &end, 10);
    if (0 != errno || NULL == end || '\0' != *end) {
        free(ptr);
        return PRTE_ERR_BAD_PARAM;
    }
    PMIX_LOAD_NSPACE(nspace, ptr);
    free(ptr);
    *rank = (pmix_rank_t) rk;
    return PRTE_SUCCESS;
}

/* Put each value of the prefix option `key` on our command line onto
 * `jobdata` under `infokey`, as the app parser would have - unless the app
 * parser already put that prefix there */
static void prefix_from_cli(pmix_cli_result_t *results, pmix_list_t *jobdata, const char *key,
                            const char *infokey)
{
    prte_info_item_t *item;
    pmix_cli_item_t *opt;
    int n;

    PMIX_LIST_FOREACH(item, jobdata, prte_info_item_t) {
        if (PMIx_Check_key(item->info.key, infokey)) {
            return;
        }
    }
    opt = pmix_cmd_line_get_param(results, key);
    if (NULL == opt || NULL == opt->values) {
        return;
    }
    for (n = 0; NULL != opt->values[n]; n++) {
        item = PMIX_NEW(prte_info_item_t);
        PMIX_INFO_LOAD(&item->info, infokey, opt->values[n], PMIX_STRING);
        pmix_list_append(jobdata, &item->super);
    }
}

PRTE_EXPORT int prte(int argc, char *argv[])
{
    int rc = 1, i;
    char *param, *tpath, *cptr;
    prte_pmix_lock_t lock;
    pmix_list_t apps, jobdata;
    prte_pmix_app_t *app;
    pmix_info_t *iptr, *iptr2, info;
    pmix_status_t ret;
    size_t n, ninfo;
    pmix_app_t *papps;
    size_t napps;
    mylock_t mylock;
    char **pargv, **split;
    int pargc, tag;
    prte_job_t *jdata;
    prte_app_context_t *dapp;
    bool proxyrun = false;
    void *jinfo;
    pmix_proc_t pname;
    pmix_value_t *val;
    pmix_data_array_t darray;
    char **hostfiles = NULL;
    char **hosts = NULL;
    prte_schizo_base_module_t *schizo;
    prte_ess_base_signal_t *sig;
    pmix_status_t code;
    char *personality;
    pmix_cli_result_t results;
    pmix_cli_item_t *opt;
    pmix_cli_item_t dispopt;
    bool dispdefault = false;
    prte_info_item_t *iprteinfo;
    struct sigaction hup;
    char *endp = NULL;
    long size = 0;

    /* init the globals */
    PMIX_CONSTRUCT(&apps, pmix_list_t);
    PMIX_CONSTRUCT(&jobdata, pmix_list_t);
    if (NULL == (param = getenv("PRTE_BASENAME"))) {
        prte_tool_basename = pmix_basename(argv[0]);
    } else {
        prte_tool_basename = strdup(param);
    }
    if (0 == strcmp(prte_tool_basename, "prterun")) {
        prte_tool_actual = "prterun";
    } else {
        prte_tool_actual = "prte";
    }
    pargc = argc;
    pargv = PMIx_Argv_copy(argv);
    /* save a pristine copy of the environment for launch purposes.
     * This MUST be done so that we can pass it to any local procs we
     * spawn - otherwise, those local procs will get a bunch of
     * params only relevant to PRRTE. Skip all PMIx and PRRTE params
     * as those are only targeting us
     */
    prte_launch_environ = NULL;
    for (i=0; NULL != environ[i]; i++) {
        if (0 != strncmp(environ[i], "PMIX_", 5) &&
            0 != strncmp(environ[i], "PRTE_", 5)) {
            PMIx_Argv_append_nosize(&prte_launch_environ, environ[i]);
        }
    }

    /* because we have to use the schizo framework and init our hostname
     * prior to parsing the incoming argv for cmd line options, do a hacky
     * search to support passing of impacted options (e.g., verbosity for schizo).
     * The --tune files go first, so a param given explicitly on the
     * cmd line overrides the one in a file */
    rc = prte_schizo_base_parse_tune(pargc, 0, pargv);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }

    rc = prte_schizo_base_parse_prte(pargc, 0, pargv, NULL);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }

    rc = prte_schizo_base_parse_pmix(pargc, 0, pargv, NULL);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }

    /* init the tiny part of PRTE we initially need */
    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        return 1;
    }

    /** setup callbacks for abort signals - from this point
     * forward, we need to abort in a manner that allows us
     * to cleanup. However, we cannot directly use libevent
     * to trap these signals as otherwise we cannot respond
     * to them if we are stuck in an event! So instead use
     * the basic POSIX trap functions to handle the signal,
     * and then let that signal handler do some magic to
     * avoid the hang
     *
     * NOTE: posix traps don't allow us to do anything major
     * in them, so use a pipe tied to a libevent event to
     * reach a "safe" place where the termination event can
     * be created
     */
    if (0 != (rc = pipe(term_pipe))) {
        exit(1);
    }
    /* setup an event to attempt normal termination on signal */
    rc = prte_event_base_open();
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "Unable to initialize event library\n");
        exit(1);
    }
    prte_event_set(prte_event_base, &term_handler, term_pipe[0], PRTE_EV_READ, clean_abort, NULL);
    prte_event_add(&term_handler, NULL);

    /* Set both ends of this pipe to be close-on-exec so that no
     children inherit it */
    if (pmix_fd_set_cloexec(term_pipe[0]) != PRTE_SUCCESS ||
        pmix_fd_set_cloexec(term_pipe[1]) != PRTE_SUCCESS) {
        fprintf(stderr, "unable to set the pipe to CLOEXEC\n");
        prte_progress_thread_finalize(NULL);
        exit(1);
    }

    /* setup callback for SIGPIPE */
    setup_sighandler(SIGPIPE, &epipe_handler, epipe_signal_callback);

    /* point the signal trap to a function that will activate that event */
    signal(SIGTERM, abort_signal_callback);
    signal(SIGINT, abort_signal_callback);
    /* a hangup that was being ignored when we were started, as nohup
     * arranges, goes on being ignored */
    memset(&hup, 0, sizeof(hup));
    if (0 != sigaction(SIGHUP, NULL, &hup) || SIG_IGN != hup.sa_handler) {
        signal(SIGHUP, abort_signal_callback);
    }

    /* open the SCHIZO framework */
    rc = pmix_mca_base_framework_open(&prte_schizo_base_framework,
                                      PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }

    if (PRTE_SUCCESS != (rc = prte_schizo_base_select())) {
        PRTE_ERROR_LOG(rc);
        return rc;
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
    if (0 != strcmp(schizo->name, "prte")) {
        proxyrun = true;
    } else {
        /* if we are using the "prte" personality, but we
         * are not actually running as "prte" or are actively
         * testing the proxy capability , then we are acting
         * as a proxy */
        if (0 != strcmp(prte_tool_basename, "prte") ||
            prte_schizo_base.test_proxy_launch) {
            proxyrun = true;
        }
    }
    if (NULL == personality) {
        personality = schizo->name;
    }
    /* ensure we don't confuse any downstream PRRTE tools on
     * choice of proxy since some environments forward their envars */
    unsetenv("PRTE_MCA_schizo_proxy");
    unsetenv("PRTE_MCA_personality");

    /* Register all global MCA Params */
    if (PRTE_SUCCESS != (rc = prte_register_params())) {
        if (PRTE_ERR_SILENT != rc) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:startup:internal-failure", true,
                           "prte register params",
                           PRTE_ERROR_NAME(rc), rc);
        }
        return 1;
    }

    /* Create the DVM key.  Each daemon we launch is handed it, privately,
     * and must prove it holds it before any other daemon will talk to it -
     * see src/util/prte_dvm_key.h.  It is created before we might detach,
     * so the DVM has one key however it is started. */
    if (PRTE_SUCCESS != prte_dvm_key_generate()) {
        return 1;
    }

    /* parse the input argv to get values, including everyone's MCA params */
    PMIX_CONSTRUCT(&results, pmix_cli_result_t);
    // check for special case of executable immediately following tool
    if (proxyrun && pargc > 1 && '-' != pargv[1][0]) {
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
            return rc;
        }
    }

    // check for an appfile
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_APPFILE);
    if (NULL != opt) {
        // the file supplies every app - refuse one named here as well
        if (PRTE_SUCCESS != prte_check_appfile_tail(results.tail)) {
            param = PMIx_Argv_join(results.tail, ' ');
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "appfile-with-app", true,
                           opt->values[0], (NULL == param) ? "" : param);
            free(param);
            return 1;
        }
        // parse the file and add its context to the argv array
        rc = prte_load_appfile(opt->values[0], &pargv);
        if (PRTE_SUCCESS != rc) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "appfile-failure", true, opt->values[0]);
            return 1;
        }
        pargc = PMIx_Argv_count(pargv);
    }

    /* what later app segments say of the job as a whole */
    rc = prte_collect_job_options(schizo, pargv, &results);
    if (PRTE_SUCCESS != rc) {
        PMIX_DESTRUCT(&results);
        return 1;
    }

    /* the options that are shorthand for MCA parameters. Each is a
     * command-line setting of its parameter: it overrides the environment
     * and the parameter files, and conflicts with a different setting of
     * the same parameter on the command line. Done before we daemonize, so
     * that a conflict is reported where it can be seen */
    if (PMIX_SUCCESS != pmix_cmd_line_apply_shortcuts(&results, prte_shortcuts)) {
        PMIX_DESTRUCT(&results);
        return PRTE_ERR_SILENT;
    }
    /* these two parameters were registered before the command line was
     * parsed, and so have already read the environment: give them the
     * values from the command line directly */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_LAUNCH_AGENT);
    if (NULL != opt) {
        free(prte_launch_agent);
        prte_launch_agent = strdup(opt->values[0]);
    }
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_MAX_VM_SIZE);
    if (NULL != opt) {
        errno = 0;
        size = strtol(opt->values[0], &endp, 10);
        if (endp == opt->values[0] || '\0' != *endp || 0 != errno || 1 > size || INT_MAX < size) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "bad-option-input", true,
                           prte_tool_basename, "--" PRTE_CLI_MAX_VM_SIZE,
                           opt->values[0], "a number of daemons, 1 or more");
            PMIX_DESTRUCT(&results);
            return 1;
        }
        prte_max_vm_size = (int) size;
    }
    /* Did the user specify a default hostfile? */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_DEFAULT_HOSTFILE);
    if (NULL != opt) {
        char cwd[PRTE_PATH_MAX];
        if (PRTE_SUCCESS != (rc = pmix_getcwd(cwd, sizeof(cwd)))) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "prun:init-failure", true, "get the cwd", rc);
            return 1;
        }
        // can only be one value
        if (1 < PMIx_Argv_count(opt->values)) {
            // report the error and abort
            param = PMIx_Argv_join(opt->values, ',');
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prterun.txt", "multiple-default-hostfiles", true, param);
            return 1;
         }
        if (NULL != prte_default_hostfile) {
            free(prte_default_hostfile);
        }
        /* take ownership of the path directly - copying it through a
         * temporary and then strdup'ing that leaked the temporary, as the
         * relative case builds a fresh string with pmix_os_path() */
        if (!pmix_path_is_absolute(opt->values[0])) {
            prte_default_hostfile = pmix_os_path(false, cwd, opt->values[0], NULL);
        } else {
            prte_default_hostfile = strdup(opt->values[0]);
        }
        prte_default_hostfile_given = true;
    }

    /* check if we are running as root - if we are, then only allow
     * us to proceed if the allow-run-as-root flag was given. Otherwise,
     * exit with a giant warning message
     */
    if (0 == geteuid()) {
        schizo->allow_run_as_root(&results); // will exit us if not allowed
    }

    /* decide if we are to use a persistent DVM, or act alone */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_DVM);
    if (proxyrun && (NULL != opt || NULL != getenv("PRTEPROXY_USE_DVM"))) {
        /* use a persistent DVM - act like prun.  prun_common() works out
         * which one from the --dvm directive, as it does for prun */
        // open the ess framework so it can init the signal forwarding
        // list - we don't actually need the components.  prun_common()
        // closes it, because it has to be closed before PMIx_tool_finalize
        // unloads our components with its own; see the note there.
        rc = pmix_mca_base_framework_open(&prte_ess_base_framework,
                                        PMIX_MCA_BASE_OPEN_DEFAULT);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            (void) pmix_mca_base_framework_close(&prte_ess_base_framework);
            exit(rc);
        }
        /* pargv, not argv: it is the copy the MCA pre-scan, the spelling
         * normalizer and the --app expansion all worked on, and that
         * "results" was parsed from.  Handing over the raw argv made the
         * app parse see "--map-by" where every option table spells it
         * "--mapby", so "mpirun --dvm ... --map-by X" was refused as an
         * unrecognized option, and an --app file's contents were lost. */
        rc = prun_common(&results, schizo, pargc, pargv);

        exit(rc);
    }

    /** RUN INDEPENDENTLY */

    /* --dvm-user names the user of a DVM to connect to: alone, we start
     * our own DVM and connect to none, so the user asked for something
     * that cannot happen */
    if (NULL != pmix_cmd_line_get_param(&results, PRTE_CLI_DVM_USER)) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prterun.txt", "dvm-user-without-dvm",
                       true, prte_tool_basename, prte_tool_basename);
        return 1;
    }

    /* -v was accepted and never read: "verbose" was a file-scope bool
     * hardwired to false, so every "if (verbose)" below it was dead and the
     * option did nothing at all */
    verbose = pmix_cmd_line_is_taken(&results, PRTE_CLI_VERBOSE);

    /* if we were given a keepalive pipe, set up to monitor it now */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_KEEPALIVE);
    if (NULL != opt) {
        keepalive = true;
        PMIx_Setenv("PMIX_KEEPALIVE_PIPE", opt->values[0], true, &environ);
    }

    /* check for debug options */
    if (pmix_cmd_line_is_taken(&results, PRTE_CLI_DEBUG_DAEMONS)) {
        prte_debug_daemons_flag = true;
    }
    if (pmix_cmd_line_is_taken(&results, PRTE_CLI_DEBUG_DAEMONS_FILE)) {
        prte_debug_daemons_file_flag = true;
    }
    if (pmix_cmd_line_is_taken(&results, PRTE_CLI_LEAVE_SESSION_ATTACHED)) {
        prte_leave_session_attached = true;
    }

    // check for homo nodes
    if (pmix_cmd_line_is_taken(&results, PRTE_CLI_HOMO_NODES)) {
        prte_homo_nodes = true;
    }

    /* detach from controlling terminal
     * otherwise, remain attached so output can get to us
     */
    if (pmix_cmd_line_is_taken(&results, PRTE_CLI_DAEMONIZE)) {
        if (0 > pipe(wait_pipe)) {
            return PRTE_ERROR;
        }
        prte_state_base.parent_fd = wait_pipe[1];
        prte_daemon_init_callback(NULL, wait_dvm);
        close(wait_pipe[0]);
        /* the event base was opened before we forked, and some
         * backends (e.g., kqueue on macOS) do not survive a fork.
         * Reinitialize the base so the child gets a functional
         * backend - otherwise the event loop spins on a dead
         * kernel queue and the DVM never reports ready */
        if (0 != prte_event_reinit(prte_event_base)) {
            return PRTE_ERROR;
        }
    } else {
#if defined(HAVE_SETSID)
        /* see if we were directed to separate from current session */
        if (pmix_cmd_line_is_taken(&results, PRTE_CLI_SET_SID)) {
            setsid();
        }
#endif
    }

    if (pmix_cmd_line_is_taken(&results, PRTE_CLI_NO_READY_MSG)) {
        prte_state_base.ready_msg = false;
    } else {
        prte_state_base.ready_msg = true;
    }

    /* always act as session-level PMIx server */
    PMIx_Setenv("PRTE_MCA_pmix_session_server", "1", true, &environ);
    /* if we were asked to report a uri, set the MCA param to do so */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_REPORT_URI);
    if (NULL != opt) {
        prte_pmix_server_globals.report_uri = strdup(opt->values[0]);
    }

    /* If we are supporting a singleton, cache its ID so it can get picked
     * up and registered by server init.  Validate it here, before prte_init:
     * the value is handed straight down to PMIx_server_init as
     * PMIX_SINGLETON, and a value that is not "<nspace>.<rank>" faults
     * inside the PMIx library long before PRRTE's own prep_singleton would
     * ever see it. */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_SINGLETON);
    if (NULL != opt) {
        pmix_nspace_t sgltn;
        pmix_rank_t sgrank;
        if (PRTE_SUCCESS != prte_parse_singleton_id(opt->values[0], sgltn, &sgrank)) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte.txt", "bad-singleton", true,
                           prte_tool_basename, opt->values[0]);
            return 1;
        }
        prte_pmix_server_globals.singleton = strdup(opt->values[0]);
    }

    /* Check the stdin target now, while we can still refuse it.  Anything
     * that is neither "all" nor "none" has to be a bare rank: strtoul
     * would otherwise read a misspelled value as rank 0, and our stdin
     * would be pushed to a process the user never named - the DVM's own
     * copy of the directive lands on the same silent 0, so nothing further
     * down would question it either. */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_STDIN);
    if (NULL != opt &&
        0 != strcmp(opt->values[0], "all") &&
        0 != strcmp(opt->values[0], "none")) {
        endp = NULL;
        errno = 0;
        (void) strtoul(opt->values[0], &endp, 10);
        if (!isdigit((unsigned char) opt->values[0][0]) ||
            NULL == endp || '\0' != *endp || 0 != errno) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "bad-option-input", true,
                           prte_tool_basename, "--" PRTE_CLI_STDIN,
                           opt->values[0], "all, none, or a rank");
            return 1;
        }
    }

    /* default to a persistent DVM */
    prte_persistent = true;

    /* if we are told to daemonize, then we cannot have apps */
    if (!pmix_cmd_line_is_taken(&results, PRTE_CLI_DAEMONIZE)) {
        /* see if they want to run an application - let's parse
         * the cmd line to get it */
        rc = prte_parse_locals(schizo, &apps, pargv, &hostfiles, &hosts, &jobdata, &results);
        // not-found => no app given
        if (PRTE_SUCCESS != rc && PRTE_ERR_NOT_FOUND != rc) {
            PRTE_UPDATE_EXIT_STATUS(rc);
            goto DONE;
        }
        /* did they provide an app? */
        if (PRTE_SUCCESS != rc || 0 == pmix_list_get_size(&apps)) {
            if (proxyrun) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "prun:executable-not-specified", true,
                               prte_tool_basename);
                PRTE_UPDATE_EXIT_STATUS(rc);
                goto DONE;
            }
            /* nope - just need to wait for instructions */
        } else {
            /* they did provide an app - this is only allowed
             * when running as a proxy! */
            if (!proxyrun) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "prun:executable-incorrectly-given", true,
                               prte_tool_basename, prte_tool_basename);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
                goto DONE;
            }
            /* mark that we are not a persistent DVM */
            prte_persistent = false;
        }
    }

    /* check if they asked for XML output from us.  This has to come AFTER
     * prte_parse_locals(), which is what puts a "--output" written in a
     * later app segment of an MPMD line back into the parse result - and
     * it can: the only readers of prte_xml_output run inside prte_init()
     * below and later still. */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_OUTPUT);
    if (NULL != opt) {
        for (i = 0; NULL != opt->values[i]; i++) {
            split = PMIx_Argv_split(opt->values[i], ',');
            for (n = 0; NULL != split && NULL != split[n]; n++) {
                /* an abbreviation that fits more than "xml", or a malformed
                 * value, is reported where the directive is parsed - all
                 * this needs is to not act on it */
                if (PMIX_CLI_MATCH_FOUND == pmix_cli_match(split[n], prte_cli_output_directives, &tag) &&
                    PRTE_OUTPUT_XML == tag) {
                    if (PRTE_SUCCESS != prte_cli_bool_value(PMIX_CLI_QUALIFIER_VALUE(split[n]),
                                                            &prte_xml_output)) {
                        /* the value is reported where the directive is
                         * parsed - all this needs is to not act on it */
                        prte_xml_output = false;
                    }
                    break;
                }
            }
            PMIx_Argv_free(split);
        }
    }

    /* setup PRTE infrastructure */
    if (PRTE_SUCCESS != (ret = prte_init(&pargc, &pargv, PRTE_PROC_MASTER))) {
        PRTE_ERROR_LOG(ret);
        // ensure we cleanup any session dir we might have dropped
        prte_finalizing = true;
        prte_job_session_dir_finalize(NULL);
        return ret;
    }
    /* get my proc ID */
    ret = PMIx_Get(NULL, PMIX_PROCID, NULL, 0, &val);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }
    memcpy(&myproc, val->data.proc, sizeof(pmix_proc_t));
    PMIX_VALUE_RELEASE(val);

    /* setup callbacks for signals we should forward */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_FWD_SIGNALS);
    if (NULL != opt) {
        param = opt->values[0];
    } else {
        param = NULL;
    }
    if (PMIX_SUCCESS != (rc = prte_ess_base_setup_signals(param))) {
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }
    if (0 < (i = pmix_list_get_size(&prte_ess_base_signals))) {
        forward_signals_events = (prte_event_t *) malloc(sizeof(prte_event_t) * i);
        if (NULL == forward_signals_events) {
            ret = PRTE_ERR_OUT_OF_RESOURCE;
            PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
            goto DONE;
        }
        i = 0;
        PMIX_LIST_FOREACH(sig, &prte_ess_base_signals, prte_ess_base_signal_t)
        {
            setup_sighandler(sig->signal, forward_signals_events + i, signal_forward_callback);
            ++i;
        }
    }
    signals_set = true;

    /* if we are supporting a singleton, add it to our jobs */
    if (NULL != prte_pmix_server_globals.singleton) {
        rc = prep_singleton(prte_pmix_server_globals.singleton);
        if (PRTE_SUCCESS != rc) {
            PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
            goto DONE;
        }
    }

    /* setup the keepalive event registration */
    PRTE_PMIX_CONSTRUCT_LOCK(&mylock.lock);
    code = PMIX_ERR_JOB_TERMINATED;
    PMIX_LOAD_PROCID(&pname, "PMIX_KEEPALIVE_PIPE", PMIX_RANK_UNDEF);
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROC, &pname, PMIX_PROC);
    PMIx_Register_event_handler(&code, 1, &info, 1, parent_died_fn, evhandler_reg_callbk,
                                (void *) &mylock);
    /* the registration callback shifts its wakeup onto our event
     * base, so we must cycle the event library while we wait. Do
     * not add an escape from this loop - the callback references
     * the stack-based lock, so we cannot leave until it has fired */
    while (mylock.lock.active) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
    }
    PMIX_ACQUIRE_OBJECT(&mylock.lock);
    PMIX_INFO_DESTRUCT(&info);
    PRTE_PMIX_DESTRUCT_LOCK(&mylock.lock);

    /* This is where launch directives from a tool wanting to direct our
     * operation would be picked up - before the DVM starts, since they may
     * name the daemon executable, the fork/exec agent the daemons are to
     * use, or something else about the DVM itself.
     *
     * Nothing is read here today.  The one directive that used to be was
     * PMIX_FORKEXEC_AGENT, and the value was released without being acted
     * on, so the tool's directive was silently ignored - the Get is gone
     * rather than left looking like it does something.  Making it work is
     * not a line here: every daemon reads its exec agent from its own MCA
     * state, so the value has to reach them.  See docs/todo.rst. */

    /* start the DVM */

    /* get the daemon job object - was created by ess/hnp component */
    if (NULL == (jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace))) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "bad-job-object", true, prte_tool_basename);
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }
    /* ess/hnp also should have created a daemon "app" */
    if (NULL == (dapp = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0))) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prun.txt", "bad-app-object", true, prte_tool_basename);
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }

    /* The app parser puts every prefix it finds onto the jobdata list -
     * but it runs only when there may be an app: never under --daemonize,
     * and with no app given it returns before it reads any option. A
     * persistent DVM's --prefix and --pmix-prefix are then on our own
     * command line alone, and the daemons were started without them */
    prefix_from_cli(&results, &jobdata, PRTE_CLI_PREFIX, "PRTE_PREFIX");
    prefix_from_cli(&results, &jobdata, PRTE_CLI_PMIX_PREFIX, PMIX_PREFIX);

    /* check if we were given multiple prefixes on the cmd line,
     * and if so, are any of them different from each other. The
     * app parser puts every prefix it finds, regardless of app_context,
     * onto the jobdata list */
    param = NULL;
    PMIX_LIST_FOREACH(iprteinfo, &jobdata, prte_info_item_t) {
        if (PMIx_Check_key(iprteinfo->info.key, "PRTE_PREFIX")) {
            if (NULL == param) {
                param = strdup(iprteinfo->info.value.data.string);
            } else if (0 != strcmp(param, iprteinfo->info.value.data.string)) {
                // we have non-matching prefixes
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-base.txt", "multiple-prefixes", true,
                               prte_tool_basename, PRTE_CLI_PREFIX,
                               PRTE_CLI_PREFIX, "PRRTE", PRTE_CLI_PREFIX,
                               param, iprteinfo->info.value.data.string);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
                goto DONE;
            }
        }
    }

    /* Did the user specify a prefix, or want prefix by default? We
     * already checked for any prefixes on the cmd line, so we can
     * just use that result */
    if (NULL != param || want_prefix_by_default) {
        if (NULL == param) {
            /* --enable-prte-prefix-default was given at time of configure.
             * NOTE: if the PRTE_PREFIX envar was set, then the installdirs
             * framework would have picked that value up during init and
             * populated the prte_install_dirs struct accordingly, so we
             * do not need to explicitly check the environment here */
            param = strdup(prte_install_dirs.prefix);
        }
        /* "Parse" the param, aka remove superfluous path_sep. */
        prte_strip_trailing_pathsep(param);
    } else if (NULL != (cptr = getenv("PRTE_PREFIX"))) {
        /* need to cover the case where "want prefix by default" is not
         * given, but PRTE_PREFIX was added to the environment prior
         * to actually invoking prte */
        param = strdup(cptr);
        /* "Parse" the param, aka remove superfluous path_sep. */
        prte_strip_trailing_pathsep(param);
    } else {
        /* Check if called with fully-qualified path to prte.
           (Note: Put this second so can override with --prefix (above). */
        tpath = NULL;
        if ('/' == argv[0][0]) {
            char *tmp_basename = NULL;
            tpath = pmix_dirname(argv[0]);

            if (NULL != tpath) {
                /* Quick sanity check to ensure we got
                   something/bin/<exec_name> and that the installation
                   tree is at least more or less what we expect it to
                   be */
                tmp_basename = pmix_basename(tpath);
                if (0 == strcmp("bin", tmp_basename)) {
                    char *tmp = tpath;
                    tpath = pmix_dirname(tmp);
                    free(tmp);
                } else {
                    free(tpath);
                    tpath = NULL;
                }
                free(tmp_basename);
            }
            if (NULL != tpath) {
                param = tpath;
            }
        }
    }
    if (NULL != param) {
        // add the directive to the daemon job object
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_PREFIX, (void **) &cptr, PMIX_STRING)) {
            // already have a prefix directory entry - see if they are the same
            if (0 != strcmp(cptr, param)) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-base.txt", "multiple-prrte-prefixes", true,
                               prte_tool_basename, prte_tool_basename,
                               prte_tool_basename, prte_tool_basename, param, cptr);
                free(param);
                free(cptr);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
                goto DONE;
            }
            free(cptr);
        }
        prte_set_attribute(&jdata->attributes, PRTE_JOB_PREFIX, PRTE_ATTR_GLOBAL,
                           param, PMIX_STRING);
        free(param);
    }

    /* do the same for PMIx prefixes for the daemons. Note that we don't
     * have a prefix-by-default setting here because that only applies
     * to PRRTE itself. If the PMIx library used by PRRTE was configured
     * with that option, we have no way of knowing about it, so there is
     * nothing we can do. Likewise, the use of an absolute path for PRRTE
     * doesn't say anything about the location of the PMIx library */
    param = NULL;
    PMIX_LIST_FOREACH(iprteinfo, &jobdata, prte_info_item_t) {
        if (PMIx_Check_key(iprteinfo->info.key, PMIX_PREFIX)) {
            if (NULL == param) {
                param = strdup(iprteinfo->info.value.data.string);
            } else if (0 != strcmp(param, iprteinfo->info.value.data.string)) {
                // we have non-matching prefixes
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-base.txt", "multiple-prefixes", true,
                               prte_tool_basename, PRTE_CLI_PMIX_PREFIX,
                               PRTE_CLI_PMIX_PREFIX, "PMIx", PRTE_CLI_PMIX_PREFIX,
                               param, iprteinfo->info.value.data.string);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
                goto DONE;
            }
        }
    }
    /* Did the user specify a prefix? We checked for any prefixes on the
     * cmd line above, so we can just use that result */
    if (NULL != param) {
        /* "Parse" the param, aka remove superfluous path_sep. */
        prte_strip_trailing_pathsep(param);
    } else if (NULL != (cptr = getenv("PMIX_PREFIX"))) {
        param = strdup(cptr);
        /* "Parse" the param, aka remove superfluous path_sep. */
        prte_strip_trailing_pathsep(param);
    }
    if (NULL != param) {
        // add the directive to the daemon job object
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_PMIX_PREFIX, (void **) &cptr, PMIX_STRING)) {
            // already have a prefix directory entry - see if they are the same
            if (0 != strcmp(cptr, param)) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-base.txt", "multiple-pmix-prefixes", true,
                               prte_tool_basename, prte_tool_basename,
                               param, cptr);
                free(param);
                free(cptr);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
                goto DONE;
            }
            free(cptr);
        }
        prte_set_attribute(&jdata->attributes, PRTE_JOB_PMIX_PREFIX, PRTE_ATTR_GLOBAL,
                           param, PMIX_STRING);
        free(param);
    }

    /* apply any provided runtime options to the DVM itself */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_RTOS);
    if (NULL != opt) {
        rc = prte_state_base_set_runtime_options(jdata, opt->values[0]);
    } else {
        rc = prte_state_base_set_runtime_options(jdata, prte_schizo_base.default_runtime_options);
    }
    if (PRTE_SUCCESS != rc) {
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }
    /* the users= and groups= among them say who else may change the DVM -
     * create a session in it, say */
    rc = prte_pmix_server_access_record_dvm(jdata);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }

    /* Check a couple of display options for the DVM itself.  Ask the same
     * parser the job's copy of these directives goes through rather than
     * re-reading the directive list here: this used to be two more hand
     * -written scans of it (one for the cmd line, one for the MCA default),
     * and a directive spelling either of them failed to recognize was
     * silently honored for the job and ignored by the DVM. */
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_DISPLAY);
    if (NULL == opt && NULL != prte_schizo_base.default_display_options) {
        PMIX_CONSTRUCT(&dispopt, pmix_cli_item_t);
        dispopt.key = strdup(PRTE_CLI_DISPLAY);
        PMIx_Argv_append_nosize(&dispopt.values, prte_schizo_base.default_display_options);
        opt = &dispopt;
        dispdefault = true;
    }
    if (NULL != opt) {
        void *dinfo;
        pmix_data_array_t darray2;

        PMIX_INFO_LIST_START(dinfo);
        rc = prte_schizo_base_parse_display(opt, dinfo);
        if (PRTE_SUCCESS == rc) {
            PMIX_INFO_LIST_CONVERT(ret, dinfo, &darray2);
            if (PMIX_SUCCESS == ret) {
                pmix_info_t *dptr = (pmix_info_t *) darray2.array;
                size_t dn;
                for (dn = 0; dn < darray2.size; dn++) {
                    if (PMIX_CHECK_KEY(&dptr[dn], PMIX_DISPLAY_ALLOCATION)) {
                        prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_ALLOC, PRTE_ATTR_GLOBAL, true);
                    } else if (PMIX_CHECK_KEY(&dptr[dn], PMIX_DISPLAY_PARSEABLE_OUTPUT)) {
                        prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT, PRTE_ATTR_GLOBAL, true);
                    }
                }
                PMIX_DATA_ARRAY_DESTRUCT(&darray2);
            }
        }
        PMIX_INFO_LIST_RELEASE(dinfo);
        if (dispdefault) {
            PMIX_DESTRUCT(&dispopt);
        }
        if (PRTE_SUCCESS != rc) {
            /* the parser reported what was wrong with it */
            PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
            goto DONE;
        }
    }

    /* setup to listen for commands sent specifically to me, even though I would probably
     * be the one sending them! Unfortunately, since I am a participating daemon,
     * there are times I need to send a command to "all daemons", and that means *I* have
     * to receive it too
     */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DAEMON,
                  PRTE_RML_PERSISTENT, prte_daemon_recv, NULL);
    /* The launch message rides its own tag so grpcomm can tell it apart from
     * the commands, but it is the same command stream and the same handler -
     * prte_daemon_recv ignores the tag it was delivered on. */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DAEMON_LAUNCH,
                  PRTE_RML_PERSISTENT, prte_daemon_recv, NULL);
    /* The half of the launch message addressed to us alone: the bindings
     * of the procs we are about to fork. */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_LAUNCH_SLICE,
                  PRTE_RML_PERSISTENT, prte_odls_base_recv_cpuset_slice, NULL);

    /* setup to capture job-level info */
    PMIX_INFO_LIST_START(jinfo);

    /* Carry over the mapping/ranking/binding and memory-binding directives
     * the app parser determined belong to the job rather than to any one
     * app - a directive given once applies to the whole job, however many
     * apps were given.
     * The rest of the jobdata list (prefixes) is examined separately above. */
    PMIX_LIST_FOREACH(iprteinfo, &jobdata, prte_info_item_t) {
        if (PMIx_Check_key(iprteinfo->info.key, PMIX_MAPBY) ||
            PMIx_Check_key(iprteinfo->info.key, PMIX_RANKBY) ||
            PMIx_Check_key(iprteinfo->info.key, PMIX_BINDTO) ||
            PMIx_Check_key(iprteinfo->info.key, PMIX_MEMBIND)) {
            PMIX_INFO_LIST_XFER(ret, jinfo, &iprteinfo->info);
        }
    }

    /* see if we ourselves were spawned by someone */
    PMIX_LOAD_PROCID(&pname, myproc.nspace, PMIX_RANK_WILDCARD);
    ret = PMIx_Get(&pname, PMIX_PARENT_ID, NULL, 0, &val);
    if (PMIX_SUCCESS == ret) {
        PMIX_LOAD_PROCID(&prte_process_info.my_parent, val->data.proc->nspace, val->data.proc->rank);
        PMIX_VALUE_RELEASE(val);
        PMIX_INFO_LIST_ADD(ret, jinfo, PMIX_REQUESTOR_IS_TOOL, NULL, PMIX_BOOL);
        /* indicate that we are launching on behalf of a parent */
        PMIX_INFO_LIST_ADD(ret, jinfo, PMIX_PARENT_ID, &prte_process_info.my_parent, PMIX_PROC);
    } else {
        PMIX_LOAD_PROCID(&prte_process_info.my_parent, prte_process_info.myproc.nspace, prte_process_info.myproc.rank);
    }

    /* add any hostfile directives to the daemon job */
    if (prte_persistent) {
        opt = pmix_cmd_line_get_param(&results, PRTE_CLI_HOSTFILE);
        if (NULL != opt) {
            tpath = PMIx_Argv_join(opt->values, ',');
            prte_set_attribute(&dapp->attributes, PRTE_APP_HOSTFILE,
                               PRTE_ATTR_GLOBAL, tpath, PMIX_STRING);
            free(tpath);
        }

        /* Did the user specify any hosts? */
        opt = pmix_cmd_line_get_param(&results, PRTE_CLI_HOST);
        if (NULL != opt) {
            char *tval;
            tval = PMIx_Argv_join(opt->values, ',');
            prte_set_attribute(&dapp->attributes, PRTE_APP_DASH_HOST,
                               PRTE_ATTR_GLOBAL, tval, PMIX_STRING);
            free(tval);
        }
    } else {
        /* the directives might be in the app(s) */
        if (NULL != hostfiles) {
            char *tval;
            tval = PMIx_Argv_join(hostfiles, ',');
            prte_set_attribute(&dapp->attributes, PRTE_APP_HOSTFILE,
                               PRTE_ATTR_GLOBAL, tval, PMIX_STRING);
            free(tval);
            PMIx_Argv_free(hostfiles);
        }
        if (NULL != hosts) {
            char *tval;
            tval = PMIx_Argv_join(hosts, ',');
            prte_set_attribute(&dapp->attributes, PRTE_APP_DASH_HOST,
                               PRTE_ATTR_GLOBAL, tval, PMIX_STRING);
            free(tval);
            PMIx_Argv_free(hosts);
        }
    }

    /* When we daemonized, whoever started us goes on as soon as the DVM is
     * ready, and our output is detached at that point - so our pid has to
     * have been reported by then. Otherwise it is reported once the DVM is
     * ready, as it always has been */
    if (pmix_cmd_line_is_taken(&results, PRTE_CLI_DAEMONIZE) &&
        PRTE_SUCCESS != (rc = report_pid(&results))) {
        PRTE_UPDATE_EXIT_STATUS(rc);
        goto DONE;
    }

    /* spawn the DVM - we skip the initial steps as this
     * isn't a user-level application */
    PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOCATE);

    /* we need to loop the event library until the DVM is alive */
    while (prte_event_base_active && !prte_dvm_ready) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
    }

    /* check if something went wrong with setting up the dvm, bail out */
    if (!prte_dvm_ready) {
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }

    // see if we are to suicide
    if (PMIX_RANK_INVALID != prted_debug_failure) {
        /* are we the specified vpid? */
        if (PRTE_PROC_MY_NAME->rank == prted_debug_failure ||
            prted_debug_failure == PMIX_RANK_WILDCARD) {
            /* if the user specified we delay, then setup a timer
             * and have it kill us
             */
            if (0 < prted_debug_failure_delay) {
                PRTE_TIMER_EVENT(prted_debug_failure_delay, 0, shutdown_callback);

            } else {
                pmix_output(0, "%s is executing clean abnormal termination",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

                /* do -not- call finalize as this will send a message to the HNP
                 * indicating clean termination! Instead, just forcibly cleanup
                 * the local session_dir tree and exit
                 */
                prte_finalizing = true;
#if PRTE_PMIX_STOP_PRGTHRD
                PMIx_Progress_thread_stop(NULL, 0);
#endif
                prte_job_session_dir_finalize(NULL);
                PMIx_server_finalize();
                exit(PRTE_ERROR_DEFAULT_EXIT_CODE);
            }
        }
    }

    if (!pmix_cmd_line_is_taken(&results, PRTE_CLI_DAEMONIZE) &&
        PRTE_SUCCESS != (rc = report_pid(&results))) {
        PRTE_UPDATE_EXIT_STATUS(rc);
        goto DONE;
    }

    if (prte_persistent) {
        PMIX_INFO_LIST_RELEASE(jinfo);
        goto proceed;
    }

    /***** CHECK FOR LAUNCH DIRECTIVES - ADD THEM TO JOB INFO IF FOUND ****/
    PMIX_LOAD_PROCID(&pname, myproc.nspace, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&info, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    ret = PMIx_Get(&pname, PMIX_LAUNCH_DIRECTIVES, &info, 1, &val);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS == ret) {
        /* Whoever launched us supplied this, so its type is not ours to
         * assume: reading a value of any other type as a data array walks
         * whatever else the value union happens to hold. */
        if (PMIX_DATA_ARRAY != val->type || NULL == val->data.darray ||
            PMIX_INFO != val->data.darray->type) {
            pmix_output(0, "%s: ignoring launch directives given as %s - "
                        "they must be an array of info",
                        prte_tool_basename, PMIx_Data_type_string(val->type));
        } else {
            iptr = (pmix_info_t *) val->data.darray->array;
            ninfo = val->data.darray->size;
            for (n = 0; n < ninfo; n++) {
                PMIX_INFO_LIST_XFER(ret, jinfo, &iptr[n]);
            }
        }
        PMIX_VALUE_RELEASE(val);
    }

    ret = prte_prun_parse_common_cli(jinfo, &results, schizo, &apps);
    if (PRTE_SUCCESS != ret) {
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    }

    /* convert the job info into an array */
    PMIX_INFO_LIST_CONVERT(ret, jinfo, &darray);
    if (PMIX_ERR_EMPTY == ret) {
        iptr = NULL;
        ninfo = 0;
    } else if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        /* report the failure, not "rc" - which is still PRTE_SUCCESS here,
         * and PRTE_UPDATE_EXIT_STATUS discards a zero, so the launcher
         * exited 0 having spawned nothing */
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        goto DONE;
    } else {
        iptr = (pmix_info_t *) darray.array;
        ninfo = darray.size;
    }
    PMIX_INFO_LIST_RELEASE(jinfo);

    /* convert the apps to an array */
    napps = pmix_list_get_size(&apps);
    PMIX_APP_CREATE(papps, napps);
    n = 0;
    PMIX_LIST_FOREACH(app, &apps, prte_pmix_app_t)
    {
        papps[n].cmd = strdup(app->app.cmd);
        papps[n].argv = PMIx_Argv_copy(app->app.argv);
        papps[n].env = PMIx_Argv_copy(app->app.env);
        /* cwd is deliberately left NULL when --set-cwd-to-session-dir was
         * given (the session dir becomes the cwd on the backend via the
         * PMIX_SET_SESSION_CWD directive), so guard against strdup(NULL)
         */
        papps[n].cwd = (NULL == app->app.cwd) ? NULL : strdup(app->app.cwd);
        papps[n].maxprocs = app->app.maxprocs;
        PMIX_INFO_LIST_CONVERT(ret, app->info, &darray);
        if (PMIX_SUCCESS != ret) {
            if (PMIX_ERR_EMPTY == ret) {
                papps[n].info = NULL;
                papps[n].ninfo = 0;
            } else {
                PMIX_ERROR_LOG(ret);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
                goto DONE;
            }
        } else {
            papps[n].info = (pmix_info_t *) darray.array;
            papps[n].ninfo = darray.size;
        }
        ++n;
    }

    if (verbose) {
        pmix_output(0, "Spawning job");
    }
    /* let the PMIx server handle it for us so that all the job infos
     * get properly recorded - e.g., forwarding IOF */
    PRTE_PMIX_CONSTRUCT_LOCK(&lock);
    ret = PMIx_Spawn_nb(iptr, ninfo, papps, napps, spcbfunc, &lock);
    if (PMIX_SUCCESS != ret) {
        /* SILENT means the DVM has already explained itself through
         * show_help - restating it as a bare error code contradicts what the
         * code means and buries the explanation the user was given */
        if (PMIX_ERR_SILENT != ret) {
            pmix_output(0, "PMIx_Spawn failed (%d): %s", ret, PMIx_Error_string(ret));
        }
        rc = ret;
        PRTE_UPDATE_EXIT_STATUS(rc);
        goto DONE;
    }
    /* we have to cycle the event library here so we can process
     * the spawn request */
    while (prte_event_base_active && lock.active) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
    }
    if (lock.active) {
        /* We are shutting down before the spawn answered, so there is no
         * job to report or to push stdin to - and lock.status and lock.msg
         * are still their constructed defaults, which read as a successful
         * spawn of a job with no name. The callback still holds this lock,
         * so leave it alone: destructing it, or constructing it again for
         * the stdin push below, would hand that late wakeup a lock that no
         * longer means the spawn. This frame never returns (DONE exits), so
         * the storage stays valid for it. */
        goto DONE;
    }
    PMIX_ACQUIRE_OBJECT(&lock.lock);
    if (PMIX_SUCCESS != lock.status) {
        /* The request was accepted but the spawn itself failed - e.g., the
         * job named an allocation the DVM does not have, or it could not be
         * mapped. Nothing else reports this: we are the tool, and the only
         * trace of the failure is the status handed back through the
         * callback. Say the same thing the synchronous failure above says,
         * so which side of the call detected it is not something the user
         * has to care about - including its silence on SILENT, which is the
         * DVM saying it has already printed the explanation itself. */
        if (PMIX_ERR_SILENT != lock.status) {
            pmix_output(0, "PMIx_Spawn failed (%d): %s", lock.status,
                        PMIx_Error_string(lock.status));
        }
        rc = lock.status;
        /* PMIx_Spawn has just told this tool that its job never launched,
         * and that is the tool's exit status. Force it: on a launch that
         * failed on every node the DVM state machine has nothing left to
         * account for and can record the job's per-proc reason first, which
         * would otherwise stand instead - the same failure exiting 183
         * rather than 75 depending on which got there first. See
         * PRTE_FORCE_EXIT_STATUS. */
        PRTE_FORCE_EXIT_STATUS(rc);
        goto DONE;
    }
    PMIX_LOAD_NSPACE(spawnednspace, lock.msg);
    PRTE_PMIX_DESTRUCT_LOCK(&lock);

    if (verbose) {
        pmix_output(0, "JOB %s EXECUTING", PRTE_JOBID_PRINT(spawnednspace));
    }

    /* check what user wants us to do with stdin */
    PMIX_LOAD_NSPACE(pname.nspace, spawnednspace);
    opt = pmix_cmd_line_get_param(&results, PRTE_CLI_STDIN);
    if (NULL != opt) {
        if (0 == strcmp(opt->values[0], "all")) {
            pname.rank = PMIX_RANK_WILDCARD;
        } else if (0 == strcmp(opt->values[0], "none")) {
            pname.rank = PMIX_RANK_INVALID;
        } else {
            pname.rank = strtoul(opt->values[0], NULL, 10);
        }
    } else {
        pname.rank = 0;
    }
    if (PMIX_RANK_INVALID != pname.rank) {
        PMIX_INFO_CREATE(iptr2, 1);
        PMIX_INFO_LOAD(&iptr2[0], PMIX_IOF_PUSH_STDIN, NULL, PMIX_BOOL);
        PRTE_PMIX_CONSTRUCT_LOCK(&lock);
        ret = PMIx_IOF_push(&pname, 1, NULL, iptr2, 1, opcbfunc, &lock);
        if (PMIX_SUCCESS != ret && PMIX_OPERATION_SUCCEEDED != ret) {
            pmix_output(0, "IOF push of stdin failed: %s", PMIx_Error_string(ret));
        } else if (PMIX_SUCCESS == ret) {
            /* the callback shifts its wakeup onto our event base,
             * so we must cycle the event library while we wait. Do
             * not add an escape from this loop - the callback
             * references the stack-based lock, so we cannot leave
             * until it has fired */
            while (lock.active) {
                prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
            }
            PMIX_ACQUIRE_OBJECT(&lock);
        }
        PRTE_PMIX_DESTRUCT_LOCK(&lock);
        PMIX_INFO_FREE(iptr2, 1);
    }

proceed:
    /* loop the event lib until an exit event is detected */
    while (prte_event_base_active) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
    }

    PMIX_ACQUIRE_OBJECT(prte_event_base_active);

    /* close the push of our stdin */
    PMIX_INFO_LOAD(&info, PMIX_IOF_COMPLETE, NULL, PMIX_BOOL);
    PRTE_PMIX_CONSTRUCT_LOCK(&lock);
    ret = PMIx_IOF_push(NULL, 0, NULL, &info, 1, opcbfunc, &lock);
    if (PMIX_SUCCESS != ret && PMIX_OPERATION_SUCCEEDED != ret) {
        pmix_output(0, "IOF close of stdin failed: %s", PMIx_Error_string(ret));
    } else if (PMIX_SUCCESS == ret) {
        /* the callback shifts its wakeup onto our event base. The
         * main event loop above has already exited, so we must
         * cycle the event library ourselves until the wakeup
         * arrives - the callback references the stack-based lock,
         * so we cannot leave until it has fired */
        while (lock.active) {
            prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
        }
        PMIX_ACQUIRE_OBJECT(&lock);
    }
    PRTE_PMIX_DESTRUCT_LOCK(&lock);
    PMIX_INFO_DESTRUCT(&info);

DONE:
    /* cleanup and leave */
    prte_finalize();
    remove_pidfile();

    if (prte_debug_daemons_flag) {
        fprintf(stderr, "exiting with status %d\n", prte_exit_status);
    }
    exit(prte_exit_status);
}

static void surekill(void)
{
    prte_proc_t *child;
    int n;
    pid_t pid;

    /* we don't know how far we got, so be careful here */
    if (NULL != prte_local_children) {
        for (n=0; n < prte_local_children->size; n++) {
            child = (prte_proc_t*)pmix_pointer_array_get_item(prte_local_children, n);
            /* a child that is no longer alive keeps its pid for the
             * record, and that pid may since belong to somebody else */
            if (NULL != child && 0 < child->pid &&
                PRTE_FLAG_TEST(child, PRTE_PROC_FLAG_ALIVE)) {
                pid = child->pid;
#if HAVE_SETPGID
                /* the group the child was given at fork, so that the
                 * processes it started die too - that group, and the
                 * child on its own once it has left it; a group it moved
                 * itself into is not ours to kill (see
                 * odls_default_kill_local()) */
                kill(-pid, SIGKILL);
                if (pid == getpgid(pid)) {
                    continue;
                }
#endif
                kill(pid, SIGKILL);
            }
        }
    }
}

/* Say what our pid is where --report-pid asks for it. What goes wrong is
 * reported here */
static int report_pid(pmix_cli_result_t *results)
{
    pmix_cli_item_t *opt;
    char *leftover = NULL;
    FILE *fp = NULL;
    int outpipe = -1, rc = PRTE_SUCCESS;

    opt = pmix_cmd_line_get_param(results, PRTE_CLI_REPORT_PID);
    if (NULL == opt) {
        return PRTE_SUCCESS;
    }
    /* if the string is a "-", then output to stdout */
    if (0 == strcmp(opt->values[0], "-")) {
        fprintf(stdout, "%lu\n", (unsigned long) getpid());
        return PRTE_SUCCESS;
    }
    if (0 == strcmp(opt->values[0], "+")) {
        /* output to stderr */
        fprintf(stderr, "%lu\n", (unsigned long) getpid());
        return PRTE_SUCCESS;
    }
    /* See if it is an integer pipe.  It has to start with a digit
     * to be one: strtol accepts leading whitespace and a sign and
     * returns 0 for a string with no digits at all, so an empty
     * --report-pid value used to write our pid onto file
     * descriptor 0 and then close our own stdin. */
    outpipe = strtol(opt->values[0], &leftover, 10);
    if (isdigit((unsigned char) opt->values[0][0]) &&
        (NULL == leftover || 0 == strlen(leftover))) {
        pmix_asprintf(&leftover, "%lu", (unsigned long) getpid());
        rc = pmix_fd_write(outpipe, strlen(leftover) + 1, leftover);
        free(leftover);
        close(outpipe);
        if (PRTE_SUCCESS != rc) {
            /* whoever handed us the pipe is waiting for this and
             * has no other way to learn that it never arrived */
            pmix_output(0, "Unable to report my PID on pipe %d: %s", outpipe, prte_strerror(rc));
        }
        return rc;
    }
    /* must be a file */
    fp = prte_output_file_open(opt->values[0], 0666, &mypidstat);
    if (NULL == fp) {
        pmix_output(0, "Impossible to open the file %s in write mode: %s\n", opt->values[0],
                    strerror(errno));
        return 1;
    }
    fprintf(fp, "%lu\n", (unsigned long) getpid());
    fclose(fp);
    mypidfile = strdup(opt->values[0]);
    return PRTE_SUCCESS;
}

/* the file --report-pid named goes away with us, however we end */
static void remove_pidfile(void)
{
    if (NULL != mypidfile) {
        prte_output_file_remove(mypidfile, &mypidstat);
        free(mypidfile);
        mypidfile = NULL;
    }
}

static void clean_abort(int fd, short flags, void *arg)
{
    PRTE_HIDE_UNUSED_PARAMS(fd, flags);

    if (keepalive && NULL == arg) {
        // ignore this
        return;
    }

    /* if we have already ordered this once, don't keep
     * doing it to avoid race conditions
     */
    if (pmix_mutex_trylock(&prun_abort_inprogress_lock)) { /* returns 1 if already locked */
        if (forcibly_die) {
            /* exit with a non-zero status */
            exit(1);
        }
        fprintf(stderr,
                "%s: abort is already in progress...hit ctrl-c again to forcibly terminate\n\n",
                prte_tool_basename);
        forcibly_die = true;
        /* reset the event */
        prte_event_add(&term_handler, NULL);
        return;
    }

    fflush(stderr);
    prte_finalizing = true;
    /* ensure we exit with a non-zero status */
#if PRTE_PMIX_STOP_PRGTHRD
    PMIx_Progress_thread_stop(NULL, 0);
#endif
    surekill();  // ensure we attempt to kill everything
    remove_pidfile();
    prte_job_session_dir_finalize(NULL);
    PMIx_server_finalize();
    exit(PRTE_ERROR_DEFAULT_EXIT_CODE);
}

static bool first = true;
static bool second = true;

/*
 * Attempt to terminate the job and wait for callback indicating
 * the job has been aborted.
 */
static void abort_signal_callback(int fd)
{
    uint8_t foo = 1;
    char *msg = "Abort is in progress...hit ctrl-c again to forcibly terminate\n\n";
    PRTE_HIDE_UNUSED_PARAMS(fd);

    /* if this is the first time thru, just get
     * the current time
     */
    if (first) {
        first = false;
        /* tell the event lib to attempt to abnormally terminate */
        if (-1 == write(term_pipe[1], &foo, 1)) {
            exit(1);
        }
    } else if (second) {
        if (-1 == write(2, (void *) msg, strlen(msg))) {
            exit(1);
        }
        fflush(stderr);
        second = false;
    } else {
        surekill();  // ensure we attempt to kill everything
        remove_pidfile();
        prte_finalizing = true;
#if PRTE_PMIX_STOP_PRGTHRD
        PMIx_Progress_thread_stop(NULL, 0);
#endif
        prte_job_session_dir_finalize(NULL);
        PMIx_server_finalize();
        exit(1);
    }
}

static int prep_singleton(const char *name)
{
    pmix_nspace_t nspace;
    prte_job_t *jdata;
    prte_node_t *node;
    prte_proc_t *proc;
    int rc;
    pmix_rank_t rank;
    prte_app_context_t *app;
    char cwd[PRTE_PATH_MAX];
    prte_pmix_lock_t lock;

    rc = prte_parse_singleton_id(name, nspace, &rank);
    if (PRTE_SUCCESS != rc) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte.txt", "bad-singleton", true, prte_tool_basename, name);
        return rc;
    }
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    prte_set_job_session(jdata, prte_default_session);
    rc = prte_set_job_data_object(jdata);
    if (PRTE_SUCCESS != rc) {
        PRTE_UPDATE_EXIT_STATUS(PRTE_ERR_FATAL);
        PMIX_RELEASE(jdata);
        return PRTE_ERR_FATAL;
    }
    /* must have an app */
    app = PMIX_NEW(prte_app_context_t);
    app->app = strdup(jdata->nspace);
    app->num_procs = 1;
    PMIx_Argv_append_nosize(&app->argv, app->app);
    pmix_pointer_array_set_item(jdata->apps, 0, app);
    jdata->num_apps = 1;

    /* add a map */
    jdata->map = PMIX_NEW(prte_job_map_t);
    /* add our node to the map since the singleton must
     * be here */
    node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, PRTE_PROC_MY_NAME->rank);
    if (NULL == node) {
        // should never happen
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        return PRTE_ERR_NOT_FOUND;
    }
    if (PRTE_SUCCESS != pmix_getcwd(cwd, sizeof(cwd))) {
        cwd[0] = '\0';
    }
    free(app->cwd);
    app->cwd = strdup(cwd);
    PMIX_RETAIN(node);
    pmix_pointer_array_add(jdata->map->nodes, node);
    ++(jdata->map->num_nodes);

    /* create a proc for the singleton */
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, jdata->nspace, rank);
    proc->parent = PRTE_PROC_MY_NAME->rank;
    proc->app_idx = 0;
    proc->app_rank = rank;
    proc->local_rank = 0;
    proc->node_rank = 0;
    proc->state = PRTE_PROC_STATE_RUNNING;
    /* link it to the app */
    PMIX_RETAIN(proc);
    pmix_pointer_array_set_item(&app->procs, rank, proc);
    app->first_rank = rank;
    /* link it to the node - the backpointer is borrowed, not retained */
    proc->node = node;
    /* add it to the job */
    pmix_pointer_array_set_item(jdata->procs, rank, proc);
    jdata->num_procs = 1;
    jdata->num_local_procs = 1;
    /* add it to the node */
    PMIX_RETAIN(proc);
    pmix_pointer_array_add(node->procs, proc);
    node->num_procs = 1;
    node->slots_inuse = 1;

    // register the info with our PMIx server - the registration
    // completes asynchronously, with the callback firing on our
    // own progress thread, so we must cycle the event library
    // while we wait for it
    PRTE_PMIX_CONSTRUCT_LOCK(&lock);
    rc = prte_pmix_server_register_nspace(jdata, opcbfunc, &lock);
    if (PRTE_SUCCESS != rc) {
        PRTE_PMIX_DESTRUCT_LOCK(&lock);
        return rc;
    }
    while (lock.active) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
    }
    PMIX_ACQUIRE_OBJECT(&lock);
    rc = prte_pmix_convert_status(lock.status);
    PRTE_PMIX_DESTRUCT_LOCK(&lock);

    return rc;
}

/* Release the request PMIx borrowed from us.  This may run on either our
 * own progress thread (the normal completion, arriving back through our
 * job_control upcall) or the PMIx one (an early failure inside PMIx), so it
 * must touch nothing but the allocation it is handed. */
static void sigfwd_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                          void *cbdata, pmix_release_cbfunc_t release_fn,
                          void *release_cbdata)
{
    prte_sigfwd_t *sf = (prte_sigfwd_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(status, info, ninfo);

    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    PMIX_INFO_DESTRUCT(&sf->info);
    free(sf);
}

static void signal_forward_callback(int signum, short args, void *cbdata)
{
    pmix_status_t rc;
    prte_sigfwd_t *sf;
    PRTE_HIDE_UNUSED_PARAMS(args, cbdata);

    /* A persistent DVM has no job of its own, so there is nothing here to
     * forward a signal to - and "nothing" must not be spelled as an empty
     * namespace.  That is what we would hand the job-control path, which
     * packs it into the daemon command verbatim, and an empty namespace
     * there means *every* job: one signal to a shared persistent DVM would
     * be delivered to every process in it, including jobs belonging to
     * other users. */
    if (0 == strlen(spawnednspace)) {
        return;
    }

    if (verbose) {
        fprintf(stderr, "%s: Forwarding signal %d to job\n", prte_tool_basename, signum);
    }

    /* Send the signal out to the processes.  This has to be the
     * non-blocking form.  We run on the thread that drives prte_event_base,
     * and we are ourselves the PMIx server that will be asked to carry the
     * request out: PMIx hands it to our own job_control upcall, which
     * thread-shifts the actual work back onto this very event base.  The
     * blocking form therefore waits for a completion that only this thread
     * can produce, and a single forwarded signal - every forwardable signal
     * is forwarded by default - wedged the DVM master permanently.
     *
     * PMIx borrows both arrays rather than copying them, and reads them
     * long after this call returns, so neither may live on our stack. */
    sf = (prte_sigfwd_t *) malloc(sizeof(prte_sigfwd_t));
    if (NULL == sf) {
        return;
    }
    PMIX_LOAD_PROCID(&sf->proc, spawnednspace, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&sf->info, PMIX_JOB_CTRL_SIGNAL, &signum, PMIX_INT);
    rc = PMIx_Job_control_nb(&sf->proc, 1, &sf->info, 1, sigfwd_cbfunc, sf);
    if (PMIX_SUCCESS != rc) {
        /* the callback will not fire, so the request is ours to release */
        fprintf(stderr, "Signal %d could not be sent to job %s (returned %s)", signum,
                spawnednspace, PMIx_Error_string(rc));
        PMIX_INFO_DESTRUCT(&sf->info);
        free(sf);
    }
}

/**
 * Deal with sigpipe errors
 */
static int sigpipe_error_count = 0;
static void epipe_signal_callback(int fd, short args, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(fd, args, cbdata);

    sigpipe_error_count++;

    /* Say this - and try to abort - exactly once.  clean_abort() does not
     * necessarily abort: under --keepalive it declines, because the DVM is
     * to outlive everything but its parent.  Calling it again on every
     * subsequent SIGPIPE simply reprinted "aborting" forever. */
    if (11 == sigpipe_error_count) {
        pmix_output(0, "%s: SIGPIPE detected - aborting", prte_tool_basename);
        clean_abort(0, 0, NULL);
    }

    return;
}
