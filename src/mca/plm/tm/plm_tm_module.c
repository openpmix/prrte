/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2007-2012 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2018-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Launch the daemons of a DVM inside a PBS job as tasks of the job, so
 * that PBS charges the job for each of them and for everything they run,
 * and takes them down with it.
 *
 * Only the TM API starts a task of the job, and PRRTE does not call it:
 * some builds of the TM library carry private copies of libraries PMIx is
 * also linked against, and the two cannot share a process. So every TM
 * call is made by a helper, prte_tm_spawn, installed in
 * $(libexecdir)/prte and linked against the TM library and nothing of
 * ours. One helper is started per launch, for all of that launch's
 * daemons:
 *
 *  - its argv is the daemon's argv, and which argument is the vpid. Its
 *    environment is the one the daemons get - ours, with our PMIX_ and
 *    PRTE_ variables taken out (they are on the daemon's command line) and
 *    the prefix's search paths put in;
 *  - its stdin is the DVM key, as PRTE_DVM_KEY - added to the daemons'
 *    environment and to nothing else - followed by "<vpid> <host>" for
 *    each daemon. The helper hands each daemon the key in the environment
 *    tm_spawn() sends to the mom, and the prted reads it from there, as it
 *    does under srun;
 *  - its stdout tells us of each daemon that could not be started or whose
 *    task has ended. One that ends before it reported in failed to start;
 *    one that had reported has died, and its lost connection already tells
 *    errmgr.
 *
 * The daemon is never told to daemonize: it has to remain the task PBS
 * started, or PBS stops accounting for it. There is no tree spawn - the
 * mother superior's mom fans the spawns out itself.
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_SYS_WAIT_H
#    include <sys/wait.h>
#endif

#include "src/event/event-internal.h"
#include "src/mca/pinstalldirs/pinstalldirs_types.h"
#include "src/mca/prteinstalldirs/prteinstalldirs.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/rmaps/rmaps.h"
#include "src/mca/state/state.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"
#include "src/util/prte_child.h"
#include "src/util/prte_dvm_key.h"
#include "src/util/prte_hmac.h"
#include "src/util/prte_show_help.h"

#include "plm_tm.h"
#include "src/mca/plm/base/base.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/plm/plm.h"

static int plm_tm_init(void);
static int plm_tm_launch_job(prte_job_t *jdata);
static int plm_tm_terminate_orteds(void);
static int plm_tm_finalize(void);

prte_plm_base_module_t prte_plm_tm_module = {
    .init = plm_tm_init,
    .set_hnp_name = prte_plm_base_set_hnp_name,
    .spawn = plm_tm_launch_job,
    .remote_spawn = NULL,
    .terminate_job = prte_plm_base_prted_terminate_job,
    .terminate_orteds = plm_tm_terminate_orteds,
    .terminate_procs = prte_plm_base_prted_kill_local_procs,
    .signal_job = prte_plm_base_prted_signal_local_procs,
    .finalize = plm_tm_finalize
};

/* One run of the helper: the daemons it was asked to start, and the
 * helper itself. On `launches` from the start until the helper is reaped. */
typedef struct {
    pmix_list_item_t super;
    /* the helper, run by prte_child */
    prte_child_t *helper;
    /* this launch's daemons, retained, and whether each has been settled -
     * reported as failed, or seen to need no report */
    prte_proc_t **daemons;
    bool *settled;
    int ndaemons;
} tm_launch_t;

static void launch_con(tm_launch_t *l)
{
    l->helper = NULL;
    l->daemons = NULL;
    l->settled = NULL;
    l->ndaemons = 0;
}
static void launch_des(tm_launch_t *l)
{
    int n;

    for (n = 0; n < l->ndaemons; n++) {
        if (NULL != l->daemons[n]) {
            PMIX_RELEASE(l->daemons[n]);
        }
    }
    free(l->daemons);
    free(l->settled);
    if (NULL != l->helper) {
        PMIX_RELEASE(l->helper);
    }
}
static PMIX_CLASS_INSTANCE(tm_launch_t, pmix_list_item_t, launch_con, launch_des);

static pmix_list_t launches;
static bool initialized = false;

static void launch_daemons(int fd, short args, void *cbdata);

static int plm_tm_init(void)
{
    int rc;

    if (PRTE_SUCCESS != (rc = prte_state.add_job_state(PRTE_JOB_STATE_LAUNCH_DAEMONS,
                                                       launch_daemons))) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    if (PRTE_SUCCESS != (rc = prte_plm_base_comm_start())) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    /* the helper starts each daemon on the node we name */
    prte_plm_globals.daemon_nodes_assigned_at_launch = true;
    PMIX_CONSTRUCT(&launches, pmix_list_t);
    initialized = true;
    return PRTE_SUCCESS;
}

static int plm_tm_launch_job(prte_job_t *jdata)
{
    if (PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_RESTART)) {
        PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_MAP);
    } else {
        PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_INIT);
    }
    return PRTE_SUCCESS;
}

/* A daemon of this launch will not report in. Says so once per daemon,
 * and not for one that has reported - its later end is a lost connection,
 * which errmgr hears of already - nor while the DVM is coming down. */
static void daemon_failed(tm_launch_t *l, int n, int status, const char *reason)
{
    prte_proc_t *daemon = l->daemons[n];
    prte_job_t *jdata;

    if (l->settled[n]) {
        return;
    }
    l->settled[n] = true;
    if (prte_prteds_term_ordered || prte_abnormal_term_ordered || NULL != daemon->rml_uri) {
        return;
    }

    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-tm.txt", "daemon-failed", true,
                   prte_process_info.nodename,
                   (NULL == daemon->node || NULL == daemon->node->name) ? "<unknown>"
                                                                         : daemon->node->name,
                   reason);
    jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    PRTE_UPDATE_EXIT_STATUS((0 < status) ? status : PRTE_ERROR_DEFAULT_EXIT_CODE);
    daemon->state = PRTE_PROC_STATE_FAILED_TO_START;
    if (NULL != jdata) {
        jdata->num_terminated++;
    }
    prte_rml_route_lost(daemon->name.rank);
    PRTE_ACTIVATE_PROC_STATE(&daemon->name, PRTE_PROC_STATE_FAILED_TO_START);
}

/* one line of the helper's output: "<vpid> <event> <value>" */
static void helper_line(tm_launch_t *l, const char *line)
{
    unsigned long vpid;
    char event[32], *reason = NULL;
    int value, n;

    if (3 != sscanf(line, "%lu %31s %d", &vpid, event, &value)) {
        pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                            "%s plm:tm: unexpected line from the helper: %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), line);
        return;
    }
    for (n = 0; n < l->ndaemons; n++) {
        if (l->daemons[n]->name.rank == (pmix_rank_t) vpid) {
            break;
        }
    }
    if (n == l->ndaemons) {
        return;
    }
    pmix_output_verbose(5, prte_plm_base_framework.framework_output,
                        "%s plm:tm: daemon %s %s %d", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_VPID_PRINT(l->daemons[n]->name.rank), event, value);

    if (0 == strcmp(event, "exited")) {
        pmix_asprintf(&reason, "its task ended (exit value %d) before it reported to the HNP",
                      value);
    } else if (0 == strcmp(event, "spawn-failed")) {
        pmix_asprintf(&reason, "PBS did not start it (TM error %d)", value);
    } else if (0 == strcmp(event, "no-such-host")) {
        reason = strdup("the host is not a node of the job's PBS_NODEFILE");
    } else {
        return;
    }
    daemon_failed(l, n, value, (NULL == reason) ? event : reason);
    free(reason);
}

/* one line of the helper's output */
static void helper_said(prte_child_t *child, const char *line, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(child);
    helper_line((tm_launch_t *) cbdata, line);
}

/* The helper has ended, and all it wrote has been read: any daemon it said
 * nothing about is lost with it. */
static void helper_exited(prte_child_t *child, void *cbdata)
{
    tm_launch_t *l = (tm_launch_t *) cbdata;
    char *reason = NULL;
    int status, n;

    status = child->status;
    if (WIFEXITED(status)) {
        pmix_asprintf(&reason, "%s exited with status %d without starting it",
                      prte_mca_plm_tm_component.helper, WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        pmix_asprintf(&reason, "%s was killed by signal %d without starting it",
                      prte_mca_plm_tm_component.helper, WTERMSIG(status));
    }
    for (n = 0; n < l->ndaemons; n++) {
        daemon_failed(l, n, PRTE_ERROR_DEFAULT_EXIT_CODE,
                      (NULL == reason) ? "the TM helper ended without starting it" : reason);
    }
    free(reason);

    pmix_list_remove_item(&launches, &l->super);
    PMIX_RELEASE(l);
}

/* Start the helper for `l`, whose daemons are filled in. Its input holds
 * the DVM key; prte_child copies it, and zeroes its copy once written. */
static int start_helper(tm_launch_t *l, char **dargv, int vpid_index, char **env,
                        const char *input, size_t input_len)
{
    prte_child_opts_t opts;
    char **hargv = NULL, *tmp;
    int n, rc;

    PMIx_Argv_append_nosize(&hargv, prte_mca_plm_tm_component.helper);
    pmix_asprintf(&tmp, "%d", vpid_index);
    PMIx_Argv_append_nosize(&hargv, tmp);
    free(tmp);
    for (n = 0; NULL != dargv[n]; n++) {
        PMIx_Argv_append_nosize(&hargv, dargv[n]);
    }

    memset(&opts, 0, sizeof(opts));
    opts.argv = hargv;
    opts.env = env;
    opts.input = input;
    opts.input_len = input_len;
    opts.output = PRTE_CHILD_OUTPUT_LINES;
    /* no line of the helper's is longer */
    opts.max_output = 255;
    opts.stderr_to = PRTE_CHILD_STDERR_INHERIT;
    /* keep a Ctrl-C to us from reaching the helper: it has to report on
     * the daemons while we bring them down - see plm/ssh */
    opts.own_pgrp = true;
    opts.line_fn = helper_said;
    opts.exit_fn = helper_exited;
    opts.cbdata = l;

    rc = prte_child_start(&opts, &l->helper);
    PMIx_Argv_free(hargv);
    if (PRTE_SUCCESS != rc) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-tm.txt", "helper-failed", true,
                       prte_mca_plm_tm_component.helper,
                       (PRTE_ERR_NOT_FOUND == rc) ? "exec" : "fork",
                       (PRTE_ERR_NOT_FOUND == rc) ? strerror(ENOENT) : strerror(errno));
        return PRTE_ERR_SILENT;
    }
    pmix_list_append(&launches, &l->super);
    return PRTE_SUCCESS;
}

/* prepend `dir` to the search path `name` in `env` */
static void prepend_path(char ***env, const char *name, const char *dir)
{
    char *old = NULL, *new = NULL;
    int n;
    size_t len = strlen(name);

    for (n = 0; NULL != *env && NULL != (*env)[n]; n++) {
        if (0 == strncmp((*env)[n], name, len) && '=' == (*env)[n][len]) {
            old = (*env)[n] + len + 1;
            break;
        }
    }
    if (NULL != old && '\0' != *old) {
        pmix_asprintf(&new, "%s:%s", dir, old);
    } else {
        new = strdup(dir);
    }
    if (NULL != new) {
        PMIx_Setenv(name, new, true, env);
        free(new);
    }
}

/* The environment the helper and every daemon run in. Ours, less the
 * PMIX_ and PRTE_ variables, which reach the daemon on its command line
 * and would only confuse a daemon that inherited them - as plm/slurm does
 * for srun. Then what finds the prefix's daemon and libraries. */
static char **daemon_env(const char *prefix_dir, const char *pmix_prefix)
{
    char **env = NULL, *tmp, *base;
    mode_t current_umask;
    int n;

    for (n = 0; NULL != prte_launch_environ && NULL != prte_launch_environ[n]; n++) {
        if (0 == strncmp(prte_launch_environ[n], "PMIX_", 5) ||
            0 == strncmp(prte_launch_environ[n], "PRTE_", 5)) {
            continue;
        }
        PMIx_Argv_append_nosize(&env, prte_launch_environ[n]);
    }
    if (NULL != prefix_dir) {
        base = pmix_basename(prte_install_dirs.bindir);
        pmix_asprintf(&tmp, "%s/%s", prefix_dir, base);
        free(base);
        prepend_path(&env, "PATH", tmp);
        free(tmp);
        base = pmix_basename(prte_install_dirs.libdir);
        pmix_asprintf(&tmp, "%s/%s", prefix_dir, base);
        free(base);
        prepend_path(&env, "LD_LIBRARY_PATH", tmp);
        free(tmp);
        PMIx_Setenv("PRTE_PREFIX", prefix_dir, true, &env);
    }
    if (NULL != pmix_prefix) {
        base = pmix_basename(pmix_pinstall_dirs.libdir);
        pmix_asprintf(&tmp, "%s/%s", pmix_prefix, base);
        free(base);
        prepend_path(&env, "LD_LIBRARY_PATH", tmp);
        free(tmp);
        PMIx_Setenv("PMIX_PREFIX", pmix_prefix, true, &env);
    }

    /* our umask - see the note in prted.c */
    current_umask = umask(0);
    umask(current_umask);
    pmix_asprintf(&tmp, "0%o", current_umask);
    PMIx_Setenv("PRTE_DAEMON_UMASK_VALUE", tmp, true, &env);
    free(tmp);

    return env;
}

/* The helper's input: the key, then each daemon of this launch */
static int helper_input(tm_launch_t *l, prte_job_map_t *map, char **input, size_t *input_len)
{
    char keyhex[PRTE_DVM_KEY_HEXLEN + 1];
    prte_node_t *node;
    const char *host;
    size_t cap, len;
    char *buf;
    int n, k;

    for (n = 0; n < map->nodes->size; n++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, n);
        if (NULL != node && NULL != node->daemon &&
            !PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_DAEMON_LAUNCHED)) {
            l->ndaemons++;
        }
    }
    l->daemons = calloc(l->ndaemons, sizeof(prte_proc_t *));
    l->settled = calloc(l->ndaemons, sizeof(bool));
    if (NULL == l->daemons || NULL == l->settled) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    cap = strlen(PRTE_DVM_KEY_ENVAR) + PRTE_DVM_KEY_HEXLEN + 4;
    k = 0;
    for (n = 0; n < map->nodes->size; n++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, n);
        if (NULL == node || NULL == node->daemon ||
            PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_DAEMON_LAUNCHED)) {
            continue;
        }
        host = (NULL != node->rawname) ? node->rawname : node->name;
        if (NULL == host) {
            return PRTE_ERR_BAD_PARAM;
        }
        cap += strlen(host) + 24;
        PMIX_RETAIN(node->daemon);
        l->daemons[k++] = node->daemon;
    }
    if (NULL == (buf = malloc(cap))) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    prte_dvm_key_to_hex(prte_dvm_key, keyhex);
    len = snprintf(buf, cap, "%s=%s\n\n", PRTE_DVM_KEY_ENVAR, keyhex);
    prte_secure_zero(keyhex, sizeof(keyhex));
    for (k = 0; k < l->ndaemons; k++) {
        node = l->daemons[k]->node;
        host = (NULL != node->rawname) ? node->rawname : node->name;
        len += snprintf(buf + len, cap - len, "%u %s\n", (unsigned) l->daemons[k]->name.rank,
                        host);
    }
    *input = buf;
    *input_len = len;
    return PRTE_SUCCESS;
}

static void launch_daemons(int fd, short args, void *cbdata)
{
    prte_state_caddy_t *state = (prte_state_caddy_t *) cbdata;
    prte_job_t *daemons;
    prte_job_map_t *map;
    tm_launch_t *l = NULL;
    char **dargv = NULL, **env = NULL, *prefix_dir = NULL, *pmix_prefix = NULL;
    char *input = NULL;
    size_t input_len = 0;
    int argc = 0, idx, vpid_index, rc, n;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    PMIX_ACQUIRE_OBJECT(state);

    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    if (NULL == daemons) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        goto cleanup;
    }
    if (PRTE_SUCCESS != (rc = prte_plm_base_setup_virtual_machine(state->jdata))) {
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }

    /* nothing to start: a map display, or every node already has one */
    map = daemons->map;
    if (PRTE_ATTR_IS_TRUE(&daemons->attributes, PRTE_JOB_DO_NOT_LAUNCH) ||
        (NULL != map && 0 == map->num_new_daemons)) {
        state->jdata->state = PRTE_JOB_STATE_DAEMONS_LAUNCHED;
        PRTE_ACTIVATE_JOB_STATE(state->jdata, PRTE_JOB_STATE_DAEMONS_REPORTED);
        PMIX_RELEASE(state);
        return;
    }
    if (NULL == map) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        goto cleanup;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                         "%s plm:tm: launching %d daemons through %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) map->num_new_daemons,
                         prte_mca_plm_tm_component.helper));

    /* the daemon's own argv; it is never told to daemonize */
    idx = prte_plm_base_setup_prted_cmd(&argc, &dargv);
    if (NULL == dargv || NULL == dargv[idx]) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        goto cleanup;
    }
    argc = PMIx_Argv_count(dargv);
    prte_plm_base_prted_append_basic_args(&argc, &dargv, "env", &vpid_index);

    if (!prte_get_attribute(&daemons->attributes, PRTE_JOB_PREFIX, (void **) &prefix_dir,
                            PMIX_STRING)) {
        prefix_dir = NULL;
    }
    if (!prte_get_attribute(&daemons->attributes, PRTE_JOB_PMIX_PREFIX, (void **) &pmix_prefix,
                            PMIX_STRING)) {
        pmix_prefix = NULL;
    }
    env = daemon_env(prefix_dir, pmix_prefix);

    if (0 < pmix_output_get_verbosity(prte_plm_base_framework.framework_output)) {
        char *param = PMIx_Argv_join(dargv, ' ');
        pmix_output(prte_plm_base_framework.framework_output, "%s plm:tm: daemon argv: %s",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (NULL == param) ? "NULL" : param);
        free(param);
    }

    l = PMIX_NEW(tm_launch_t);
    if (PRTE_SUCCESS != (rc = helper_input(l, map, &input, &input_len))) {
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }
    rc = start_helper(l, dargv, vpid_index, env, input, input_len);
    /* it holds the DVM key */
    prte_secure_zero(input, input_len);
    free(input);
    input = NULL;
    if (PRTE_SUCCESS != rc) {
        goto cleanup;
    }
    for (n = 0; n < l->ndaemons; n++) {
        l->daemons[n]->state = PRTE_PROC_STATE_RUNNING;
    }
    /* the launch list owns it now */
    l = NULL;

    state->jdata->state = PRTE_JOB_STATE_DAEMONS_LAUNCHED;
    PMIx_Argv_free(dargv);
    PMIx_Argv_free(env);
    free(prefix_dir);
    free(pmix_prefix);
    PMIX_RELEASE(state);
    return;

cleanup:
    if (NULL != input) {
        prte_secure_zero(input, input_len);
        free(input);
    }
    if (NULL != l) {
        PMIX_RELEASE(l);
    }
    PMIx_Argv_free(dargv);
    PMIx_Argv_free(env);
    free(prefix_dir);
    free(pmix_prefix);
    PRTE_ACTIVATE_JOB_STATE(state->jdata, PRTE_JOB_STATE_FAILED_TO_START);
    PMIX_RELEASE(state);
}

static int plm_tm_terminate_orteds(void)
{
    int rc;

    if (PRTE_SUCCESS != (rc = prte_plm_base_prted_exit(PRTE_DAEMON_EXIT_CMD))) {
        PRTE_ERROR_LOG(rc);
    }
    return rc;
}

static int plm_tm_finalize(void)
{
    tm_launch_t *l;
    int rc;

    if (!initialized) {
        return PRTE_SUCCESS;
    }
    initialized = false;
    if (PRTE_SUCCESS != (rc = prte_plm_base_comm_stop())) {
        PRTE_ERROR_LOG(rc);
    }

    /* A helper still running is waiting on daemons that are going, or
     * never got the order to. Nothing is left to read its reports: let it
     * go. The daemons are PBS's tasks and do not depend on it. */
    while (NULL != (l = (tm_launch_t *) pmix_list_remove_first(&launches))) {
        prte_child_disown(l->helper);
        prte_child_signal(l->helper, SIGTERM);
        PMIX_RELEASE(l);
    }
    PMIX_DESTRUCT(&launches);
    return rc;
}
