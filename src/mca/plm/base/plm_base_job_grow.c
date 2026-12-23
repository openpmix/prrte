/*
 * Copyright (c) 2026      Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Adding processes to a running job: PMIx_Spawn with
 * PMIX_SPAWN_ADD_TO_NSPACE.
 *
 * The request arrives at the master like any spawn, but it is not a job.
 * Its apps are appended to the job it names, and that job goes back through
 * the part of the launch that places and starts procs - MAP, SYSTEM_PREP,
 * LAUNCH_APPS, SEND_LAUNCH_MSG - with two attributes saying what is new:
 * PRTE_JOB_GROW_APP, the first app the request added, and PRTE_JOB_GROW_RANK,
 * the first rank.  The mapper places only those apps, ranked after the job's
 * own procs.  The launch message carries the whole job as it now is; a
 * daemon that holds the job already merges the new apps and procs into it,
 * registers the namespace with its PMIx server as an update, and starts its
 * new procs.  The procs already running are told of the new job size and
 * maps by the PMIx server's update of their job data.
 *
 * The job's state is not moved by any of this: it stays RUNNING throughout,
 * so a failure of one of its own procs, or its end, is handled exactly as
 * it would be had nobody asked to grow it.  RUNNING is activated again once
 * every new proc has been launched (the count of launched procs reaches the
 * job's new size), and that is where the request is answered - with the
 * job's own namespace.
 *
 * A request that cannot be placed or started is rolled back: the procs and
 * apps it added are taken out of the job and the requester told it failed.
 * The job itself carries on.  One grow is in flight per job at a time; a
 * request for a job that is already growing waits for it.
 */

#include "prte_config.h"
#include "constants.h"

#include "src/class/pmix_list.h"
#include "src/mca/plm/base/base.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/mca/state/state.h"
#include "src/pmix/pmix-internal.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/prte_globals.h"
#include "src/util/error_strings.h"
#include "src/util/name_fns.h"
#include "src/util/prte_show_help.h"

typedef struct {
    pmix_list_item_t super;
    prte_job_t *req;       // the request - its originator, room number and
                           // proxy are where the answer goes
    prte_job_t *target;    // the job being grown
    int exit_code;         // the job's, before the mapper could change it
    int32_t first_app;     // first app the request added
    uint32_t first_rank;   // first rank it added
} prte_plm_grow_req_t;

static void grcon(prte_plm_grow_req_t *p)
{
    p->req = NULL;
    p->target = NULL;
    p->exit_code = 0;
    p->first_app = 0;
    p->first_rank = 0;
}
static void grdes(prte_plm_grow_req_t *p)
{
    if (NULL != p->req) {
        PMIX_RELEASE(p->req);
    }
    if (NULL != p->target) {
        PMIX_RELEASE(p->target);
    }
}
static PMIX_CLASS_INSTANCE(prte_plm_grow_req_t, pmix_list_item_t, grcon, grdes);

/* the grows in flight - one per job - and the requests waiting behind them */
static pmix_list_t active, pending;
static bool lists_ready = false;

static void lists_init(void)
{
    if (!lists_ready) {
        PMIX_CONSTRUCT(&active, pmix_list_t);
        PMIX_CONSTRUCT(&pending, pmix_list_t);
        lists_ready = true;
    }
}

static prte_plm_grow_req_t *find_active(prte_job_t *jdata)
{
    prte_plm_grow_req_t *g;

    if (!lists_ready) {
        return NULL;
    }
    PMIX_LIST_FOREACH (g, &active, prte_plm_grow_req_t) {
        if (g->target == jdata) {
            return g;
        }
    }
    return NULL;
}

/* A job that may be grown: an application job whose procs have all been
 * launched and that has not begun to end. */
static bool target_running(prte_job_t *jdata)
{
    if (PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TERMINATING) ||
        PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_ABORTED) ||
        jdata->num_launched < jdata->num_procs) {
        return false;
    }
    return (PRTE_JOB_STATE_RUNNING == jdata->state ||
            PRTE_JOB_STATE_REGISTERED == jdata->state ||
            PRTE_JOB_STATE_READY_FOR_DEBUG == jdata->state);
}

int prte_plm_base_job_grow_check(prte_job_t *req, const pmix_proc_t *requester)
{
    prte_job_t *target;
    char *ns = NULL;
    const char *what = NULL;
    uid_t uid;

    if (!prte_get_attribute(&req->attributes, PRTE_JOB_ADD_TO_NSPACE, (void **) &ns,
                            PMIX_STRING) || NULL == ns) {
        return PRTE_ERR_BAD_PARAM;
    }
    target = prte_get_job_data_object(ns);
    if (NULL == target || NULL == target->map ||
        PMIX_CHECK_NSPACE(target->nspace, PRTE_PROC_MY_NAME->nspace) ||
        PRTE_FLAG_TEST(target, PRTE_JOB_FLAG_TOOL) ||
        (NULL == find_active(target) && !target_running(target))) {
        prte_show_help_job(req, "help-plm-base.txt", "grow-not-running", true, ns);
        free(ns);
        return PRTE_ERR_NOT_FOUND;
    }

    /* one of the job's own procs may grow it, and so may anything running
     * as the user it belongs to - a tool that user started included - or as
     * root or the DVM's own user, as for any other privileged request */
    uid = prte_pmix_server_job_owner(req);
    if (!PMIX_CHECK_NSPACE(requester->nspace, target->nspace) &&
        (PRTE_INVALID_UID == uid ||
         (uid != prte_pmix_server_job_owner(target) && !prte_pmix_server_privileged(uid)))) {
        prte_show_help_job(req, "help-plm-base.txt", "grow-not-permitted", true, ns,
                           PRTE_NAME_PRINT(requester));
        free(ns);
        return PRTE_ERR_PERM;
    }

    /* the procs join the job's session, and are placed as the job's */
    if (prte_get_attribute(&req->attributes, PRTE_JOB_SPAWN_ALLOC, NULL, PMIX_DATA_ARRAY)) {
        what = "PMIX_SPAWN_ALLOC";
    } else if (prte_get_attribute(&req->attributes, PRTE_JOB_SPAWN_TARGET, NULL, PMIX_STRING)) {
        what = "PMIX_SPAWN_TARGET";
    } else if (prte_get_attribute(&req->attributes, PRTE_JOB_COLOCATE_PROCS, NULL,
                                  PMIX_DATA_ARRAY)) {
        what = "PMIX_COLOCATE_PROCS";
    }
    if (NULL != what) {
        prte_show_help_job(req, "help-plm-base.txt", "grow-not-supported", true, ns, what);
        free(ns);
        return PRTE_ERR_NOT_SUPPORTED;
    }
    free(ns);
    return PRTE_SUCCESS;
}

/* tell the requester how it went, and let go of the request */
static void answer(prte_plm_grow_req_t *g, pmix_status_t status)
{
    int rc;

    if (NULL != g->target) {
        PMIX_LOAD_NSPACE(g->req->nspace, g->target->nspace);
    }
    rc = prte_plm_base_spawn_response(status, g->req);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
    }
    PMIX_RELEASE(g);
}

/* Take back what a grow added: its procs - placed, ranked or only part
 * placed when the mapper gave up - its apps, and any node it brought into
 * the job's map that nothing of the job's is on now. */
static void rollback(prte_plm_grow_req_t *g)
{
    prte_job_t *jdata = g->target;
    prte_node_t *node;
    prte_proc_t *proc;
    prte_app_context_t *app;
    int n, m, nprocs;

    for (n = 0; NULL != jdata->map && n < jdata->map->nodes->size; n++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(jdata->map->nodes, n);
        if (NULL == node) {
            continue;
        }
        nprocs = 0;
        for (m = 0; m < node->procs->size; m++) {
            proc = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, m);
            if (NULL == proc || !PMIX_CHECK_NSPACE(proc->name.nspace, jdata->nspace)) {
                continue;
            }
            if ((int32_t) proc->app_idx < g->first_app) {
                ++nprocs;
                continue;
            }
            pmix_pointer_array_set_item(node->procs, m, NULL);
            app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, proc->app_idx);
            if (prte_app_is_tool(jdata, app)) {
                node->num_tool_procs--;
            } else {
                node->num_procs--;
                node->slots_inuse--;
            }
            if (PMIX_RANK_INVALID != proc->name.rank &&
                proc == pmix_pointer_array_get_item(jdata->procs, proc->name.rank)) {
                pmix_pointer_array_set_item(jdata->procs, proc->name.rank, NULL);
            }
            PMIX_RELEASE(proc);
        }
        if (0 == nprocs) {
            pmix_pointer_array_set_item(jdata->map->nodes, n, NULL);
            jdata->map->num_nodes--;
            PMIX_RELEASE(node);
        }
    }
    for (n = g->first_app; n < jdata->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
        if (NULL != app) {
            pmix_pointer_array_set_item(jdata->apps, n, NULL);
            jdata->num_apps--;
            PMIX_RELEASE(app);
        }
    }
    jdata->num_procs = g->first_rank;
    jdata->exit_code = g->exit_code;
    /* whatever launch message was being built for the grow goes with it */
    PMIX_DATA_BUFFER_DESTRUCT(&jdata->launch_msg);
    PMIX_DATA_BUFFER_CONSTRUCT(&jdata->launch_msg);
}

static void finish(prte_plm_grow_req_t *g)
{
    pmix_list_remove_item(&active, &g->super);
    prte_remove_attribute(&g->target->attributes, PRTE_JOB_GROW_APP);
    prte_remove_attribute(&g->target->attributes, PRTE_JOB_GROW_RANK);
    PRTE_FLAG_UNSET(g->target, PRTE_JOB_FLAG_LAUNCH_PENDING);
}

static void begin(prte_plm_grow_req_t *g);

/* the next request waiting for this job, if any */
static void start_next(prte_job_t *jdata)
{
    prte_plm_grow_req_t *g;

    PMIX_LIST_FOREACH (g, &pending, prte_plm_grow_req_t) {
        if (g->target == jdata) {
            pmix_list_remove_item(&pending, &g->super);
            begin(g);
            return;
        }
    }
}

static void begin(prte_plm_grow_req_t *g)
{
    prte_job_t *jdata = g->target;
    prte_app_context_t *app, *app0;
    pmix_status_t status;
    char *pset = NULL;
    int n, i;

    if (!target_running(jdata)) {
        status = PMIX_ERR_JOB_TERMINATED;
        goto fail;
    }
    /* a process set name free when the request was accepted may since have been
     * taken: until now the name was not the job's */
    if (PRTE_SUCCESS != prte_plm_base_check_psets(g->req, &pset)) {
        prte_show_help_job(g->req, "help-plm-base.txt", "pset-exists", true, jdata->nspace, pset);
        free(pset);
        status = PMIX_ERR_EXISTS;
        goto fail;
    }
    /* new ranks follow the job's, and new apps its apps. A job whose arrays
     * reach past its counts - a hole the numbering would land in - is not
     * one the numbering below can extend */
    g->first_rank = jdata->num_procs;
    g->first_app = jdata->num_apps;
    if (NULL != pmix_pointer_array_get_item(jdata->procs, jdata->num_procs) ||
        NULL != pmix_pointer_array_get_item(jdata->apps, jdata->num_apps)) {
        status = PMIX_ERR_NOT_SUPPORTED;
        goto fail;
    }
    g->exit_code = jdata->exit_code;

    /* a new app finds the PMIx library where the job's first app did,
     * exactly as a spawned job's apps do from their parent's */
    app0 = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
    for (n = 0; n < g->req->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(g->req->apps, n);
        if (NULL == app) {
            continue;
        }
        app->idx = jdata->num_apps;
        PMIX_RETAIN(app);
        status = pmix_pointer_array_set_item(jdata->apps, app->idx, app);
        if (PMIX_SUCCESS != status) {
            PMIX_RELEASE(app);
            rollback(g);
            goto fail;
        }
        jdata->num_apps++;
        if (NULL != app0 && NULL != app0->env) {
            for (i = 0; NULL != app0->env[i]; i++) {
                if (0 == strncmp(app0->env[i], "PMIX_PREFIX=", strlen("PMIX_PREFIX="))) {
                    PMIx_Argv_append_unique_nosize(&app->env, app0->env[i]);
                    break;
                }
            }
        }
    }
    if ((int32_t) jdata->num_apps == g->first_app) {
        status = PMIX_ERR_BAD_PARAM;
        goto fail;
    }

    prte_set_attribute(&jdata->attributes, PRTE_JOB_GROW_APP, PRTE_ATTR_GLOBAL,
                       &g->first_app, PMIX_INT32);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_GROW_RANK, PRTE_ATTR_GLOBAL,
                       &g->first_rank, PMIX_UINT32);
    /* nobody has been sent what the job now is - a daemon joining the DVM
     * meanwhile learns it from the launch message, not from a catch-up */
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_LAUNCH_PENDING);
    /* the request makes no job, so it has no parent to be connected to */
    prte_set_bool_attribute(&g->req->attributes, PRTE_JOB_NO_PARENT_PROC, PRTE_ATTR_LOCAL, true);
    pmix_list_append(&active, &g->super);

    pmix_output_verbose(2, prte_plm_base_framework.framework_output,
                        "%s plm:base:job_grow adding %d app(s) to job %s at rank %u",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) jdata->num_apps - (int) g->first_app,
                        PRTE_JOBID_PRINT(jdata->nspace), g->first_rank);

    PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_MAP);
    return;

fail:
    /* the job is held by the job array for as long as it is worth growing,
     * but hold it across the answer, which lets go of the request's hold */
    PMIX_RETAIN(jdata);
    answer(g, status);
    start_next(jdata);
    PMIX_RELEASE(jdata);
}

void prte_plm_base_job_grow_start(prte_job_t *req)
{
    prte_plm_grow_req_t *g;
    prte_job_t *target;
    char *ns = NULL;

    lists_init();
    g = PMIX_NEW(prte_plm_grow_req_t);
    /* the request's own reference is the one we keep */
    g->req = req;
    if (!prte_get_attribute(&req->attributes, PRTE_JOB_ADD_TO_NSPACE, (void **) &ns,
                            PMIX_STRING) || NULL == ns) {
        answer(g, PMIX_ERR_BAD_PARAM);
        return;
    }
    target = prte_get_job_data_object(ns);
    free(ns);
    if (NULL == target) {
        answer(g, PMIX_ERR_NOT_FOUND);
        return;
    }
    PMIX_RETAIN(target);
    g->target = target;
    if (NULL != find_active(target)) {
        pmix_list_append(&pending, &g->super);
        return;
    }
    begin(g);
}

bool prte_plm_base_job_growing(prte_job_t *jdata)
{
    return (NULL != find_active(jdata));
}

bool prte_plm_base_job_grow_launched(prte_job_t *jdata)
{
    prte_plm_grow_req_t *g = find_active(jdata);

    if (NULL == g) {
        return false;
    }
    finish(g);
    PMIX_RETAIN(jdata);
    answer(g, PMIX_SUCCESS);
    start_next(jdata);
    PMIX_RELEASE(jdata);
    return true;
}

bool prte_plm_base_job_grow_failed(prte_job_t *jdata, prte_job_state_t state)
{
    prte_plm_grow_req_t *g = find_active(jdata);

    /* only a failure to place or start what the grow added is the grow's -
     * once the launch message has gone, the new procs are the job's, and so
     * is any failure of theirs */
    if (NULL == g || !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_LAUNCH_PENDING)) {
        return false;
    }
    if (PRTE_JOB_STATE_MAP_FAILED != state && PRTE_JOB_STATE_NEVER_LAUNCHED != state &&
        PRTE_JOB_STATE_FAILED_TO_LAUNCH != state && PRTE_JOB_STATE_CANNOT_LAUNCH != state &&
        PRTE_JOB_STATE_ALLOC_FAILED != state && PRTE_JOB_STATE_FILES_POSN_FAILED != state) {
        return false;
    }
    pmix_output_verbose(2, prte_plm_base_framework.framework_output,
                        "%s plm:base:job_grow grow of job %s failed: %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(jdata->nspace),
                        prte_job_state_to_str(state));
    rollback(g);
    finish(g);
    PMIX_RETAIN(jdata);
    answer(g, prte_pmix_convert_job_state_to_error(state));
    start_next(jdata);
    PMIX_RELEASE(jdata);
    return true;
}

bool prte_plm_base_job_grow_abandoned(prte_job_t *jdata)
{
    return (NULL != find_active(jdata) &&
            (PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TERMINATING) ||
             PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_ABORTED)));
}

void prte_plm_base_job_grow_cancel(prte_job_t *jdata)
{
    prte_plm_grow_req_t *g, *next;

    if (!lists_ready) {
        return;
    }
    /* a grow whose procs were launched made them the job's, and they have
     * now ended with it; one still being placed or started is stopped by
     * the next step it takes (prte_plm_base_job_grow_abandoned) */
    g = find_active(jdata);
    if (NULL != g && !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_LAUNCH_PENDING)) {
        finish(g);
        answer(g, PMIX_ERR_JOB_TERMINATED);
    }
    PMIX_LIST_FOREACH_SAFE (g, next, &pending, prte_plm_grow_req_t) {
        if (g->target == jdata) {
            pmix_list_remove_item(&pending, &g->super);
            answer(g, PMIX_ERR_JOB_TERMINATED);
        }
    }
}
