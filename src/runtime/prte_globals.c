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
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2009-2010 Oracle and/or its affiliates.  All rights reserved.
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2017-2020 IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_pointer_array.h"
#include "src/class/pmix_value_array.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/threads/pmix_threads.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/rmaps/rmaps.h"
#include "src/rml/rml.h"
#include "src/mca/state/state.h"

#include "src/util/pmix_argv.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"
#include "src/util/proc_info.h"
#include "src/util/session_dir.h"

#include "src/mca/ras/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/runtime/runtime_internals.h"

/* State Machine */
pmix_list_t prte_job_states = PMIX_LIST_STATIC_INIT(prte_job_states);
pmix_list_t prte_proc_states = PMIX_LIST_STATIC_INIT(prte_proc_states);
pmix_list_t prte_setop_states = PMIX_LIST_STATIC_INIT(prte_setop_states);

/* a clean output channel without prefix */
int prte_clean_output = -1;

/* globals used by RTE */
bool prte_debug_daemons_file_flag = false;
bool prte_leave_session_attached = false;
char *prte_data_server_uri = NULL;
char *prte_tool_basename = NULL;
char *prte_tool_actual = NULL;
bool prte_dvm_ready = false;
bool prte_dvm_started = false;
pmix_pointer_array_t *prte_cache = NULL;

int prte_dvm_launch_fence = 0;
pmix_pointer_array_t *prte_held_jobs = NULL;
pmix_pointer_array_t *prte_prelaunch_held_jobs = NULL;
pmix_list_t prte_shrink_campaigns;
pmix_list_t prte_grow_campaigns;

static void campaign_construct(prte_shrink_campaign_t *p)
{
    /* zero the pointer/count fields: PMIX_NEW does not zero the object, and the
     * creators set alloc_id/req_id only when the corresponding key is present,
     * so without this the destructor would free() uninitialized garbage. */
    p->targets = NULL;
    p->ntargets = 0;
    p->pending = 0;
    PMIX_PROC_LOAD(&p->requester, NULL, PMIX_RANK_INVALID);
    p->alloc_id = NULL;
    p->req_id = NULL;
    p->have_requester = false;
    p->session = NULL;
}
static void campaign_destruct(prte_shrink_campaign_t *p)
{
    free(p->targets);
    free(p->alloc_id);
    free(p->req_id);
    if (NULL != p->session) {
        PMIX_RELEASE(p->session);
    }
}
PMIX_CLASS_INSTANCE(prte_shrink_campaign_t, pmix_list_item_t,
                    campaign_construct, campaign_destruct);

static void grow_campaign_construct(prte_grow_campaign_t *p)
{
    p->targets = NULL;
    p->ntargets = 0;
    p->requesters = NULL;
    p->nrequesters = 0;
}
static void grow_campaign_destruct(prte_grow_campaign_t *p)
{
    int r;

    free(p->targets);
    for (r = 0; r < p->nrequesters; r++) {
        free(p->requesters[r].alloc_id);
        free(p->requesters[r].req_id);
    }
    free(p->requesters);
}
PMIX_CLASS_INSTANCE(prte_grow_campaign_t, pmix_list_item_t,
                    grow_campaign_construct, grow_campaign_destruct);
/* "this DVM outlives any one job" - true for a DVM started by prte, false
 * for the one prterun stands up around a single job.
 *
 * Every process establishes this for itself: the HNP works it out in
 * prte(), and a daemon is TOLD by the HNP on its command line (registered
 * as the prte_persistent MCA parameter, appended by
 * prte_plm_base_prted_append_basic_args). It used to default to true and
 * be assigned only in prte(), which a daemon never runs - so every daemon
 * believed it was persistent no matter how the DVM was started. Default
 * false so that a daemon which somehow learns nothing sizes itself for the
 * job in front of it rather than for the largest case. */
bool prte_persistent = false;
/* A daemon's cue that plm/ssh is writing its DVM key down its stdin */
bool prte_dvm_key_stdin = false;
bool prte_allow_run_as_root = false;
bool prte_fwd_environment = false;
bool prte_show_launch_progress = false;
bool prte_bootstrap_setup = false;
bool prte_xml_output = false;
bool prte_elastic_mode = false;

/* PRTE OOB port flags */
bool prte_static_ports = false;
char *prte_oob_static_ports = NULL;

bool prte_keep_fqdn_hostnames = false;
bool prte_show_resolved_nodenames = false;
bool prte_do_not_resolve = false;
int prte_hostname_cutoff = 1000;

pmix_rank_t prted_debug_failure = PMIX_RANK_INVALID;
int prted_debug_failure_delay = -1;
bool prte_never_launched = false;
bool prte_devel_level_output = false;
bool prte_display_topo_with_map = false;

char **prte_launch_environ = NULL;

bool prte_hnp_is_allocated = false;
bool prte_allocation_required = false;
char *prte_set_slots = NULL;
bool prte_set_slots_override = false;
bool prte_nidmap_communicated = false;
bool prte_node_info_communicated = false;

/* launch agents */
char *prte_launch_agent = NULL;
char **prted_cmd_line = NULL;

/* exit flags */
int prte_exit_status = 0;
bool prte_abnormal_term_ordered = false;
bool prte_routing_is_enabled = true;
bool prte_dvm_abort_ordered = false;
bool prte_prteds_term_ordered = false;
bool prte_allowed_exit_without_sync = false;
bool prte_dvm_leaving = false;

int prte_timeout_usec_per_proc = -1;
float prte_max_timeout = -1.0;
prte_timer_t *prte_mpiexec_timeout = NULL;

int prte_stack_trace_wait_timeout = 30;

/* global arrays for data storage */
pmix_pointer_array_t *prte_sessions = NULL;
pmix_pointer_array_t *prte_job_data = NULL;
pmix_pointer_array_t *prte_node_pool = NULL;
pmix_pointer_array_t *prte_setops = NULL;
pmix_pointer_array_t *prte_psets = NULL;
pmix_pointer_array_t *prte_node_topologies = NULL;
pmix_pointer_array_t *prte_local_children = NULL;
pmix_rank_t prte_total_procs = 0;
char *prte_base_compute_node_sig = NULL;
bool prte_homo_nodes = false;

/* report launch progress */
bool prte_report_launch_progress = false;

/* allocation specification */
char *prte_default_hostfile = NULL;
bool prte_default_hostfile_given = false;
int prte_num_allocated_nodes = 0;
char *prte_default_dash_host = NULL;
prte_session_t *prte_default_session = NULL;
int prte_num_setops = 0;

/* tool communication controls */
bool prte_report_events = false;
char *prte_report_events_uri = NULL;

/* report bindings */
bool prte_report_bindings = false;

/* exit status reporting */
bool prte_report_child_jobs_separately = false;
struct timeval prte_child_time_to_exit = {0};

/* length of stat history to keep */
int prte_stat_history_size = -1;

/* maximum size of virtual machine - used to subdivide allocation */
int prte_max_vm_size = -1;

int prte_debug_output = -1;
bool prte_debug_daemons_flag = false;
char *prte_job_ident = NULL;
bool prte_execute_quiet = false;
bool prte_report_silent_errors = false;
bool prte_hwloc_shmem_available = false;

/* See comment in src/tools/prun/debuggers.c about this MCA
   param */
bool prte_in_parallel_debugger = false;

char *prte_daemon_cores = NULL;

int prte_dt_init(void)
{
    /* set default output */
    prte_debug_output = pmix_output_open(NULL);

    /* open up the verbose output for PRTE debugging */
    if (0 < prte_debug_verbosity
        || (prte_debug_daemons_flag && (PRTE_PROC_IS_DAEMON || PRTE_PROC_IS_MASTER))) {
        if (0 < prte_debug_verbosity) {
            pmix_output_set_verbosity(prte_debug_output, prte_debug_verbosity);
        } else {
            pmix_output_set_verbosity(prte_debug_output, 1);
        }
    }

    return PRTE_SUCCESS;
}

prte_job_t *prte_get_job_data_object(const pmix_nspace_t job)
{
    prte_job_t *jptr;
    int i;

    /* if the job data wasn't setup, we cannot provide the data */
    if (NULL == prte_job_data) {
        return NULL;
    }
    /* if the nspace is invalid, then reject it */
    if (PMIX_NSPACE_INVALID(job)) {
        return NULL;
    }
    for (i = 0; i < prte_job_data->size; i++) {
        if (NULL == (jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, i))) {
            continue;
        }
        if (PMIX_CHECK_NSPACE(jptr->nspace, job)) {
            return jptr;
        }
    }
    return NULL;
}

/* The job a spawned job is linked under - on its children list, its spawn
 * tree rooted where that job's is - or NULL for one with no parent job.
 * That is the job of whoever asked for it (PRTE_JOB_LAUNCH_PROXY), never
 * the daemons', and not the job whose name a tool holds when the tool asked
 * for the job for itself (PRTE_JOB_NO_PARENT_PROC): a prun in a job script
 * spawns no child of the script. A tool's own job is a parent here, as it
 * always was - a tool's tree is rooted at the tool.
 *
 * Linking and unlinking both ask this, so they cannot disagree about whether
 * a job is on a list. Returns a borrowed pointer. */
prte_job_t *prte_get_spawn_parent(prte_job_t *jdata)
{
    pmix_proc_t *proxy = NULL;
    prte_job_t *parent = NULL;

    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY, (void **) &proxy,
                            PMIX_PROC) ||
        NULL == proxy) {
        return NULL;
    }
    if (!PMIX_CHECK_NSPACE_STRICT(proxy->nspace, PRTE_PROC_MY_NAME->nspace)) {
        parent = prte_get_job_data_object(proxy->nspace);
    }
    PMIX_PROC_RELEASE(proxy);
    if (NULL != parent && !PRTE_FLAG_TEST(parent, PRTE_JOB_FLAG_TOOL) &&
        PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_NO_PARENT_PROC)) {
        parent = NULL;
    }
    return parent;
}

/* Did a tool ask for this job - a prun, say - as opposed to an application
 * process, or the DVM itself? Such a job's results are the tool's: its output
 * is delivered to it and its exit status returned to it, for it to act on.
 * PRTE_JOB_DVM_JOB says the requester was a tool; prterun also marks its own
 * job so when something launched prterun, but prterun is the requester there
 * (the launch proxy is our own daemon), and that job is not a tool's. */
bool prte_job_requested_by_tool(prte_job_t *jdata)
{
    pmix_proc_t *proxy = NULL;
    bool tool;

    if (NULL == jdata || !PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DVM_JOB)) {
        return false;
    }
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY, (void **) &proxy,
                            PMIX_PROC) ||
        NULL == proxy) {
        return false;
    }
    tool = !PMIX_CHECK_NSPACE_STRICT(proxy->nspace, PRTE_PROC_MY_NAME->nspace);
    PMIX_PROC_RELEASE(proxy);
    return tool;
}

int prte_set_job_data_object(prte_job_t *jdata)
{
    prte_job_t *jptr;
    int i, save = -1;

    /* if the job data wasn't setup, we cannot set the data */
    if (NULL == prte_job_data) {
        return PRTE_ERROR;
    }
    /* if the nspace is invalid, then that's an error */
    if (PMIX_NSPACE_INVALID(jdata->nspace)) {
        return PRTE_ERROR;
    }
    /* verify that we don't already have this object */
    for (i = 0; i < prte_job_data->size; i++) {
        if (NULL == (jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, i))) {
            if (0 > save) {
                save = i;
            }
            continue;
        }
        if (PMIX_CHECK_NSPACE(jptr->nspace, jdata->nspace)) {
            return PRTE_EXISTS;
        }
    }

    if (-1 == save) {
        jdata->index = pmix_pointer_array_add(prte_job_data, jdata);
    } else {
        jdata->index = save;
        pmix_pointer_array_set_item(prte_job_data, save, jdata);
    }
    if (0 > jdata->index) {
        return PRTE_ERROR;
    }
    return PRTE_SUCCESS;
}

int prte_set_or_replace_job_data_object(prte_job_t *jdata)
{
    prte_job_t *jptr;
    int i, save = -1, exists = -1;

    /* if the job data wasn't setup, we cannot set the data */
    if (NULL == prte_job_data) {
        return PRTE_ERROR;
    }
    /* if the nspace is invalid, then that's an error */
    if (PMIX_NSPACE_INVALID(jdata->nspace)) {
        return PRTE_ERROR;
    }
    /* verify that we don't already have this object */
    for (i = 0; i < prte_job_data->size; i++) {
        if (NULL == (jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, i))) {
            if (0 > save) {
                save = i;
            }
            continue;
        }
        if (PMIX_CHECK_NSPACE(jptr->nspace, jdata->nspace)) {
            
            exists = i;
            break;
        }
    }

    if(-1 < exists){
        jdata->index = exists;
        jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, exists);
        jptr->index = -1;
        pmix_pointer_array_set_item(prte_job_data, exists, jdata);
        PMIX_RELEASE(jptr);
        jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, exists);
    }
    else if (-1 == save) {
        jdata->index = pmix_pointer_array_add(prte_job_data, jdata);
    } else {
        jdata->index = save;
        pmix_pointer_array_set_item(prte_job_data, save, jdata);
    }
    if (0 > jdata->index) {
        return PRTE_ERROR;
    }
    return PRTE_SUCCESS;
}

prte_proc_t *prte_get_proc_object_by_rank(const prte_job_t *jdata, pmix_rank_t rank)
{
    prte_proc_t *proct;
    int pr;
    bool found = false;
    if (NULL == jdata) {
        return NULL;
    }
    /* Do a linear search */
    for(pr = 0 ; pr < jdata->procs->size; pr++){
        if(NULL == (proct = pmix_pointer_array_get_item(jdata->procs, pr))){
            continue;
        }
        if(proct->name.rank == rank){
            found = true;
            break;
        }
    }
    if(!found){
        proct = NULL;
    }
    return proct;
}

char **prte_dpp_split_names(const char *names)
{
    char **argv = NULL;

    if (NULL == names) {
        return NULL;
    }
    if ('\0' == names[0]) {
        PMIx_Argv_append_nosize(&argv, "");
        return argv;
    }
    return PMIx_Argv_split_with_empty(names, ',');
}

pmix_status_t prte_set_pset_object(prte_pset_t *pset){
    prte_pset_t *pset_ptr;
    int i, save = -1;
    for(i = 0; i < prte_psets->size; i++){
        if(NULL == (pset_ptr = (prte_pset_t *) pmix_pointer_array_get_item(prte_psets, i))){
            if (0 > save) {
                save = i;
            }
            continue;
        }
        if(0 == strcmp(pset_ptr->name, pset->name)){
            return PRTE_EXISTS;
        }
    }
    if (-1 == save) {
        pset->idx = pmix_pointer_array_add(prte_psets, pset);
    } else {
        pset->idx = save;
        pmix_pointer_array_set_item(prte_psets, save, pset);
    }
    if (0 > pset->idx) {
        return PRTE_ERROR;
    }
    return PRTE_SUCCESS;
}

prte_pset_t * prte_get_pset_object(char * pset_name){
    prte_pset_t *pset;
    int i;
    for(i = 0; i < prte_psets->size; i++){
        if(NULL == (pset = (prte_pset_t *) pmix_pointer_array_get_item(prte_psets, i))){
            continue;
        }
        if(0 == strcmp(pset->name, pset_name)){
            return pset;
        }

    }
    return NULL;
}

prte_setop_t * prte_get_setop_object(char * id){
    prte_setop_t *setop;
    int i;
    for(i = 0; i < prte_setops->size; i++){
        if(NULL == (setop = pmix_pointer_array_get_item(prte_setops, i))){
            continue;
        }
        if(0 == strcmp(setop->alloc_id, id)){
            return setop;
        }

    }
    return NULL;
}

int prte_set_setop_object(prte_setop_t *setop){
    setop->idx = pmix_pointer_array_add(prte_setops, setop);
    if(-1 < setop->idx){
        prte_num_setops++;
        return PRTE_SUCCESS;
    }
    return PRTE_ERROR;
}

prte_setop_t * prte_remove_setop_object(char * id){
    prte_setop_t *setop;
    int i, rc;
    for(i = 0; i < prte_setops->size; i++){
        if(NULL == (setop = pmix_pointer_array_get_item(prte_setops, i))){
            continue;
        }
        if(0 == strcmp(setop->alloc_id, id)){
            rc = pmix_pointer_array_set_item(prte_setops, i, NULL);
            if(rc != PMIX_SUCCESS){
                PRTE_ERROR_LOG(rc);
                return NULL;
            }
            prte_num_setops--;
            return setop;
        }

    }
    return NULL;
}

/* The registered session whose session id is session_id, pending or not */
static prte_session_t *session_from_session_id(const uint32_t session_id)
{
    prte_session_t *session;
    int i;

    /* if the job data wasn't setup, we cannot provide the data */
    if (NULL == prte_sessions) {
        return NULL;
    }
    for (i = 0; i < prte_sessions->size; i++) {
        session = (prte_session_t *) pmix_pointer_array_get_item(prte_sessions, i);
        if (NULL == session) {
            continue;
        }
        if (session->session_id == session_id) {
            return session;
        }
    }
    return NULL;
}

prte_session_t *prte_get_session_object(const uint32_t session_id)
{
    prte_session_t *session = session_from_session_id(session_id);

    if (NULL != session && PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_PENDING)) {
        return NULL;
    }
    return session;
}

bool prte_session_id_in_use(const uint32_t session_id)
{
    return NULL != session_from_session_id(session_id);
}

/* The registered session whose PMIX_ALLOC_ID is id, pending or not */
static prte_session_t *session_from_alloc_id(const char *id)
{
    prte_session_t *session;
    int i;

    /* if the job data wasn't setup, we cannot provide the data */
    if (NULL == prte_sessions) {
        return NULL;
    }
    /* if the session ID is invalid, then reject it */
    if (NULL == id) {
        return NULL;
    }
    for (i = 0; i < prte_sessions->size; i++) {
        session = (prte_session_t *) pmix_pointer_array_get_item(prte_sessions, i);
        if (NULL == session) {
            continue;
        }
        if (NULL == session->alloc_refid) {
            continue;
        }
        if (0 == strcasecmp(session->alloc_refid, id)) {
            return session;
        }
    }
    return NULL;
}

prte_session_t *prte_get_session_object_from_id(const char *id)
{
    prte_session_t *session = session_from_alloc_id(id);

    if (NULL != session && PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_PENDING)) {
        return NULL;
    }
    return session;
}

prte_session_t *prte_get_pending_session(const char *id)
{
    prte_session_t *session = session_from_alloc_id(id);

    if (NULL != session && !PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_PENDING)) {
        return NULL;
    }
    return session;
}

bool prte_session_alloc_id_in_use(const char *id)
{
    return NULL != session_from_alloc_id(id);
}

/* See the block comment in prte_globals.h.  These three are the gate between
 * code that wants allocation state and the fact that only the master has it. */
int prte_get_allocated_nodes(const char *allocid, pmix_pointer_array_t **nodes)
{
    prte_session_t *session;

    *nodes = NULL;
    if (!PRTE_PROC_IS_MASTER) {
        return PRTE_ERR_NOT_AUTHORITATIVE;
    }
    if (NULL == allocid) {
        *nodes = prte_node_pool;
        return PRTE_SUCCESS;
    }
    session = prte_get_session_object_from_id(allocid);
    if (NULL == session) {
        return PRTE_ERR_NOT_FOUND;
    }
    *nodes = session->nodes;
    return PRTE_SUCCESS;
}

int prte_get_allocation_session(const char *allocid, prte_session_t **session)
{
    *session = NULL;
    if (!PRTE_PROC_IS_MASTER) {
        return PRTE_ERR_NOT_AUTHORITATIVE;
    }
    if (NULL == allocid) {
        return PRTE_ERR_BAD_PARAM;
    }
    /* a pending allocation too: it is what the allocation queries report,
     * alongside the granted ones */
    *session = session_from_alloc_id(allocid);
    if (NULL == *session) {
        return PRTE_ERR_NOT_FOUND;
    }
    return PRTE_SUCCESS;
}

int prte_get_allocation_sessions(pmix_pointer_array_t **sessions)
{
    *sessions = NULL;
    if (!PRTE_PROC_IS_MASTER) {
        return PRTE_ERR_NOT_AUTHORITATIVE;
    }
    *sessions = prte_sessions;
    return PRTE_SUCCESS;
}

/* See the block comment in prte_globals.h.  This is the same gate in a
 * second dimension: what only the daemon hosting a proc, and the master it
 * reports to, actually know about it. */
int prte_get_proc_runtime_state(const prte_proc_t *proc, prte_proc_state_t *state,
                                pid_t *pid, prte_exit_code_t *exit_code)
{
    if (NULL == proc) {
        return PRTE_ERR_BAD_PARAM;
    }
    /* the master is told about every proc; a daemon knows only its own */
    if (!PRTE_PROC_IS_MASTER && !PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_LOCAL)) {
        return PRTE_ERR_NOT_AUTHORITATIVE;
    }
    if (NULL != state) {
        *state = proc->state;
    }
    if (NULL != pid) {
        *pid = proc->pid;
    }
    if (NULL != exit_code) {
        *exit_code = proc->exit_code;
    }
    return PRTE_SUCCESS;
}

int prte_get_session_object_from_refid(const char *nspace, const char *refid,
                                       prte_session_t **session)
{
    prte_session_t *s;
    int i;

    *session = NULL;
    if (NULL == prte_sessions || NULL == nspace || NULL == refid) {
        return PRTE_ERR_NOT_FOUND;
    }
    for (i = 0; i < prte_sessions->size; i++) {
        s = (prte_session_t *) pmix_pointer_array_get_item(prte_sessions, i);
        if (NULL == s || NULL == s->user_refid ||
            PRTE_FLAG_TEST(s, PRTE_SESSION_FLAG_PENDING) ||
            !PMIX_CHECK_NSPACE(s->requested_by.nspace, nspace) ||
            0 != strcasecmp(s->user_refid, refid)) {
            continue;
        }
        if (NULL != *session) {
            *session = NULL;
            return PRTE_ERR_BAD_PARAM;
        }
        *session = s;
    }
    return (NULL == *session) ? PRTE_ERR_NOT_FOUND : PRTE_SUCCESS;
}

void prte_session_set_requested_by(prte_session_t *session, const pmix_proc_t *proc)
{
    prte_job_t *job;
    prte_app_context_t *app;

    PMIX_XFER_PROCID(&session->requested_by, proc);
    if (NULL != session->requested_cmd) {
        free(session->requested_cmd);
        session->requested_cmd = NULL;
    }
    /* a tool's job holds the command line it sent when it connected, if it
     * sent one; an application's, the one it was started with */
    job = prte_get_job_data_object(proc->nspace);
    if (NULL == job || NULL == job->apps) {
        return;
    }
    app = (prte_app_context_t *) pmix_pointer_array_get_item(job->apps, 0);
    if (NULL != app && NULL != app->argv) {
        session->requested_cmd = PMIx_Argv_join(app->argv, ' ');
    }
}

/* Monotonic, never reused: a released session's slot is handed to the next
 * one registered, so position in prte_sessions says nothing about age. Every
 * session is registered exactly once, so stamping here covers every path. */
static uint32_t prte_session_acquisitions = 0;

int prte_set_session_object(prte_session_t *session)
{
    prte_session_t *session_ptr;
    int i, save = -1;

    /* if the session data wasn't setup, we cannot set the data */
    if (NULL == prte_sessions) {
        return PRTE_ERROR;
    }
    /* verify that we don't already have this object */
    for (i = 0; i < prte_sessions->size; i++) {
        session_ptr = (prte_session_t *) pmix_pointer_array_get_item(prte_sessions, i);
        if (NULL == session_ptr) {
            if (0 > save) {
                save = i;
            }
            continue;
        }
        if (session_ptr->session_id == session->session_id) {
            return PRTE_EXISTS;
        }
    }

    if (-1 == save) {
        session->index = pmix_pointer_array_add(prte_sessions, session);
        if (0 > session->index) {
            return PRTE_ERROR;
        }
    } else {
        session->index = save;
        pmix_pointer_array_set_item(prte_sessions, save, session);
    }
    session->acquisition = ++prte_session_acquisitions;
    return PRTE_SUCCESS;
}

void prte_set_job_session(prte_job_t *jdata, prte_session_t *session)
{
    prte_session_t *old;

    if (NULL == jdata || jdata->session == session) {
        return;
    }
    /* retain BEFORE releasing: the two may be the same object reached by
     * different paths, and dropping the last reference first would free it */
    old = jdata->session;
    if (NULL != session) {
        PMIX_RETAIN(session);
        /* Record the id where the daemons will find it. jdata->session is
         * known only here on the HNP; the job's global attributes travel
         * with it, and each daemon gives PMIx the job's session from this
         * attribute when it registers the namespace. PMIx cannot work the
         * session out for itself, so a job bound to one by any path - a
         * spawn target included - has to carry it */
        prte_set_attribute(&jdata->attributes, PRTE_JOB_SESSION_ID, PRTE_ATTR_GLOBAL,
                           &session->session_id, PMIX_UINT32);
    } else {
        prte_remove_attribute(&jdata->attributes, PRTE_JOB_SESSION_ID);
    }
    jdata->session = session;
    if (NULL != old) {
        PMIX_RELEASE(old);
    }
}

prte_proc_t *prte_get_proc_object(const pmix_proc_t *proc)
{
    prte_job_t *jdata;
    prte_proc_t *proct;

    if (NULL == (jdata = prte_get_job_data_object(proc->nspace))) {
        return NULL;
    }
    proct = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, proc->rank);
    return proct;
}

pmix_rank_t prte_get_proc_daemon_vpid(const pmix_proc_t *proc)
{
    prte_job_t *jdata;
    prte_proc_t *proct;

    if (NULL == (jdata = prte_get_job_data_object(proc->nspace))) {
        return PMIX_RANK_INVALID;
    }
    if (NULL == (proct = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, proc->rank))) {
        return PMIX_RANK_INVALID;
    }
    if (NULL == proct->node || NULL == proct->node->daemon) {
        return PMIX_RANK_INVALID;
    }
    return proct->node->daemon->name.rank;
}

char *prte_get_proc_hostname(const pmix_proc_t *proc)
{
    prte_proc_t *proct;

    /* don't bother error logging any not-found situations
     * as the layer above us will have something to say
     * about it */

    /* look it up on our arrays */
    if (NULL == (proct = prte_get_proc_object(proc))) {
        return NULL;
    }
    if (NULL == proct->node || NULL == proct->node->name) {
        return NULL;
    }
    return proct->node->name;
}

prte_node_rank_t prte_get_proc_node_rank(const pmix_proc_t *proc)
{
    prte_proc_t *proct;

    /* look it up on our arrays */
    if (NULL == (proct = prte_get_proc_object(proc))) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        return PRTE_NODE_RANK_INVALID;
    }
    return proct->node_rank;
}

/* does this node answer to either the name as given or the name it was
 * resolved to?  Kept in one place so the list walk and the pool walk below
 * cannot drift apart. */
static bool node_answers_to(prte_node_t *nptr, const char *name, const char *nm)
{
    int m;

    if (NULL == nptr->name) {
        return false;
    }
    if (0 == strcmp(nptr->name, nm)) {
        return true;
    }
    if (NULL == nptr->aliases) {
        return false;
    }
    /* no choice but an exhaustive search - fortunately, these lists are short! */
    for (m = 0; NULL != nptr->aliases[m]; m++) {
        if (0 == strcmp(name, nptr->aliases[m])) {
            /* this is the node! */
            return true;
        }
    }
    return false;
}

prte_node_t* prte_node_match(pmix_list_t *nodes, const char *name)
{
    int n;
    prte_node_t *nptr;
    char *nm;

    if (NULL == name) {
        return NULL;
    }

    /* does the name refer to me? */
    if (prte_check_host_is_local(name)) {
        nm = prte_process_info.nodename;
    } else {
        nm = (char*)name;
    }

    if (NULL != nodes) {
        PMIX_LIST_FOREACH(nptr, nodes, prte_node_t) {
            if (node_answers_to(nptr, name, nm)) {
                return nptr;
            }
        }
        return NULL;
    }

    /* check the node pool - which may not exist yet if we are being
     * called before prte_init laid out the global arrays */
    if (NULL == prte_node_pool) {
        return NULL;
    }
    for (n=0; n < prte_node_pool->size; n++) {
        nptr = (prte_node_t*)pmix_pointer_array_get_item(prte_node_pool, n);
        if (NULL == nptr) {
            continue;
        }
        if (node_answers_to(nptr, name, nm)) {
            return nptr;
        }
    }

    return NULL;
}

/* Does not ask prte_check_host_is_local() about either name, though
 * prte_quickmatch() and prte_node_match() below both do, and this used to as
 * well. Every caller has already resolved local names before it gets here:
 * hostfile_parse_line() and the dash-host parser rewrite any name answering
 * to this host into prte_process_info.nodename as they read it, and
 * prte_ras_base_node_insert() folds a locally-named node into the HNP's pool
 * entry in a branch that never reaches the dedup loop calling this. So the
 * check would find nothing - at the price of putting pmix_ifislocal(), which
 * resolves addresses and appends to a process-global alias list, inside a
 * loop that runs once per pool entry for every node inserted. Do not put it
 * back; fix the caller that failed to normalize instead. */
bool prte_nptr_match(prte_node_t *n1, prte_node_t *n2)
{
    size_t i, m;

    /* start with the simple check */
    if (0 == strcmp(n1->name, n2->name)) {
        return true;
    }

    /* each side's alias list has to be checked against the other's name
     * independently of whether the far side has aliases at all. A node
     * parsed out of a hostfile or a dash-host spec carries no aliases of
     * its own, while the allocation's node has the name the user gave
     * demoted to an alias the moment its daemon reports the hostname it
     * found for itself - so nesting either test inside the other means a
     * node named by an address, and reported by name, stops matching. */
    if (NULL != n1->aliases) {
        for (i = 0; NULL != n1->aliases[i]; i++) {
            if (0 == strcmp(n1->aliases[i], n2->name)) {
                return true;
            }
        }
    }
    if (NULL != n2->aliases) {
        for (m = 0; NULL != n2->aliases[m]; m++) {
            if (0 == strcmp(n2->aliases[m], n1->name)) {
                return true;
            }
        }
    }
    if (NULL != n1->aliases && NULL != n2->aliases) {
        for (i = 0; NULL != n1->aliases[i]; i++) {
            for (m = 0; NULL != n2->aliases[m]; m++) {
                if (0 == strcmp(n1->aliases[i], n2->aliases[m])) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool prte_quickmatch(prte_node_t *nd, char *name)
{
    int n;

    if (0 == strcmp(nd->name, name)) {
        return true;
    }
    if (prte_check_host_is_local(nd->name) &&
        prte_check_host_is_local(name)) {
        return true;
    }
    if (NULL != nd->aliases) {
        for (n=0; NULL != nd->aliases[n]; n++) {
            if (0 == strcmp(nd->aliases[n], name)) {
                return true;
            }
        }
    }
    return false;
}

/*
 * CONSTRUCTORS, DESTRUCTORS, AND CLASS INSTANTIATIONS
 * FOR PRTE CLASSES
 */

static void prte_app_context_construct(prte_app_context_t *app_context)
{
    app_context->job = NULL;
    app_context->idx = 0;
    app_context->app = NULL;
    app_context->num_procs = 0;
    app_context->num_terminated = 0;
    PMIX_CONSTRUCT(&app_context->procs, pmix_pointer_array_t);
    pmix_pointer_array_init(&app_context->procs, 1, PRTE_GLOBAL_ARRAY_MAX_SIZE, 16);
    app_context->state = PRTE_APP_STATE_UNDEF;
    app_context->first_rank = 0;
    app_context->argv = NULL;
    app_context->env = NULL;
    app_context->cwd = NULL;
    app_context->flags = 0;
    PMIX_CONSTRUCT(&app_context->attributes, pmix_list_t);
    PMIX_CONSTRUCT(&app_context->cli, pmix_cli_result_t);
}

static void prte_app_context_destructor(prte_app_context_t *app_context)
{
    int i;
    prte_proc_t *proc;

    if (NULL != app_context->app) {
        free(app_context->app);
        app_context->app = NULL;
    }

    for (i = 0; i < app_context->procs.size; i++) {
        if (NULL != (proc = (prte_proc_t *) pmix_pointer_array_get_item(&app_context->procs, i))) {
            PMIX_RELEASE(proc);
        }
    }
    PMIX_DESTRUCT(&app_context->procs);

    /* argv and env lists created by util/argv copy functions */
    if (NULL != app_context->argv) {
        PMIx_Argv_free(app_context->argv);
        app_context->argv = NULL;
    }

    if (NULL != app_context->env) {
        PMIx_Argv_free(app_context->env);
        app_context->env = NULL;
    }

    if (NULL != app_context->cwd) {
        free(app_context->cwd);
        app_context->cwd = NULL;
    }

    PMIX_LIST_DESTRUCT(&app_context->attributes);
    PMIX_DESTRUCT(&app_context->cli);
}

PMIX_CLASS_INSTANCE(prte_app_context_t, pmix_object_t, prte_app_context_construct,
                    prte_app_context_destructor);

static void prte_job_construct(prte_job_t *job)
{
    job->exit_code = 0;
    job->session = NULL;
    job->personality = NULL;
    job->schizo = NULL;
    PMIX_LOAD_NSPACE(job->nspace, NULL);
    job->session_dir = NULL;
    job->index = -1;
    job->offset = 0;
    job->apps = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(job->apps, 1, PRTE_GLOBAL_ARRAY_MAX_SIZE, 2);
    job->num_apps = 0;
    job->stdin_target = 0;
    job->total_slots_alloc = 0;
    job->num_procs = 0;
    job->procs = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(job->procs, PRTE_GLOBAL_ARRAY_BLOCK_SIZE, PRTE_GLOBAL_ARRAY_MAX_SIZE,
                            PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    job->map = NULL;
    job->bookmark = NULL;
    job->state = PRTE_JOB_STATE_UNDEF;

    job->num_mapped = 0;
    job->num_launched = 0;
    job->num_reported = 0;
    job->num_terminated = 0;
    job->num_daemons_reported = 0;
    job->num_ready_for_debug = 0;

    PMIX_LOAD_PROCID(&job->originator, NULL, PMIX_RANK_INVALID);
    /* Left unsized: the constructor uncaps max_size and set_bit grows the
     * map from nothing, so a job with no interested daemon - which is
     * most of them - carries no allocation at all. */
    PMIX_CONSTRUCT(&job->iof_daemons, pmix_bitmap_t);
    job->num_local_procs = 0;

    job->flags = 0;
    PRTE_FLAG_SET(job, PRTE_JOB_FLAG_FORWARD_OUTPUT);

    PMIX_CONSTRUCT(&job->attributes, pmix_list_t);
    PMIX_DATA_BUFFER_CONSTRUCT(&job->launch_msg);
    PMIX_CONSTRUCT(&job->children, pmix_list_t);
    PMIX_LOAD_NSPACE(job->launcher, NULL);
    job->uid = PRTE_INVALID_UID;
    job->gid = PRTE_INVALID_GID;
    job->access = NULL;
    job->target_sessions = NULL;
    job->num_target_sessions = 0;
    job->ntraces = 0;
    job->traces = NULL;
    job->traces_requested = false;
    PMIX_CONSTRUCT(&job->cli, pmix_cli_result_t);
}

static void prte_job_destruct(prte_job_t *job)
{
    prte_proc_t *proc;
    prte_app_context_t *app;
    int n;
    prte_timer_t *evtimer;
    pmix_list_t *cache = NULL;

    if (NULL == job) {
        /* probably just a race condition - just return */
        return;
    }

    prte_pmix_server_access_release_job(job);

    if (NULL != job->personality) {
        PMIx_Argv_free(job->personality);
    }

    PMIX_DESTRUCT(&job->iof_daemons);

    for (n = 0; n < job->apps->size; n++) {
        if (NULL == (app = (prte_app_context_t *) pmix_pointer_array_get_item(job->apps, n))) {
            continue;
        }
        PMIX_RELEASE(app);
    }
    PMIX_RELEASE(job->apps);

    /* release any pointers in the attributes */
    evtimer = NULL;
    if (prte_get_attribute(&job->attributes, PRTE_JOB_TIMEOUT_EVENT, (void **) &evtimer, PMIX_POINTER) &&
        NULL != evtimer) {
        prte_event_evtimer_del(evtimer->ev);
        prte_remove_attribute(&job->attributes, PRTE_JOB_TIMEOUT_EVENT);
        /* the timer is a pointer to prte_timer_t */
        PMIX_RELEASE(evtimer);
    }
    evtimer = NULL;
    if (prte_get_attribute(&job->attributes, PRTE_SPAWN_TIMEOUT_EVENT, (void **) &evtimer, PMIX_POINTER) &&
        NULL != evtimer) {
        prte_event_evtimer_del(evtimer->ev);
        prte_remove_attribute(&job->attributes, PRTE_SPAWN_TIMEOUT_EVENT);
        /* the timer is a pointer to prte_timer_t */
        PMIX_RELEASE(evtimer);
    }
    proc = NULL;
    if (prte_get_attribute(&job->attributes, PRTE_JOB_ABORTED_PROC, (void **) &proc, PMIX_POINTER) &&
        NULL != proc) {
        prte_remove_attribute(&job->attributes, PRTE_JOB_ABORTED_PROC);
        /* points to an prte_proc_t */
        PMIX_RELEASE(proc);
    }

    if (prte_get_attribute(&job->attributes, PRTE_JOB_INFO_CACHE, (void **) &cache, PMIX_POINTER) &&
        NULL != cache) {
        prte_remove_attribute(&job->attributes, PRTE_JOB_INFO_CACHE);
        PMIX_LIST_RELEASE(cache);
    }
    if (NULL != job->map) {
        PMIX_RELEASE(job->map);
        job->map = NULL;
    }

    for (n = 0; n < job->procs->size; n++) {
        if (NULL == (proc = (prte_proc_t *) pmix_pointer_array_get_item(job->procs, n))) {
            continue;
        }
        pmix_pointer_array_set_item(job->procs, n, NULL);
        PMIX_RELEASE(proc);
    }
    PMIX_RELEASE(job->procs);

    /* release the attributes */
    PMIX_LIST_DESTRUCT(&job->attributes);

    PMIX_DATA_BUFFER_DESTRUCT(&job->launch_msg);

    /* Release the child list - we retained the child jobs before adding them to the list*/
    PMIX_LIST_DESTRUCT(&job->children);

    if (NULL != job->session_dir) {
        prte_job_session_dir_finalize(job);
        if (NULL != job->session_dir) {
            free(job->session_dir);
            job->session_dir = NULL;
        }
    }

    if (NULL != prte_job_data && 0 <= job->index) {
        /* remove the job from the global array */
        pmix_pointer_array_set_item(prte_job_data, job->index, NULL);
    }
    if (NULL != job->traces) {
        PMIx_Argv_free(job->traces);
    }
    /* A session's job array holds BORROWED pointers - see prte_session_t -
     * so a job that dies while still listed there leaves the session holding
     * a dangling one, and every later walk of that array reads freed memory.
     * The job pool above is kept honest the same way, by the object removing
     * itself as it goes; do the same here rather than relying on whichever
     * state-machine path happened to run first.  check_complete_resume()
     * normally drops the entry, but it has exits that return before reaching
     * that point, and a job can be released without completing at all.
     *
     * Matched by identity, not by namespace: PMIX_CHECK_NSPACE treats an
     * empty namespace as a wildcard, and this array legitimately holds
     * not-yet-named jobs - plm_base_receive adds a spawn request to it before
     * prte_plm_base_setup_job mints the namespace - so a namespace compare
     * here can match, and clear, somebody else's entry. */
    if (NULL != job->session && NULL != job->session->jobs) {
        for (n = 0; n < job->session->jobs->size; n++) {
            if (job == (prte_job_t *) pmix_pointer_array_get_item(job->session->jobs, n)) {
                pmix_pointer_array_set_item(job->session->jobs, n, NULL);
            }
        }
    }

    /* Both the primary session and every target carry a counted reference -
     * see prte_job_t::session.  Dropping them here is what finally reclaims a
     * reservation that was torn down while this job was still running in it:
     * teardown deregisters the session and gives up the registry's reference,
     * and the last job to let go is what frees the object. */
    if (NULL != job->target_sessions) {
        for (n = 0; n < (int) job->num_target_sessions; n++) {
            if (NULL != job->target_sessions[n]) {
                PMIX_RELEASE(job->target_sessions[n]);
            }
        }
        free(job->target_sessions);
        job->target_sessions = NULL;
    }
    job->num_target_sessions = 0;
    if (NULL != job->session) {
        PMIX_RELEASE(job->session);
        job->session = NULL;
    }
    PMIX_DESTRUCT(&job->cli);
}

PMIX_CLASS_INSTANCE(prte_job_t,
                    pmix_list_item_t,
                    prte_job_construct,
                    prte_job_destruct);

static void prte_node_construct(prte_node_t *node)
{
    node->index = -1;
    node->name = NULL;
    node->rawname = NULL;
    node->aliases = NULL;
    node->daemon = NULL;
    node->available = NULL;
    node->jobcache = hwloc_bitmap_alloc();

    node->num_procs = 0;
    node->procs = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(node->procs, PRTE_GLOBAL_ARRAY_BLOCK_SIZE, PRTE_GLOBAL_ARRAY_MAX_SIZE,
                            PRTE_GLOBAL_ARRAY_BLOCK_SIZE);

    node->state = PRTE_NODE_STATE_UNKNOWN;
    node->slots = 0;
    node->slots_available = 0;
    node->slots_inuse = 0;
    node->slots_max = 0;
    node->topology = NULL;
    node->topodiff = NULL;

    node->flags = 0;
    PMIX_CONSTRUCT(&node->attributes, pmix_list_t);
    node->session = NULL;
}

static void prte_node_destruct(prte_node_t *node)
{
    int i;
    prte_proc_t *proc;

    if (NULL != node->name) {
        free(node->name);
        node->name = NULL;
    }
    if (NULL != node->rawname) {
        free(node->rawname);
        node->rawname = NULL;
    }
    if (NULL != node->aliases) {
        PMIx_Argv_free(node->aliases);
        node->aliases = NULL;
    }
    if (NULL != node->daemon) {
        node->daemon->node = NULL;
        PMIX_RELEASE(node->daemon);
        node->daemon = NULL;
    }
    if (NULL != node->available) {
        hwloc_bitmap_free(node->available);
    }
    if (NULL != node->jobcache) {
        hwloc_bitmap_free(node->jobcache);
    }
    for (i = 0; i < node->procs->size; i++) {
        if (NULL != (proc = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, i))) {
            pmix_pointer_array_set_item(node->procs, i, NULL);
            /* the proc borrows its backpointer to us, so clear it before we
             * go away - a proc can outlive its node (its job holds a
             * reference too) */
            if (proc->node == node) {
                proc->node = NULL;
            }
            PMIX_RELEASE(proc);
        }
    }
    PMIX_RELEASE(node->procs);

    /* release our reference to the topology - the topology object itself
     * lives until the last node pointing at it (and the entry in
     * prte_node_topologies) has been released */
    if (NULL != node->topology) {
        PMIX_RELEASE(node->topology);
        node->topology = NULL;
    }

    // release any diffs
    if (NULL != node->topodiff) {
        hwloc_topology_diff_destroy(node->topodiff);
    }

    /* release the attributes */
    PMIX_LIST_DESTRUCT(&node->attributes);

    /* the session backpointer is borrowed, not retained - just clear it */
    node->session = NULL;
}

PMIX_CLASS_INSTANCE(prte_node_t, pmix_list_item_t,
                    prte_node_construct, prte_node_destruct);

static void prte_proc_construct(prte_proc_t *proc)
{
    proc->name = *PRTE_NAME_INVALID;
    proc->parent = PMIX_RANK_INVALID;
    proc->pid = 0;
    proc->local_rank = PRTE_LOCAL_RANK_INVALID;
    proc->node_rank = PRTE_NODE_RANK_INVALID;
    proc->numa_rank = PRTE_LOCAL_RANK_INVALID;
    proc->app_rank = -1;
    proc->last_errmgr_state = PRTE_PROC_STATE_UNDEF;
    proc->state = PRTE_PROC_STATE_UNDEF;
    proc->app_idx = 0;
    proc->node = NULL;
    proc->obj = NULL;
    proc->cpuset = NULL;
    proc->exit_code = 0; /* Assume we won't fail unless otherwise notified */
    proc->rml_uri = NULL;
    proc->flags = 0;
    PMIX_CONSTRUCT(&proc->attributes, pmix_list_t);
}

static void prte_proc_destruct(prte_proc_t *proc)
{
    /* proc->node is a BORROWED backpointer - the node is owned by
     * prte_node_pool (and by any job map that retained it), and it is
     * cleared by prte_node_destruct on the procs it knows about. Retaining
     * it here would form a reference cycle with node->daemon /
     * node->procs, which both hold real references: neither object could
     * then ever reach a zero count, so neither destructor would run and
     * every node and proc would leak. */
    proc->node = NULL;
    if (NULL != proc->cpuset) {
        free(proc->cpuset);
        proc->cpuset = NULL;
    }
    if (NULL != proc->rml_uri) {
        free(proc->rml_uri);
        proc->rml_uri = NULL;
    }

    PMIX_LIST_DESTRUCT(&proc->attributes);
}

PMIX_CLASS_INSTANCE(prte_proc_t, pmix_list_item_t,
                    prte_proc_construct, prte_proc_destruct);

static void prte_job_map_construct(prte_job_map_t *map)
{
    map->mapping = 0;
    map->ranking = 0;
    map->binding = 0;
    map->rtos_set = false;
    map->num_new_daemons = 0;
    map->daemon_vpid_start = PMIX_RANK_INVALID;
    map->num_nodes = 0;
    map->nodes = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(map->nodes, PRTE_GLOBAL_ARRAY_BLOCK_SIZE, PRTE_GLOBAL_ARRAY_MAX_SIZE,
                            PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
}

static void prte_job_map_destruct(prte_job_map_t *map)
{
    int32_t i;
    prte_node_t *node;

    for (i = 0; i < map->nodes->size; i++) {
        if (NULL != (node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, i))) {
            PMIX_RELEASE(node);
            pmix_pointer_array_set_item(map->nodes, i, NULL);
        }
    }
    PMIX_RELEASE(map->nodes);
}

PMIX_CLASS_INSTANCE(prte_job_map_t, pmix_object_t,
                    prte_job_map_construct, prte_job_map_destruct);

static void prte_attr_cons(prte_attribute_t *p)
{
    p->key = 0;
    p->local = true; // default to local-only data
    memset(&p->data, 0, sizeof(p->data));
}
static void prte_attr_des(prte_attribute_t *p)
{
    PMIX_VALUE_DESTRUCT(&p->data);
}
PMIX_CLASS_INSTANCE(prte_attribute_t, pmix_list_item_t,
                    prte_attr_cons, prte_attr_des);

static void tcon(prte_topology_t *t)
{
    t->topo = NULL;
}
static void tdes(prte_topology_t *t)
{
    if (NULL != t->topo) {
        /* the root carries a topology summary, but placement also attaches
         * a counter object to every object it considers - all of them have
         * to go back before hwloc frees the objects holding them */
        prte_hwloc_base_release_userdata(t->topo);
        hwloc_topology_destroy(t->topo);
    }
}
PMIX_CLASS_INSTANCE(prte_topology_t, pmix_object_t,
                    tcon, tdes);

static void session_con(prte_session_t *s)
{
    s->flags = 0;
    s->index = -1;
    s->session_id = UINT32_MAX;
    s->user_refid = NULL;
    s->alloc_refid = NULL;
    s->alloc_module = NULL;
    memset(&s->timeout, 0, sizeof(struct timeval));
    s->expires = 0;
    s->timer = NULL;
    s->results = NULL;
    s->nresults = 0;
    s->nodes = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(s->nodes, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                            PRTE_GLOBAL_ARRAY_MAX_SIZE,
                            PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    s->jobs = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(s->jobs, PRTE_GLOBAL_ARRAY_BLOCK_SIZE,
                            PRTE_GLOBAL_ARRAY_MAX_SIZE,
                            PRTE_GLOBAL_ARRAY_BLOCK_SIZE);
    PMIX_LOAD_NSPACE(s->owner, NULL);
    s->owner_job = NULL;
    PMIX_LOAD_PROCID(&s->requestor, NULL, PMIX_RANK_INVALID);
    PMIX_LOAD_PROCID(&s->requested_by, NULL, PMIX_RANK_INVALID);
    s->requested_cmd = NULL;
    s->owner_uid = PRTE_INVALID_UID;
    s->owner_gid = PRTE_INVALID_GID;
    s->inheritance = PRTE_INHERIT_DEFAULT_VALUE;
    s->acquisition = 0;
    memset(&s->granted, 0, sizeof(struct timeval));
    memset(&s->submitted, 0, sizeof(struct timeval));
}
static void session_des(prte_session_t *s)
{
    int n;
    prte_node_t *nd;
    prte_job_t *job;

    /* notify the RAS so it can release the underlying allocation */
    prte_ras_base_release_allocation(s);

    /* disarm the session time limit, if one was in force - the event holds a
     * bare pointer to us and would fire on freed memory */
    if (NULL != s->timer) {
        prte_event_evtimer_del(s->timer->ev);
        PMIX_RELEASE(s->timer);
        s->timer = NULL;
    }
    if (NULL != s->results) {
        PMIX_INFO_FREE(s->results, s->nresults);
        s->results = NULL;
        s->nresults = 0;
    }

    if (NULL != s->user_refid) {
        free(s->user_refid);
    }
    if (NULL != s->alloc_refid) {
        free(s->alloc_refid);
    }
    if (NULL != s->alloc_module) {
        free(s->alloc_module);
    }
    if (NULL != s->requested_cmd) {
        free(s->requested_cmd);
    }

    for (n=0; n < s->nodes->size; n++) {
        nd = (prte_node_t*)pmix_pointer_array_get_item(s->nodes, n);
        if (NULL != nd) {
            /* The node's session backpointer is borrowed, so it does not keep
             * us alive - which means a node that survives this release (the
             * global pool holds its own reference) would be left pointing at
             * freed memory. Clear it while the node is still here. Must come
             * BEFORE the release, which may be the node's last. */
            if (nd->session == s) {
                nd->session = NULL;
            }
            pmix_pointer_array_set_item(s->nodes, n, NULL);
            PMIX_RELEASE(nd);
        }
    }
    PMIX_RELEASE(s->nodes);

    /* Unlike the node array, s->jobs holds BORROWED references: a job is
     * added to it without a retain and removed from it without a release
     * when the job terminates. A job's lifetime is governed by the global
     * job pool, not by the session it ran in, so releasing here would drop
     * a reference this session never took. */
    for (n=0; n < s->jobs->size; n++) {
        job = (prte_job_t*)pmix_pointer_array_get_item(s->jobs, n);
        if (NULL != job) {
            pmix_pointer_array_set_item(s->jobs, n, NULL);
        }
    }
    PMIX_RELEASE(s->jobs);

    /* balance the PMIX_RETAIN taken in create_reservation */
    if (NULL != s->owner_job) {
        PMIX_RELEASE(s->owner_job);
        s->owner_job = NULL;
    }
    // remove this from the global array, if it still exists - a session
    // whose last reference is released after prte_sessions itself has
    // already been torn down (e.g. a ras component's finalize, which
    // runs after prte_finalize's own session sweep) has nothing to clear
    if (0 <= s->index && NULL != prte_sessions) {
        pmix_pointer_array_set_item(prte_sessions, s->index, NULL);
    }
}
/* The parent class here has to be pmix_object_t, because that is what
 * prte_session_t actually embeds. Declaring pmix_list_item_t made the class
 * system run pmix_list_item_t's constructor and destructor over a struct
 * that has no room for one: next/prev and the debug bookkeeping land on top
 * of the session's own leading fields. The constructor damage is masked
 * because session_con runs afterwards and rewrites those fields, but the
 * destructor is not - pmix_list_item_destruct asserts that the item is not
 * still linked into a list, and reads that "refcount" out of the middle of
 * the session's own data. Releasing any session under a debug PMIx
 * therefore aborted the process; it went unnoticed only because the one
 * session that always exists, prte_default_session, is never released.
 * A session lives in prte_sessions (a pointer array) and is never placed on
 * a pmix_list_t, so it needs nothing pmix_list_item_t provides. */
PMIX_CLASS_INSTANCE(prte_session_t,
                    pmix_object_t,
                    session_con, session_des);

static void pscon(prte_pset_t *p)
{
    p->name = NULL;
    p->members = NULL;
    p->num_members = 0;
    p->flags = PRTE_PSET_FLAG_NONE;
    p->idx = 0;
}
static void psdes(prte_pset_t *p)
{
    if (NULL != p->name) {
        free(p->name);
    }
    if (NULL != p->members) {
        free(p->members);
    }
}

PMIX_CLASS_INSTANCE(prte_pset_t, pmix_list_item_t, pscon, psdes);


/* PRTE SETOP */
static void prte_setop_con(prte_setop_t *setop){
    setop->op = PMIX_PSETOP_NULL;
    setop->alloc_id = NULL;
    setop->idx = -1;
    setop->state = PRTE_SETOP_STATE_UNDEF;
    setop->input_names = NULL;
    setop->n_input_names = 0;
    setop->output_names = NULL;
    setop->n_output_names = 0;
    setop->col = NULL;
    setop->n_col = 0;
    setop->set_info_arrays = NULL;
    setop->nset_info_arrays = 0;
    setop->n_procs_launch = 0;
    setop->n_procs_term = 0;
    setop->n_procs_launched = 0;
    setop->n_procs_terminated = 0;
    setop->error_code = PMIX_SUCCESS;
    setop->shrink_dvm = false;
    setop->finalize_queued = false;
    PMIX_LOAD_NSPACE(setop->nspace, NULL);
    PMIX_CONSTRUCT(&setop->attributes, pmix_list_t);
}
static void prte_setop_des(prte_setop_t *setop){
    size_t n;

    if(NULL != setop->alloc_id){
        free(setop->alloc_id);
    }

    if(0 < setop->nset_info_arrays && NULL != setop->set_info_arrays){
        for(n = 0; n < setop->nset_info_arrays; n++){
            PMIX_DATA_ARRAY_DESTRUCT(&setop->set_info_arrays[n]);    
        }
        free(setop->set_info_arrays);
    }
    if(0 < setop->n_col && NULL != setop->col){
        PMIX_INFO_FREE(setop->col, setop->n_col);
    }
    if(0 < setop->n_output_names && NULL != setop->output_names){
        PMIx_Argv_free(setop->output_names);
    }
    if(0 < setop->n_input_names && NULL != setop->input_names){
        PMIx_Argv_free(setop->input_names);
    }
    PMIX_LIST_DESTRUCT(&setop->attributes);
}
PMIX_CLASS_INSTANCE(prte_setop_t, pmix_list_item_t, prte_setop_con, prte_setop_des);

#if PRTE_PICKY_COMPILERS
void prte_hide_unused_params(int x, ...)
{
    va_list ap;
    (void)x;
    va_start(ap, x);
    va_end(ap);
}
#endif
