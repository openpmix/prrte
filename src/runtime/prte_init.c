/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2018 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2007-2008 Sun Microsystems, Inc.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2016 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/** @file **/

#include "prte_config.h"
#include "constants.h"

#include <sys/types.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_STRING_H
#include <string.h>
#endif

#include "src/util/error.h"
#include "src/util/error_strings.h"
#include "src/util/pmix_keyval_parse.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_os_path.h"
#include "src/util/proc_info.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/stacktrace.h"
#include "src/util/sys_limits.h"

#include "src/hwloc/hwloc-internal.h"
#include "src/prted/pmix/pmix_server.h"
#include "src/threads/pmix_threads.h"
#include "src/include/prte_frameworks.h"

#include "src/mca/base/pmix_base.h"
#include "src/mca/base/pmix_mca_base_var.h"
#include "src/mca/base/pmix_mca_base_vari.h"
#include "src/mca/errmgr/base/base.h"
#include "src/mca/ess/base/base.h"
#include "src/mca/ess/ess.h"
#include "src/mca/filem/base/base.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/iof/base/base.h"
#include "src/mca/odls/base/base.h"
#include "src/mca/plm/base/base.h"
#include "src/mca/pmdl/base/base.h"
#include "src/mca/prtebacktrace/base/base.h"
#include "src/mca/prteinstalldirs/base/base.h"
#include "src/mca/ras/base/base.h"
#include "src/mca/rmaps/base/base.h"
#include "src/mca/schizo/base/base.h"
#include "src/mca/state/base/base.h"

#include "src/runtime/pmix_init_util.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_locks.h"
#include "src/runtime/prte_worker_pool.h"
#include "src/runtime/runtime.h"
#include "src/runtime/runtime_internals.h"

/*
 * Whether we have completed prte_init or we are in prte_finalize
 */
bool prte_initialized = false;
bool prte_finalizing = false;
int prte_debug_verbosity = -1;
char *prte_prohibited_session_dirs = NULL;
bool prte_create_session_dirs = true;
prte_event_base_t *prte_event_base = {0};
bool prte_event_base_active = true;
bool prte_proc_is_bound = false;
int prte_progress_thread_debug = -1;
hwloc_cpuset_t prte_proc_applied_binding = NULL;
int prte_cache_line_size = 128;

pmix_proc_t prte_name_wildcard = {{0}, PMIX_RANK_WILDCARD};

pmix_proc_t prte_name_invalid = {{0}, PMIX_RANK_INVALID};

pmix_nspace_t prte_nspace_wildcard = {0};

static bool util_initialized = false;
static bool min_initialized = false;

const char prte_version_string[] = PRTE_IDENT_STRING;

static bool check_exist(char *path)
{
    struct stat buf;
    /* coverity[TOCTOU] */
    if (0 == stat(path, &buf)) { /* exists */
        return true;
    }
    return false;
}

static void print_error(unsigned major, unsigned minor, unsigned release,
                        unsigned reqmajor, unsigned reqminor, unsigned reqrelease,
                        char *minmax, char *limit)
{
    fprintf(stderr, "************************************************\n");
    fprintf(stderr, "We have detected that the runtime version\n");
    fprintf(stderr, "of the PMIx library we were given violates\n");
    fprintf(stderr, "the %s version requirement:\n\n", minmax);
    fprintf(stderr, "    Runtime:  0x%x%02x%02x\n", major, minor, release);
    fprintf(stderr, "    %s:  0x%x%02x%02x\n\n", limit, reqmajor, reqminor, reqrelease);
    fprintf(stderr, "Please update your LD_LIBRARY_PATH to point\n");
    fprintf(stderr, "us to the same PMIx version used to build PRRTE.\n");
    fprintf(stderr, "************************************************\n");
}

static bool check_range(unsigned major, unsigned minor, unsigned release,
                        unsigned limmajor, unsigned limminor, unsigned limrelease)
{
    if (major > limmajor) {
        // we are good - nothing more to check
        return true;
    } else if (major < limmajor) {
        return false;
    }
    // checking within the major release series
    if (minor > limminor) {
        // we are good - nothing more to check
        return true;
    } else if (minor < limminor) {
        return false;
    }
    // checking within the minor release series
    if (release < limrelease) {
        return false;
    }
    return true;
}

/* Tell PMIx which generic MCA parameters are ours.  PMIx decides whether
 * a parameter belongs to PRRTE by the first segment of its name, and it
 * reads the list of those segments from PRTE_MCA_PREFIXES exactly once -
 * on the first question it is asked - keeping the answer for the life of
 * the process.  So this must run before anything asks: the tools' argv
 * pre-scans do, well ahead of prte_init_minimum(), and each of them calls
 * this first. */
void prte_publish_mca_prefixes(void)
{
    static bool published = false;
    char *evar;

    if (published) {
        return;
    }
    published = true;

    evar = PMIx_Argv_join(prte_framework_names, ',');
    if (NULL != evar) {
        pmix_setenv("PRTE_MCA_PREFIXES", evar, true, &environ);
        free(evar);
    }
}

int prte_init_minimum(void)
{
    int ret;
    char *path = NULL;
    char *extra;
    const char *rvers;
    char token[100];
    unsigned int major, minor, release;
    unsigned int reqmajor, reqminor, reqrelease;
    unsigned int maxmajor, maxminor, maxrelease;

    if (min_initialized) {
        return PRTE_SUCCESS;
    }
    min_initialized = true;

    /* check to see if the version of PMIx we were given in the
     * library path matches the version we were built against.
     * Because we are using PMIx internals, we cannot support
     * cross version operations from inside of PRRTE.
     */
    rvers = PMIx_Get_version();
    /* Check what sscanf actually converted. These returns used to be
     * assigned and thrown away, so a version string we could not parse left
     * major/minor/release uninitialized and the range checks below then ran
     * on whatever was on the stack - which can as easily pass as fail. */
    if (4 != sscanf(rvers, "%s %u.%u.%u",
                    token, &major, &minor, &release) ||
        3 != sscanf(PRTE_PMIX_MIN_VERSION_STRING, "%u.%u.%u",
                    &reqmajor, &reqminor, &reqrelease) ||
        3 != sscanf(PRTE_PMIX_MAX_VERSION_STRING, "%u.%u.%u",
                    &maxmajor, &maxminor, &maxrelease)) {
        fprintf(stderr, "************************************************\n");
        fprintf(stderr, "We were unable to parse the version of the PMIx\n");
        fprintf(stderr, "library we were given:\n\n");
        fprintf(stderr, "    Runtime:  %s\n", (NULL == rvers) ? "NULL" : rvers);
        fprintf(stderr, "    Minimum:  %s\n", PRTE_PMIX_MIN_VERSION_STRING);
        fprintf(stderr, "    Maximum:  %s\n\n", PRTE_PMIX_MAX_VERSION_STRING);
        fprintf(stderr, "Please update your LD_LIBRARY_PATH to point\n");
        fprintf(stderr, "us to the same PMIx version used to build PRRTE.\n");
        fprintf(stderr, "************************************************\n");
        return PRTE_ERR_SILENT;
    }

    /* check the version triplet agains the min values
     * specified in VERSION
     */
    if (!check_range(major, minor, release,
                     reqmajor, reqminor, reqrelease)) {
        print_error(major, minor, release,
                    reqmajor, reqminor, reqrelease,
                    "minimum", "Minimum");
        return PRTE_ERR_SILENT;
    }

    /* check the version triplet agains the max values
     * specified in VERSION
     */
    if (check_range(major, minor, release,
                    maxmajor, maxminor, maxrelease)) {
        print_error(major, minor, release,
                    maxmajor, maxminor, maxrelease,
                    "maximum", "Maximum");
        return PRTE_ERR_SILENT;
    }

    /* Protect against the envar version of the Slurm
     * custom args MCA param. This is an unfortunate
     * hack that hopefully will eventually go away.
     * See both of the following for detailed
     * explanations and discussion:
     *
     * https://github.com/openpmix/prrte/issues/1974
     * https://github.com/open-mpi/ompi/issues/12471
     *
     * Orgs/users wanting to add custom args to the
     * internal "srun" command used to spawn the
     * PRRTE daemons must do so via the default MCA
     * param files (system or user), or via the
     * prterun (or its proxy) cmd line
     */
    unsetenv("PRTE_MCA_plm_slurm_args");
    unsetenv("OMPI_MCA_plm_slurm_args");

    /* carry across the toolname */
    pmix_tool_basename = prte_tool_basename;

    prte_publish_mca_prefixes();

    /* initialize install dirs code */
    ret = pmix_mca_base_framework_open(&prte_prteinstalldirs_base_framework,
                                       PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != ret) {
        fprintf(stderr,
                "prte_prteinstalldirs_base_open() failed -- process will likely abort (%s:%d, "
                "returned %d instead of PRTE_SUCCESS)\n",
                __FILE__, __LINE__, ret);
        return ret;
    }

    /* initialize the MCA infrastructure.  PRTE_MCA_mca_base_component_path
     * names additional directories to search, mirroring what PMIx offers
     * for its own components: the installed location is the only one we
     * would otherwise look in, which leaves no way to run against
     * components that have been built but not installed - a build tree,
     * for one, which is where "make check" runs. */
    extra = getenv("PRTE_MCA_mca_base_component_path");
    if (check_exist(prte_install_dirs.pmixlibdir)) {
        if (NULL == extra) {
            pmix_asprintf(&path, "prte@%s", prte_install_dirs.pmixlibdir);
        } else {
            pmix_asprintf(&path, "prte@%s%c%s", extra, PMIX_ENV_SEP,
                          prte_install_dirs.pmixlibdir);
        }
    } else if (NULL != extra) {
        pmix_asprintf(&path, "prte@%s", extra);
    }
    ret = pmix_init_util(NULL, 0, path);
    if (NULL != path) {
        free(path);
    }
    if (PMIX_SUCCESS != ret) {
        return prte_pmix_convert_status(ret);
    }
    pmix_show_help_add_data("prte", prte_show_help_data);

    /* keyval lex-based parser */
    /* Setup the parameter system */
    if (PRTE_SUCCESS != (ret = pmix_mca_base_var_init())) {
        return ret;
    }

    /* Registration happens in two phases, and the order below is the whole
     * point of splitting it: an MCA variable evaluates its environment exactly
     * once, when it is first registered, and the parameter files are applied
     * by publishing their contents into the environment.  So anything
     * registered before that publication would ignore the files entirely -
     * which is precisely what every prte_* parameter used to do.
     *
     * Phase one therefore registers only the parameters that say where the
     * files are (they cannot come from the files they locate); the files are
     * then read; and everything else is registered afterwards, so it sees an
     * environment that already carries the files' values.  The install
     * directories - and thus the default config-file path - are known by now,
     * so this is the earliest point at which any of it can run. */
    ret = prte_register_paramfile_params();
    if (PRTE_SUCCESS != ret) {
        if (PRTE_ERR_SILENT != ret) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:startup:internal-failure", true,
                           "prte register paramfile params", PRTE_ERROR_NAME(ret), ret);
        }
        return 1;
    }

    /* pre-load any default mca param files. A malformed file has to be
     * fatal: the values in it steer component selection and launch, so
     * silently carrying on with a partial set - which is what discarding
     * this return did - starts a DVM configured differently from what the
     * files say. */
    ret = prte_preload_default_mca_params();
    if (PRTE_SUCCESS != ret) {
        if (PRTE_ERR_SILENT != ret) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:startup:internal-failure", true,
                           "prte preload mca params", PRTE_ERROR_NAME(ret), ret);
        }
        return ret;
    }

    /* A bootstrapping daemon must publish the DVM-wide MCA parameters it reads
     * from prte.conf before those parameters are first registered below.  It
     * runs after the param files so that its own overwrite=true settings win
     * over them, as a DVM-wide configuration must.  prte_bootstrap_setup comes
     * either from the argument vector (prted sets it before prte_init_util was
     * called) or from the parameter registered in phase one above. */
    if (prte_bootstrap_setup) {
        if (PRTE_SUCCESS != (ret = prte_ess_base_bootstrap_params())) {
            if (PRTE_ERR_SILENT != ret) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:startup:internal-failure", true,
                               "prte bootstrap params", PRTE_ERROR_NAME(ret), ret);
            }
            return 1;
        }
    }

    /* Register all global MCA Params */
    if (PRTE_SUCCESS != (ret = prte_register_params())) {
        if (PRTE_ERR_SILENT != ret) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:startup:internal-failure", true,
                           "prte register params",
                           PRTE_ERROR_NAME(ret), ret);
        }
        return 1;
    }

    return PRTE_SUCCESS;
}

int prte_init_util(prte_proc_type_t flags)
{
    int ret;
    char *error = NULL;

    if (util_initialized) {
        return PRTE_SUCCESS;
    }
    util_initialized = true;

    ret = prte_init_minimum();
    if (PRTE_SUCCESS != ret) {
        return ret;
    }

    /* ensure we know the type of proc for when we finalize */
    prte_process_info.proc_type = flags;

    /* initialize the output system */
    pmix_output_init();

    /* set the nodename so anyone who needs it has it - this
     * must come AFTER we initialize the installdirs */
    prte_setup_hostname();

    /* pretty-print stack handlers */
    if (PRTE_SUCCESS != (ret = prte_util_register_stackhandlers())) {
        error = "prte_util_register_stackhandlers";
        goto error;
    }

    /* set system resource limits - internally protected against
     * doing so twice in cases where the launch agent did it for us
     */
    if (PRTE_SUCCESS != (ret = prte_util_init_sys_limits(&error))) {
        // the message is rendered already; it is missing only if that failed
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:syslimit", false,
                       (NULL == error) ? "PRTE was unable to set the system resource limits it was asked to set" : error);
        free(error);
        return PRTE_ERR_SILENT;
    }

    ret = pmix_mca_base_framework_open(&prte_prtebacktrace_base_framework,
                                       PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != ret) {
        error = "prte_backtrace_base_open";
        goto error;
    }

    return PRTE_SUCCESS;

error:
    if (PRTE_ERR_SILENT != ret) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:startup:internal-failure", true, error,
                       PRTE_ERROR_NAME(ret), ret);
    }

    return ret;
}

int prte_init(int *pargc, char ***pargv, prte_proc_type_t flags)
{
    int ret;
    char *error = NULL;

    PMIX_ACQUIRE_THREAD(&prte_init_lock);
    if (prte_initialized) {
        PMIX_RELEASE_THREAD(&prte_init_lock);
        return PRTE_SUCCESS;
    }
    PMIX_RELEASE_THREAD(&prte_init_lock);

    ret = prte_init_util(flags);
    if (PRTE_SUCCESS != ret) {
        return ret;
    }

    /*
     * Initialize the event library
     */
    if (PRTE_SUCCESS != (ret = prte_event_base_open())) {
        error = "prte_event_base_open";
        goto error;
    }

    /* setup the locks */
    if (PRTE_SUCCESS != (ret = prte_locks_init())) {
        error = "prte_locks_init";
        goto error;
    }

    /* Ensure the rest of the process info structure is initialized */
    if (PRTE_SUCCESS != (ret = prte_proc_info())) {
        error = "prte_proc_info";
        goto error;
    }

    if (PRTE_SUCCESS != (ret = prte_hwloc_base_register())) {
        error = "prte_hwloc_base_register";
        goto error;
    }

    /* let the pmix server register params */
    pmix_server_register_params();

    /* open hwloc - this is where the DVM-wide "bindto" value is validated,
     * so a bad one has to stop us here rather than be diagnosed and ignored */
    if (PRTE_SUCCESS != (ret = prte_hwloc_base_open())) {
        error = "prte_hwloc_base_open";
        goto error;
    }

    /* setup the global job and node arrays */
    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    ret = pmix_pointer_array_init(prte_job_data,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                  PRTE_GLOBAL_ARRAY_MAX_SIZE,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "setup job array";
        goto error;
    }
    prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
    ret = pmix_pointer_array_init(prte_node_pool, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                  PRTE_GLOBAL_ARRAY_MAX_SIZE,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "setup node array";
        goto error;
    }
    prte_setops = PMIX_NEW(pmix_pointer_array_t);
    ret = pmix_pointer_array_init(prte_setops, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                  PRTE_GLOBAL_ARRAY_MAX_SIZE,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "setup setops array";
        goto error;
    }
    prte_psets = PMIX_NEW(pmix_pointer_array_t);
    ret = pmix_pointer_array_init(prte_psets, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                  PRTE_GLOBAL_ARRAY_MAX_SIZE,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "setup psets array";
        goto error;
    }
    prte_sessions = PMIX_NEW(pmix_pointer_array_t);
    ret = pmix_pointer_array_init(prte_sessions,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                  PRTE_GLOBAL_ARRAY_MAX_SIZE,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "setup session array";
        goto error;
    }
    /* Create a session object for the DVM and let it point to the node
     * pool. Its id is 0: the session holding the DVM's initial nodes, as
     * the scheduler numbers its own from 1. UINT32_MAX is no session's id -
     * PMIx reserves it for "not assigned", and session control for "every
     * session" */
    prte_default_session = PMIX_NEW(prte_session_t);
    prte_default_session->session_id = 0;
    prte_default_session->alloc_refid = strdup("prte://session/default");
    PMIX_RELEASE(prte_default_session->nodes);
    prte_default_session->nodes = prte_node_pool;
    ret = prte_set_session_object(prte_default_session);
    if (PRTE_SUCCESS != ret) {
        error = "set session object";
        goto error;
    }

    prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
    ret = pmix_pointer_array_init(prte_node_topologies, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                  PRTE_GLOBAL_ARRAY_MAX_SIZE,
                                  PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "setup node topologies array";
        goto error;
    }

    /* open the SCHIZO framework as everyone needs it, and the
     * ess will use it to help select its component */
    ret = pmix_mca_base_framework_open(&prte_schizo_base_framework,
                                       PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "prte_schizo_base_open";
        goto error;
    }

    if (PRTE_SUCCESS != (ret = prte_schizo_base_select())) {
        error = "prte_schizo_base_select";
        goto error;
    }

    /* The master runs each personality's one-time setup here, before
     * prte_ess.init() starts the PMIx server: the ompi personality sets
     * environment variables, which is safe only while no PMIx thread can
     * be reading the environment. Done at the first spawn that asks for
     * it, as it used to be, it raced with that thread */
    if (PRTE_PROC_IS_MASTER) {
        if (PRTE_SUCCESS != (ret = prte_schizo_base_init_modules())) {
            error = "prte_schizo_base_init_modules";
            goto error;
        }
    }

    /* open the ESS and select the correct module for this environment */
    ret = pmix_mca_base_framework_open(&prte_ess_base_framework,
                                       PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        error = "prte_ess_base_open";
        goto error;
    }

    if (PRTE_SUCCESS != (ret = prte_ess_base_select())) {
        error = "prte_ess_base_select";
        goto error;
    }

    /* Stand up the pool of worker threads.  Only the DVM master and the
     * daemons have anything to put on it - peer sockets and local children -
     * so a tool spins no threads it will never use.
     *
     * This must precede prte_ess.init(), which is where the OOB is opened:
     * a peer built before the pool exists is pinned to the main progress
     * thread for its whole life, and a daemon's peer to the HNP - the one
     * socket everything it does crosses - is built right there. */
    if (PRTE_PROC_IS_MASTER || PRTE_PROC_IS_DAEMON) {
        if (PRTE_SUCCESS != (ret = prte_worker_pool_init())) {
            error = "prte_worker_pool_init";
            goto error;
        }
    }

    /* initialize the RTE for this environment */
    if (PRTE_SUCCESS != (ret = prte_ess.init(*pargc, *pargv))) {
        error = "prte_ess_init";
        goto error;
    }

    /* initialize the cache */
    prte_cache = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_cache, 1, INT_MAX, 1);

    /* initialize launch-fence held-job arrays */
    prte_held_jobs = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_held_jobs, 1, INT_MAX, 1);
    prte_prelaunch_held_jobs = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_prelaunch_held_jobs, 1, INT_MAX, 1);
    PMIX_CONSTRUCT(&prte_shrink_campaigns, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grow_campaigns, pmix_list_t);

    /* All done */
    PMIX_ACQUIRE_THREAD(&prte_init_lock);
    prte_initialized = true;
    PMIX_RELEASE_THREAD(&prte_init_lock);
    return PRTE_SUCCESS;

error:
    if (PRTE_ERR_SILENT != ret) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "prte_init:startup:internal-failure", true, error,
                       PRTE_ERROR_NAME(ret), ret);
    }

    return ret;
}

static bool check_pmix_overlap(char *var, char *value, bool overwrite)
{
    char *tmp;

    if (0 == strncmp(var, "dl_", 3)) {
        pmix_asprintf(&tmp, "PMIX_MCA_pdl_%s", &var[3]);
        setenv(tmp, value, overwrite);
        free(tmp);
        return true;
    } else if (0 == strncmp(var, "oob_", 4) &&
               NULL == strstr(var, "verbose")) {
        pmix_asprintf(&tmp, "PMIX_MCA_ptl_%s", &var[4]);
        setenv(tmp, value, overwrite);
        free(tmp);
        return true;
    } else if (0 == strncmp(var, "hwloc_", 6)) {
        pmix_asprintf(&tmp, "PMIX_MCA_%s", var);
        setenv(tmp, value, overwrite);
        free(tmp);
        return true;
    } else if (0 == strncmp(var, "if_", 3)) {
        // need to convert if to pif
        pmix_asprintf(&tmp, "PMIX_MCA_pif_%s", &var[3]);
        setenv(tmp, value, overwrite);
        free(tmp);
        return true;
    } else if (0 == strncmp(var, "mca_", 4)) {
        pmix_asprintf(&tmp, "PMIX_MCA_%s", var);
        setenv(tmp, value, overwrite);
        free(tmp);
        return true;
    }
    return false;
}

int prte_preload_default_mca_params(void)
{
    char *file, *home, *tmp, **paths = NULL;
    pmix_list_t params, params2, pfinal;
    pmix_mca_base_var_file_value_t *fv, *fv2, *fvnext, *fvnext2;
    bool match;
    int i, rc;

    home = (char*)pmix_home_directory(-1);
    PMIX_CONSTRUCT(&params, pmix_list_t);
    PMIX_CONSTRUCT(&params2, pmix_list_t);
    PMIX_CONSTRUCT(&pfinal, pmix_list_t);

    if (NULL == prte_param_files) {
        /* start with the system-level defaults */
        file = pmix_os_path(false, prte_install_dirs.sysconfdir, "prte-mca-params.conf", NULL);
        rc = pmix_mca_base_parse_paramfile(file, &params);
        free(file);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            // it is okay if the file isn't found
            goto failed;
        }
        /* now get the user-level defaults */
        file = pmix_os_path(false, home, ".prte", "mca-params.conf", NULL);
        rc = pmix_mca_base_parse_paramfile(file, &params2);
        free(file);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            // it is okay if the file isn't found
            goto failed;
        }
    } else {
        // split the string on commas
        paths = PMIx_Argv_split(prte_param_files, ',');
        // process each path
        for (i=0; NULL != paths[i]; i++) {
            rc = pmix_mca_base_parse_paramfile(paths[i], &params);
            if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
                // it is okay if the file isn't found
                PMIx_Argv_free(paths);
                goto failed;
            }
        }
        PMIx_Argv_free(paths);
    }

    /* cross-check the lists, keeping the params2 entries over any
     * matching params entries as they overwrite the system ones */
    PMIX_LIST_FOREACH_SAFE(fv, fvnext, &params, pmix_mca_base_var_file_value_t) {
        match = false;
        PMIX_LIST_FOREACH_SAFE(fv2, fvnext2, &params2, pmix_mca_base_var_file_value_t) {
            /* do we have a match? */
            if (0 == strcmp(fv->mbvfv_var, fv2->mbvfv_var)) {
                /* transfer the user-level default to the final list */
                pmix_list_remove_item(&params2, &fv2->super);
                pmix_list_append(&pfinal, &fv2->super);
                /* remove and release the system-level duplicate */
                pmix_list_remove_item(&params, &fv->super);
                PMIX_RELEASE(fv);
                match = true;
                break;
            }
        }
        if (!match) {
            /* transfer the system-level default to the final list */
            pmix_list_remove_item(&params, &fv->super);
            pmix_list_append(&pfinal, &fv->super);
        }
    }
    /* transfer any remaining use-level defaults to the final list
     * as they had no matches */
    while (NULL != (fv2 = (pmix_mca_base_var_file_value_t*)pmix_list_remove_first(&params2))) {
        pmix_list_append(&pfinal, &fv2->super);
    }
    PMIX_LIST_DESTRUCT(&params);
    PMIX_LIST_DESTRUCT(&params2);

    // process any override params. Both lists are re-constructed (params2
    // stays empty) so that the shared error exit below can destruct all
    // three unconditionally.
    PMIX_CONSTRUCT(&params, pmix_list_t);
    PMIX_CONSTRUCT(&params2, pmix_list_t);
    if (NULL != prte_override_param_file) {
        // process the file
        rc = pmix_mca_base_parse_paramfile(prte_override_param_file, &params);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            // it is okay if the file isn't found
            goto failed;
        }
        if (0 < pmix_list_get_size(&params)) {
            // check the params against any given
            PMIX_LIST_FOREACH(fv, &pfinal, pmix_mca_base_var_file_value_t) {
                PMIX_LIST_FOREACH(fv2, &params, pmix_mca_base_var_file_value_t) {
                    if (0 == strcmp(fv->mbvfv_var, fv2->mbvfv_var)) {
                        if (!prte_suppress_override_warning) {
                            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-pmix-mca-var.txt", "overridden-param-set", true, fv->mbvfv_var);
                        }
                        free(fv->mbvfv_var);
                        fv->mbvfv_var = strdup(fv2->mbvfv_var);
                        free(fv->mbvfv_value);
                        fv->mbvfv_value = strdup(fv2->mbvfv_value);
                        break;
                    }
                }
            }
            // now overwrite any envars
            PMIX_LIST_FOREACH(fv, &params, pmix_mca_base_var_file_value_t) {
                if (pmix_pmdl_base_check_pmix_param(fv->mbvfv_var)) {
                    pmix_asprintf(&tmp, "PMIX_MCA_%s", fv->mbvfv_var);
                    if (!prte_suppress_override_warning && NULL != getenv(tmp)) {
                        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-pmix-mca-var.txt", "overridden-param-set", true, tmp);
                    }
                    // set it, and overwrite if they already
                    // have a value in our environment
                    setenv(tmp, fv->mbvfv_value, true);
                    free(tmp);
                } else {
                    pmix_asprintf(&tmp, "PRTE_MCA_%s", fv->mbvfv_var);
                    if (!prte_suppress_override_warning && NULL != getenv(tmp)) {
                        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-pmix-mca-var.txt", "overridden-param-set", true, tmp);
                    }
                    // set it, and overwrite if they already
                    // have a value in our environment
                    setenv(tmp, fv->mbvfv_value, true);
                    free(tmp);
                    // if this relates to the DL, OOB, HWLOC, or IF,
                    // or mca frameworks, then we also need to set
                    // the equivalent PMIx value
                    if (check_pmix_overlap(fv->mbvfv_var, fv->mbvfv_value, true) &&
                        !prte_suppress_override_warning) {
                        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-pmix-mca-var.txt", "overridden-param-set", true, fv->mbvfv_var);
                    }
                }
            }
        }
        PMIX_LIST_DESTRUCT(&params);
        PMIX_CONSTRUCT(&params, pmix_list_t);
    }
    PMIX_LIST_DESTRUCT(&params);
    PMIX_LIST_DESTRUCT(&params2);

    /* now process the final list - but do not overwrite if the
     * user already has the param in our environment as their
     * environment settings override all defaults */
    PMIX_LIST_FOREACH(fv, &pfinal, pmix_mca_base_var_file_value_t) {
        if (pmix_pmdl_base_check_pmix_param(fv->mbvfv_var)) {
            pmix_asprintf(&tmp, "PMIX_MCA_%s", fv->mbvfv_var);
            // set it, but don't overwrite if they already
            // have a value in our environment
            setenv(tmp, fv->mbvfv_value, false);
            free(tmp);
        } else {
            pmix_asprintf(&tmp, "PRTE_MCA_%s", fv->mbvfv_var);
            // set it, but don't overwrite if they already
            // have a value in our environment
            setenv(tmp, fv->mbvfv_value, false);
            free(tmp);
            // if this relates to the DL, OOB, HWLOC, or IF,
            // or mca frameworks, then we also need to set
            // the equivalent PMIx value
            check_pmix_overlap(fv->mbvfv_var, fv->mbvfv_value, false);
        }
    }

    PMIX_LIST_DESTRUCT(&pfinal);
    return PRTE_SUCCESS;

failed:
    /* every one of these bail-outs used to return with the three lists still
     * holding their parsed entries */
    PMIX_LIST_DESTRUCT(&params);
    PMIX_LIST_DESTRUCT(&params2);
    PMIX_LIST_DESTRUCT(&pfinal);
    return rc;
}
