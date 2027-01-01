/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the plm (Process Launch Manager) framework.
 *
 * The substantive work of plm -- standing up prted daemons and driving the
 * job state machine as they report back -- needs a live DVM (and, for the
 * RM components, a live resource manager), so it is covered by the
 * integration and dockerswarm harnesses. What can be checked in isolation
 * is everything the launch path *builds* before it ever forks anything,
 * plus the invariants the rest of the tree depends on:
 *
 *   1. plm_types.h. The job/proc/node/app state codes and the PLM command
 *      codes are hand-assigned integers consumed tree-wide, and the
 *      top-level AGENTS.md rule is that every value must stay unique
 *      within its family -- a duplicate silently makes two distinct codes
 *      compare equal. We check uniqueness mechanically, plus the
 *      "boundary" relationships (UNTERMINATED / TERMINATED / ERROR) that
 *      code all over the tree tests with < and >.
 *
 *   2. The module contract. Every component fills in the same vtable and
 *      the selected one is copied wholesale into prte_plm, so a NULL slot
 *      is a crash at first use. The default (local-only) module and the
 *      ssh module -- the always-built fallback -- are checked here.
 *
 *   3. prte_plm_base_wrap_args: quotes the value of a "...mca" option so
 *      launchers/shells do not split multi-word values.
 *
 *   4. prte_plm_base_setup_prted_cmd: splits prte_launch_agent and reports
 *      where the "prted" word landed, which is what lets a wrapper
 *      ("valgrind ... prted") be handled.
 *
 *   5. prte_plm_base_prted_append_basic_args: the daemon command line.
 *      This is the one every launcher hands to ssh/srun/aprun/lsb_launch,
 *      so its content matters: the vpid template must be recorded, the
 *      frameworks the daemons must not open (rmaps/ras/plm) must be
 *      dropped, MCA values must survive intact (including values that
 *      themselves contain '='), and the pass_environ_mca_params opt-out
 *      must actually suppress the environment-derived params.
 *
 *   6. prte_plm_base_set_hnp_name / prte_plm_base_create_jobid: the DVM
 *      base nspace and the monotonic "base@N" job nspaces derived from it.
 */

#include "prte_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "constants.h"
#include "src/mca/base/pmix_base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_environ.h"
#include "src/util/proc_info.h"

#include "src/rml/rml.h"
#include "src/rml/oob/oob.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/mca/state/state.h"

#include "src/mca/plm/base/base.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/plm/plm.h"
#include "src/mca/plm/plm_types.h"
#include "src/mca/plm/ssh/plm_ssh.h"
#include "src/prted/pmix/pmix_server_internal.h"

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* find "needle" in an argv array, returning its index or -1 */
static int idx_of(char **argv, const char *needle)
{
    int i;

    for (i = 0; NULL != argv && NULL != argv[i]; i++) {
        if (0 == strcmp(argv[i], needle)) {
            return i;
        }
    }
    return -1;
}

/* does argv contain the three-word sequence <flag> <name> <value>? */
static bool has_mca(char **argv, const char *flag, const char *name, const char *value)
{
    int i;

    for (i = 0; NULL != argv && NULL != argv[i] && NULL != argv[i + 1] && NULL != argv[i + 2];
         i++) {
        if (0 == strcmp(argv[i], flag) &&
            0 == strcmp(argv[i + 1], name) &&
            0 == strcmp(argv[i + 2], value)) {
            return true;
        }
    }
    return false;
}

/* is "name" present as the value of any --prtemca/--pmixmca option? */
static bool has_mca_name(char **argv, const char *name)
{
    int i;

    for (i = 0; NULL != argv && NULL != argv[i] && NULL != argv[i + 1]; i++) {
        if ((0 == strcmp(argv[i], "--prtemca") || 0 == strcmp(argv[i], "--pmixmca")) &&
            0 == strcmp(argv[i + 1], name)) {
            return true;
        }
    }
    return false;
}

/*
 * The state codes are hand-assigned offsets and MUST stay unique within
 * their family: a collision makes two distinct states compare equal, which
 * is a miserable bug to track down at runtime.
 */
static int test_state_code_uniqueness(void)
{
    int failures = 0;
    size_t i, j;

    int32_t jobstates[] = {
        PRTE_JOB_STATE_UNDEF, PRTE_JOB_STATE_INIT, PRTE_JOB_STATE_INIT_COMPLETE,
        PRTE_JOB_STATE_ALLOCATE, PRTE_JOB_STATE_ALLOCATION_COMPLETE, PRTE_JOB_STATE_MAP,
        PRTE_JOB_STATE_MAP_COMPLETE, PRTE_JOB_STATE_SYSTEM_PREP, PRTE_JOB_STATE_LAUNCH_DAEMONS,
        PRTE_JOB_STATE_DAEMONS_LAUNCHED, PRTE_JOB_STATE_DAEMONS_REPORTED, PRTE_JOB_STATE_VM_READY,
        PRTE_JOB_STATE_LAUNCH_APPS, PRTE_JOB_STATE_SEND_LAUNCH_MSG, PRTE_JOB_STATE_RUNNING,
        PRTE_JOB_STATE_SUSPENDED, PRTE_JOB_STATE_REGISTERED, PRTE_JOB_STATE_WAITING_FOR_DAEMONS,
        PRTE_JOB_STATE_LOCAL_LAUNCH_COMPLETE, PRTE_JOB_STATE_READY_FOR_DEBUG,
        PRTE_JOB_STATE_STARTED, PRTE_JOB_STATE_UNTERMINATED, PRTE_JOB_STATE_TERMINATED,
        PRTE_JOB_STATE_ALL_JOBS_COMPLETE, PRTE_JOB_STATE_DAEMONS_TERMINATED,
        PRTE_JOB_STATE_NOTIFY_COMPLETED, PRTE_JOB_STATE_NOTIFIED, PRTE_JOB_STATE_ERROR,
        PRTE_JOB_STATE_KILLED_BY_CMD, PRTE_JOB_STATE_ABORTED, PRTE_JOB_STATE_FAILED_TO_START,
        PRTE_JOB_STATE_ABORTED_BY_SIG, PRTE_JOB_STATE_ABORTED_WO_SYNC, PRTE_JOB_STATE_COMM_FAILED,
        PRTE_JOB_STATE_SENSOR_BOUND_EXCEEDED, PRTE_JOB_STATE_CALLED_ABORT,
        PRTE_JOB_STATE_HEARTBEAT_FAILED, PRTE_JOB_STATE_NEVER_LAUNCHED,
        PRTE_JOB_STATE_ABORT_ORDERED, PRTE_JOB_STATE_NON_ZERO_TERM,
        PRTE_JOB_STATE_FAILED_TO_LAUNCH, PRTE_JOB_STATE_FORCED_EXIT,
        PRTE_JOB_STATE_SILENT_ABORT, PRTE_JOB_STATE_REPORT_PROGRESS,
        PRTE_JOB_STATE_ALLOC_FAILED, PRTE_JOB_STATE_MAP_FAILED, PRTE_JOB_STATE_CANNOT_LAUNCH,
        PRTE_JOB_STATE_FILES_POSN_FAILED, PRTE_JOB_STATE_FT_CHECKPOINT,
        PRTE_JOB_STATE_FT_CONTINUE, PRTE_JOB_STATE_FT_RESTART
    };
    int32_t procstates[] = {
        PRTE_PROC_STATE_UNDEF, PRTE_PROC_STATE_INIT, PRTE_PROC_STATE_RESTART,
        PRTE_PROC_STATE_TERMINATE, PRTE_PROC_STATE_RUNNING, PRTE_PROC_STATE_REGISTERED,
        PRTE_PROC_STATE_IOF_COMPLETE, PRTE_PROC_STATE_WAITPID_FIRED,
        PRTE_PROC_STATE_MODEX_READY, PRTE_PROC_STATE_READY_FOR_DEBUG,
        PRTE_PROC_STATE_UNTERMINATED, PRTE_PROC_STATE_TERMINATED, PRTE_PROC_STATE_ERROR,
        PRTE_PROC_STATE_KILLED_BY_CMD, PRTE_PROC_STATE_ABORTED, PRTE_PROC_STATE_FAILED_TO_START,
        PRTE_PROC_STATE_ABORTED_BY_SIG, PRTE_PROC_STATE_TERM_WO_SYNC,
        PRTE_PROC_STATE_COMM_FAILED, PRTE_PROC_STATE_SENSOR_BOUND_EXCEEDED,
        PRTE_PROC_STATE_CALLED_ABORT, PRTE_PROC_STATE_HEARTBEAT_FAILED,
        PRTE_PROC_STATE_MIGRATING, PRTE_PROC_STATE_CANNOT_RESTART,
        PRTE_PROC_STATE_TERM_NON_ZERO, PRTE_PROC_STATE_FAILED_TO_LAUNCH,
        PRTE_PROC_STATE_UNABLE_TO_SEND_MSG, PRTE_PROC_STATE_LIFELINE_LOST,
        PRTE_PROC_STATE_NO_PATH_TO_TARGET, PRTE_PROC_STATE_FAILED_TO_CONNECT,
        PRTE_PROC_STATE_PEER_UNKNOWN
    };
    int32_t nodestates[] = {
        PRTE_NODE_STATE_UNDEF, PRTE_NODE_STATE_UNKNOWN, PRTE_NODE_STATE_DOWN,
        PRTE_NODE_STATE_UP, PRTE_NODE_STATE_REBOOT, PRTE_NODE_STATE_DO_NOT_USE,
        PRTE_NODE_STATE_NOT_INCLUDED, PRTE_NODE_STATE_ADDED
    };
    int32_t appstates[] = {
        PRTE_APP_STATE_UNDEF, PRTE_APP_STATE_INIT, PRTE_APP_STATE_ALL_MAPPED,
        PRTE_APP_STATE_RUNNING, PRTE_APP_STATE_COMPLETED
    };
    int32_t cmds[] = {
        PRTE_PLM_LAUNCH_JOB_CMD, PRTE_PLM_UPDATE_PROC_STATE, PRTE_PLM_REGISTERED_CMD,
        PRTE_PLM_TOOL_ATTACHED_CMD, PRTE_PLM_READY_FOR_DEBUG_CMD, PRTE_PLM_LOCAL_LAUNCH_COMP_CMD
    };
    struct {
        const char *name;
        int32_t *vals;
        size_t n;
    } families[] = {
        {"job state", jobstates, sizeof(jobstates) / sizeof(jobstates[0])},
        {"proc state", procstates, sizeof(procstates) / sizeof(procstates[0])},
        {"node state", nodestates, sizeof(nodestates) / sizeof(nodestates[0])},
        {"app state", appstates, sizeof(appstates) / sizeof(appstates[0])},
        {"plm cmd", cmds, sizeof(cmds) / sizeof(cmds[0])}
    };
    size_t f;

    for (f = 0; f < sizeof(families) / sizeof(families[0]); f++) {
        for (i = 0; i < families[f].n; i++) {
            for (j = i + 1; j < families[f].n; j++) {
                if (families[f].vals[i] == families[f].vals[j]) {
                    fprintf(stderr, "FAIL [%s]: duplicate value %d at entries %d and %d\n",
                            families[f].name, (int) families[f].vals[i], (int) i, (int) j);
                    failures++;
                }
            }
        }
    }

    /* the boundaries are load-bearing: code all over the tree decides
     * "still running?" and "abnormal?" by comparing against them */
    CHECK("job running states below UNTERMINATED",
          PRTE_JOB_STATE_STARTED < PRTE_JOB_STATE_UNTERMINATED &&
          PRTE_JOB_STATE_RUNNING < PRTE_JOB_STATE_UNTERMINATED &&
          PRTE_JOB_STATE_READY_FOR_DEBUG < PRTE_JOB_STATE_UNTERMINATED);
    CHECK("job TERMINATED above UNTERMINATED",
          PRTE_JOB_STATE_UNTERMINATED < PRTE_JOB_STATE_TERMINATED);
    CHECK("job errors above ERROR",
          PRTE_JOB_STATE_TERMINATED < PRTE_JOB_STATE_ERROR &&
          PRTE_JOB_STATE_ERROR < PRTE_JOB_STATE_FAILED_TO_START &&
          PRTE_JOB_STATE_ERROR < PRTE_JOB_STATE_NEVER_LAUNCHED);
    CHECK("proc running states below UNTERMINATED",
          PRTE_PROC_STATE_RUNNING < PRTE_PROC_STATE_UNTERMINATED &&
          PRTE_PROC_STATE_REGISTERED < PRTE_PROC_STATE_UNTERMINATED);
    CHECK("proc TERMINATED above UNTERMINATED",
          PRTE_PROC_STATE_UNTERMINATED < PRTE_PROC_STATE_TERMINATED);
    CHECK("proc errors above ERROR",
          PRTE_PROC_STATE_TERMINATED < PRTE_PROC_STATE_ERROR &&
          PRTE_PROC_STATE_ERROR < PRTE_PROC_STATE_FAILED_TO_START &&
          PRTE_PROC_STATE_ERROR < PRTE_PROC_STATE_COMM_FAILED);
    /* external developers key off these starting points */
    CHECK("job DYNAMIC above every defined job state",
          PRTE_JOB_STATE_FT_RESTART < PRTE_JOB_STATE_DYNAMIC);
    CHECK("proc DYNAMIC above every defined proc state",
          PRTE_PROC_STATE_PEER_UNKNOWN < PRTE_PROC_STATE_DYNAMIC);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_state_code_uniqueness\n");
    }
    return failures;
}

/*
 * The selected module is copied wholesale into prte_plm and called without
 * NULL checks, so every slot a launcher relies on must be wired. Only
 * remote_spawn is genuinely optional (ssh alone implements the tree
 * fan-out) and finalize is optional for the default module.
 */
/*
 * Ask the framework for a component by name, and for the module that
 * component hands *this* process.
 *
 * These are two different questions.  A component is present whenever the
 * framework opened it; whether it yields a module is up to its query,
 * which is free to decline - iof/prted, for one, answers only a daemon.
 * Naming the component's module symbol instead would assume it was linked
 * into libprrte, which is false with --enable-mca-dso: there the component
 * is a separate DSO and the symbol is not there to link against.
 */
static prte_plm_base_module_t *plm_module(const char *name)
{
    pmix_mca_base_component_list_item_t *cli;
    pmix_mca_base_module_t *mod = NULL;
    int pri = 0;

    PMIX_LIST_FOREACH(cli, &prte_plm_base_framework.framework_components,
                      pmix_mca_base_component_list_item_t)
    {
        if (0 != strcmp(name, cli->cli_component->pmix_mca_component_name)) {
            continue;
        }
        if (NULL == cli->cli_component->pmix_mca_query_component) {
            return NULL;
        }
        if (PRTE_SUCCESS != cli->cli_component->pmix_mca_query_component(&mod, &pri)) {
            return NULL;
        }
        return (prte_plm_base_module_t *) mod;
    }
    return NULL;
}

static int test_module_contract(void)
{
    int failures = 0;

    /* the default "local only" module installed by the framework */
    CHECK("default init set", NULL != prte_plm.init);
    CHECK("default set_hnp_name set", NULL != prte_plm.set_hnp_name);
    CHECK("default spawn set", NULL != prte_plm.spawn);
    CHECK("default terminate_job set", NULL != prte_plm.terminate_job);
    CHECK("default terminate_orteds set", NULL != prte_plm.terminate_orteds);
    CHECK("default terminate_procs set", NULL != prte_plm.terminate_procs);
    CHECK("default signal_job set", NULL != prte_plm.signal_job);
    CHECK("default set_hnp_name identity",
          prte_plm_base_set_hnp_name == prte_plm.set_hnp_name);
    CHECK("default terminate_job identity",
          prte_plm_base_prted_terminate_job == prte_plm.terminate_job);
    CHECK("default terminate_procs identity",
          prte_plm_base_prted_kill_local_procs == prte_plm.terminate_procs);
    CHECK("default signal_job identity",
          prte_plm_base_prted_signal_local_procs == prte_plm.signal_job);

    /* ssh: the always-available fallback and the only tree-spawner.  Its
     * query is environment-sensitive (it declines when an indicated launch
     * agent is missing), so a NULL module here is an answer, not a fault. */
    prte_plm_base_module_t *ssh = plm_module("ssh");
    if (NULL == ssh) {
        fprintf(stdout, "  (skipping ssh module checks: component declined)\n");
        goto ssh_done;
    }
    CHECK("ssh init set", NULL != ssh->init);
    CHECK("ssh set_hnp_name set", NULL != ssh->set_hnp_name);
    CHECK("ssh spawn set", NULL != ssh->spawn);
    CHECK("ssh remote_spawn set", NULL != ssh->remote_spawn);
    CHECK("ssh terminate_job set", NULL != ssh->terminate_job);
    CHECK("ssh terminate_orteds set", NULL != ssh->terminate_orteds);
    CHECK("ssh terminate_procs set", NULL != ssh->terminate_procs);
    CHECK("ssh signal_job set", NULL != ssh->signal_job);
    CHECK("ssh finalize set", NULL != ssh->finalize);
    CHECK("ssh set_hnp_name identity",
          prte_plm_base_set_hnp_name == ssh->set_hnp_name);
ssh_done:

    /* the base defaults every component inherits */
    CHECK("nodes assigned at launch defaults true",
          prte_plm_globals.daemon_nodes_assigned_at_launch);
    CHECK("environ mca params passed by default", prte_plm_globals.pass_environ_mca_params);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_module_contract\n");
    }
    return failures;
}

/*
 * A kill command that names no procs tells the daemons to kill every proc they
 * have, so an array with nothing in it must not become one. Nothing here can
 * send, so a refusal is the only way to get an answer at all.
 */
static int test_kill_names_nobody(void)
{
    int failures = 0;
    pmix_pointer_array_t procs;

    PMIX_CONSTRUCT(&procs, pmix_pointer_array_t);
    pmix_pointer_array_init(&procs, 1, INT_MAX, 1);
    CHECK("an empty array is refused",
          PRTE_ERR_NOT_FOUND == prte_plm_base_prted_kill_local_procs(&procs));
    PMIX_DESTRUCT(&procs);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_kill_names_nobody\n");
    }
    return failures;
}

/*
 * wrap_args quotes the VALUE of any option whose name ends in "mca" so a
 * multi-word value survives the trip through a shell or a launcher.
 */
static int test_wrap_args(void)
{
    int failures = 0;
    char **argv = NULL;

    PMIx_Argv_append_nosize(&argv, "prted");
    PMIx_Argv_append_nosize(&argv, "--prtemca");
    PMIx_Argv_append_nosize(&argv, "prte_base_help_aggregate");
    PMIx_Argv_append_nosize(&argv, "one two");
    PMIx_Argv_append_nosize(&argv, "--pmixmca");
    PMIx_Argv_append_nosize(&argv, "pmix_foo");
    PMIx_Argv_append_nosize(&argv, "\"already quoted\"");
    PMIx_Argv_append_nosize(&argv, "--leave-session-attached");

    prte_plm_base_wrap_args(argv);

    CHECK("value after --prtemca is quoted", 0 == strcmp(argv[3], "\"one two\""));
    CHECK("mca option name untouched", 0 == strcmp(argv[2], "prte_base_help_aggregate"));
    CHECK("already-quoted value left alone", 0 == strcmp(argv[6], "\"already quoted\""));
    CHECK("non-mca args untouched", 0 == strcmp(argv[0], "prted"));
    CHECK("trailing non-mca arg untouched",
          0 == strcmp(argv[7], "--leave-session-attached"));
    PMIx_Argv_free(argv);

    /* a truncated tail must not run off the end of the array */
    argv = NULL;
    PMIx_Argv_append_nosize(&argv, "--prtemca");
    PMIx_Argv_append_nosize(&argv, "dangling");
    prte_plm_base_wrap_args(argv);
    CHECK("dangling mca option survives", 0 == strcmp(argv[1], "dangling"));
    PMIx_Argv_free(argv);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_wrap_args\n");
    }
    return failures;
}

/*
 * setup_prted_cmd splits the launch agent and returns the index of the
 * "prted" word, which is what lets ssh separate a wrapper prefix
 * ("valgrind --tool=memcheck prted") from the daemon command itself.
 */
static int test_setup_prted_cmd(void)
{
    int failures = 0;
    char *save = prte_launch_agent;
    char **argv;
    int argc, loc;

    prte_launch_agent = "prted";
    argv = NULL;
    argc = 0;
    loc = prte_plm_base_setup_prted_cmd(&argc, &argv);
    CHECK("plain prted -> index 0", 0 == loc);
    CHECK("plain prted -> one word", 1 == argc && 0 == strcmp(argv[0], "prted"));
    PMIx_Argv_free(argv);

    prte_launch_agent = "valgrind --tool=memcheck prted";
    argv = NULL;
    argc = 0;
    loc = prte_plm_base_setup_prted_cmd(&argc, &argv);
    CHECK("wrapped prted -> index of prted", 2 == loc);
    CHECK("wrapped prted -> all words kept", 3 == argc);
    CHECK("wrapped prted -> wrapper first", 0 == strcmp(argv[0], "valgrind"));
    CHECK("wrapped prted -> prted at loc", 0 == strcmp(argv[loc], "prted"));
    PMIx_Argv_free(argv);

    /* a custom daemon: no "prted" word at all, so nothing to prefix */
    prte_launch_agent = "my_daemon";
    argv = NULL;
    argc = 0;
    loc = prte_plm_base_setup_prted_cmd(&argc, &argv);
    CHECK("custom daemon -> index 0", 0 == loc);
    CHECK("custom daemon -> kept verbatim", 0 == strcmp(argv[0], "my_daemon"));
    PMIx_Argv_free(argv);

    prte_launch_agent = save;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_setup_prted_cmd\n");
    }
    return failures;
}

/*
 * The daemon command line every launcher hands to its launch mechanism.
 * We drive it as a non-master so it reads the daemon count from
 * prte_process_info rather than needing a daemon job object.
 */
static int test_append_basic_args(void)
{
    int failures = 0;
    char **argv = NULL;
    int argc = 0, vpid_index = -1;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    char *save_uri = prte_process_info.my_hnp_uri;

    PRTE_PROC_MY_NAME->rank = 0;
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    prte_process_info.num_daemons = 7;
    prte_process_info.my_hnp_uri = strdup("prte-test@0.0;tcp://10.0.0.1:1234");

    /* a normal param, one whose VALUE contains '=', and three that must be
     * dropped because the daemons must not re-run mapping/allocation or
     * open a PLM they were not told to open */
    setenv("PRTE_MCA_plm_base_verbose", "5", 1);
    setenv("PRTE_MCA_prte_test_kv", "a=b", 1);
    setenv("PRTE_MCA_rmaps_base_mapping_policy", "byslot", 1);
    setenv("PRTE_MCA_ras_base_verbose", "5", 1);
    setenv("PRTE_MCA_plm", "ssh", 1);

    CHECK("append_basic_args succeeds",
          PRTE_SUCCESS == prte_plm_base_prted_append_basic_args(&argc, &argv, "env", &vpid_index));

    /* the vpid slot must be recorded so the launcher can substitute the
     * real vpid per node */
    CHECK("vpid index recorded", 0 <= vpid_index && vpid_index < argc);
    if (0 <= vpid_index && vpid_index < argc) {
        CHECK("vpid slot holds the template", 0 == strcmp(argv[vpid_index], "<template>"));
        CHECK("vpid slot follows ess_base_vpid",
              0 == strcmp(argv[vpid_index - 1], "ess_base_vpid"));
    }

    CHECK("ess module passed", has_mca(argv, "--prtemca", "ess", "env"));
    CHECK("daemon nspace passed",
          has_mca(argv, "--prtemca", "ess_base_nspace", prte_process_info.myproc.nspace));
    CHECK("daemon count passed", has_mca(argv, "--prtemca", "ess_base_num_procs", "7"));
    CHECK("hnp uri passed",
          has_mca(argv, "--prtemca", "prte_hnp_uri", prte_process_info.my_hnp_uri));

    /* environment-derived params: forwarded, with the value intact */
    CHECK("environ mca param forwarded",
          has_mca(argv, "--prtemca", "plm_base_verbose", "5"));
    CHECK("mca value containing '=' is not truncated",
          has_mca(argv, "--prtemca", "prte_test_kv", "a=b"));

    /* ... except the frameworks the daemons must never open */
    CHECK("rmaps param dropped", !has_mca_name(argv, "rmaps_base_mapping_policy"));
    CHECK("ras param dropped", !has_mca_name(argv, "ras_base_verbose"));
    CHECK("plm selection dropped", !has_mca_name(argv, "plm"));

    PMIx_Argv_free(argv);

    /* the documented remedy for an over-long command line: drop the
     * environment-derived params entirely, keeping everything else */
    prte_plm_globals.pass_environ_mca_params = false;
    argv = NULL;
    argc = 0;
    vpid_index = -1;
    CHECK("append_basic_args succeeds (no environ params)",
          PRTE_SUCCESS == prte_plm_base_prted_append_basic_args(&argc, &argv, "env", &vpid_index));
    CHECK("environ mca param suppressed", !has_mca_name(argv, "plm_base_verbose"));
    CHECK("required params still present", has_mca(argv, "--prtemca", "ess", "env"));
    CHECK("vpid slot still recorded", 0 <= vpid_index && 0 <= idx_of(argv, "<template>"));
    PMIx_Argv_free(argv);
    prte_plm_globals.pass_environ_mca_params = true;

    unsetenv("PRTE_MCA_plm_base_verbose");
    unsetenv("PRTE_MCA_prte_test_kv");
    unsetenv("PRTE_MCA_rmaps_base_mapping_policy");
    unsetenv("PRTE_MCA_ras_base_verbose");
    unsetenv("PRTE_MCA_plm");
    free(prte_process_info.my_hnp_uri);
    prte_process_info.my_hnp_uri = save_uri;
    prte_process_info.proc_type = save_type;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_append_basic_args\n");
    }
    return failures;
}

/*
 * The DVM's base nspace and the "base@N" job nspaces derived from it. Every
 * job in the DVM -- and the routing that finds it -- keys off these names.
 */
static int test_naming(void)
{
    int failures = 0;
    char *save_base = prte_plm_globals.base_nspace;
    uint32_t save_next = prte_plm_globals.next_jobid;
    pmix_proc_t save_me, save_hnp;
    prte_job_t *jdata, *jdata2;
    char expect[PMIX_MAX_NSLEN + 1];
    char expect2[PMIX_MAX_NSLEN + 1];

    memcpy(&save_me, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));
    memcpy(&save_hnp, PRTE_PROC_MY_HNP, sizeof(pmix_proc_t));

    /* create_jobid does not register the job, but it consults the global job
     * array when it has wrapped and is looking for a reusable jobid -- so we
     * still need the array a full prte_init() would have built for us */
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                PRTE_GLOBAL_ARRAY_MAX_SIZE, PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    }

    /* set_hnp_name honors an inherited PMIx server nspace */
    setenv("PMIX_SERVER_NSPACE", "inherited-nspace", 1);
    prte_plm_globals.base_nspace = NULL;
    CHECK("set_hnp_name (inherited) succeeds", PRTE_SUCCESS == prte_plm_base_set_hnp_name());
    CHECK("inherited nspace adopted",
          NULL != prte_plm_globals.base_nspace &&
          0 == strcmp(prte_plm_globals.base_nspace, "inherited-nspace"));
    CHECK("inherited nspace is my nspace",
          0 == strcmp(PRTE_PROC_MY_NAME->nspace, "inherited-nspace"));
    CHECK("HNP is me", 0 == strcmp(PRTE_PROC_MY_HNP->nspace, PRTE_PROC_MY_NAME->nspace) &&
                       PRTE_PROC_MY_HNP->rank == PRTE_PROC_MY_NAME->rank);
    free(prte_plm_globals.base_nspace);
    unsetenv("PMIX_SERVER_NSPACE");

    /* A base too long to leave room for "@" and a ten-digit jobid is
     * refused, wherever it comes from: cut short, every job's name came out
     * the same, and the jobid search then ran through every jobid. The
     * longest that fits is taken, and its last jobid still fits whole. */
    {
        char longbase[PMIX_MAX_NSLEN + 2];
        pmix_nspace_t nm;

        memset(longbase, 'n', sizeof(longbase));
        longbase[PMIX_MAX_NSLEN - 10] = '\0'; /* one too many */
        setenv("PMIX_SERVER_NSPACE", longbase, 1);
        prte_plm_globals.base_nspace = NULL;
        CHECK("an inherited base too long for a jobid is refused",
              PRTE_ERR_SILENT == prte_plm_base_set_hnp_name() &&
              NULL == prte_plm_globals.base_nspace);
        unsetenv("PMIX_SERVER_NSPACE");

        prte_plm_globals.base_nspace = strdup(longbase);
        CHECK("a derived base too long for a jobid is refused",
              PRTE_ERR_SILENT == prte_plm_base_set_hnp_name());
        free(prte_plm_globals.base_nspace);

        longbase[PMIX_MAX_NSLEN - 11] = '\0'; /* the longest that fits */
        prte_plm_globals.base_nspace = strdup(longbase);
        CHECK("the longest base that fits is taken",
              PRTE_SUCCESS == prte_plm_base_set_hnp_name());
        prte_plm_globals.next_jobid = UINT32_MAX - 1;
        CHECK("...and its largest jobid is named whole",
              PRTE_SUCCESS == prte_plm_base_next_jobid(nm) &&
              PMIX_MAX_NSLEN == strlen(nm) &&
              0 == strcmp(nm + strlen(longbase), "@4294967294"));
        free(prte_plm_globals.base_nspace);
        prte_plm_globals.base_nspace = NULL;
    }

    /* PMIX_SERVER_RANK is a rank in full or refused */
    setenv("PMIX_SERVER_NSPACE", "inherited-nspace", 1);
    setenv("PMIX_SERVER_RANK", "12x", 1);
    CHECK("a server rank with trailing junk is refused",
          PRTE_ERR_SILENT == prte_plm_base_set_hnp_name());
    free(prte_plm_globals.base_nspace);
    prte_plm_globals.base_nspace = NULL;
    setenv("PMIX_SERVER_RANK", "-1", 1);
    CHECK("a negative server rank is refused",
          PRTE_ERR_SILENT == prte_plm_base_set_hnp_name());
    free(prte_plm_globals.base_nspace);
    prte_plm_globals.base_nspace = NULL;
    setenv("PMIX_SERVER_RANK", "7", 1);
    CHECK("a server rank is taken",
          PRTE_SUCCESS == prte_plm_base_set_hnp_name() && 7 == PRTE_PROC_MY_NAME->rank);
    free(prte_plm_globals.base_nspace);
    prte_plm_globals.base_nspace = NULL;
    unsetenv("PMIX_SERVER_RANK");
    unsetenv("PMIX_SERVER_NSPACE");
    PRTE_PROC_MY_NAME->rank = 0;

    /* otherwise it derives one and hangs the HNP off it at "@0" */
    prte_plm_globals.base_nspace = strdup("prte-testhost-1234");
    CHECK("set_hnp_name succeeds", PRTE_SUCCESS == prte_plm_base_set_hnp_name());
    CHECK("HNP nspace is base@0",
          0 == strcmp(PRTE_PROC_MY_NAME->nspace, "prte-testhost-1234@0"));
    CHECK("HNP rank is 0", 0 == PRTE_PROC_MY_NAME->rank);
    CHECK("HNP field mirrors my name",
          0 == strcmp(PRTE_PROC_MY_HNP->nspace, PRTE_PROC_MY_NAME->nspace));

    /* jobids are handed out monotonically from the same base */
    prte_plm_globals.next_jobid = 1;
    jdata = PMIX_NEW(prte_job_t);
    CHECK("create_jobid succeeds", PRTE_SUCCESS == prte_plm_base_create_jobid(jdata));
    snprintf(expect, sizeof(expect), "%s@1", prte_plm_globals.base_nspace);
    CHECK("first jobid is base@1", 0 == strcmp(jdata->nspace, expect));
    CHECK("next_jobid advanced", 2 == prte_plm_globals.next_jobid);

    /* Naming does NOT enter the job in the global registry.  The two are
     * separate steps on purpose: a job is named at the DVM's door, where an
     * empty nspace would be read as a wildcard by every identity test it
     * then passes, but it is registered only when it reaches INIT -- until
     * then it may still be waiting on an allocation, or parked in
     * prte_cache, with no map for a joining daemon to be caught up from. */
    CHECK("naming did not register the job", NULL == prte_get_job_data_object(jdata->nspace));

    /* The "base@N" names are the DVM's own.  A tool naming itself takes one
     * only to join a job already there: one taking the name of a job named
     * but not yet registered - this one - left that job unable to register.
     * The test is of the name alone; a job under it decides the rest. */
    {
        char nm[PMIX_MAX_NSLEN + 8];

        CHECK("dvm nspace: base@1 is the DVM's", prte_plm_base_dvm_nspace(jdata->nspace));
        snprintf(nm, sizeof(nm), "%s@123456", prte_plm_globals.base_nspace);
        CHECK("dvm nspace: ...as is any base@N", prte_plm_base_dvm_nspace(nm));
        snprintf(nm, sizeof(nm), "%s@", prte_plm_globals.base_nspace);
        CHECK("dvm nspace: not base@ with no number", !prte_plm_base_dvm_nspace(nm));
        snprintf(nm, sizeof(nm), "%s@1x", prte_plm_globals.base_nspace);
        CHECK("dvm nspace: not base@ and more than a number", !prte_plm_base_dvm_nspace(nm));
        snprintf(nm, sizeof(nm), "%sx@1", prte_plm_globals.base_nspace);
        CHECK("dvm nspace: not another base", !prte_plm_base_dvm_nspace(nm));
        CHECK("dvm nspace: not the base itself",
              !prte_plm_base_dvm_nspace(prte_plm_globals.base_nspace));
        CHECK("dvm nspace: not a name of the tool's own", !prte_plm_base_dvm_nspace("mytool"));
        CHECK("dvm nspace: not nothing", !prte_plm_base_dvm_nspace(NULL));

        CHECK("tool name: a tool may not name itself into a job not yet registered",
              PRTE_EXISTS == prte_pmix_server_tool_may_name(jdata->nspace, NULL));
        CHECK("tool name: ...but may join one that is",
              PRTE_SUCCESS == prte_pmix_server_tool_may_name(jdata->nspace, jdata));
        CHECK("tool name: ...and may take a name of its own",
              PRTE_SUCCESS == prte_pmix_server_tool_may_name("mytool", NULL));
    }

    /* ...so a second job named while the first is still unregistered must
     * still get a name of its own */
    jdata2 = PMIX_NEW(prte_job_t);
    CHECK("second create_jobid succeeds", PRTE_SUCCESS == prte_plm_base_create_jobid(jdata2));
    snprintf(expect2, sizeof(expect2), "%s@2", prte_plm_globals.base_nspace);
    CHECK("second jobid is base@2", 0 == strcmp(jdata2->nspace, expect2));
    CHECK("second jobid differs from the first", 0 != strcmp(jdata2->nspace, jdata->nspace));
    CHECK("next_jobid advanced again", 3 == prte_plm_globals.next_jobid);
    PMIX_RELEASE(jdata2);

    /* a job that already has a name keeps it -- a restarting job, and the
     * ordinary case of a job named at the door reaching INIT later */
    CHECK("create_jobid on a named job succeeds",
          PRTE_SUCCESS == prte_plm_base_create_jobid(jdata));
    CHECK("named job kept its nspace", 0 == strcmp(jdata->nspace, expect));
    CHECK("naming a named job consumed no jobid", 3 == prte_plm_globals.next_jobid);
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_RESTART);
    CHECK("create_jobid on restart succeeds", PRTE_SUCCESS == prte_plm_base_create_jobid(jdata));
    CHECK("restart kept its nspace", 0 == strcmp(jdata->nspace, expect));
    CHECK("restart did not consume a jobid", 3 == prte_plm_globals.next_jobid);
    PRTE_FLAG_UNSET(jdata, PRTE_JOB_FLAG_RESTART);
    PMIX_RELEASE(jdata);

    /* A tool may name itself, and one that took the next name in line
     * holds it in the registry. The next job, or tool, is not handed that
     * name - it would join the tool's namespace - but the one after */
    {
        prte_job_t *tool, *jdata3;
        pmix_nspace_t pjid;
        char expect4[PMIX_MAX_NSLEN + 1];

        tool = PMIX_NEW(prte_job_t);
        snprintf(expect, sizeof(expect), "%s@3", prte_plm_globals.base_nspace);
        PMIX_LOAD_NSPACE(tool->nspace, expect);
        PRTE_FLAG_SET(tool, PRTE_JOB_FLAG_TOOL);
        CHECK("a tool holds base@3", PRTE_SUCCESS == prte_set_job_data_object(tool));
        jdata3 = PMIX_NEW(prte_job_t);
        CHECK("create_jobid past a tool's name succeeds",
              PRTE_SUCCESS == prte_plm_base_create_jobid(jdata3));
        snprintf(expect4, sizeof(expect4), "%s@4", prte_plm_globals.base_nspace);
        CHECK("the job skips the name the tool holds", 0 == strcmp(jdata3->nspace, expect4));
        CHECK("next_jobid is past it", 5 == prte_plm_globals.next_jobid);
        /* and a name for a tool the DVM names is found the same way */
        prte_plm_globals.next_jobid = 3;
        CHECK("next_jobid for a host-named tool succeeds",
              PRTE_SUCCESS == prte_plm_base_next_jobid(pjid));
        CHECK("it skips the name a tool holds too", PMIX_CHECK_NSPACE(pjid, expect4));
        /* nor the scheduler's: it names itself, and holds no job object,
         * and a request in its namespace is taken for its own */
        {
            pmix_proc_t savesched = prte_pmix_server_globals.scheduler;
            char expect5[PMIX_MAX_NSLEN + 1];

            PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, expect4, 0);
            prte_plm_globals.next_jobid = 3;
            CHECK("next_jobid past the scheduler's name succeeds",
                  PRTE_SUCCESS == prte_plm_base_next_jobid(pjid));
            snprintf(expect5, sizeof(expect5), "%s@5", prte_plm_globals.base_nspace);
            CHECK("it skips the scheduler's namespace", PMIX_CHECK_NSPACE(pjid, expect5));
            prte_pmix_server_globals.scheduler = savesched;
        }
        PMIX_RELEASE(jdata3);
        pmix_pointer_array_set_item(prte_job_data, tool->index, NULL);
        PMIX_RELEASE(tool);
    }

    free(prte_plm_globals.base_nspace);
    prte_plm_globals.base_nspace = save_base;
    prte_plm_globals.next_jobid = save_next;
    memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
    memcpy(PRTE_PROC_MY_HNP, &save_hnp, sizeof(pmix_proc_t));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_naming\n");
    }
    return failures;
}

/*
 * Stand up a synthetic prte_local_children array.  The report packers read
 * that global to decide which procs belong in the message, so a test can
 * pose the question by populating it directly.
 */
static prte_proc_t *add_child(const char *nspace, pmix_rank_t rank, bool alive)
{
    prte_proc_t *p = PMIX_NEW(prte_proc_t);

    PMIX_LOAD_PROCID(&p->name, nspace, rank);
    p->pid = 1000 + rank;
    p->state = alive ? PRTE_PROC_STATE_RUNNING : PRTE_PROC_STATE_TERMINATED;
    p->exit_code = alive ? 0 : (int32_t) rank;
    if (alive) {
        PRTE_FLAG_SET(p, PRTE_PROC_FLAG_ALIVE);
    }
    pmix_pointer_array_add(prte_local_children, p);
    return p;
}

static void reset_children(void)
{
    int i;
    prte_proc_t *p;

    if (NULL == prte_local_children) {
        prte_local_children = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_local_children, 8, INT32_MAX, 8);
        return;
    }
    for (i = 0; i < prte_local_children->size; i++) {
        p = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
        if (NULL != p) {
            pmix_pointer_array_set_item(prte_local_children, i, NULL);
            PMIX_RELEASE(p);
        }
    }
}


/* Whom a job arriving in a launch request belongs to.
 *
 * It is the owner of the job that asked for it. When that job is not one the
 * master holds, the owner used to be left unset - and an unset owner is read
 * as the DVM's own user, so the job would have run as the DVM rather than as
 * its requester. That is refused now. The cases the DVM itself decides are
 * kept: a job it asks for itself is its own user's, and the apps of a
 * session it builds name their owner. */
static int test_job_owner(void)
{
    int failures = 0;
    pmix_proc_t save_me, sender, proxy;
    prte_job_t *req, *jdata;
    uint32_t id = 0, *idptr = &id;
    int rc;

    memcpy(&save_me, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "prte-owner-test@0", 0);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                                PRTE_GLOBAL_ARRAY_MAX_SIZE, PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    }

    /* the requester's job, as a tool's is recorded when it connects */
    req = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(req->nspace, "prte-owner-test-tool");
    PRTE_FLAG_SET(req, PRTE_JOB_FLAG_TOOL);
    req->uid = 4242;
    req->gid = 4343;
    CHECK("job_owner: register the requester", PRTE_SUCCESS == prte_set_job_data_object(req));
    PMIX_LOAD_PROCID(&sender, "prte-owner-test@0", 3);   /* a daemon relayed it */

    PMIX_LOAD_PROCID(&proxy, req->nspace, 0);
    jdata = PMIX_NEW(prte_job_t);
    rc = prte_plm_base_job_owner(jdata, &sender, &proxy);
    CHECK("job_owner: a known requester's job owns it",
          PRTE_SUCCESS == rc && 4242 == jdata->uid && 4343 == jdata->gid);
    PMIX_RELEASE(jdata);

    /* an owner a job brings with it from anywhere but the master is dropped */
    jdata = PMIX_NEW(prte_job_t);
    id = 0;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &id, PMIX_UINT32);
    rc = prte_plm_base_job_owner(jdata, &sender, &proxy);
    CHECK("job_owner: an owner from a daemon is not taken",
          PRTE_SUCCESS == rc && 4242 == jdata->uid &&
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, NULL, PMIX_UINT32));
    PMIX_RELEASE(jdata);

    /* a singleton's job names no owner: what it spawns is our own user's, and
     * has to say so for the other daemons to know its group */
    req->uid = PRTE_INVALID_UID;
    req->gid = PRTE_INVALID_GID;
    jdata = PMIX_NEW(prte_job_t);
    rc = prte_plm_base_job_owner(jdata, &sender, &proxy);
    CHECK("job_owner: a singleton's job is given our user and group",
          PRTE_SUCCESS == rc && prte_process_info.euid == jdata->uid &&
          prte_process_info.egid == jdata->gid);
    PMIX_RELEASE(jdata);
    req->uid = 4242;
    req->gid = 4343;

    /* the group the requester's job asked for is its children's too, unless
     * they ask for another */
    id = 4545;
    prte_set_attribute(&req->attributes, PRTE_JOB_REQUESTED_GID, PRTE_ATTR_GLOBAL, &id,
                       PMIX_UINT32);
    jdata = PMIX_NEW(prte_job_t);
    rc = prte_plm_base_job_owner(jdata, &sender, &proxy);
    id = 0;
    CHECK("job_owner: the group asked for is inherited",
          PRTE_SUCCESS == rc &&
          prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, (void **) &idptr,
                             PMIX_UINT32) && 4545 == id);
    PMIX_RELEASE(jdata);
    jdata = PMIX_NEW(prte_job_t);
    id = 4646;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, PRTE_ATTR_GLOBAL, &id,
                       PMIX_UINT32);
    rc = prte_plm_base_job_owner(jdata, &sender, &proxy);
    id = 0;
    CHECK("job_owner: ...but not over the job's own",
          PRTE_SUCCESS == rc &&
          prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, (void **) &idptr,
                             PMIX_UINT32) && 4646 == id);
    PMIX_RELEASE(jdata);
    prte_remove_attribute(&req->attributes, PRTE_JOB_REQUESTED_GID);

    /* the requester's job is gone */
    PMIX_LOAD_PROCID(&proxy, "prte-owner-test-gone", 0);
    jdata = PMIX_NEW(prte_job_t);
    rc = prte_plm_base_job_owner(jdata, &sender, &proxy);
    CHECK("job_owner: an unknown requester's job is refused", PRTE_ERR_NOT_FOUND == rc);
    CHECK("job_owner: ...and the job is left with no owner", PRTE_INVALID_UID == jdata->uid);
    PMIX_RELEASE(jdata);
    /* an empty namespace must not match ours */
    PMIX_LOAD_PROCID(&proxy, NULL, 0);
    jdata = PMIX_NEW(prte_job_t);
    CHECK("job_owner: an empty requester namespace is refused",
          PRTE_ERR_NOT_FOUND == prte_plm_base_job_owner(jdata, &sender, &proxy));
    PMIX_RELEASE(jdata);
    jdata = PMIX_NEW(prte_job_t);
    CHECK("job_owner: no requester at all is refused",
          PRTE_ERR_NOT_FOUND == prte_plm_base_job_owner(jdata, &sender, NULL));
    PMIX_RELEASE(jdata);

    /* a job the DVM asks for itself - prterun's own */
    PMIX_LOAD_PROCID(&proxy, PRTE_PROC_MY_NAME->nspace, 0);
    jdata = PMIX_NEW(prte_job_t);
    rc = prte_plm_base_job_owner(jdata, PRTE_PROC_MY_NAME, &proxy);
    CHECK("job_owner: the DVM's own job is its user's",
          PRTE_SUCCESS == rc && prte_process_info.euid == jdata->uid);
    PMIX_RELEASE(jdata);

    /* the apps of a session the master built name their owner */
    PMIX_LOAD_PROCID(&proxy, "prte-owner-test-gone", 0);
    jdata = PMIX_NEW(prte_job_t);
    id = 5151;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &id, PMIX_UINT32);
    id = 5252;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL, &id, PMIX_UINT32);
    rc = prte_plm_base_job_owner(jdata, PRTE_PROC_MY_NAME, &proxy);
    CHECK("job_owner: a session's apps keep the owner the master gave them",
          PRTE_SUCCESS == rc && 5151 == jdata->uid && 5252 == jdata->gid);
    PMIX_RELEASE(jdata);

    pmix_pointer_array_set_item(prte_job_data, req->index, NULL);
    PMIX_RELEASE(req);
    memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_job_owner\n");
    }
    return failures;
}

/*
 * A daemon reports proc state to the HNP with a PRTE_PLM_UPDATE_PROC_STATE
 * message built by prte_plm_base_pack_state_{for_proc,update}.  Its only
 * reader is prte_plm_base_recv(), a few hundred lines from the writers; the
 * wire carries no format version, so the two must change together.  This
 * test *is* that reader - it repeats the receiver's unpack sequence
 * verbatim - so a field added, dropped or retyped on either side alone shows
 * up here rather than as a desynchronized buffer in a running DVM.
 *
 * Both callers are covered: errmgr/prted's failure reports, which pack every
 * local child of the job, and state/prted's normal-termination report, which
 * passes skip_reported so that a proc already flagged TERM_REPORTED is not
 * sent twice.
 */
static int unpack_and_check(pmix_data_buffer_t *bkt, const char *expect_nspace,
                            prte_proc_t **expect, int nexpect, bool terminated)
{
    int failures = 0, n = 0;
    pmix_nspace_t job;
    pmix_rank_t vpid;
    pid_t pid;
    uint32_t state;
    int32_t exit_code;
    int32_t count;
    prte_conn_type_t conn;
    pmix_status_t rc;

    count = 1;
    rc = PMIx_Data_unpack(NULL, bkt, &job, &count, PMIX_PROC_NSPACE);
    CHECK("wire: nspace unpacks", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        return failures;
    }
    CHECK("wire: nspace matches", PMIX_CHECK_NSPACE(job, expect_nspace));

    while (1) {
        count = 1;
        rc = PMIx_Data_unpack(NULL, bkt, &vpid, &count, PMIX_PROC_RANK);
        if (PMIX_SUCCESS != rc) {
            /* running off the end is how a single-proc report ends */
            CHECK("wire: clean end of buffer", PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc);
            break;
        }
        if (PMIX_RANK_INVALID == vpid) {
            /* the terminator: the job is complete */
            CHECK("wire: terminator expected", terminated);
            terminated = false;
            break;
        }
        count = 1;
        rc = PMIx_Data_unpack(NULL, bkt, &pid, &count, PMIX_PID);
        CHECK("wire: pid unpacks", PMIX_SUCCESS == rc);
        count = 1;
        rc = PMIx_Data_unpack(NULL, bkt, &state, &count, PMIX_UINT32);
        CHECK("wire: state unpacks", PMIX_SUCCESS == rc);
        count = 1;
        rc = PMIx_Data_unpack(NULL, bkt, &exit_code, &count, PMIX_INT32);
        CHECK("wire: exit code unpacks", PMIX_SUCCESS == rc);
        count = 1;
        rc = PMIx_Data_unpack(NULL, bkt, &conn, &count, PMIX_UINT8);
        CHECK("wire: connection type unpacks", PMIX_SUCCESS == rc);
        if (PMIX_SUCCESS != rc) {
            break;
        }
        if (n < nexpect) {
            CHECK("wire: rank round-trips", expect[n]->name.rank == vpid);
            CHECK("wire: pid round-trips", expect[n]->pid == pid);
            CHECK("wire: state round-trips", (uint32_t) expect[n]->state == state);
            CHECK("wire: exit code round-trips", expect[n]->exit_code == exit_code);
            CHECK("wire: connection type round-trips", expect[n]->conn_type == conn);
        }
        ++n;
    }
    CHECK("wire: proc count", n == nexpect);
    CHECK("wire: terminator consumed", !terminated);
    return failures;
}

static int test_state_update_wire(void)
{
    int failures = 0;
    pmix_data_buffer_t bkt;
    prte_proc_t *expect[3];
    prte_job_t *jdata;

    reset_children();

    /* jobA has two local children; jobB's child must not leak into jobA's
     * report */
    expect[0] = add_child("jobA", 0, true);
    add_child("jobB", 7, true);
    expect[1] = add_child("jobA", 1, false);
    expect[1]->state = PRTE_PROC_STATE_TERM_NON_ZERO;
    expect[1]->exit_code = 42;
    expect[1]->conn_type = PRTE_CONN_TOOL;

    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "jobA");

    /* a whole-job update: nspace, every local child of that job, terminator */
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack state update", PRTE_SUCCESS == prte_plm_base_pack_state_update(&bkt, jdata, false));
    failures += unpack_and_check(&bkt, "jobA", expect, 2, true);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);

    /* a single-proc report: the nspace, then exactly the one proc that
     * failed - and no other.  This is the shape the CALLED_ABORT /
     * TERM_NON_ZERO / abnormal-termination paths send. */
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack single nspace",
          PMIX_SUCCESS == PMIx_Data_pack(NULL, &bkt, &jdata->nspace, 1, PMIX_PROC_NSPACE));
    CHECK("pack single proc",
          PRTE_SUCCESS == prte_plm_base_pack_state_for_proc(&bkt, expect[1]));
    failures += unpack_and_check(&bkt, "jobA", &expect[1], 1, false);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);

    /* skip_reported is what the normal-termination path passes: a child
     * already flagged TERM_REPORTED must not be sent again, and the ones
     * that are sent must come back flagged so a second call sends nothing
     * but the nspace and the terminator.  The proc sent is one that ended
     * normally: a failure was flagged when the first report above sent it */
    CHECK("an error report flagged the failed proc it sent",
          PRTE_FLAG_TEST(expect[1], PRTE_PROC_FLAG_TERM_REPORTED));
    PRTE_FLAG_UNSET(expect[1], PRTE_PROC_FLAG_TERM_REPORTED);
    expect[1]->state = PRTE_PROC_STATE_TERMINATED;
    PRTE_FLAG_SET(expect[0], PRTE_PROC_FLAG_TERM_REPORTED);
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack skip-reported",
          PRTE_SUCCESS == prte_plm_base_pack_state_update(&bkt, jdata, true));
    failures += unpack_and_check(&bkt, "jobA", &expect[1], 1, true);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);
    CHECK("packing flagged the proc it sent",
          PRTE_FLAG_TEST(expect[1], PRTE_PROC_FLAG_TERM_REPORTED));
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack skip-reported again",
          PRTE_SUCCESS == prte_plm_base_pack_state_update(&bkt, jdata, true));
    failures += unpack_and_check(&bkt, "jobA", NULL, 0, true);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);

    /* a proc that failed is reported once even by an error report, which
     * otherwise says everything again: a daemon can activate its job's
     * launch failure twice, and the HNP counts the proc gone on the first.
     * That holds when the failure is known by another name the second time,
     * as a proc whose exec failed is once it has been reaped.  Nor is it sent
     * again by the normal-termination report that follows. */
    reset_children();
    expect[0] = add_child("jobA", 0, true);
    expect[0]->state = PRTE_PROC_STATE_RUNNING;
    expect[1] = add_child("jobA", 1, false);
    expect[1]->state = PRTE_PROC_STATE_FAILED_TO_LAUNCH;
    expect[1]->exit_code = 42;
    expect[2] = add_child("jobA", 2, false);
    expect[2]->state = PRTE_PROC_STATE_FAILED_TO_START;
    expect[2]->exit_code = 43;
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack launch failure", PRTE_SUCCESS == prte_plm_base_pack_state_update(&bkt, jdata, false));
    failures += unpack_and_check(&bkt, "jobA", expect, 3, true);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);
    expect[2]->state = PRTE_PROC_STATE_TERM_NON_ZERO;
    expect[2]->exit_code = 1;
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack launch failure again",
          PRTE_SUCCESS == prte_plm_base_pack_state_update(&bkt, jdata, false));
    failures += unpack_and_check(&bkt, "jobA", expect, 1, true);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);
    expect[0]->state = PRTE_PROC_STATE_TERMINATED;
    expect[1]->state = PRTE_PROC_STATE_TERMINATED;
    expect[2]->state = PRTE_PROC_STATE_TERMINATED;
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack termination after a launch failure",
          PRTE_SUCCESS == prte_plm_base_pack_state_update(&bkt, jdata, true));
    failures += unpack_and_check(&bkt, "jobA", expect, 1, true);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);

    /* a job with no local children still produces a well-formed, complete
     * report - nspace plus terminator */
    reset_children();
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    CHECK("pack empty update", PRTE_SUCCESS == prte_plm_base_pack_state_update(&bkt, jdata, false));
    failures += unpack_and_check(&bkt, "jobA", NULL, 0, true);
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);

    PMIX_RELEASE(jdata);
    reset_children();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_state_update_wire\n");
    }
    return failures;
}

/*
 * prte_init_util() stops short of building the global job/node arrays --
 * that happens in prte_init(), which wants a live ESS, session directories
 * and a network stack.  Stand up just the pieces setup_virtual_machine
 * touches: the job pool with the daemon job in it, the node pool with the
 * HNP's own node at index 0, and the topology array.
 */
/* create the array if this process has none yet, else empty the one it has -
 * an earlier test in this binary may already have registered jobs, and they
 * must not be visible to (or leaked by) this one */
static void fresh_array(pmix_pointer_array_t **array)
{
    int i;
    void *item;

    if (NULL == *array) {
        *array = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(*array, 8, INT_MAX, 8);
        return;
    }
    for (i = 0; i < (*array)->size; i++) {
        item = pmix_pointer_array_get_item(*array, i);
        if (NULL != item) {
            pmix_pointer_array_set_item(*array, i, NULL);
            PMIX_RELEASE(item);
        }
    }
}

static int setup_vm_globals(const char *dvm_nspace)
{
    prte_job_t *djob;
    prte_node_t *hnp;

    fresh_array(&prte_job_data);
    fresh_array(&prte_node_pool);
    fresh_array(&prte_node_topologies);

    djob = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(djob->nspace, dvm_nspace);
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, dvm_nspace, 0);
    /* the HNP is daemon 0 and is already "launched" */
    djob->num_procs = 1;
    prte_set_job_data_object(djob);

    hnp = PMIX_NEW(prte_node_t);
    hnp->name = strdup("plm-test-hnp");
    hnp->state = PRTE_NODE_STATE_UP;
    hnp->slots = 1;
    hnp->index = pmix_pointer_array_add(prte_node_pool, hnp);
    PRTE_FLAG_SET(hnp, PRTE_NODE_FLAG_DAEMON_LAUNCHED);

    return (0 == hnp->index) ? PRTE_SUCCESS : PRTE_ERROR;
}

/* add a node to the pool in the given state */
static prte_node_t *pool_node(const char *name, prte_node_state_t state)
{
    prte_node_t *nd = PMIX_NEW(prte_node_t);

    nd->name = strdup(name);
    nd->state = state;
    nd->slots = 2;
    nd->index = pmix_pointer_array_add(prte_node_pool, nd);
    return nd;
}

/*
 * A job to be placed with another job's processes - debugger daemons for a
 * target, or colocated with a job's procs - goes on the nodes of the
 * session holding them, and only where its user may use that session.
 */
/* a job as a launch request brings it, its apps given these process set names */
static prte_job_t *pset_job(const char *nspace, const char *first, const char *second)
{
    prte_job_t *jdata = PMIX_NEW(prte_job_t);
    prte_app_context_t *app;
    const char *names[2] = {first, second};
    int n;

    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    for (n = 0; n < 2; n++) {
        app = PMIX_NEW(prte_app_context_t);
        app->idx = n;
        if (NULL != names[n]) {
            prte_set_attribute(&app->attributes, PRTE_APP_PSET_NAME, PRTE_ATTR_GLOBAL,
                               (void *) names[n], PMIX_STRING);
        }
        pmix_pointer_array_set_item(jdata->apps, n, app);
        jdata->num_apps++;
    }
    return jdata;
}

/* what a job giving its apps these names would be told */
static int pset_try(const char *first, const char *second, const char *taken)
{
    prte_job_t *jdata = pset_job("pset.new", first, second);
    char *name = NULL;
    int rc;

    rc = prte_plm_base_check_psets(jdata, &name);
    if ((NULL == taken) != (NULL == name) || (NULL != taken && 0 != strcmp(taken, name))) {
        rc = PRTE_ERROR;
    }
    free(name);
    PMIX_RELEASE(jdata);
    return rc;
}

/*
 * A process set name is unique in the DVM. It is a job's from the moment the
 * job is accepted, which is before the job is in the job pool, until the job
 * completes.
 */
static int test_pset_names(void)
{
    int failures = 0;
    bool made = (NULL == prte_sessions);
    prte_session_t *session;
    prte_job_t *held, *parent = NULL, *child = NULL;
    pmix_proc_t asker;
    int32_t refs = 0;

    if (made) {
        prte_sessions = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_sessions, 8, INT32_MAX, 8);
    }
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);
    session = PMIX_NEW(prte_session_t);
    session->session_id = 4711;
    prte_set_session_object(session);
    held = pset_job("pset.held", NULL, "taken");
    pmix_pointer_array_add(session->jobs, held);

    CHECK("pset: a job naming no set is accepted", PRTE_SUCCESS == pset_try(NULL, NULL, NULL));
    CHECK("pset: a new name is accepted", PRTE_SUCCESS == pset_try("one", "two", NULL));
    CHECK("pset: an accepted job's name is refused",
          PRTE_EXISTS == pset_try("one", "taken", "taken"));
    CHECK("pset: one name for two apps of a job is refused",
          PRTE_EXISTS == pset_try("one", "one", "one"));
    {
        char *name = NULL;

        CHECK("pset: a job is not in its own way",
              PRTE_SUCCESS == prte_plm_base_check_psets(held, &name) && NULL == name);
    }

    /* a job refused after it was accepted gives its names back */
    held->session = session;
    prte_plm_base_unlink_job(held);
    held->session = NULL;
    CHECK("pset: a refused job leaves its session",
          NULL == pmix_pointer_array_get_item(session->jobs, 0));
    /* ...and its parent, which would else take it for a child still running */
    {
        parent = PMIX_NEW(prte_job_t);
        child = PMIX_NEW(prte_job_t);
        PMIX_LOAD_NSPACE(parent->nspace, "spawn.parent");
        PMIX_LOAD_NSPACE(child->nspace, "spawn.child");
        PMIX_LOAD_PROCID(&asker, "spawn.parent", 0);
        prte_set_attribute(&child->attributes, PRTE_JOB_LAUNCH_PROXY, PRTE_ATTR_GLOBAL, &asker,
                           PMIX_PROC);
        CHECK("unlink: register the parent", PRTE_SUCCESS == prte_set_job_data_object(parent));
        prte_plm_base_unlink_job(child);
        CHECK("unlink: a job on no list is left alone",
              0 == pmix_list_get_size(&parent->children));
        PMIX_RETAIN(child);
        pmix_list_append(&parent->children, &child->super);
        refs = child->super.super.obj_reference_count;
        prte_plm_base_unlink_job(child);
        CHECK("unlink: a refused job leaves its parent",
              0 == pmix_list_get_size(&parent->children));
        CHECK("unlink: ...which gives up its reference",
              refs - 1 == child->super.super.obj_reference_count);
        PMIX_RELEASE(child);
        pmix_pointer_array_set_item(prte_job_data, parent->index, NULL);
        PMIX_RELEASE(parent);
    }
    /* a job whose session has gone is found in the pool, until it ends */
    CHECK("pset: a name no job holds is free", PRTE_SUCCESS == pset_try("taken", NULL, NULL));
    CHECK("pset: register the job", PRTE_SUCCESS == prte_set_job_data_object(held));
    held->state = PRTE_JOB_STATE_RUNNING;
    CHECK("pset: a running job's name is refused", PRTE_EXISTS == pset_try("taken", NULL, "taken"));
    held->state = PRTE_JOB_STATE_TERMINATED;
    CHECK("pset: ...and is free when the job has ended",
          PRTE_SUCCESS == pset_try("taken", NULL, NULL));
    CHECK("pset: a job's namespace is refused",
          PRTE_EXISTS == pset_try("pset.held", NULL, "pset.held"));

    /* a set defined while the DVM runs has its name for as long as the job of
     * a member is here */
    {
        prte_pmix_server_pset_t *set = PMIX_NEW(prte_pmix_server_pset_t);

        set->name = strdup("defined");
        set->num_members = 1;
        set->members = (pmix_proc_t *) calloc(1, sizeof(pmix_proc_t));
        PMIX_LOAD_PROCID(&set->members[0], "pset.held", 0);
        pmix_list_append(&prte_pmix_server_globals.psets, &set->super);
        CHECK("pset: the name of a set defined at run time is refused",
              PRTE_EXISTS == pset_try("defined", NULL, "defined"));
        PMIX_LOAD_PROCID(&set->members[0], "pset.gone", 0);
        CHECK("pset: ...and is free when its members' jobs have gone",
              PRTE_SUCCESS == pset_try("defined", NULL, NULL));
    }
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);

    PMIX_RELEASE(held);
    pmix_pointer_array_set_item(prte_sessions, session->index, NULL);
    PMIX_RELEASE(session);
    if (made) {
        PMIX_RELEASE(prte_sessions);
        prte_sessions = NULL;
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED test_pset_names\n");
    }
    return failures;
}

static int test_target_session(void)
{
    int failures = 0;
    uid_t me = geteuid();
    uid_t stranger = (0 == me) ? 4242 : me + 1;
    uid_t sowner = stranger + 1;
    prte_session_t *session;
    prte_job_t *held, *open, *jdata;
    pmix_proc_t target, *procs;
    pmix_data_array_t darray;
    pmix_nspace_t ns;

    /* the users the access rule records, as the server keeps them */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);
    session = PMIX_NEW(prte_session_t);
    session->owner_uid = sowner;
    session->owner_gid = sowner;
    held = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(held->nspace, "target.held");
    held->session = session;
    open = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(open->nspace, "target.open");
    open->session = prte_default_session;
    CHECK("target: register the held job", PRTE_SUCCESS == prte_set_job_data_object(held));
    CHECK("target: register the open job", PRTE_SUCCESS == prte_set_job_data_object(open));

    /* debugger daemons for a process of a job in another user's session */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "target.new");
    jdata->uid = stranger;
    PMIX_LOAD_PROCID(&target, "target.held", 0);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL, &target,
                       PMIX_PROC);
    memset(ns, 0, sizeof(ns));
    CHECK("target: a debug target in a session its user may not use is refused",
          PRTE_ERR_PERM == prte_plm_base_check_targets(jdata, NULL, ns) &&
          PMIX_CHECK_NSPACE(ns, "target.held"));
    jdata->uid = sowner;
    CHECK("target: ...and accepted for the session's owner",
          PRTE_SUCCESS == prte_plm_base_check_targets(jdata, NULL, ns));
    jdata->uid = me;
    CHECK("target: ...and for the DVM's own user",
          PRTE_SUCCESS == prte_plm_base_check_targets(jdata, NULL, ns));
    PMIX_RELEASE(jdata);

    /* a job spread across sessions is judged by every one of them, not only
     * the first */
    {
        prte_session_t *spans[2] = {prte_default_session, session};

        open->target_sessions = spans;
        open->num_target_sessions = 2;
        jdata = PMIX_NEW(prte_job_t);
        PMIX_LOAD_NSPACE(jdata->nspace, "target.new");
        jdata->uid = stranger;
        PMIX_LOAD_PROCID(&target, "target.open", 0);
        prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL, &target,
                           PMIX_PROC);
        memset(ns, 0, sizeof(ns));
        CHECK("target: a job also spawned across a session its user may not use is refused",
              PRTE_ERR_PERM == prte_plm_base_check_targets(jdata, NULL, ns) &&
              PMIX_CHECK_NSPACE(ns, "target.open"));
        PMIX_RELEASE(jdata);
        open->target_sessions = NULL;
        open->num_target_sessions = 0;
    }

    /* colocating with procs, one of them in another user's session */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "target.new");
    jdata->uid = stranger;
    PMIX_PROC_CREATE(procs, 2);
    PMIX_LOAD_PROCID(&procs[0], "target.open", 0);
    PMIX_LOAD_PROCID(&procs[1], "target.held", 1);
    darray.type = PMIX_PROC;
    darray.size = 2;
    darray.array = procs;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_COLOCATE_PROCS, PRTE_ATTR_GLOBAL, &darray,
                       PMIX_DATA_ARRAY);
    memset(ns, 0, sizeof(ns));
    CHECK("target: colocating with a proc in a session its user may not use is refused",
          PRTE_ERR_PERM == prte_plm_base_check_targets(jdata, NULL, ns) &&
          PMIX_CHECK_NSPACE(ns, "target.held"));
    PMIX_RELEASE(jdata);

    /* colocating with procs of a job we do not hold: it could only be one
     * created later under that name */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "target.new");
    jdata->uid = stranger;
    PMIX_LOAD_PROCID(&procs[1], "target.unknown", 1);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_COLOCATE_PROCS, PRTE_ATTR_GLOBAL, &darray,
                       PMIX_DATA_ARRAY);
    memset(ns, 0, sizeof(ns));
    CHECK("target: colocating with a job not yet held is refused",
          PRTE_ERR_NOT_FOUND == prte_plm_base_check_targets(jdata, NULL, ns) &&
          PMIX_CHECK_NSPACE(ns, "target.unknown"));
    PMIX_RELEASE(jdata);

    /* a debug target daemons are colocated with must be held too; one that
     * only names the job being debugged need not */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "target.new");
    jdata->uid = stranger;
    PMIX_LOAD_PROCID(&target, "target.unknown", 0);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL, &target,
                       PMIX_PROC);
    CHECK("target: an unknown debug target that places nothing is not refused",
          PRTE_SUCCESS == prte_plm_base_check_targets(jdata, NULL, ns));
    {
        uint16_t one = 1;

        prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_DAEMONS_PER_NODE,
                           PRTE_ATTR_GLOBAL, &one, PMIX_UINT16);
    }
    memset(ns, 0, sizeof(ns));
    CHECK("target: an unknown debug target daemons are placed beside is refused",
          PRTE_ERR_NOT_FOUND == prte_plm_base_check_targets(jdata, NULL, ns) &&
          PMIX_CHECK_NSPACE(ns, "target.unknown"));
    PMIX_RELEASE(jdata);

    /* only the default session's */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "target.new");
    jdata->uid = stranger;
    PMIX_LOAD_PROCID(&procs[1], "target.open", 1);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_COLOCATE_PROCS, PRTE_ATTR_GLOBAL, &darray,
                       PMIX_DATA_ARRAY);
    PMIX_LOAD_PROCID(&target, "target.open", 0);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL, &target,
                       PMIX_PROC);
    CHECK("target: the default session's procs are not refused",
          PRTE_SUCCESS == prte_plm_base_check_targets(jdata, NULL, ns));
    PMIX_RELEASE(jdata);
    PMIX_PROC_FREE(procs, 2);

    pmix_pointer_array_set_item(prte_job_data, held->index, NULL);
    pmix_pointer_array_set_item(prte_job_data, open->index, NULL);
    held->session = NULL;
    open->session = NULL;
    PMIX_RELEASE(held);
    PMIX_RELEASE(open);
    PMIX_RELEASE(session);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_target_session\n");
    }
    return failures;
}

/* a job that looks like a dynamic spawn: it has an originator, which is what
 * routes setup_virtual_machine down the "only absorb nodes this request
 * added" branch */
static prte_job_t *spawn_job(const char *nspace)
{
    prte_job_t *jdata = PMIX_NEW(prte_job_t);

    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    PMIX_LOAD_PROCID(&jdata->originator, "some-tool", 0);
    return jdata;
}

/*
 * prte_plm_base_setup_virtual_machine builds the DAEMON job's map, and that
 * map is persistent: it accumulates the DVM's nodes across every launch.
 * Two of its fields are not cumulative, though - they describe the launch
 * about to happen, and every component reads them the moment setup_vm
 * returns:
 *
 *   num_new_daemons    - whether to launch anything at all;
 *   daemon_vpid_start  - the base vpid slurm/lsf/pals substitute into the
 *                        prted command line, from which each daemon the RM
 *                        starts computes its own name.
 *
 * A stale daemon_vpid_start is invisible under ssh (which substitutes each
 * node's real vpid per node) and fatal under any RM launcher: the daemons of
 * a later add-host launch are told to claim vpids that already belong to
 * live daemons.  So check that each pass reports ITS OWN daemons.
 */
static int test_setup_vm(void)
{
    int failures = 0;
    prte_job_t *daemons, *jdata;
    prte_job_map_t *map;
    prte_node_t *n1, *n2, *n3;
    pmix_proc_t save_me;
    pmix_rank_t first_start;

    memcpy(&save_me, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));

    if (PRTE_SUCCESS != setup_vm_globals("plm-test-dvm")) {
        fprintf(stderr, "FAIL [setup_vm]: could not build globals\n");
        memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
        return 1;
    }
    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);

    /* two more nodes in the allocation.  The first pass through a dynamic
     * spawn has no map yet, so it absorbs the whole pool - the same shape as
     * initial DVM formation */
    n1 = pool_node("plm-test-n1", PRTE_NODE_STATE_UP);
    n2 = pool_node("plm-test-n2", PRTE_NODE_STATE_UP);

    jdata = spawn_job("plm-test-job1");
    CHECK("setup_vm first pass succeeds", PRTE_SUCCESS == prte_plm_base_setup_virtual_machine(jdata));
    map = daemons->map;
    CHECK("first pass has a map", NULL != map);
    if (NULL == map) {
        goto done;
    }
    CHECK("first pass launches both nodes", 2 == map->num_new_daemons);
    CHECK("first pass daemons got vpids", NULL != n1->daemon && NULL != n2->daemon);
    first_start = map->daemon_vpid_start;
    CHECK("first pass start vpid is the first new daemon",
          NULL != n1->daemon && first_start == n1->daemon->name.rank);
    CHECK("first pass start vpid is not INVALID", PMIX_RANK_INVALID != first_start);
    CHECK("daemon job spans the new vpids", 3 == daemons->num_procs);
    PMIX_RELEASE(jdata);

    /* Now a SECOND launch that brings in one more node - the add-host /
     * elastic-grow shape.  Its daemon takes the next free vpid, and that is
     * what the launcher must be told.  Before this was fixed, the map still
     * carried the first pass's start vpid and an RM launcher would have
     * started the new daemon as vpid 1 - a rank a live daemon already owns. */
    n3 = pool_node("plm-test-n3", PRTE_NODE_STATE_ADDED);
    jdata = spawn_job("plm-test-job2");
    CHECK("first pass counted every daemon", 3 == prte_process_info.num_daemons);
    /* and one of the first two has left meanwhile: the span of vpids does not
     * shrink for it, but the count of daemons has */
    --prte_process_info.num_daemons;
    CHECK("setup_vm second pass succeeds",
          PRTE_SUCCESS == prte_plm_base_setup_virtual_machine(jdata));
    CHECK("second pass launches only the added node", 1 == map->num_new_daemons);
    CHECK("second pass gave the new node a daemon", NULL != n3->daemon);
    CHECK("second pass start vpid is the NEW daemon",
          NULL != n3->daemon && map->daemon_vpid_start == n3->daemon->name.rank);
    CHECK("second pass start vpid is not the first pass's",
          map->daemon_vpid_start != first_start);
    CHECK("daemon job spans the new vpid", 4 == daemons->num_procs);
    CHECK("the count took in the new daemon, not the one that left",
          3 == prte_process_info.num_daemons);
    PMIX_RELEASE(jdata);

    /* A third pass with nothing new: the fast path every component keys off.
     * num_new_daemons must be zero AND the start vpid must not be left
     * pointing at the previous launch's daemons. */
    jdata = spawn_job("plm-test-job3");
    CHECK("setup_vm third pass succeeds",
          PRTE_SUCCESS == prte_plm_base_setup_virtual_machine(jdata));
    CHECK("third pass launches nothing", 0 == map->num_new_daemons);
    CHECK("...and counts nothing", 3 == prte_process_info.num_daemons);
    CHECK("third pass start vpid is cleared", PMIX_RANK_INVALID == map->daemon_vpid_start);
    CHECK("third pass marks the daemons reported",
          PRTE_JOB_STATE_DAEMONS_REPORTED == daemons->state);
    PMIX_RELEASE(jdata);

    /* a job pinned to a fixed DVM never launches a daemon, whatever the pool
     * looks like */
    pool_node("plm-test-n4", PRTE_NODE_STATE_ADDED);
    jdata = spawn_job("plm-test-job4");
    prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_FIXED_DVM, PRTE_ATTR_GLOBAL, true);
    CHECK("setup_vm fixed-dvm succeeds",
          PRTE_SUCCESS == prte_plm_base_setup_virtual_machine(jdata));
    CHECK("fixed dvm launches nothing", 0 == map->num_new_daemons);
    CHECK("fixed dvm start vpid is cleared", PMIX_RANK_INVALID == map->daemon_vpid_start);
    PMIX_RELEASE(jdata);

done:
    memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
    if (0 == failures) {
        fprintf(stdout, "PASSED test_setup_vm\n");
    }
    return failures;
}

/*
 * The job's RUNNING and REGISTERED transitions are counted up from per-proc
 * reports, and nothing makes those reports arrive before the procs finish.
 * A short job whose launch report was held up - the spawn thread stuck in a
 * PMIx call while the proc ran and exited - reaches TERMINATED first, and
 * the late RUNNING then overwrote it.  The termination still in progress
 * (check_complete resumes only after PMIx deregisters the namespace) then
 * found the job "alive", took the path for a DVM with other work left, and
 * a prterun never exited.  The handlers must never move a job back out of
 * termination - and must still move a live one forward.
 */
static void run_job_state(void (*handler)(int, short, void *), prte_job_t *jdata,
                          prte_job_state_t state)
{
    prte_state_caddy_t *caddy = PMIX_NEW(prte_state_caddy_t);

    PMIX_RETAIN(jdata);
    caddy->jdata = jdata;
    caddy->job_state = state;
    handler(-1, 0, caddy);
}

static int test_late_report_keeps_termination(void)
{
    int failures = 0;
    prte_job_t *jdata = PMIX_NEW(prte_job_t);

    PMIX_LOAD_NSPACE(jdata->nspace, "plm-test-late-report");

    jdata->state = PRTE_JOB_STATE_SEND_LAUNCH_MSG;
    run_job_state(prte_plm_base_post_launch, jdata, PRTE_JOB_STATE_RUNNING);
    CHECK("a launching job goes RUNNING", PRTE_JOB_STATE_RUNNING == jdata->state);
    run_job_state(prte_plm_base_registered, jdata, PRTE_JOB_STATE_REGISTERED);
    CHECK("a running job goes REGISTERED", PRTE_JOB_STATE_REGISTERED == jdata->state);

    jdata->state = PRTE_JOB_STATE_TERMINATED;
    run_job_state(prte_plm_base_post_launch, jdata, PRTE_JOB_STATE_RUNNING);
    CHECK("a late RUNNING leaves a terminated job TERMINATED",
          PRTE_JOB_STATE_TERMINATED == jdata->state);
    run_job_state(prte_plm_base_registered, jdata, PRTE_JOB_STATE_REGISTERED);
    CHECK("a late REGISTERED leaves it TERMINATED", PRTE_JOB_STATE_TERMINATED == jdata->state);

    /* nor may it clear a diagnosis */
    jdata->state = PRTE_JOB_STATE_ABORTED;
    run_job_state(prte_plm_base_post_launch, jdata, PRTE_JOB_STATE_RUNNING);
    CHECK("a late RUNNING leaves an aborted job ABORTED", PRTE_JOB_STATE_ABORTED == jdata->state);

    PMIX_RELEASE(jdata);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_late_report_keeps_termination\n");
    }
    return failures;
}

/*
 * A daemon whose launch failed is reported to the HNP on
 * PRTE_RML_TAG_REPORT_REMOTE_LAUNCH by plm/ssh - from ssh_wait_daemon (a
 * decoded exit status) and from remote_spawn (a PRRTE error code).  Its only
 * reader is prte_plm_base_daemon_failed(), and as with every other PLM body
 * the wire carries no version, so the two must agree exactly.
 *
 * This packs what the senders pack and unpacks what the receiver unpacks.
 * The status went out as PMIX_INT32 and was read back as PMIX_STATUS - two
 * distinct pmix_data_type_t values - so a fully-described buffer refused it
 * with PMIX_ERR_PACK_MISMATCH and the HNP substituted its default exit code
 * for the one the daemon actually reported.  Note that a buffer is fully
 * described only in a debug build; in an optimized one the mismatch was
 * invisible because both types happen to be four bytes wide.  That is
 * precisely why it needs a test rather than a run.
 */
/*
 * A launch request whose job object cannot be unpacked is still answered,
 * and the answer carries the requester's room number.  The room number is
 * all pmix_server_launch_resp() matches an answer on: one without it is
 * dropped, and the requester - prterun, or a tool's PMIx_Spawn - waits
 * forever.  It used to travel only inside the job object, so a job object
 * that failed to unpack took it down too; it now comes first.  The request
 * here is sent by this process to itself, as prterun's own is, and carries
 * nothing after the room number, so the job object cannot be unpacked.
 */
static int test_launch_answered_without_job(void)
{
    int failures = 0, room = 42, rroom = -1;
    int32_t count, rstat = 0;
    prte_plm_cmd_flag_t command = PRTE_PLM_LAUNCH_JOB_CMD;
    pmix_data_buffer_t *buf;
    pmix_nspace_t job;
    pmix_proc_t me;
    prte_rml_recv_t *got;
    prte_event_base_t *save_base = prte_event_base;
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    pmix_rank_t save_ndmns = prte_rml_base.n_dmns;
    prte_proc_t *dzero;
    bool lists_made;
    pmix_status_t rc;

    prte_event_base = prte_event_base_create();
    /* the DVM this process is the master of, daemon 0 of it - a command on
     * this tag is taken only from a daemon the DVM has */
    if (PRTE_SUCCESS != setup_vm_globals("prte-test-dvm")) {
        fprintf(stderr, "FAIL [launch answer]: could not build globals\n");
        return 1;
    }
    dzero = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dzero->name, PRTE_PROC_MY_NAME->nspace, 0);
    pmix_pointer_array_set_item(prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace)->procs, 0,
                                dzero);
    /* the answer goes back to the sender, which is this daemon */
    prte_rml_base.n_dmns = 1;
    lists_made = (NULL == prte_rml_base.unmatched_msgs.super.obj_class);
    if (lists_made) {
        PMIX_CONSTRUCT(&prte_rml_base.posted_recvs, pmix_list_t);
        PMIX_CONSTRUCT(&prte_rml_base.unmatched_msgs, pmix_list_t);
    }

    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &command, 1, PMIX_UINT8);
    CHECK("launch answer: command packs", PMIX_SUCCESS == rc);
    rc = PMIx_Data_pack(NULL, buf, &room, 1, PMIX_INT);
    CHECK("launch answer: room number packs", PMIX_SUCCESS == rc);
    PMIX_LOAD_PROCID(&me, PRTE_PROC_MY_NAME->nspace, 0);
    prte_plm_base_recv(PRTE_SUCCESS, &me, buf, PRTE_RML_TAG_PLM, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);

    got = (prte_rml_recv_t *) pmix_list_remove_first(&prte_rml_base.unmatched_msgs);
    CHECK("launch answer: the request is answered", NULL != got);
    if (NULL != got) {
        CHECK("launch answer: on the launch-response tag", PRTE_RML_TAG_LAUNCH_RESP == got->tag);
        count = 1;
        rc = PMIx_Data_unpack(NULL, got->dbuf, &rstat, &count, PMIX_INT32);
        CHECK("launch answer: carries a status", PMIX_SUCCESS == rc);
        CHECK("launch answer: and it is a failure", PMIX_SUCCESS != rstat);
        count = 1;
        rc = PMIx_Data_unpack(NULL, got->dbuf, &job, &count, PMIX_PROC_NSPACE);
        CHECK("launch answer: carries a namespace", PMIX_SUCCESS == rc);
        count = 1;
        rc = PMIx_Data_unpack(NULL, got->dbuf, &rroom, &count, PMIX_INT);
        CHECK("launch answer: carries the requester's room number", PMIX_SUCCESS == rc);
        CHECK("launch answer: and it is the one sent", room == rroom);
        PMIX_RELEASE(got);
    }
    CHECK("launch answer: answered once", pmix_list_is_empty(&prte_rml_base.unmatched_msgs));

    if (lists_made) {
        PMIX_LIST_DESTRUCT(&prte_rml_base.unmatched_msgs);
        PMIX_DESTRUCT(&prte_rml_base.posted_recvs);
        memset(&prte_rml_base.unmatched_msgs, 0, sizeof(prte_rml_base.unmatched_msgs));
        memset(&prte_rml_base.posted_recvs, 0, sizeof(prte_rml_base.posted_recvs));
    }
    prte_rml_base.n_dmns = save_ndmns;
    fresh_array(&prte_job_data);
    fresh_array(&prte_node_pool);
    prte_event_base_free(prte_event_base);
    prte_event_base = save_base;
    *PRTE_PROC_MY_NAME = save_name;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_launch_answered_without_job\n");
    }
    return failures;
}

static int test_remote_launch_wire(void)
{
    int failures = 0;
    pmix_data_buffer_t bkt;
    pmix_rank_t vpid = 3, rvpid = PMIX_RANK_INVALID;
    int32_t xstat = 127, rstat = 0;
    int32_t count;
    pmix_status_t rc;

    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);

    /* --- what plm/ssh packs --- */
    rc = PMIx_Data_pack(NULL, &bkt, &vpid, 1, PMIX_PROC_RANK);
    CHECK("remote launch: rank packs", PMIX_SUCCESS == rc);
    rc = PMIx_Data_pack(NULL, &bkt, &xstat, 1, PMIX_INT32);
    CHECK("remote launch: status packs", PMIX_SUCCESS == rc);

    /* --- what prte_plm_base_daemon_failed unpacks --- */
    count = 1;
    rc = PMIx_Data_unpack(NULL, &bkt, &rvpid, &count, PMIX_PROC_RANK);
    CHECK("remote launch: rank unpacks", PMIX_SUCCESS == rc);
    CHECK("remote launch: rank round-trips", vpid == rvpid);
    count = 1;
    rc = PMIx_Data_unpack(NULL, &bkt, &rstat, &count, PMIX_INT32);
    CHECK("remote launch: status unpacks", PMIX_SUCCESS == rc);
    CHECK("remote launch: status round-trips", xstat == rstat);

    PMIX_DATA_BUFFER_DESTRUCT(&bkt);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_remote_launch_wire\n");
    }
    return failures;
}

/*
 * What a daemon reports to the HNP when it comes up: its name, contact URI,
 * node name, aliases, cpus, and (here, since --uniform-nodes is off) its
 * topology, in a byte object that may be compressed.  prte_plm_base_daemon_
 * callback() reads it on the HNP, and each of these used to take the HNP down
 * on a report that was malformed rather than merely failed:
 *
 *  - an empty URI or node name unpacks as NULL, which was strdup'd or
 *    strchr'd;
 *  - a compressed byte object PMIx will not decompress (too short to hold
 *    its length) left the output byte object unwritten, and the failure
 *    branch freed whatever was on the stack;
 *  - an empty topology string unpacks as success with no topology, which
 *    went straight to hwloc.
 *
 * Each must end the launch as a failed one, without marking the daemon alive
 * or touching its node.
 */
static int recorded_job_state = -1;
static void record_job_state(prte_job_t *jdata, prte_job_state_t state)
{
    PRTE_HIDE_UNUSED_PARAMS(jdata);
    recorded_job_state = (int) state;
}

typedef enum {
    REPORT_NO_URI,
    REPORT_NO_NODENAME,
    REPORT_SHORT_COMPRESSED,
    REPORT_NO_TOPOLOGY,
    REPORT_BAD_NODENAME,
    REPORT_BAD_ALIAS
} report_flaw_t;

static pmix_data_buffer_t *daemon_report(const pmix_proc_t *dname, report_flaw_t flaw)
{
    pmix_data_buffer_t *buf, inner;
    pmix_byte_object_t bo;
    pmix_topology_t topo;
    char *uri = (REPORT_NO_URI == flaw) ? "" : "prte-test-uri";
    char *name = (REPORT_NO_NODENAME == flaw)    ? ""
                 : (REPORT_BAD_NODENAME == flaw) ? "plm test n1"
                                                 : "plm-test-n1";
    char *alias = (REPORT_BAD_ALIAS == flaw) ? "plm-test-a1,-plm-test-a2" : NULL;
    char *cpus = NULL;
    bool compressed = (REPORT_SHORT_COMPRESSED == flaw);
    uint8_t shortbytes[2] = {0, 1};

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, (void *) dname, 1, PMIX_PROC);
    (void) PMIx_Data_pack(NULL, buf, &uri, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &name, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &alias, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &cpus, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &compressed, 1, PMIX_BOOL);
    if (compressed) {
        bo.bytes = (char *) shortbytes;
        bo.size = sizeof(shortbytes);
        (void) PMIx_Data_pack(NULL, buf, &bo, 1, PMIX_BYTE_OBJECT);
        return buf;
    }
    /* a topology with nothing in it packs as an empty string */
    PMIX_DATA_BUFFER_CONSTRUCT(&inner);
    topo.source = "hwloc";
    topo.topology = NULL;
    (void) PMIx_Data_pack(NULL, &inner, &topo, 1, PMIX_TOPO);
    (void) PMIx_Data_unload(&inner, &bo);
    (void) PMIx_Data_pack(NULL, buf, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DATA_BUFFER_DESTRUCT(&inner);
    return buf;
}

static int recorded_proc_state = -1;
static void record_proc_state(pmix_proc_t *proc, prte_proc_state_t state)
{
    PRTE_HIDE_UNUSED_PARAMS(proc);
    recorded_proc_state = (int) state;
}

/* a PLM command buffer: the command, then a job's reports as `body` gives */
static pmix_data_buffer_t *plm_cmd(prte_plm_cmd_flag_t cmd)
{
    pmix_data_buffer_t *buf;

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &cmd, 1, PMIX_UINT8);
    return buf;
}

/* what the reports below say their proc connected as */
static prte_conn_type_t report_conn = PRTE_CONN_NONE;

/* one proc's state update, as a daemon's errmgr packs it */
static pmix_data_buffer_t *state_update(const char *job, pmix_rank_t rank, pid_t pid,
                                        prte_proc_state_t state)
{
    pmix_data_buffer_t *buf = plm_cmd(PRTE_PLM_UPDATE_PROC_STATE);
    pmix_nspace_t ns;
    pmix_rank_t end = PMIX_RANK_INVALID;
    prte_exit_code_t ec = 3;

    PMIX_LOAD_NSPACE(ns, job);
    (void) PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
    (void) PMIx_Data_pack(NULL, buf, &rank, 1, PMIX_PROC_RANK);
    (void) PMIx_Data_pack(NULL, buf, &pid, 1, PMIX_PID);
    (void) PMIx_Data_pack(NULL, buf, &state, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &ec, 1, PMIX_INT32);
    (void) PMIx_Data_pack(NULL, buf, &report_conn, 1, PMIX_UINT8);
    (void) PMIx_Data_pack(NULL, buf, &end, 1, PMIX_PROC_RANK);
    return buf;
}

/* one proc's launch report, as a daemon's state machine packs it */
static pmix_data_buffer_t *launch_report(const char *job, pmix_rank_t rank, pid_t pid,
                                         prte_proc_state_t state)
{
    pmix_data_buffer_t *buf = plm_cmd(PRTE_PLM_LOCAL_LAUNCH_COMP_CMD);
    pmix_nspace_t ns;
    int32_t ec = 0;

    PMIX_LOAD_NSPACE(ns, job);
    (void) PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
    (void) PMIx_Data_pack(NULL, buf, &rank, 1, PMIX_PROC_RANK);
    (void) PMIx_Data_pack(NULL, buf, &pid, 1, PMIX_PID);
    (void) PMIx_Data_pack(NULL, buf, &state, 1, PMIX_UINT32);
    if (PRTE_PROC_STATE_RUNNING != state) {
        (void) PMIx_Data_pack(NULL, buf, &ec, 1, PMIX_INT32);
    }
    return buf;
}

/* one proc's registration */
static pmix_data_buffer_t *registration(const char *job, pmix_rank_t rank)
{
    pmix_data_buffer_t *buf = plm_cmd(PRTE_PLM_REGISTERED_CMD);
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, job);
    (void) PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
    (void) PMIx_Data_pack(NULL, buf, &rank, 1, PMIX_PROC_RANK);
    (void) PMIx_Data_pack(NULL, buf, &report_conn, 1, PMIX_UINT8);
    return buf;
}

static void deliver(const pmix_proc_t *from, pmix_data_buffer_t *buf)
{
    pmix_proc_t sender = *from;

    prte_plm_base_recv(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_PLM, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}

/*
 * A report on a proc is taken only from the daemon of the node the proc was
 * placed on: only it knows how the proc is doing.  One from another daemon
 * changes nothing - not the proc's pid, state or exit code, nor the job's
 * counts - and nor does one from a process that is no daemon of this DVM.
 * A pid of 1 or below 0, which kill() reads as a whole set of processes,
 * and a state no proc can be in, are refused from the proc's own daemon
 * too.  A daemon reports on itself the same way.
 */
static int test_reports_from_host_daemon(void)
{
    int failures = 0;
    pmix_proc_t save_me, d1, d2, stranger;
    prte_job_t *daemons, *app;
    prte_proc_t *dmn[3], *p;
    prte_node_t *nd[3];
    void (*save_job)(prte_job_t *, prte_job_state_t) = prte_state.activate_job_state;
    void (*save_proc)(pmix_proc_t *, prte_proc_state_t) = prte_state.activate_proc_state;
    int i;

    memcpy(&save_me, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));
    if (PRTE_SUCCESS != setup_vm_globals("plm-test-hosts")) {
        fprintf(stderr, "FAIL [host reports]: could not build globals\n");
        memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
        return 1;
    }
    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    nd[0] = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, 0);
    nd[1] = pool_node("plm-test-h1", PRTE_NODE_STATE_UP);
    nd[2] = pool_node("plm-test-h2", PRTE_NODE_STATE_UP);
    for (i = 0; i < 3; i++) {
        dmn[i] = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn[i]->name, PRTE_PROC_MY_NAME->nspace, i);
        dmn[i]->state = PRTE_PROC_STATE_RUNNING;
        PMIX_RETAIN(nd[i]);
        dmn[i]->node = nd[i];
        PMIX_RETAIN(dmn[i]);
        nd[i]->daemon = dmn[i];
        pmix_pointer_array_set_item(daemons->procs, i, dmn[i]);
    }
    daemons->num_procs = 3;
    PMIX_LOAD_PROCID(&d1, PRTE_PROC_MY_NAME->nspace, 1);
    PMIX_LOAD_PROCID(&d2, PRTE_PROC_MY_NAME->nspace, 2);
    PMIX_LOAD_PROCID(&stranger, "plm-test-other", 1);

    /* an application job of two procs, rank 0 on daemon 1's node */
    app = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(app->nspace, "plm-test-app");
    app->num_procs = 2;
    prte_set_job_data_object(app);
    p = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&p->name, app->nspace, 0);
    p->state = PRTE_PROC_STATE_INIT;
    PMIX_RETAIN(nd[1]);
    p->node = nd[1];
    pmix_pointer_array_set_item(app->procs, 0, p);

    prte_state.activate_job_state = record_job_state;
    prte_state.activate_proc_state = record_proc_state;

    deliver(&d2, launch_report("plm-test-app", 0, 4242, PRTE_PROC_STATE_RUNNING));
    CHECK("another daemon's launch report is refused",
          0 == p->pid && PRTE_PROC_STATE_INIT == p->state && 0 == app->num_launched);
    deliver(&stranger, launch_report("plm-test-app", 0, 4242, PRTE_PROC_STATE_RUNNING));
    CHECK("so is one from no daemon of this DVM",
          0 == p->pid && PRTE_PROC_STATE_INIT == p->state && 0 == app->num_launched);
    deliver(&d1, launch_report("plm-test-app", 0, 1, PRTE_PROC_STATE_RUNNING));
    CHECK("and a pid of 1 from the proc's own daemon",
          0 == p->pid && PRTE_PROC_STATE_INIT == p->state && 0 == app->num_launched);
    deliver(&d1, launch_report("plm-test-app", 0, 4242, (prte_proc_state_t) 33));
    CHECK("and a state no proc can be in",
          0 == p->pid && PRTE_PROC_STATE_INIT == p->state && 0 == app->num_launched);
    deliver(&d1, launch_report("plm-test-app", 0, 4242, PRTE_PROC_STATE_RUNNING));
    CHECK("the proc's own daemon's launch report is taken",
          4242 == p->pid && PRTE_PROC_STATE_RUNNING == p->state && 1 == app->num_launched);

    deliver(&d2, registration("plm-test-app", 0));
    CHECK("another daemon's registration is refused",
          PRTE_PROC_STATE_RUNNING == p->state && 0 == app->num_reported);
    deliver(&d1, registration("plm-test-app", 0));
    CHECK("the proc's own daemon's is taken",
          PRTE_PROC_STATE_REGISTERED == p->state && 1 == app->num_reported);

    recorded_proc_state = -1;
    deliver(&d2, state_update("plm-test-app", 0, 1, PRTE_PROC_STATE_ABORTED));
    CHECK("another daemon's state update is refused",
          -1 == recorded_proc_state && 4242 == p->pid && 0 == p->exit_code);
    deliver(&d1, state_update("plm-test-app", 0, -1, PRTE_PROC_STATE_ABORTED));
    CHECK("and a negative pid from the proc's own daemon",
          -1 == recorded_proc_state && 4242 == p->pid);
    deliver(&d1, state_update("plm-test-app", 0, 4242, PRTE_PROC_STATE_ANY));
    CHECK("and the wildcard state", -1 == recorded_proc_state);
    deliver(&d2, state_update("plm-test-hosts", 1, 9999, PRTE_PROC_STATE_COMM_FAILED));
    CHECK("a daemon may not report on another daemon",
          -1 == recorded_proc_state && 0 == dmn[1]->pid);
    deliver(&d1, state_update("plm-test-app", 0, 4242, PRTE_PROC_STATE_ABORTED));
    CHECK("the proc's own daemon's state update is taken",
          PRTE_PROC_STATE_ABORTED == recorded_proc_state && 3 == p->exit_code);
    recorded_proc_state = -1;
    deliver(&d2, state_update("plm-test-hosts", 2, 5555, PRTE_PROC_STATE_CALLED_ABORT));
    CHECK("and a daemon's own", PRTE_PROC_STATE_CALLED_ABORT == recorded_proc_state &&
                                    5555 == dmn[2]->pid);

    /* A job's procs are all clients or all tools. The first report that says
     * which settles it; one that disagrees ends the job, once. */
    CHECK("a report that names no type leaves the job's open",
          PRTE_CONN_NONE == app->conn_type);
    app->state = PRTE_JOB_STATE_RUNNING;
    recorded_job_state = -1;
    report_conn = PRTE_CONN_MIXED;
    deliver(&d1, state_update("plm-test-app", 0, 4242, PRTE_PROC_STATE_RUNNING));
    CHECK("a type no proc can have is refused", PRTE_CONN_NONE == app->conn_type);
    report_conn = PRTE_CONN_TOOL;
    deliver(&d1, state_update("plm-test-app", 0, 4242, PRTE_PROC_STATE_RUNNING));
    CHECK("the first type reported is the job's",
          PRTE_CONN_TOOL == app->conn_type && PRTE_CONN_TOOL == p->conn_type);
    deliver(&d1, state_update("plm-test-app", 0, 4242, PRTE_PROC_STATE_RUNNING));
    CHECK("...and the same again changes nothing", -1 == recorded_job_state);
    report_conn = PRTE_CONN_CLIENT;
    deliver(&d1, registration("plm-test-app", 0));
    CHECK("a report of the other type ends the job",
          PRTE_JOB_STATE_ABORTED == recorded_job_state && 0 != app->exit_code &&
          PRTE_CONN_MIXED == app->conn_type);
    recorded_job_state = -1;
    deliver(&d1, state_update("plm-test-app", 0, 4242, PRTE_PROC_STATE_RUNNING));
    CHECK("...once", -1 == recorded_job_state);
    report_conn = PRTE_CONN_NONE;
    app->conn_type = PRTE_CONN_NONE;
    app->num_reported = 1;

    /* a command that names no proc of a job is still taken only from a
     * daemon of this DVM */
    {
        prte_job_t *tool = PMIX_NEW(prte_job_t);
        pmix_data_buffer_t *buf;
        pmix_proc_t tname, nodaemon;

        PMIX_LOAD_NSPACE(tool->nspace, "plm-test-tool");
        PRTE_FLAG_SET(tool, PRTE_JOB_FLAG_TOOL);
        prte_set_job_data_object(tool);
        PMIX_LOAD_PROCID(&tname, tool->nspace, 0);
        PMIX_LOAD_PROCID(&nodaemon, PRTE_PROC_MY_NAME->nspace, 7);
        recorded_proc_state = -1;
        buf = plm_cmd(PRTE_PLM_TOOL_DEPARTED_CMD);
        (void) PMIx_Data_pack(NULL, buf, &tname, 1, PMIX_PROC);
        deliver(&nodaemon, buf);
        CHECK("a rank the DVM has no daemon for is not heard", -1 == recorded_proc_state);
        buf = plm_cmd(PRTE_PLM_TOOL_DEPARTED_CMD);
        (void) PMIx_Data_pack(NULL, buf, &tname, 1, PMIX_PROC);
        deliver(&d2, buf);
        CHECK("a daemon of the DVM is", PRTE_PROC_STATE_TERMINATED == recorded_proc_state);
    }

    /* On the master, a report naming a proc or job it does not hold, and a
     * command it has no handler for, are dropped; the rest of a message is
     * still read.  A message that cannot be read still ends the DVM. */
    {
        prte_proc_type_t save_type = prte_process_info.proc_type;
        pmix_data_buffer_t *buf;
        pmix_nspace_t ns;
        pmix_rank_t r, end = PMIX_RANK_INVALID;
        pid_t pid = 4242;
        prte_proc_state_t st = PRTE_PROC_STATE_ABORTED_BY_SIG;
        prte_exit_code_t ec = 9;
        prte_plm_cmd_flag_t unknown = 99;

        prte_process_info.proc_type = PRTE_PROC_MASTER | PRTE_PROC_DAEMON;
        PMIX_LOAD_NSPACE(ns, "plm-test-app");

        recorded_job_state = -1;
        recorded_proc_state = -1;
        buf = plm_cmd(PRTE_PLM_UPDATE_PROC_STATE);
        (void) PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
        r = 1;
        (void) PMIx_Data_pack(NULL, buf, &r, 1, PMIX_PROC_RANK);
        (void) PMIx_Data_pack(NULL, buf, &pid, 1, PMIX_PID);
        (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_UINT32);
        (void) PMIx_Data_pack(NULL, buf, &ec, 1, PMIX_INT32);
        (void) PMIx_Data_pack(NULL, buf, &report_conn, 1, PMIX_UINT8);
        r = 0;
        (void) PMIx_Data_pack(NULL, buf, &r, 1, PMIX_PROC_RANK);
        (void) PMIx_Data_pack(NULL, buf, &pid, 1, PMIX_PID);
        (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_UINT32);
        (void) PMIx_Data_pack(NULL, buf, &ec, 1, PMIX_INT32);
        (void) PMIx_Data_pack(NULL, buf, &report_conn, 1, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &end, 1, PMIX_PROC_RANK);
        deliver(&d1, buf);
        CHECK("a state update for a rank the job does not have does not end the DVM",
              PRTE_JOB_STATE_FORCED_EXIT != recorded_job_state);
        CHECK("and the update after it is still taken",
              PRTE_PROC_STATE_ABORTED_BY_SIG == recorded_proc_state && 9 == p->exit_code);

        buf = plm_cmd(PRTE_PLM_READY_FOR_DEBUG_CMD);
        (void) PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
        r = 1;
        (void) PMIx_Data_pack(NULL, buf, &r, 1, PMIX_PROC_RANK);
        (void) PMIx_Data_pack(NULL, buf, &pid, 1, PMIX_PID);
        (void) PMIx_Data_pack(NULL, buf, &end, 1, PMIX_PROC_RANK);
        deliver(&d1, buf);
        CHECK("nor does a ready-for-debug for one",
              PRTE_JOB_STATE_FORCED_EXIT != recorded_job_state);
        deliver(&d1, registration("plm-test-app", 1));
        CHECK("nor a registration", PRTE_JOB_STATE_FORCED_EXIT != recorded_job_state &&
                                        1 == app->num_reported);
        deliver(&d1, launch_report("plm-test-app", 1, 4242, PRTE_PROC_STATE_RUNNING));
        CHECK("nor a launch report", PRTE_JOB_STATE_FORCED_EXIT != recorded_job_state &&
                                         1 == app->num_launched);
        deliver(&d1, registration("plm-test-gone", 0));
        CHECK("nor a registration for a job the DVM does not hold",
              PRTE_JOB_STATE_FORCED_EXIT != recorded_job_state);
        deliver(&d1, launch_report("plm-test-gone", 0, 4242, PRTE_PROC_STATE_RUNNING));
        CHECK("nor a launch report for one",
              PRTE_JOB_STATE_FORCED_EXIT != recorded_job_state);
        deliver(&d1, plm_cmd(unknown));
        CHECK("nor a command with no handler",
              PRTE_JOB_STATE_FORCED_EXIT != recorded_job_state);

        buf = plm_cmd(PRTE_PLM_UPDATE_PROC_STATE);
        (void) PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
        r = 0;
        (void) PMIx_Data_pack(NULL, buf, &r, 1, PMIX_PROC_RANK);
        deliver(&d1, buf);
        CHECK("a state update cut short still does",
              PRTE_JOB_STATE_FORCED_EXIT == recorded_job_state);
        prte_process_info.proc_type = save_type;
    }

    prte_state.activate_job_state = save_job;
    prte_state.activate_proc_state = save_proc;
    fresh_array(&prte_job_data);
    fresh_array(&prte_node_pool);
    memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
    if (0 == failures) {
        fprintf(stdout, "PASSED test_reports_from_host_daemon\n");
    }
    return failures;
}

static int test_malformed_daemon_report(void)
{
    int failures = 0;
    pmix_proc_t save_me, dname, hnp;
    prte_job_t *daemons;
    prte_proc_t *dmn;
    prte_node_t *nd;
    pmix_data_buffer_t *buf;
    void (*save_activate)(prte_job_t *, prte_job_state_t) = prte_state.activate_job_state;
    const char *what[] = {"an empty URI", "an empty node name",
                          "a compressed topology too short to decompress",
                          "an empty topology", "a node name holding a space",
                          "an alias beginning with '-'"};

    memcpy(&save_me, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));
    if (PRTE_SUCCESS != setup_vm_globals("plm-test-report")) {
        fprintf(stderr, "FAIL [daemon report]: could not build globals\n");
        memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
        return 1;
    }
    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    nd = pool_node("plm-test-n1", PRTE_NODE_STATE_ADDED);
    dmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dmn->name, PRTE_PROC_MY_NAME->nspace, 1);
    dmn->state = PRTE_PROC_STATE_INIT;
    PMIX_RETAIN(nd);
    dmn->node = nd;
    PMIX_RETAIN(dmn);
    nd->daemon = dmn;
    pmix_pointer_array_set_item(daemons->procs, 1, dmn);
    daemons->num_procs = 2;
    PMIX_LOAD_PROCID(&dname, PRTE_PROC_MY_NAME->nspace, 1);
    PMIX_LOAD_PROCID(&hnp, PRTE_PROC_MY_NAME->nspace, 0);

    prte_state.activate_job_state = record_job_state;
    for (int flaw = REPORT_NO_URI; flaw <= REPORT_BAD_ALIAS; flaw++) {
        char label[128];

        recorded_job_state = -1;
        buf = daemon_report(&dname, (report_flaw_t) flaw);
        prte_plm_base_daemon_callback(PRTE_SUCCESS, &dname, buf, PRTE_RML_TAG_PRTED_CALLBACK,
                                      NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        snprintf(label, sizeof(label), "%s fails the launch", what[flaw]);
        CHECK(label, PRTE_JOB_STATE_FAILED_TO_START == recorded_job_state);
        snprintf(label, sizeof(label), "%s does not mark the daemon alive", what[flaw]);
        CHECK(label, !PRTE_FLAG_TEST(dmn, PRTE_PROC_FLAG_ALIVE) &&
                     PRTE_PROC_STATE_RUNNING != dmn->state);
        snprintf(label, sizeof(label), "%s is not counted as a report", what[flaw]);
        CHECK(label, 0 == daemons->num_reported);
        snprintf(label, sizeof(label), "%s leaves the node its name", what[flaw]);
        CHECK(label, NULL != nd->name && 0 == strcmp("plm-test-n1", nd->name));
        snprintf(label, sizeof(label), "%s records no topology", what[flaw]);
        CHECK(label, NULL == nd->topology);
        snprintf(label, sizeof(label), "%s keeps none of its aliases", what[flaw]);
        {
            bool kept = false;

            for (int a = 0; NULL != nd->aliases && NULL != nd->aliases[a]; a++) {
                if (NULL != strstr(nd->aliases[a], "plm-test-a")) {
                    kept = true;
                }
            }
            CHECK(label, !kept);
        }
    }
    prte_state.activate_job_state = save_activate;

    memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
    if (0 == failures) {
        fprintf(stdout, "PASSED test_malformed_daemon_report\n");
    }
    return failures;
}

static int daemons_reported = 0;
static void count_daemons_reported(prte_job_t *jdata, prte_job_state_t state)
{
    PRTE_HIDE_UNUSED_PARAMS(jdata);
    if (PRTE_JOB_STATE_DAEMONS_REPORTED == state) {
        daemons_reported++;
    }
}

/*
 * progress_daemons() moves a launch along once num_reported meets num_procs,
 * the span of ranks handed out - which a failed grow leaves where it was.  A
 * daemon the failed grow gave up on has to be counted all the same, or no
 * later grow gets past its own daemons reporting.  And should it report after
 * all, that must not count it twice, nor touch the node it was taken off.
 */
static int test_grow_after_failed_grow(void)
{
    int failures = 0;
    pmix_proc_t save_me, dname;
    prte_job_t *daemons;
    prte_proc_t *dmn[5];
    prte_node_t *nd[5];
    prte_grow_campaign_t *camp;
    pmix_data_buffer_t *buf;
    bool save_elastic = prte_elastic_mode, save_started = prte_dvm_started;
    int save_fence = prte_dvm_launch_fence;
    pmix_rank_t save_num = prte_process_info.num_daemons;
    void (*save_job)(prte_job_t *, prte_job_state_t) = prte_state.activate_job_state;
    void (*save_proc)(pmix_proc_t *, prte_proc_state_t) = prte_state.activate_proc_state;

    memcpy(&save_me, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));
    if (PRTE_SUCCESS != setup_vm_globals("plm-test-regrow")) {
        fprintf(stderr, "FAIL [regrow]: could not build globals\n");
        memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
        return 1;
    }
    prte_state.activate_job_state = count_daemons_reported;
    prte_state.activate_proc_state = record_proc_state;
    prte_elastic_mode = true;
    prte_dvm_started = true;
    /* the tree repair runs every subsystem's fault handler, and none of them
     * is up here - a teardown repairs nothing.  That the ranks are recorded
     * as gone is the dockerswarm case's to check */
    prte_abnormal_term_ordered = true;
    PMIX_CONSTRUCT(&prte_grow_campaigns, pmix_list_t);
    PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);
    prte_held_jobs = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_held_jobs, 1, INT_MAX, 1);
    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    daemons->num_reported = 1;
    for (int n = 1; n < 5; n++) {
        char name[32];

        snprintf(name, sizeof(name), "plm-test-n%d", n);
        nd[n] = pool_node(name, PRTE_NODE_STATE_ADDED);
        dmn[n] = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn[n]->name, PRTE_PROC_MY_NAME->nspace, n);
        dmn[n]->state = PRTE_PROC_STATE_RUNNING;
        PRTE_FLAG_SET(dmn[n], PRTE_PROC_FLAG_ALIVE);
        dmn[n]->node = nd[n];
        PMIX_RETAIN(dmn[n]);
        nd[n]->daemon = dmn[n];
        pmix_pointer_array_set_item(daemons->procs, n, dmn[n]);
    }
    /* two grows in flight: 1 and 2, neither of which has reported, and 3,
     * which has */
    daemons->num_procs = 4;
    prte_process_info.num_daemons = 4;
    for (int c = 0; c < 2; c++) {
        camp = PMIX_NEW(prte_grow_campaign_t);
        camp->ntargets = (0 == c) ? 2 : 1;
        camp->targets = (pmix_rank_t *) malloc(camp->ntargets * sizeof(pmix_rank_t));
        camp->targets[0] = (0 == c) ? 1 : 3;
        if (0 == c) {
            camp->targets[1] = 2;
        }
        prte_dvm_launch_fence += camp->ntargets;
        pmix_list_append(&prte_grow_campaigns, &camp->super);
    }
    dmn[3]->rml_uri = strdup("prte-test-uri");
    daemons->num_reported++;

    /* 1 fails, as the errmgr leaves it */
    PRTE_FLAG_UNSET(dmn[1], PRTE_PROC_FLAG_ALIVE);
    dmn[1]->state = PRTE_PROC_STATE_FAILED_TO_START;
    --prte_process_info.num_daemons;
    daemons_reported = 0;
    CHECK("regrow: the failure is the grow's", prte_plm_base_grow_target_failed(1));
    CHECK("regrow: both its daemons are given up", prte_plm_base_daemon_given_up(dmn[1]) &&
                                                       prte_plm_base_daemon_given_up(dmn[2]));
    CHECK("regrow: and counted", 4 == daemons->num_reported && 4 == daemons->num_procs);
    CHECK("regrow: and out of the daemon count", 2 == prte_process_info.num_daemons);
    CHECK("regrow: the other grow's daemon is not", !prte_plm_base_daemon_given_up(dmn[3]) &&
                                                        nd[3]->daemon == dmn[3]);
    CHECK("regrow: and that grow, which waited for no other, goes on", 1 == daemons_reported);

    /* 2 reports after all */
    PMIX_LOAD_PROCID(&dname, PRTE_PROC_MY_NAME->nspace, 2);
    daemons_reported = 0;
    buf = daemon_report(&dname, REPORT_NO_URI);
    prte_plm_base_daemon_callback(PRTE_SUCCESS, &dname, buf, PRTE_RML_TAG_PRTED_CALLBACK, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("regrow: a late report is not counted again",
          4 == daemons->num_reported && 0 == daemons_reported);
    CHECK("regrow: nor makes a daemon of it", !PRTE_FLAG_TEST(dmn[2], PRTE_PROC_FLAG_ALIVE) &&
                                                  prte_plm_base_daemon_given_up(dmn[2]));
    CHECK("regrow: nor touches its old node", NULL == nd[2]->daemon &&
              !PRTE_FLAG_TEST(nd[2], PRTE_NODE_FLAG_DAEMON_LAUNCHED));

    PMIX_LIST_DESTRUCT(&prte_grow_campaigns);
    PMIX_LIST_DESTRUCT(&prte_oob_base.peers);
    PMIX_RELEASE(prte_held_jobs);
    prte_held_jobs = NULL;
    prte_abnormal_term_ordered = false;
    prte_dvm_launch_fence = save_fence;
    prte_elastic_mode = save_elastic;
    prte_dvm_started = save_started;
    prte_process_info.num_daemons = save_num;
    prte_state.activate_job_state = save_job;
    prte_state.activate_proc_state = save_proc;
    fresh_array(&prte_job_data);
    fresh_array(&prte_node_pool);
    memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
    if (0 == failures) {
        fprintf(stdout, "PASSED test_grow_after_failed_grow\n");
    }
    return failures;
}

#if PRTE_TEST_PLM_SSH
/*
 * What plm/ssh reads from Grid Engine to decide whether to warn that
 * "qrsh -inherit" - which carries each daemon's DVM key - is unencrypted:
 * the rsh_command in force (the host's own over the cell's, "builtin" when
 * neither sets it) and, for the builtin transport, the cell's
 * security_mode.
 */
static int ge_case(const char *label, const char *global, const char *host,
                   const char *bootstrap, bool want_plain, const char *want_transport,
                   const char *want_mode)
{
    int failures = 0;
    char *transport = NULL, *mode = NULL;
    bool plain;

    plain = prte_plm_ssh_ge_plaintext(global, host, bootstrap, &transport, &mode);
    if (plain != want_plain) {
        fprintf(stderr, "FAIL [ge %s]: plaintext %d, wanted %d\n", label, plain, want_plain);
        failures++;
    }
    if (NULL == transport || 0 != strcmp(transport, want_transport)) {
        fprintf(stderr, "FAIL [ge %s]: transport \"%s\", wanted \"%s\"\n", label,
                (NULL == transport) ? "(null)" : transport, want_transport);
        failures++;
    }
    if (NULL == mode || 0 != strcmp(mode, want_mode)) {
        fprintf(stderr, "FAIL [ge %s]: mode \"%s\", wanted \"%s\"\n", label,
                (NULL == mode) ? "(null)" : mode, want_mode);
        failures++;
    }
    free(transport);
    free(mode);
    return failures;
}

static int test_ge_transport(void)
{
    int failures = 0;
    /* as "qconf -sconf" prints the cell's configuration */
    const char *g_builtin = "#global:\n"
                            "execd_spool_dir              /opt/sge/default/spool\n"
                            "qlogin_command               builtin\n"
                            "rsh_daemon                   builtin\n"
                            "rsh_command                  builtin\n"
                            "rlogin_command               builtin\n";
    const char *g_ssh = "#global:\n"
                        "rsh_daemon                   /usr/sbin/sshd -i\n"
                        "rsh_command                  /usr/bin/ssh -o BatchMode=yes\n";
    const char *g_unset = "#global:\n"
                          "execd_spool_dir              /opt/sge/default/spool\n"
                          "rsh_daemon                   builtin\n"
                          "rsh_command_extra            /usr/bin/ssh\n";
    const char *g_rsh = "#global:\nrsh_command /usr/bin/rsh\n";
    const char *g_none = "#global:\nrsh_command NONE\n";
    const char *g_cont = "#global:\r\n"
                         "execd_params                 ENABLE_ADDGRP_KILL=true \\\n"
                         "                             H_MEMORYLOCKED=infinity\r\n"
                         "rsh_command                  /usr/bin/ssh \\\n"
                         "                             -x\r\n";
    const char *h_ssh = "#node1:\nrsh_command /usr/bin/ssh\n";
    const char *h_builtin = "#node1:\nrsh_command builtin\n";
    /* the cell's bootstrap file */
    const char *b_none = "# Version: 8.1.9\nadmin_user sgeadmin\nsecurity_mode none\n";
    const char *b_csp = "admin_user sgeadmin\nsecurity_mode         csp\n";
    const char *b_list = "security_mode afs, CSP\n";
    const char *b_tls = "security_mode tls\n";
    const char *b_munge = "security_mode munge\n";

    failures += ge_case("builtin, mode none", g_builtin, NULL, b_none, true, "builtin", "none");
    failures += ge_case("builtin, no bootstrap", g_builtin, NULL, NULL, true, "builtin", "none");
    failures += ge_case("unset is builtin", g_unset, NULL, b_none, true, "builtin", "none");
    failures += ge_case("no configuration", NULL, NULL, NULL, true, "builtin", "none");
    failures += ge_case("builtin, csp", g_builtin, NULL, b_csp, false, "builtin", "csp");
    failures += ge_case("builtin, csp in a list", g_builtin, NULL, b_list, false, "builtin",
                        "afs, CSP");
    failures += ge_case("builtin, tls", g_builtin, NULL, b_tls, false, "builtin", "tls");
    failures += ge_case("builtin, munge", g_builtin, NULL, b_munge, true, "builtin", "munge");
    failures += ge_case("ssh", g_ssh, NULL, b_none, false, "/usr/bin/ssh -o BatchMode=yes",
                        "none");
    failures += ge_case("host ssh over cell builtin", g_builtin, h_ssh, b_none, false,
                        "/usr/bin/ssh", "none");
    failures += ge_case("host builtin over cell ssh", g_ssh, h_builtin, b_none, true, "builtin",
                        "none");
    failures += ge_case("rsh, even under csp", g_rsh, NULL, b_csp, true, "/usr/bin/rsh", "csp");
    failures += ge_case("NONE starts nothing", g_none, NULL, b_none, false, "NONE", "none");
    failures += ge_case("continued lines, CRLF", g_cont, NULL, b_none, false, "/usr/bin/ssh",
                        "none");
    return failures;
}
#endif

int main(void)
{
    int rc, failures = 0;
    pmix_status_t prc;

    /* read once, by whichever of the two inits below brings PMIx up */
    setenv("PMIX_BFROP_BUFFER_TYPE", "PMIX_BFROP_BUFFER_FULLY_DESC", 1);

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }

    /* the module tests ask the framework for their subject, so it has to
     * be open before they run */
    /* the state-update report packs a buffer, and PMIx_Data_pack refuses to
     * run until PMIx itself is up.  A daemon reaches that state through
     * PMIx_server_init, so do the same.
     *
     * Ask for FULLY_DESC buffers first.  PMIx tags each item with its type
     * only in that mode, and that tag is what turns a packer/unpacker type
     * disagreement into an unpack failure the wire tests below can see; a
     * non-described buffer carries values alone, so two same-width types are
     * indistinguishable and the tests pass vacuously.  PMIx picks the mode
     * from ITS OWN build flags - fully described only under
     * PMIX_ENABLE_DEBUG - so a PRRTE debug build linked against an optimized
     * PMIx would otherwise test nothing here. */
    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(prc));
        prte_finalize();
        return 1;
    }

    rc = pmix_mca_base_framework_open(&prte_plm_base_framework, PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "plm framework open failed: %d\n", rc);
        PMIx_server_finalize();
        prte_finalize();
        return 1;
    }

    failures += test_state_code_uniqueness();
    failures += test_module_contract();
    failures += test_kill_names_nobody();
    failures += test_wrap_args();
    failures += test_setup_prted_cmd();
    failures += test_append_basic_args();
    failures += test_naming();
    failures += test_job_owner();
    failures += test_target_session();
    failures += test_pset_names();
    failures += test_state_update_wire();
    failures += test_remote_launch_wire();
    failures += test_launch_answered_without_job();
    failures += test_late_report_keeps_termination();
    failures += test_malformed_daemon_report();
    failures += test_grow_after_failed_grow();
    failures += test_reports_from_host_daemon();
#if PRTE_TEST_PLM_SSH
    failures += test_ge_transport();
#endif
    /* leaves the global job/node pools populated, so run it last */
    failures += test_setup_vm();

    (void) pmix_mca_base_framework_close(&prte_plm_base_framework);
    PMIx_server_finalize();
    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all plm unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d plm unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
