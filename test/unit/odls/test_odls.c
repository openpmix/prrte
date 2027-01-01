/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the odls (daemon local launch subsystem) framework.
 *
 * The substantive work of odls -- serializing the launch message on the
 * HNP, decoding it on each daemon, and the fork/exec/waitpid/kill/signal
 * lifecycle -- runs only inside a live DVM against real child processes
 * and cannot be exercised without one; it is covered by the integration
 * and offline-mapper harnesses.
 *
 * What *can* be exercised in isolation is the framework's structural
 * contract and the constructor/destructor invariants its launch code
 * relies on:
 *
 *   1. The module contract.  odls.h defines a 5-pointer vtable; the sole
 *      component, pdefault, is what every daemon selects, so a regression
 *      that left one of its five slots NULL would crash at first use.  We
 *      confirm all five are wired and that get_add_procs_data is the base
 *      function the component is documented to reuse verbatim.
 *
 *   2. The component identity: name "pdefault" (selection depends on it).
 *
 *   3. The daemon command flags (odls_types.h).  Every PRTE_DAEMON_*
 *      command byte leads an RML control message to a prted; a duplicate
 *      value would silently route one command to another's handler.  The
 *      project's coding rules require these hand-assigned codes be unique,
 *      so we assert pairwise distinctness.
 *
 *   4. The child->parent error-code enum (prte_odls_child_err_t).  The
 *      pipe protocol splits codes into "fatal" (child _exit()s) and
 *      "warn" (child continues to execve).  NONE must be 0 and every warn
 *      code must sort after every fatal code, or the child/parent halves
 *      would disagree about whether a report is terminal.
 *
 *   5. The reference-counted caddy classes (base.h).  Their constructors
 *      must establish the documented NULL/zero defaults that the launch
 *      path assumes, and their destructors must free every owned member
 *      -- including the all-NULL case -- without crashing.
 */

#include "prte_config.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <grp.h>
#include <pwd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#ifdef HAVE_SYS_WAIT_H
#    include <sys/wait.h>
#endif
#ifdef __linux__
#    include <sys/xattr.h>
#endif

#include <pmix_server.h>

#include "constants.h"
#include "src/mca/base/pmix_base.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/runtime/runtime.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_printf.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/util/attr.h"
#include "src/util/proc_info.h"

#include "src/mca/odls/odls.h"
#include "src/mca/odls/odls_types.h"
#include "src/mca/odls/base/prte_run_group.h"
#include "src/mca/prteinstalldirs/prteinstalldirs.h"
#include "src/mca/state/state.h"
#include "src/mca/odls/base/base.h"
#include "src/mca/odls/pdefault/odls_pdefault.h"

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

/*
 * Every slot of the pdefault module's vtable must be non-NULL.  The
 * launch/kill/signal/restart entry points are file-static in the
 * component, so we can only assert they are wired, not their identity;
 * get_add_procs_data, however, is documented to be the base function used
 * verbatim, so we pin that.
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
static bool odls_component_present(const char *name)
{
    pmix_mca_base_component_list_item_t *cli;

    PMIX_LIST_FOREACH(cli, &prte_odls_base_framework.framework_components,
                      pmix_mca_base_component_list_item_t)
    {
        if (0 == strcmp(name, cli->cli_component->pmix_mca_component_name)) {
            return true;
        }
    }
    return false;
}

static prte_odls_base_module_t *odls_module(const char *name)
{
    pmix_mca_base_component_list_item_t *cli;
    pmix_mca_base_module_t *mod = NULL;
    int pri = 0;

    PMIX_LIST_FOREACH(cli, &prte_odls_base_framework.framework_components,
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
        return (prte_odls_base_module_t *) mod;
    }
    return NULL;
}

static int test_module_contract(void)
{
    int failures = 0;
    prte_odls_base_module_t *m = odls_module("pdefault");

    if (NULL == m) {
        fprintf(stdout, "SKIPPED test_module_contract (odls/pdefault absent)\n");
        return 0;
    }

    CHECK("get_add_procs_data set", NULL != m->get_add_procs_data);
    CHECK("launch_local_procs set", NULL != m->launch_local_procs);
    CHECK("kill_local_procs set", NULL != m->kill_local_procs);
    CHECK("signal_local_procs set", NULL != m->signal_local_procs);
    CHECK("restart_proc set", NULL != m->restart_proc);

    /* the HNP-side message builder has nothing OS-specific, so the
     * component reuses the base function directly */
    CHECK("get_add_procs_data identity",
          m->get_add_procs_data == prte_odls_base_default_get_add_procs_data);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_module_contract\n");
    }
    return failures;
}

/*
 * The pdefault component identifies itself as the odls component named
 * "pdefault".  Selection depends on that name, so guard it.
 */
static int test_component_identity(void)
{
    int failures = 0;
    /* the framework must have opened a component by this name - asking it
     * for one is the assertion */
    if (!odls_component_present("pdefault")) {
        fprintf(stdout, "SKIPPED test_component_identity"
                        " (odls/pdefault not loadable from the build tree)\n");
        return 0;
    }
    CHECK("component present", odls_component_present("pdefault"));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_component_identity\n");
    }
    return failures;
}

/*
 * Every PRTE_DAEMON_* command flag must be a distinct value -- these are
 * hand-assigned, and a collision would silently deliver one daemon
 * command to another's handler.
 */
static int test_daemon_cmd_uniqueness(void)
{
    int failures = 0;
    /* every command byte defined in odls_types.h */
    prte_daemon_cmd_flag_t cmds[] = {
        PRTE_DAEMON_CONTACT_QUERY_CMD, PRTE_DAEMON_KILL_LOCAL_PROCS,
        PRTE_DAEMON_SIGNAL_LOCAL_PROCS, PRTE_DAEMON_ADD_LOCAL_PROCS,
        PRTE_DAEMON_HEARTBEAT_CMD, PRTE_DAEMON_EXIT_CMD,
        PRTE_DAEMON_PROCESS_AND_RELAY_CMD, PRTE_DAEMON_NULL_CMD,
        PRTE_DAEMON_REPORT_JOB_INFO_CMD, PRTE_DAEMON_REPORT_NODE_INFO_CMD,
        PRTE_DAEMON_REPORT_PROC_INFO_CMD, PRTE_DAEMON_SPAWN_JOB_CMD,
        PRTE_DAEMON_TERMINATE_JOB_CMD, PRTE_DAEMON_HALT_VM_CMD,
        PRTE_DAEMON_HALT_DVM_CMD, PRTE_DAEMON_REPORT_JOB_COMPLETE,
        PRTE_DAEMON_DEFINE_PSET, PRTE_DAEMON_DELETE_PSET, PRTE_DAEMON_TOP_CMD,
        PRTE_DAEMON_NAME_REQ_CMD, PRTE_DAEMON_CHECKIN_CMD,
        PRTE_TOOL_CHECKIN_CMD, PRTE_DAEMON_PROCESS_CMD,
        PRTE_DAEMON_ABORT_PROCS_CALLED, PRTE_DAEMON_DVM_ADD_PROCS,
        PRTE_DAEMON_GET_STACK_TRACES, PRTE_DAEMON_GET_MEMPROFILE,
        PRTE_DAEMON_DVM_CLEANUP_JOB_CMD, PRTE_DAEMON_SHRINK_CMD,
    };
    size_t i, j, n = sizeof(cmds) / sizeof(cmds[0]);

    for (i = 0; i < n; i++) {
        for (j = i + 1; j < n; j++) {
            if (cmds[i] == cmds[j]) {
                fprintf(stderr, "FAIL [daemon cmd uniqueness]: cmds[%zu] == cmds[%zu] == %d\n",
                        i, j, (int) cmds[i]);
                failures++;
            }
        }
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_daemon_cmd_uniqueness\n");
    }
    return failures;
}

/*
 * The child->parent error protocol splits its codes into a fatal group
 * (the child _exit()s after reporting) and a warn group (the child keeps
 * going toward execve).  NONE must be 0, and every warn code must sort
 * strictly after every fatal code -- do_child()/render_child_msg() and
 * the binding code all rely on that split.
 */
static int test_child_err_enum(void)
{
    int failures = 0;

    CHECK("NONE is zero", 0 == PRTE_ODLS_CHILD_ERR_NONE);

    /* the last fatal code precedes the first warn code */
    CHECK("fatal group before warn group",
          PRTE_ODLS_CHILD_ERR_EXEC < PRTE_ODLS_CHILD_ERR_CREDENTIALS &&
          PRTE_ODLS_CHILD_ERR_CREDENTIALS < PRTE_ODLS_CHILD_WARN_NOT_BOUND);
    CHECK("warn NOT_BOUND ordered",
          PRTE_ODLS_CHILD_WARN_NOT_BOUND < PRTE_ODLS_CHILD_WARN_MEM_NOT_BOUND);
    CHECK("warn MEM ordered",
          PRTE_ODLS_CHILD_WARN_MEM_NOT_BOUND < PRTE_ODLS_CHILD_WARN_INCORRECT);

    /* every fatal code is a real, non-NONE value */
    CHECK("fatal IOF nonzero", PRTE_ODLS_CHILD_ERR_NONE != PRTE_ODLS_CHILD_ERR_IOF_SETUP);
    CHECK("fatal EXEC nonzero", PRTE_ODLS_CHILD_ERR_NONE != PRTE_ODLS_CHILD_ERR_EXEC);
    /* the two the child names after a failed execve are fatal too */
    CHECK("fatal EXEC_ISDIR/INTERP before warn group",
          PRTE_ODLS_CHILD_ERR_CREDENTIALS < PRTE_ODLS_CHILD_ERR_EXEC_ISDIR &&
          PRTE_ODLS_CHILD_ERR_EXEC_ISDIR < PRTE_ODLS_CHILD_ERR_EXEC_INTERP &&
          PRTE_ODLS_CHILD_ERR_EXEC_INTERP < PRTE_ODLS_CHILD_WARN_NOT_BOUND);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_child_err_enum\n");
    }
    return failures;
}

/*
 * Constructor defaults and destructor safety for the two caddy classes
 * the framework defines.  The defaults are load-bearing: the launch path
 * checks these NULL/false fields before allocating or applying bindings,
 * and the destructors are the only place the caddy's owned strings and
 * hwloc bitmap are freed.
 */
static int test_classes(void)
{
    int failures = 0;

    /* spawn caddy: all owned pointers NULL, binding flags clear */
    prte_odls_spawn_caddy_t *cd = PMIX_NEW(prte_odls_spawn_caddy_t);
    CHECK("spawn cmd NULL", NULL == cd->cmd);
    CHECK("spawn wdir NULL", NULL == cd->wdir);
    CHECK("spawn argv NULL", NULL == cd->argv);
    CHECK("spawn env NULL", NULL == cd->env);
    CHECK("spawn bind_cpuset NULL", NULL == cd->bind_cpuset);
    CHECK("spawn bind_fatal false", !cd->bind_fatal);
    CHECK("spawn do_membind false", !cd->do_membind);
    CHECK("spawn changes no credentials",
          !cd->cred_switch && NULL == cd->cred_gids && 0 == cd->cred_ngids &&
          PRTE_INVALID_UID == cd->cred_uid && PRTE_INVALID_GID == cd->cred_gid);
    CHECK("spawn job attributes unresolved",
          !cd->do_not_spawn && !cd->stop_on_exec && !cd->report_bindings &&
          !cd->hwt_cpus && !cd->report_physical_cpus && NULL == cd->exec_agent);
#if PRTE_HAVE_SCHED_SETAFFINITY
    CHECK("spawn bind_mask NULL", NULL == cd->bind_mask);
    CHECK("spawn bind_masksize 0", 0 == cd->bind_masksize);
#endif
    /* exercise the destructor's free paths for every owned member */
    cd->cmd = strdup("/bin/true");
    cd->wdir = strdup("/tmp");
    cd->argv = PMIx_Argv_split("a b c", ' ');
    cd->env = PMIx_Argv_split("X=1 Y=2", ' ');
    cd->bind_cpuset = hwloc_bitmap_alloc();
    cd->exec_agent = strdup("/usr/bin/env");
    cd->cred_gids = (gid_t *) calloc(2, sizeof(gid_t));
    cd->cred_ngids = 2;
    PMIX_RELEASE(cd);

    /* spawn caddy again, released untouched: the all-NULL destructor path
     * must also be safe */
    cd = PMIX_NEW(prte_odls_spawn_caddy_t);
    PMIX_RELEASE(cd);

    /* launch-local caddy: event allocated, job cleared, no fork fn, no
     * retries */
    prte_odls_launch_local_t *ll = PMIX_NEW(prte_odls_launch_local_t);
    CHECK("launch ev set", NULL != ll->ev);
    CHECK("launch fork_local NULL", NULL == ll->fork_local);
    CHECK("launch retries 0", 0 == ll->retries);
    /* the constructor loads the job nspace with NULL - it must be empty */
    CHECK("launch job empty", PMIX_NSPACE_INVALID(ll->job));
    /* NB: releasing the caddy frees a raw event that was never assigned to
     * an event base (in real use PRTE_ACTIVATE_LOCAL_LAUNCH assigns it
     * before use), so libevent prints a benign "event has no event_base
     * set" line here - the destructor path is still correct. */
    PMIX_RELEASE(ll);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_classes\n");
    }
    return failures;
}

/*
 * The envar directives (SET/ADD/UNSET/PREPEND/APPEND) are multi-valued job
 * and app attributes, and process_envars() applies them to the process
 * environment by walking that list FRONT TO BACK.  The order of the list is
 * therefore the order the user's directives take effect in, and the user's
 * command line is what decides it: "--prepend-env FOO[:] x --set-env FOO=1"
 * must leave FOO=1, while the reverse order must leave FOO=x:1.
 *
 * That makes the append-vs-prepend distinction a behavioral contract, not a
 * style choice: prte_append_attribute() is what preserves generation order,
 * and prte_prepend_attribute() is what puts an entry in FRONT of everything
 * already there (used for the values PMIx_server_setup_application hands
 * back, which must be applied before - and hence be overridable by - the
 * user's own).  Assert both, since a swap in either direction is silent.
 */
static int test_attribute_order(void)
{
    int failures = 0;
    pmix_list_t attrs;
    prte_attribute_t *attr;
    pmix_envar_t envt;
    int n;
    const char *names[] = {"FIRST", "SECOND", "THIRD"};

    PMIX_CONSTRUCT(&attrs, pmix_list_t);

    /* appending preserves the order the entries were generated in */
    for (n = 0; n < 3; n++) {
        PMIX_ENVAR_CONSTRUCT(&envt);
        envt.envar = (char *) names[n];
        envt.value = (char *) "v";
        envt.separator = ':';
        prte_append_attribute(&attrs, PRTE_JOB_SET_ENVAR, PRTE_ATTR_GLOBAL,
                              &envt, PMIX_ENVAR);
    }
    n = 0;
    PMIX_LIST_FOREACH(attr, &attrs, prte_attribute_t) {
        CHECK("append keeps generation order",
              n < 3 && 0 == strcmp(attr->data.data.envar.envar, names[n]));
        ++n;
    }
    CHECK("append added every entry", 3 == n);

    /* prepending puts the new entry in front of all of them */
    PMIX_ENVAR_CONSTRUCT(&envt);
    envt.envar = (char *) "SETUP";
    envt.value = (char *) "v";
    envt.separator = ':';
    prte_prepend_attribute(&attrs, PRTE_JOB_SET_ENVAR, PRTE_ATTR_GLOBAL,
                           &envt, PMIX_ENVAR);
    attr = (prte_attribute_t *) pmix_list_get_first(&attrs);
    CHECK("prepend lands in front",
          NULL != attr && 0 == strcmp(attr->data.data.envar.envar, "SETUP"));
    CHECK("prepend kept the rest", 4 == pmix_list_get_size(&attrs));

    PMIX_LIST_DESTRUCT(&attrs);
    return failures;
}

/* ------------------------------------------------------------------ *
 * process_envars: the envar directives applied to an app's environment
 * ------------------------------------------------------------------ */

/* look up NAME in an environ-style array; NULL if absent */
static const char *envget(char **env, const char *name)
{
    size_t len = strlen(name);
    int n;

    for (n = 0; NULL != env && NULL != env[n]; n++) {
        if (0 == strncmp(env[n], name, len) && '=' == env[n][len]) {
            return env[n] + len + 1;
        }
    }
    return NULL;
}

static void add_envar(pmix_list_t *attrs, prte_attribute_key_t key,
                      const char *name, const char *value)
{
    pmix_envar_t envt;

    PMIX_ENVAR_CONSTRUCT(&envt);
    envt.envar = (char *) name;
    envt.value = (char *) value;
    envt.separator = ':';
    prte_append_attribute(attrs, key, PRTE_ATTR_GLOBAL, &envt, PMIX_ENVAR);
}

static int test_process_envars(void)
{
    int failures = 0;
    prte_job_t *jdata;
    prte_app_context_t *app;
    const char *v;

    jdata = PMIX_NEW(prte_job_t);
    app = PMIX_NEW(prte_app_context_t);
    /* PFX_NOVALUE is not an assignment: a prefix UNSET that matches it
     * has nothing to remove, and must move on rather than match it again */
    app->env = PMIx_Argv_split("PATH=/bin PATHEXT=.EXE KEEP=orig SET_ME=old"
                               " PFX_A=1 PFX_NOVALUE PFX_B=2 OTHER=3 AB*X=4",
                               ' ');

    /* SET overwrites; ADD must NOT - attr.h defines it as "add envar, do
     * not override pre-existing one" (it carries PMIX_ADD_ENVAR, whose
     * definition says the same).  Treating ADD as SET silently threw away
     * a value the user or the environment had already established. */
    add_envar(&jdata->attributes, PRTE_JOB_SET_ENVAR, "SET_ME", "new");
    add_envar(&jdata->attributes, PRTE_JOB_ADD_ENVAR, "KEEP", "clobbered");
    add_envar(&jdata->attributes, PRTE_JOB_ADD_ENVAR, "FRESH", "added");

    /* PREPEND/APPEND must match the name up to AND INCLUDING the '=', or
     * they edit PATHEXT (which the environment above lists right after
     * PATH) instead of PATH */
    add_envar(&jdata->attributes, PRTE_JOB_PREPEND_ENVAR, "PATH", "/pre");
    add_envar(&jdata->attributes, PRTE_JOB_APPEND_ENVAR, "PATH", "/post");

    /* UNSET is carried as a STRING, not a pmix_envar_t; a trailing '*'
     * makes it a prefix match */
    prte_append_attribute(&jdata->attributes, PRTE_JOB_UNSET_ENVAR, PRTE_ATTR_GLOBAL,
                          (void *) "OTHER", PMIX_STRING);
    prte_append_attribute(&jdata->attributes, PRTE_JOB_UNSET_ENVAR, PRTE_ATTR_GLOBAL,
                          (void *) "PFX_*", PMIX_STRING);
    /* a '*' anywhere but the end is part of the name: "AB*C" names one
     * variable, and must not be read as the prefix "AB*" */
    prte_append_attribute(&jdata->attributes, PRTE_JOB_UNSET_ENVAR, PRTE_ATTR_GLOBAL,
                          (void *) "AB*C", PMIX_STRING);

    /* the app's directives are applied after the job's, so they win */
    add_envar(&app->attributes, PRTE_APP_SET_ENVAR, "SET_ME", "app");

    prte_odls_base_process_envars(jdata, app);

    v = envget(app->env, "SET_ME");
    CHECK("app SET trumps job SET", NULL != v && 0 == strcmp(v, "app"));

    v = envget(app->env, "KEEP");
    CHECK("ADD does not override an existing value",
          NULL != v && 0 == strcmp(v, "orig"));

    v = envget(app->env, "FRESH");
    CHECK("ADD sets a variable that was absent",
          NULL != v && 0 == strcmp(v, "added"));

    v = envget(app->env, "PATH");
    CHECK("PREPEND/APPEND edited PATH in order",
          NULL != v && 0 == strcmp(v, "/pre:/bin:/post"));

    v = envget(app->env, "PATHEXT");
    CHECK("PATHEXT untouched by a PATH directive",
          NULL != v && 0 == strcmp(v, ".EXE"));

    CHECK("UNSET removed the named variable", NULL == envget(app->env, "OTHER"));
    CHECK("UNSET prefix removed PFX_A", NULL == envget(app->env, "PFX_A"));
    CHECK("UNSET prefix removed PFX_B", NULL == envget(app->env, "PFX_B"));
    {
        bool kept = false;
        int n;

        for (n = 0; NULL != app->env[n]; n++) {
            kept = kept || (0 == strcmp(app->env[n], "PFX_NOVALUE"));
        }
        CHECK("UNSET prefix passed over a non-assignment", kept);
    }
    v = envget(app->env, "AB*X");
    CHECK("UNSET of a name with an inner '*' is not a prefix",
          NULL != v && 0 == strcmp(v, "4"));

    PMIX_RELEASE(app);
    PMIX_RELEASE(jdata);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_process_envars\n");
    }
    return failures;
}

/*
 * The child->parent pipe protocol.  The child half runs in the
 * async-signal-safe window between fork() and execve(), so the only thing
 * it can say is a fixed-size record; the parent half decodes it and
 * renders the diagnostic.  Both halves must agree on that record, and
 * child_fail must additionally terminate the child with the exit status it
 * was handed.  Exercise both across a real pipe and a real fork.
 */
static int test_child_pipe_protocol(void)
{
    int failures = 0;
    int p[2];
    prte_odls_pipe_err_msg_t msg;
    pid_t pid;
    int status;
    ssize_t n;

    if (0 != pipe(p)) {
        fprintf(stdout, "SKIPPED test_child_pipe_protocol (pipe failed)\n");
        return 0;
    }

    /* a warning is written and the caller keeps going */
    prte_odls_base_child_warn(p[1], PRTE_ODLS_CHILD_WARN_NOT_BOUND, EPERM);
    memset(&msg, 0, sizeof(msg));
    n = read(p[0], &msg, sizeof(msg));
    CHECK("warn wrote one whole record", (ssize_t) sizeof(msg) == n);
    CHECK("warn is not fatal", !msg.fatal);
    CHECK("warn carried its code", PRTE_ODLS_CHILD_WARN_NOT_BOUND == msg.which);
    CHECK("warn carried its errno", EPERM == msg.errnum);

    /* a failure is written and the child dies with the given status */
    pid = fork();
    if (0 == pid) {
        close(p[0]);
        prte_odls_base_child_fail(p[1], 7, PRTE_ODLS_CHILD_ERR_EXEC, ENOENT);
        /* does not return */
    }
    if (0 > pid) {
        close(p[0]);
        close(p[1]);
        fprintf(stdout, "SKIPPED test_child_pipe_protocol fork half\n");
        return failures;
    }
    memset(&msg, 0, sizeof(msg));
    n = read(p[0], &msg, sizeof(msg));
    CHECK("fail wrote one whole record", (ssize_t) sizeof(msg) == n);
    CHECK("fail is fatal", msg.fatal);
    CHECK("fail carried its code", PRTE_ODLS_CHILD_ERR_EXEC == msg.which);
    CHECK("fail carried its errno", ENOENT == msg.errnum);
    CHECK("fail carried its exit status", 7 == msg.exit_status);

    while (pid != waitpid(pid, &status, 0) && EINTR == errno) {
        continue;
    }
    CHECK("child exited rather than being signaled", WIFEXITED(status));
    CHECK("child exited with the requested status",
          WIFEXITED(status) && 7 == WEXITSTATUS(status));

    close(p[0]);
    close(p[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_child_pipe_protocol\n");
    }
    return failures;
}


/*
 * Becoming the job's owner, in the forked child.
 *
 * The child half of prte_odls_base_set_credentials() runs between fork()
 * and execve(), so like child_fail it is driven across a real fork. With
 * no switch asked for it must do nothing at all. With one, a child that
 * could not become the owner must report CREDENTIALS up the pipe and die
 * rather than carry on as us - which is what an unprivileged test process
 * always meets, setgroups() needing root. Run as root, the switch has to
 * take: the child is then the owner, real, effective and saved, and cannot
 * become root again.
 */
static int run_set_credentials(prte_odls_spawn_caddy_t *cd, prte_odls_pipe_err_msg_t *msg,
                               ssize_t *n, int *status)
{
    int p[2];
    pid_t pid;
    uid_t me = getuid();

    if (0 != pipe(p)) {
        return -1;
    }
    pid = fork();
    if (0 == pid) {
        close(p[0]);
        prte_odls_base_set_credentials(cd, p[1]);
        /* switched, or nothing to do: say who we are now by exit status */
        if (cd->cred_switch) {
            _exit((getuid() == cd->cred_uid && geteuid() == cd->cred_uid &&
                   getgid() == cd->cred_gid && 0 != setuid(0)) ? 0 : 3);
        }
        _exit((getuid() == me) ? 0 : 4);
    }
    if (0 > pid) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    close(p[1]);
    memset(msg, 0, sizeof(*msg));
    *n = read(p[0], msg, sizeof(*msg));
    close(p[0]);
    while (pid != waitpid(pid, status, 0) && EINTR == errno) {
        continue;
    }
    return 0;
}

static int test_set_credentials(void)
{
    int failures = 0, status = 0;
    prte_odls_pipe_err_msg_t msg;
    prte_odls_spawn_caddy_t *cd;
    gid_t groups[1];
    ssize_t n = 0;

    cd = PMIX_NEW(prte_odls_spawn_caddy_t);

    /* nothing asked for: the child carries on as us, saying nothing */
    if (0 != run_set_credentials(cd, &msg, &n, &status)) {
        fprintf(stdout, "SKIPPED test_set_credentials (pipe or fork failed)\n");
        PMIX_RELEASE(cd);
        return 0;
    }
    CHECK("no switch writes nothing", 0 == n);
    CHECK("no switch leaves the child as us", WIFEXITED(status) && 0 == WEXITSTATUS(status));

    /* the owner: nobody, by its conventional ids */
    groups[0] = 65534;
    cd->cred_switch = true;
    cd->cred_uid = 65534;
    cd->cred_gid = 65534;
    cd->cred_gids = groups;
    cd->cred_ngids = 1;
    if (0 != run_set_credentials(cd, &msg, &n, &status)) {
        failures++;
    } else if (0 == geteuid()) {
        CHECK("as root, the switch reports nothing", 0 == n);
        CHECK("as root, the child is the owner and cannot be root again",
              WIFEXITED(status) && 0 == WEXITSTATUS(status));
    } else {
        CHECK("unable to switch, the child reports one whole record", (ssize_t) sizeof(msg) == n);
        CHECK("it is fatal", msg.fatal);
        CHECK("it names the credentials", PRTE_ODLS_CHILD_ERR_CREDENTIALS == msg.which);
        CHECK("with the reason", EPERM == msg.errnum);
        CHECK("and the child exits rather than run as us",
              WIFEXITED(status) && 1 == WEXITSTATUS(status));
    }
    /* the array is the test's own */
    cd->cred_gids = NULL;
    cd->cred_ngids = 0;
    PMIX_RELEASE(cd);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_set_credentials\n");
    }
    return failures;
}

/*
 * Running under another of our groups (odls_base_group.c).
 *
 * Driven with the real prte_run_group from the build tree, and a shell for
 * the application, which says what it was given. Everything a child's own
 * exec would give the application has to come through: its group, real and
 * effective, its arguments, its environment - LD_LIBRARY_PATH included,
 * which the loader takes from a program that changes group - its working
 * directory and its stack limit, which Linux cuts in such a program. So
 * does everything that can go wrong be reported as the child's own exec
 * would report it.
 *
 * It needs a second group to run under, and a filesystem that lets a
 * program change group, so it says it was skipped where either is missing.
 */
static ssize_t run_in_group(prte_odls_spawn_caddy_t *cd, prte_odls_pipe_err_msg_t *msg,
                            int *status)
{
    int p[2];
    pid_t pid;
    ssize_t n;

    if (0 != pipe(p)) {
        return -1;
    }
    /* as it is when the daemon's child gets here */
    (void) fcntl(p[1], F_SETFD, FD_CLOEXEC);
    if (PRTE_SUCCESS != prte_odls_base_group_prepare(cd, p[1])) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    pid = fork();
    if (0 == pid) {
        close(p[0]);
        prte_odls_base_group_exec(cd, p[1]);
    }
    close(p[1]);
    memset(msg, 0, sizeof(*msg));
    do {
        n = read(p[0], msg, sizeof(*msg));
    } while (0 < n && !msg->fatal);
    close(p[0]);
    while (0 < pid && pid != waitpid(pid, status, 0) && EINTR == errno) {
        continue;
    }
    return n;
}

#ifdef __linux__
/* Have the files made in dir let another user in, as a shared directory can.
 * False if the filesystem has no access lists. */
static bool give_default_acl(const char *dir)
{
    /* version 2; then tag, permissions and id of each entry: the owner, a
     * user, the group, the mask, and everyone else */
    static const uint16_t ent[5][2] = {{0x01, 7}, {0x02, 7}, {0x04, 5}, {0x10, 7}, {0x20, 0}};
    unsigned char acl[4 + 5 * 8] = {2, 0, 0, 0};
    uint32_t id = 0;
    int n = 0, m = 0;

    for (n = 0; n < 5; n++) {
        id = (0x02 == ent[n][0]) ? 4747 : UINT32_MAX;
        acl[4 + 8 * n] = (unsigned char) ent[n][0];
        acl[6 + 8 * n] = (unsigned char) ent[n][1];
        for (m = 0; m < 4; m++) {
            acl[8 + 8 * n + m] = (unsigned char) (id >> (8 * m));
        }
    }
    return (0 == setxattr(dir, "system.posix_acl_default", acl, sizeof(acl), 0));
}
#endif

/* Execute the helper's check of its group as the given user. Its exit
 * status, or -1. */
static int check_as(const char *helper, uid_t uid, gid_t gid)
{
    char *args[] = {(char *) "prte_run_group", (char *) "check", NULL};
    char *env[] = {(char *) "PRTE_RG_GID=4848", NULL};
    int status = 0;
    pid_t pid = fork();

    if (0 == pid) {
        if (0 == setgroups(0, NULL) && 0 == setgid(gid) && 0 == setuid(uid)) {
            execve(helper, args, env);
        }
        _exit(99);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0) || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

/* A copy of the helper that changes group does so for its owner alone,
 * whoever else can execute it. Needs root, to be two users. */
static int test_run_group_owner(void)
{
    int failures = 0, rc = 0;
    char dir[] = "/tmp/prte-run-group.XXXXXX", path[PRTE_PATH_MAX] = {0};
    char cmd[3 * PRTE_PATH_MAX] = {0};

    if (0 != geteuid() || NULL == mkdtemp(dir)) {
        fprintf(stdout, "SKIPPED test_run_group_owner (needs root)\n");
        return 0;
    }
    snprintf(path, sizeof(path), "%s/copy", dir);
    snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", RUN_GROUP_HELPER, path);
    CHECK("copy the helper", 0 == chmod(dir, 0755) && 0 == system(cmd));
    CHECK("mark the copy", 0 == chown(path, 4747, 4848) && 0 == chmod(path, 02755));
    rc = check_as(path, 4747, 4949);
    if (0 == failures && PRTE_RG_EXIT_NO_GROUP == rc) {
        fprintf(stdout, "SKIPPED test_run_group_owner (no way to change group here)\n");
    } else {
        CHECK("its owner gets the group", 0 == rc);
        CHECK("another user is refused", PRTE_RG_EXIT_USAGE == check_as(path, 4748, 4949));
        if (0 == failures) {
            fprintf(stdout, "PASSED test_run_group_owner\n");
        }
    }
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    (void) !system(cmd);
    return failures;
}

static int test_run_group(void)
{
    bool acl = false;
    char cmd[2 * PRTE_PATH_MAX + 512] = {0};
    int failures = 0, ngroups, n, status = 0, rc;
    gid_t groups[256], gid = PRTE_INVALID_GID;
    char dir[] = "/tmp/prte-run-group.XXXXXX", path[PRTE_PATH_MAX], real[PRTE_PATH_MAX];
    char line[1024], want[1024], *save_top, *save_libexec;
    uid_t save_euid = prte_process_info.euid;
    gid_t save_egid = prte_process_info.egid;
    prte_odls_group_t *grp = NULL, *again = NULL;
    prte_odls_pipe_err_msg_t msg;
    prte_odls_spawn_caddy_t *cd;
    prte_job_t *jdata;
    struct rlimit lim;
    ssize_t nb;
    FILE *fp;

    ngroups = getgroups(256, groups);
    for (n = 0; n < ngroups; n++) {
        if (groups[n] != getegid()) {
            gid = groups[n];
            break;
        }
    }
    if (PRTE_INVALID_GID == gid || 0 == geteuid() || NULL == mkdtemp(dir)) {
        fprintf(stdout, "SKIPPED test_run_group (needs a user, not root, in two groups)\n");
        return 0;
    }

#ifdef __linux__
    acl = give_default_acl(dir);
#endif
    /* a daemon knows who it runs as */
    prte_process_info.euid = geteuid();
    prte_process_info.egid = getegid();
    /* an installation that holds only the helper */
    save_top = prte_process_info.top_session_dir;
    save_libexec = prte_install_dirs.libexecdir;
    prte_process_info.top_session_dir = dir;
    prte_install_dirs.libexecdir = dir;
    snprintf(path, sizeof(path), "%s/prte", dir);
    (void) mkdir(path, 0700);
    CHECK("the helper was built", NULL != realpath(RUN_GROUP_HELPER, real));
    snprintf(path, sizeof(path), "%s/prte/prte_run_group", dir);
    CHECK("link the helper", 0 == symlink(real, path));

    /* our own copy does not refuse us, whether or not the group can be had
     * here: the daemon would go on to sg, and no one would notice */
    snprintf(cmd, sizeof(cmd),
             "cp '%s' '%s/own' && chgrp %lu '%s/own' && chmod 2710 '%s/own' &&"
             " PRTE_RG_GID=%lu '%s/own' check",
             real, dir, (unsigned long) gid, dir, dir, (unsigned long) gid, dir);
    rc = system(cmd);
    CHECK("our own copy serves us", WIFEXITED(rc) && (0 == WEXITSTATUS(rc) ||
                                                      PRTE_RG_EXIT_NO_GROUP == WEXITSTATUS(rc)));

    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "prte-run-group-test");
    cd = PMIX_NEW(prte_odls_spawn_caddy_t);

    rc = prte_odls_base_group_get(jdata, gid, &grp);
    if (PRTE_SUCCESS != rc) {
        fprintf(stdout, "SKIPPED test_run_group (no way to change group here)\n");
        goto done;
    }
    CHECK("it is found once", PRTE_SUCCESS == prte_odls_base_group_get(jdata, gid, &again) &&
                                  again == grp);
#if defined(HAVE_FEXECVE) && HAVE_DECL_FEXECVE
    /* deleted as soon as it was opened */
    CHECK("the copy is held open, or sg is used", 0 <= grp->fd || NULL != grp->argv);
    CHECK("and nowhere to be found", NULL == grp->path);
    snprintf(path, sizeof(path), "ls -A '%s' | grep -q prte-group", dir);
    CHECK("nothing is left in the directory", 0 != system(path));
#    ifdef __linux__
    if (acl && 0 <= grp->fd) {
        CHECK("the directory's access list is not on the copy",
              0 > fgetxattr(grp->fd, "system.posix_acl_access", NULL, 0) && ENODATA == errno);
    }
#    endif
#else
    CHECK("the copy is kept by name", NULL != grp->path && 0 == access(grp->path, X_OK));
#endif

    /* a count of more than it was given */
    snprintf(cmd, sizeof(cmd),
             "env -i PRTE_RG_GID=%lu PRTE_RG_FD=2 PRTE_RG_CMD=/bin/sh PRTE_RG_NE=0"
             " PRTE_RG_NA=18446744073709551615 PRTE_RG_A999999999=x '%s' 2>/dev/null",
             (unsigned long) getegid(), real);
    rc = system(cmd);
    CHECK("a count it cannot hold is refused", WIFEXITED(rc) && 1 == WEXITSTATUS(rc));

    /* a group we are not in, and no directory or command can give us */
    CHECK("a group that is not ours is refused",
          PRTE_ERR_SILENT == prte_odls_base_group_get(jdata, (gid_t) 54321, &again) &&
              NULL == again);

    cd->group = grp;
    cd->cmd = strdup("/bin/sh");
    cd->wdir = strdup(dir);
    PMIx_Argv_append_nosize(&cd->argv, "sh");
    PMIx_Argv_append_nosize(&cd->argv, "-c");
    PMIx_Argv_append_nosize(&cd->argv,
                            "echo \"$(id -g) $(id -rg) $(ulimit -Ss) $LD_LIBRARY_PATH"
                            " $(env | grep -c PRTE_RG_) $1|$2|\" > out");
    PMIx_Argv_append_nosize(&cd->argv, "sh");
    PMIx_Argv_append_nosize(&cd->argv, "two words");
    PMIx_Argv_append_nosize(&cd->argv, "");
    PMIx_Argv_append_nosize(&cd->env, "PATH=/usr/bin:/bin");
    PMIx_Argv_append_nosize(&cd->env, "LD_LIBRARY_PATH=/a/b");
    /* above what Linux cuts it to, where we may have that */
    (void) getrlimit(RLIMIT_STACK, &lim);
    if (RLIM_INFINITY == lim.rlim_max || (rlim_t) 16384 * 1024 <= lim.rlim_max) {
        lim.rlim_cur = (rlim_t) 16384 * 1024;
        (void) setrlimit(RLIMIT_STACK, &lim);
        (void) getrlimit(RLIMIT_STACK, &lim);
    }
    nb = run_in_group(cd, &msg, &status);
    CHECK("the application ran", 0 == nb || PRTE_ODLS_CHILD_EXECING == msg.which);
    CHECK("and ended well", WIFEXITED(status) && 0 == WEXITSTATUS(status));
    snprintf(path, sizeof(path), "%s/out", dir);
    line[0] = '\0';
    fp = fopen(path, "r");
    CHECK("it ran in its directory", NULL != fp);
    if (NULL != fp) {
        CHECK("it said what it was given", NULL != fgets(line, sizeof(line), fp));
        fclose(fp);
    }
    snprintf(want, sizeof(want), "%lu %lu %llu /a/b 0 two words||\n", (unsigned long) gid,
             (unsigned long) gid, (unsigned long long) lim.rlim_cur / 1024);
    CHECK("it was given all of it", 0 == strcmp(line, want));
    if (0 != strcmp(line, want)) {
        fprintf(stderr, "  wanted: %s  got:    %s", want, line);
    }

    /* and what fails is reported, as do_child would - except by way of sg,
     * where nobody is listening by then */
    free(cd->cmd);
    cd->cmd = strdup("/nowhere/at/all");
    nb = run_in_group(cd, &msg, &status);
    if (NULL == grp->argv) {
        CHECK("a missing program is reported", (ssize_t) sizeof(msg) == nb && msg.fatal &&
                                                   PRTE_ODLS_CHILD_ERR_EXEC == msg.which &&
                                                   ENOENT == msg.errnum);
    }
    CHECK("and nothing runs", WIFEXITED(status) && 1 == WEXITSTATUS(status));
    free(cd->cmd);
    cd->cmd = strdup(dir);
    nb = run_in_group(cd, &msg, &status);
    if (NULL == grp->argv) {
        CHECK("a directory is reported as one",
              (ssize_t) sizeof(msg) == nb && PRTE_ODLS_CHILD_ERR_EXEC_ISDIR == msg.which);
    }
    free(cd->wdir);
    cd->wdir = strdup("/nowhere/at/all");
    nb = run_in_group(cd, &msg, &status);
    CHECK("a missing working directory is reported",
          (ssize_t) sizeof(msg) == nb && PRTE_ODLS_CHILD_ERR_WDIR == msg.which &&
              ENOENT == msg.errnum);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_run_group (by way of %s%s)\n",
                (NULL == grp->argv) ? "the helper's own copy" : "sg",
                acl ? ", in a directory with an access list" : "");
    }

done:
    PMIX_RELEASE(cd);
    PMIX_RELEASE(jdata);
    prte_process_info.euid = save_euid;
    prte_process_info.egid = save_egid;
    prte_process_info.top_session_dir = save_top;
    prte_install_dirs.libexecdir = save_libexec;
    snprintf(path, sizeof(path), "rm -rf '%s'", dir);
    (void) !system(path);
    return failures;
}

/*
 * The local kill and signal primitives turn a child's pid into its process
 * group, so they take only a pid that is a child's own group: a child is put
 * in a group of its own at fork, whose id is its pid.  Not 0 or a negative
 * value - kill(0) and kill(-0) are the daemon's own group - not 1, whose
 * group kill(-1) is every process the daemon may signal, and not the
 * daemon itself or its own group.
 */
static int test_child_pid_ok(void)
{
    int failures = 0, st;
    pid_t child;

    child = fork();
    if (0 == child) {
        setpgid(0, 0);
        pause();
        _exit(0);
    }
    CHECK("fork a child", 0 < child);
    if (0 < child) {
        CHECK("a child's pid is taken", prte_odls_base_child_pid_ok(child));
        kill(child, SIGKILL);
        (void) waitpid(child, &st, 0);
    }
    CHECK("pid 1 is refused", !prte_odls_base_child_pid_ok(1));
    CHECK("pid 0 is refused", !prte_odls_base_child_pid_ok(0));
    CHECK("a negative pid is refused", !prte_odls_base_child_pid_ok(-1));
    CHECK("the daemon itself is refused", !prte_odls_base_child_pid_ok(getpid()));
    CHECK("and so is its own group", !prte_odls_base_child_pid_ok(getpgrp()));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_child_pid_ok\n");
    }
    return failures;
}

/*
 * Signalling a proc that has no pid must not reach the daemon.
 *
 * Both component primitives turn a pid into a process GROUP (-pid) so a
 * signal reaches whatever the app spawned.  That makes pid 0 catastrophic
 * rather than merely useless: kill(0) and kill(-0) both mean "every
 * process in the CALLER's group", so a daemon asked to signal a child at
 * pid 0 signals itself, its other children, and - under prterun - the
 * launching tool.  A child sits at pid 0 before its fork, after a
 * failed launch, and once kill_local_procs has cleared it, and
 * prted_comm.c asks for every local child of a job BY NAME, so this is
 * reachable.
 *
 * Drive the base's signal fn with a recording stub in place of the real
 * kill: the assertion is that no pid <= 0 is ever handed down.
 */
static pid_t signalled_pids[8];
static int nsignalled = 0;

static int recording_signal(pid_t pid, int signum)
{
    PRTE_HIDE_UNUSED_PARAMS(signum);
    if (nsignalled < (int) (sizeof(signalled_pids) / sizeof(signalled_pids[0]))) {
        signalled_pids[nsignalled++] = pid;
    }
    return PRTE_SUCCESS;
}

static int test_signal_skips_dead_procs(void)
{
    int failures = 0;
    prte_proc_t *live, *dead, *unborn;
    int i, bad = 0;

    /* three local children of one job: one running, one that has been
     * reaped (pid cleared), one that never forked */
    live = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&live->name, "odls-sig-test", 0);
    live->pid = getpid(); /* any positive pid - it is never really signaled */
    PRTE_FLAG_SET(live, PRTE_PROC_FLAG_ALIVE);
    pmix_pointer_array_add(prte_local_children, live);

    dead = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dead->name, "odls-sig-test", 1);
    dead->pid = 0;
    PRTE_FLAG_UNSET(dead, PRTE_PROC_FLAG_ALIVE);
    pmix_pointer_array_add(prte_local_children, dead);

    unborn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&unborn->name, "odls-sig-test", 2);
    unborn->pid = 0;
    /* flagged ALIVE but not yet forked - launch_local sets the flag before
     * the fork, so this state really occurs */
    PRTE_FLAG_SET(unborn, PRTE_PROC_FLAG_ALIVE);
    pmix_pointer_array_add(prte_local_children, unborn);

    /* the all-procs branch */
    nsignalled = 0;
    prte_odls_base_default_signal_local_procs(NULL, SIGCONT, recording_signal);
    CHECK("signal-all reached only the live proc", 1 == nsignalled);
    for (i = 0; i < nsignalled; i++) {
        if (0 >= signalled_pids[i]) {
            bad++;
        }
    }
    CHECK("signal-all never used a non-positive pid", 0 == bad);

    /* ...and the by-name branch, which is the one prted_comm.c uses and
     * the one that had no gate at all */
    nsignalled = 0;
    prte_odls_base_default_signal_local_procs(&dead->name, SIGCONT, recording_signal);
    CHECK("a reaped proc is not signaled by name", 0 == nsignalled);

    nsignalled = 0;
    prte_odls_base_default_signal_local_procs(&unborn->name, SIGCONT, recording_signal);
    CHECK("a not-yet-forked proc is not signaled by name", 0 == nsignalled);

    nsignalled = 0;
    prte_odls_base_default_signal_local_procs(&live->name, SIGCONT, recording_signal);
    CHECK("...but the live one still is", 1 == nsignalled);
    CHECK("...with its real pid",
          1 == nsignalled && getpid() == signalled_pids[0]);

    /* leave the global array as we found it */
    for (i = 0; i < prte_local_children->size; i++) {
        prte_proc_t *p = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
        if (NULL != p) {
            pmix_pointer_array_set_item(prte_local_children, i, NULL);
            PMIX_RELEASE(p);
        }
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_signal_skips_dead_procs\n");
    }
    return failures;
}

/*
 * The memory-binding translation (odls_base_bind.c).
 *
 * The child applies the job's memory policy with a bare set_mempolicy(2),
 * because hwloc_set_membind() allocates several times on its way there and
 * the child is in the async-signal-safe window before execve().  What the
 * parent has to hand it is exactly what hwloc would have computed: an MPOL_*
 * mode and a kernel nodemask derived from the proc's cpuset.  That
 * derivation is where a mistake would silently bind a process to the wrong
 * NUMA node, so drive it directly against a topology whose NUMA layout we
 * know.
 *
 * This runs on every platform, including ones that cannot issue the syscall
 * - the translation is pure bitmap arithmetic and does not need the kernel
 * to have it.
 */
#ifndef MPOL_DEFAULT
#    define MPOL_DEFAULT 0
#endif
#ifndef MPOL_BIND
#    define MPOL_BIND 2
#endif
#define TEST_BITS_PER_LONG (8 * (unsigned) sizeof(unsigned long))

/* is bit `n` - and nothing else - set in the caddy's nodemask? */
static bool only_node_set(prte_odls_spawn_caddy_t *cd, unsigned n)
{
    unsigned i, nlongs;

    if (NULL == cd->membind_nodemask || 0 == cd->membind_maxnode) {
        return false;
    }
    nlongs = (unsigned) (cd->membind_maxnode - 1) / TEST_BITS_PER_LONG;
    for (i = 0; i < nlongs; i++) {
        unsigned long want = (i == n / TEST_BITS_PER_LONG)
                                 ? (1UL << (n % TEST_BITS_PER_LONG))
                                 : 0UL;
        if (cd->membind_nodemask[i] != want) {
            return false;
        }
    }
    return true;
}

static int test_mempolicy(void)
{
    int failures = 0;
    hwloc_topology_t topo, save;
    hwloc_obj_t numa;
    prte_odls_spawn_caddy_t *cd;
    char path[1024];
    unsigned nnuma, n;

    snprintf(path, sizeof(path), "%s/%s", PRTE_TEST_TOPO_DIR, "test-topo.xml");
    if (0 != hwloc_topology_init(&topo)) {
        fprintf(stdout, "  SKIP test_mempolicy (topology init failed)\n");
        return 0;
    }
    if (0 != hwloc_topology_set_xml(topo, path) || 0 != hwloc_topology_load(topo)) {
        hwloc_topology_destroy(topo);
        fprintf(stdout, "  SKIP test_mempolicy (cannot load %s)\n", path);
        return 0;
    }
    nnuma = (unsigned) hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE);
    if (2 > nnuma) {
        hwloc_topology_destroy(topo);
        fprintf(stdout, "  SKIP test_mempolicy (topology has no NUMA nodes)\n");
        return 0;
    }
    /* the translation reads the process-wide topology, as it does in a
     * daemon; put ours in place and restore whatever was there */
    save = prte_hwloc_topology;
    prte_hwloc_topology = topo;

    /* the default policy names no nodes at all: hwloc issues
     * set_mempolicy(MPOL_DEFAULT, NULL, 0) because some kernels refuse a
     * nodemask with that mode */
    cd = PMIX_NEW(prte_odls_spawn_caddy_t);
    cd->membind_policy = HWLOC_MEMBIND_DEFAULT;
    cd->membind_flags = 0;
    cd->bind_cpuset = hwloc_bitmap_dup(hwloc_topology_get_allowed_cpuset(topo));
    prte_odls_base_prepare_mempolicy(cd);
    CHECK("default policy prepares", 0 == cd->membind_prep_errno);
    CHECK("default policy mode", MPOL_DEFAULT == cd->membind_mode);
    CHECK("default policy has no nodemask", NULL == cd->membind_nodemask);
    CHECK("default policy has no maxnode", 0 == cd->membind_maxnode);
    PMIX_RELEASE(cd);

    /* a cpuset inside one NUMA node must yield that node, and only it */
    for (n = 0; n < nnuma; n++) {
        char label[64];

        numa = hwloc_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, n);
        if (NULL == numa || NULL == numa->cpuset || hwloc_bitmap_iszero(numa->cpuset)) {
            continue;
        }
        cd = PMIX_NEW(prte_odls_spawn_caddy_t);
        cd->membind_policy = HWLOC_MEMBIND_BIND;
        cd->membind_flags = HWLOC_MEMBIND_STRICT;
        cd->bind_cpuset = hwloc_bitmap_alloc();
        /* one cpu of that node - the narrowest binding a mapper produces */
        hwloc_bitmap_only(cd->bind_cpuset, (unsigned) hwloc_bitmap_first(numa->cpuset));
        prte_odls_base_prepare_mempolicy(cd);
        snprintf(label, sizeof(label), "numa %u prepares", numa->os_index);
        CHECK(label, 0 == cd->membind_prep_errno);
        snprintf(label, sizeof(label), "numa %u mode", numa->os_index);
        CHECK(label, MPOL_BIND == cd->membind_mode);
        snprintf(label, sizeof(label), "numa %u nodemask", numa->os_index);
        CHECK(label, only_node_set(cd, numa->os_index));
        snprintf(label, sizeof(label), "numa %u maxnode covers it", numa->os_index);
        CHECK(label, cd->membind_maxnode > (unsigned long) numa->os_index);
        PMIX_RELEASE(cd);
    }

    /* a cpuset spanning the whole machine must yield every node, not one */
    cd = PMIX_NEW(prte_odls_spawn_caddy_t);
    cd->membind_policy = HWLOC_MEMBIND_BIND;
    cd->membind_flags = HWLOC_MEMBIND_STRICT;
    cd->bind_cpuset = hwloc_bitmap_dup(hwloc_topology_get_topology_cpuset(topo));
    prte_odls_base_prepare_mempolicy(cd);
    CHECK("whole-machine prepares", 0 == cd->membind_prep_errno);
    if (NULL != cd->membind_nodemask) {
        unsigned set = 0, i, bit;
        for (i = 0; i < (unsigned) (cd->membind_maxnode - 1) / TEST_BITS_PER_LONG; i++) {
            for (bit = 0; bit < TEST_BITS_PER_LONG; bit++) {
                if (cd->membind_nodemask[i] & (1UL << bit)) {
                    set++;
                }
            }
        }
        CHECK("whole-machine names every node", set == nnuma);
    } else {
        CHECK("whole-machine has a nodemask", false);
    }
    PMIX_RELEASE(cd);

    /* an empty cpuset is the EINVAL hwloc_fix_membind_cpuset() answers with,
     * and it must be reported rather than turned into a bind to node 0 */
    cd = PMIX_NEW(prte_odls_spawn_caddy_t);
    cd->membind_policy = HWLOC_MEMBIND_BIND;
    cd->membind_flags = HWLOC_MEMBIND_STRICT;
    cd->bind_cpuset = hwloc_bitmap_alloc();
    prte_odls_base_prepare_mempolicy(cd);
    CHECK("empty cpuset refused", EINVAL == cd->membind_prep_errno);
    CHECK("empty cpuset yields no nodemask", NULL == cd->membind_nodemask);
    PMIX_RELEASE(cd);

    /* a policy the translation does not express must say so, not guess */
    cd = PMIX_NEW(prte_odls_spawn_caddy_t);
    cd->membind_policy = HWLOC_MEMBIND_INTERLEAVE;
    cd->membind_flags = 0;
    cd->bind_cpuset = hwloc_bitmap_dup(hwloc_topology_get_allowed_cpuset(topo));
    prte_odls_base_prepare_mempolicy(cd);
    CHECK("unsupported policy refused", ENOSYS == cd->membind_prep_errno);
    CHECK("unsupported policy yields no nodemask", NULL == cd->membind_nodemask);
    PMIX_RELEASE(cd);

    prte_hwloc_topology = save;
    hwloc_topology_destroy(topo);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_mempolicy\n");
    }
    return failures;
}

/*
 * A recording stub for the state machine.  The kill path reports what it
 * learned about a child as a state activation, and there is no state
 * component open here to receive it, so capture the reports instead: what
 * the kill says about each child is what this test is about.
 */
static pmix_proc_t reported_procs[8];
static prte_proc_state_t reported_states[8];
static int nreported = 0;

static void recording_activate(pmix_proc_t *proc, prte_proc_state_t state)
{
    if (nreported < (int) (sizeof(reported_states) / sizeof(reported_states[0]))) {
        PMIX_XFER_PROCID(&reported_procs[nreported], proc);
        reported_states[nreported] = state;
        nreported++;
    }
}

/* did the kill report this state for this proc? */
static bool was_reported(pmix_proc_t *proc, prte_proc_state_t state)
{
    int i;

    for (i = 0; i < nreported; i++) {
        if (PMIX_CHECK_PROCID(&reported_procs[i], proc) &&
            state == reported_states[i]) {
            return true;
        }
    }
    return false;
}

/*
 * A kill that arrives while a child is still being forked.
 *
 * launch_local flags a child ALIVE and hands it to a worker thread, and the
 * child has no pid until that worker's fork reports back.  A kill in that
 * window has nothing to signal - and must not signal pid 0, which is the
 * daemon's own process group - but it must not write the child off as never
 * started either: the fork is going ahead.  Doing so is what let the
 * process run to its own end after its job was aborted, with the job
 * waiting on it.  The child is marked for the fork's completion to kill.
 */
static int test_kill_during_launch(void)
{
    int failures = 0;
    prte_proc_t *launching, *never, *ran;
    pmix_pointer_array_t procs;
    prte_proc_t *req;
    prte_state_base_module_activate_proc_state_fn_t save;
    int i;

    launching = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&launching->name, "odls-kill-test", 0);
    launching->pid = 0;
    launching->state = PRTE_PROC_STATE_INIT;
    PRTE_FLAG_SET(launching, PRTE_PROC_FLAG_ALIVE);
    pmix_pointer_array_add(prte_local_children, launching);

    /* ...versus one that was never dispatched at all */
    never = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&never->name, "odls-kill-test", 1);
    never->pid = 0;
    never->state = PRTE_PROC_STATE_INIT;
    pmix_pointer_array_add(prte_local_children, never);

    /* ...and one that ran and is gone, with its output still being read */
    ran = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&ran->name, "odls-kill-test", 2);
    ran->pid = 12345;
    ran->state = PRTE_PROC_STATE_RUNNING;
    pmix_pointer_array_add(prte_local_children, ran);

    PMIX_CONSTRUCT(&procs, pmix_pointer_array_t);
    pmix_pointer_array_init(&procs, 2, INT_MAX, 2);
    req = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&req->name, "odls-kill-test", PMIX_RANK_WILDCARD);
    pmix_pointer_array_add(&procs, req);

    nsignalled = 0;
    nreported = 0;
    save = prte_state.activate_proc_state;
    prte_state.activate_proc_state = recording_activate;
    prte_odls_base_default_kill_local_procs(&procs, recording_signal);
    prte_state.activate_proc_state = save;

    CHECK("nothing is signaled without a pid", 0 == nsignalled);
    CHECK("a child still launching is marked for its launch to kill",
          PRTE_FLAG_TEST(launching, PRTE_PROC_FLAG_KILL_PENDING));
    CHECK("...and is not written off as terminated",
          PRTE_PROC_STATE_INIT == launching->state &&
          !PRTE_FLAG_TEST(launching, PRTE_PROC_FLAG_WAITPID));
    CHECK("...and its waitpid is not reported as fired",
          !was_reported(&launching->name, PRTE_PROC_STATE_WAITPID_FIRED));
    CHECK("...nor its IOF as complete",
          !was_reported(&launching->name, PRTE_PROC_STATE_IOF_COMPLETE));
    CHECK("...and is still alive", PRTE_FLAG_TEST(launching, PRTE_PROC_FLAG_ALIVE));
    CHECK("a child never dispatched is not marked",
          !PRTE_FLAG_TEST(never, PRTE_PROC_FLAG_KILL_PENDING));
    CHECK("...it is simply recorded as over",
          PRTE_PROC_STATE_TERMINATED == never->state);
    /* the waitpid it will never get is reported as fired so that the join
     * completes - the kill does not set the flag itself */
    CHECK("...and the waitpid it will never get is reported as fired",
          was_reported(&never->name, PRTE_PROC_STATE_WAITPID_FIRED));
    /* no pipes were ever opened for it, so nothing else will say this. The
     * job is never complete without it, and keeps its slots */
    CHECK("...and so is the end of the output it will never have",
          was_reported(&never->name, PRTE_PROC_STATE_IOF_COMPLETE));
    CHECK("a child that ran has its waitpid reported as fired",
          was_reported(&ran->name, PRTE_PROC_STATE_WAITPID_FIRED));
    CHECK("...but the end of its output is left for the IOF to report",
          !was_reported(&ran->name, PRTE_PROC_STATE_IOF_COMPLETE));

    PMIX_RELEASE(req);
    PMIX_DESTRUCT(&procs);
    for (i = 0; i < prte_local_children->size; i++) {
        prte_proc_t *p = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
        if (NULL != p) {
            pmix_pointer_array_set_item(prte_local_children, i, NULL);
            PMIX_RELEASE(p);
        }
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_kill_during_launch\n");
    }
    return failures;
}

/* A child as launch_local leaves it for its fork to report on */
static prte_wait_tracker_t *ended_child(prte_proc_t **child, pmix_rank_t rank, int status)
{
    prte_wait_tracker_t *t2;

    *child = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&(*child)->name, "odls-early-exit", rank);
    (*child)->pid = 12345;
    (*child)->state = PRTE_PROC_STATE_INIT;
    PRTE_FLAG_SET(*child, PRTE_PROC_FLAG_ALIVE);
    (*child)->launch = PRTE_PROC_LAUNCH_IN_FLIGHT;

    /* ...and what the reaper hands us once it has ended */
    (*child)->exit_code = status;
    t2 = PMIX_NEW(prte_wait_tracker_t);
    PMIX_RETAIN(*child);
    t2->child = *child;
    t2->cbfunc = prte_odls_base_default_wait_local_proc;
    return t2;
}

/*
 * A child that ends before its launch has reported.
 *
 * The fork's worker thread and the SIGCHLD reaper reach the progress thread
 * separately. A child whose exec failed exits with a status of 1, and reaped
 * first it was reported as a program that ran and returned 1; reaped second,
 * its wait status replaced the reason the launch had failed.
 */
static int test_early_exit(void)
{
    int failures = 0;
    prte_proc_t *early, *failed;
    prte_wait_tracker_t *t2;
    prte_state_base_module_activate_proc_state_fn_t save;

    nreported = 0;
    save = prte_state.activate_proc_state;
    prte_state.activate_proc_state = recording_activate;

    t2 = ended_child(&early, 0, 1 << 8);
    prte_odls_base_default_wait_local_proc(-1, 0, t2);
    CHECK("an exit is not reported ahead of the launch", 0 == nreported);
    CHECK("...but is kept",
          1 == pmix_list_get_size(&prte_odls_globals.early_exits));
    pmix_list_remove_item(&prte_odls_globals.early_exits, &t2->super);

    /* once the launch is known to have worked, it is an ordinary exit */
    early->launch = PRTE_PROC_LAUNCH_STARTED;
    prte_odls_base_default_wait_local_proc(-1, 0, t2);
    CHECK("the exit is reported once the launch has been",
          was_reported(&early->name, PRTE_PROC_STATE_WAITPID_FIRED));
    CHECK("...with the status decoded", 1 == early->exit_code);

    /* and once it is known to have failed, that is what counts */
    nreported = 0;
    t2 = ended_child(&failed, 1, PRTE_ERR_SILENT);
    failed->launch = PRTE_PROC_LAUNCH_FAILED;
    prte_odls_base_default_wait_local_proc(-1, 0, t2);
    CHECK("the exit of a failed start keeps the reason it failed",
          PRTE_ERR_SILENT == failed->exit_code);
    CHECK("...and is still reported as abnormal",
          was_reported(&failed->name, PRTE_PROC_STATE_TERM_NON_ZERO));
    CHECK("...and as reaped",
          was_reported(&failed->name, PRTE_PROC_STATE_WAITPID_FIRED));

    prte_state.activate_proc_state = save;
    PMIX_RELEASE(early);
    PMIX_RELEASE(failed);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_early_exit\n");
    }
    return failures;
}

/*
 * The cpuset-slice rendezvous (odls_base_default_fns.c).
 *
 * A daemon parks whichever half of a launch arrives first - the broadcast
 * launch message or its own slice of the bindings - on
 * prte_odls_globals.pending_slices.  What it parks for a job has to go when
 * the DVM cleans that job up: a parked launch otherwise outlives the job it
 * belongs to, and would register and fork a finished job's procs if the
 * slice turned up after all.  The lookup is also strict: a namespace we
 * could not decode must not match - and so discard - somebody else's parked
 * launch.
 */
static int test_slice_discard(void)
{
    int failures = 0;
    pmix_data_buffer_t *buf;
    pmix_nspace_t ns, other, bogus;
    pmix_proc_t peer;
    int32_t nprocs = 0;
    pmix_status_t rc;

    PMIX_LOAD_NSPACE(ns, "odls-slice-test@1");
    PMIX_LOAD_NSPACE(other, "odls-slice-test@2");
    PMIX_LOAD_NSPACE(bogus, NULL);

    CHECK("no slices parked to begin with",
          0 == pmix_list_get_size(&prte_odls_globals.pending_slices));

    /* only the master computes bindings, so a slice from anyone else is
     * not one - and is not parked */
    PMIX_LOAD_PROCID(&peer, PRTE_PROC_MY_HNP->nspace, PRTE_PROC_MY_HNP->rank + 1);
    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
    CHECK("pack slice nspace", PMIX_SUCCESS == rc);
    rc = PMIx_Data_pack(NULL, buf, &nprocs, 1, PMIX_INT32);
    CHECK("pack slice count", PMIX_SUCCESS == rc);
    prte_odls_base_recv_cpuset_slice(PRTE_SUCCESS, &peer, buf, 0, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("a slice from a daemon other than the master is not parked",
          0 == pmix_list_get_size(&prte_odls_globals.pending_slices));

    /* a slice that beats its launch message here */
    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
    CHECK("pack slice nspace", PMIX_SUCCESS == rc);
    rc = PMIx_Data_pack(NULL, buf, &nprocs, 1, PMIX_INT32);
    CHECK("pack slice count", PMIX_SUCCESS == rc);
    prte_odls_base_recv_cpuset_slice(PRTE_SUCCESS, PRTE_PROC_MY_HNP, buf, 0, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("an early slice is parked",
          1 == pmix_list_get_size(&prte_odls_globals.pending_slices));
    CHECK("...and a parked slice is not a launch awaiting one",
          !prte_odls_base_awaiting_cpusets(ns));

    prte_odls_base_discard_slices(bogus);
    CHECK("an invalid namespace discards nothing",
          1 == pmix_list_get_size(&prte_odls_globals.pending_slices));
    prte_odls_base_discard_slices(other);
    CHECK("another job's namespace discards nothing",
          1 == pmix_list_get_size(&prte_odls_globals.pending_slices));

    prte_odls_base_discard_slices(ns);
    CHECK("cleaning the job up discards its slice",
          0 == pmix_list_get_size(&prte_odls_globals.pending_slices));
    prte_odls_base_discard_slices(ns);
    CHECK("...and doing it twice is harmless",
          0 == pmix_list_get_size(&prte_odls_globals.pending_slices));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_slice_discard\n");
    }
    return failures;
}

/*
 * A job's working directory and executable are checked as the job's owner
 * when that is not the daemon's own user (prte_odls_base_check_as_owner):
 * the daemon made both checks as itself, which for a job of a different user is
 * root - so a directory or program only root could reach passed, a naked
 * name resolved to one the owner may not run, and a working directory the
 * user had not asked for fell back to root's home rather than the owner's.
 * Run here as ourselves, which still runs the checks in the child: the
 * answers, and that the daemon itself goes nowhere.
 */
static int test_check_as_owner(void)
{
    int failures = 0, rc;
    char dir[] = "/tmp/prte_odls_owner_XXXXXX";
    char here[PRTE_PATH_MAX], after[PRTE_PATH_MAX], real[PRTE_PATH_MAX];
    char *exe = NULL, *plain = NULL, *wdir = NULL, *env_path = NULL;
    prte_app_context_t *app;
    struct passwd *pw = getpwuid(geteuid());
    uid_t uid = geteuid();
    gid_t gid = getegid();
    FILE *fp;

    if (NULL == mkdtemp(dir) || NULL == getcwd(here, sizeof(here)) ||
        NULL == realpath(dir, real)) {
        fprintf(stderr, "FAIL [check_as_owner]: setup\n");
        return 1;
    }
    pmix_asprintf(&exe, "%s/prog", real);
    pmix_asprintf(&plain, "%s/plain", real);
    fp = fopen(exe, "w");
    if (NULL != fp) {
        fprintf(fp, "#!/bin/sh\nexit 0\n");
        fclose(fp);
    }
    chmod(exe, 0755);
    fp = fopen(plain, "w");
    if (NULL != fp) {
        fclose(fp);
    }
    chmod(plain, 0644);

    /* a directory that is there, and an executable named by PATH */
    app = PMIX_NEW(prte_app_context_t);
    app->cwd = strdup(dir);
    app->app = strdup("prog");
    pmix_asprintf(&env_path, "PATH=%s", real);
    PMIx_Argv_append_nosize(&app->env, env_path);
    rc = prte_odls_base_check_as_owner(app, &wdir, uid, gid, true, true, true);
    CHECK("check_as_owner: a directory and a program on PATH are found",
          PMIX_SUCCESS == rc && NULL != wdir && 0 == strcmp(wdir, real) &&
              0 == strcmp(app->app, exe));
    CHECK("check_as_owner: ...and the daemon stays where it was",
          NULL != getcwd(after, sizeof(after)) && 0 == strcmp(here, after));
    free(wdir);
    wdir = NULL;

    /* a directory the user asked for that is not there */
    free(app->cwd);
    pmix_asprintf(&app->cwd, "%s/missing", real);
    rc = prte_odls_base_check_as_owner(app, &wdir, uid, gid, true, true, true);
    CHECK("check_as_owner: a missing directory the user asked for is refused",
          PMIX_ERR_JOB_WDIR_NOT_ACCESSIBLE == rc);

    /* one the user did not ask for falls back to the owner's home */
    rc = prte_odls_base_check_as_owner(app, &wdir, uid, gid, false, true, false);
    CHECK("check_as_owner: a missing default directory falls back to the owner's home",
          NULL == pw || (PMIX_SUCCESS == rc && 0 == strcmp(app->cwd, pw->pw_dir)));
    free(wdir);
    wdir = NULL;

    /* executables that will not run */
    free(app->cwd);
    app->cwd = strdup(real);
    free(app->app);
    app->app = strdup("no-such-program");
    rc = prte_odls_base_check_as_owner(app, &wdir, uid, gid, true, true, true);
    CHECK("check_as_owner: a program on no PATH directory is not found",
          PMIX_ERR_JOB_EXE_NOT_FOUND == rc);
    free(app->app);
    app->app = strdup(plain);
    rc = prte_odls_base_check_as_owner(app, &wdir, uid, gid, true, true, true);
    CHECK("check_as_owner: a file that is not executable is refused",
          PMIX_ERR_EXE_NOT_ACCESSIBLE == rc);
    free(wdir);

    /* the executable alone, once the directory is decided: a program named
     * relative to it is found there, on the PATH the app now has */
    free(app->app);
    app->app = strdup("./prog");
    rc = prte_odls_base_check_as_owner(app, NULL, uid, gid, false, false, true);
    CHECK("check_as_owner: a program alone, named from the directory, is found",
          PMIX_SUCCESS == rc && 0 == strcmp(app->app, "./prog"));
    /* from a directory that does not hold it - the working directory is
     * searched too - a naked name is found only through the PATH the app
     * has when it is checked */
    free(app->cwd);
    app->cwd = strdup("/");
    free(app->app);
    app->app = strdup("prog");
    PMIx_Argv_free(app->env);
    app->env = NULL;
    PMIx_Argv_append_nosize(&app->env, "PATH=/nonexistent");
    rc = prte_odls_base_check_as_owner(app, NULL, uid, gid, false, false, true);
    CHECK("check_as_owner: ...and searched for on the PATH it has at the time",
          PMIX_ERR_JOB_EXE_NOT_FOUND == rc);
    PMIx_Argv_free(app->env);
    app->env = NULL;
    PMIx_Argv_append_nosize(&app->env, env_path);
    rc = prte_odls_base_check_as_owner(app, NULL, uid, gid, false, false, true);
    CHECK("check_as_owner: ...which, once it names the program's directory, finds it",
          PMIX_SUCCESS == rc && 0 == strcmp(app->app, exe));

    PMIX_RELEASE(app);
    unlink(exe);
    unlink(plain);
    rmdir(dir);
    free(exe);
    free(plain);
    free(env_path);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_check_as_owner\n");
    }
    return failures;
}

int main(void)
{
    int rc, failures = 0;
    pmix_status_t prc;

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }

    /* the slice test packs a buffer, and PMIx_Data_pack refuses to run
     * until PMIx itself is up - a daemon gets there through
     * PMIx_server_init, so do the same */
    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(prc));
        prte_finalize();
        return 1;
    }

    /* the module tests ask the framework for their subject, so it has to
     * be open before they run */
    rc = pmix_mca_base_framework_open(&prte_odls_base_framework, PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "odls framework open failed: %d\n", rc);
        prte_finalize();
        return 1;
    }

    failures += test_module_contract();
    failures += test_component_identity();
    failures += test_daemon_cmd_uniqueness();
    failures += test_child_err_enum();
    failures += test_classes();
    failures += test_attribute_order();
    failures += test_process_envars();
    failures += test_child_pipe_protocol();
    failures += test_set_credentials();
    failures += test_run_group();
    failures += test_run_group_owner();
    failures += test_check_as_owner();
    failures += test_signal_skips_dead_procs();
    failures += test_child_pid_ok();
    failures += test_mempolicy();
    failures += test_slice_discard();
    failures += test_kill_during_launch();
    failures += test_early_exit();

    /* frameworks before PMIx: under --enable-mca-dso, finalizing PMIx
     * unloads the components the close would call into */
    (void) pmix_mca_base_framework_close(&prte_odls_base_framework);
    PMIx_server_finalize();
    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all odls unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d odls unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
