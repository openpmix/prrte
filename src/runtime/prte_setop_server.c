/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2012-2016 Los Alamos National Security, LLC.
 *                         All rights reserved
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017-2018 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2022 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <string.h>
#include <unistd.h>

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "src/class/pmix_pointer_array.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/util/name_fns.h"

#include "src/mca/state/base/base.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/mca/odls/base/base.h"
#include "src/mca/ras/base/base.h"

#include "src/runtime/prte_setop_server.h"

static int alloc_counter = 0;
static int dummy_name_ctr = 0;
static char *prte_pset_base_name = "prrte://base_name/";
static pmix_list_t *highest_rank_ever_list = NULL;
static pmix_list_t *delayed_requests;
/* Failed procs removed from their job. PSets keep listing them after their
 * proc objects are gone, so the failure has to be remembered here. */
static pmix_proc_t *removed_failed_procs = NULL;
static size_t num_removed_failed_procs = 0;

/* One record per input PSet an FT op was applied on, see prte_setop_ft_resolve() */
typedef struct {
    char *input;
    char *policy;
    char *alloc_id;
    char **outputs;      /* output names, output 0 is the result */
    char *output_list;   /* the same, comma separated as sent to the requester */
    bool ready;          /* the op reached PENDING */
    pmix_list_t waiting; /* prte_pmix_server_req_t asking for the op before that */
} prte_setop_ft_record_t;
static prte_setop_ft_record_t **ft_records = NULL;
static size_t num_ft_records = 0;

static bool initialized = false;
static int prte_setop_server_output = -1;
static int prte_setop_server_verbosity = -1;

void prte_setop_alloc_request_cbfunc(pmix_status_t status, pmix_info_t info[], size_t ninfo, void *cbdata, pmix_release_cbfunc_t release_fn, void *release_cbdata);
static void prte_setop_alloc_request_apply(int sd, short args, void *cbdata);
static void prte_setops_free(prte_setop_t *setops, size_t num_setops);
static pmix_status_t psetop_ft_get_dead(prte_pset_t *input, pmix_info_t *info, size_t ninfo,
                                        pmix_proc_t **dead, size_t *ndead);
static void ft_record_free(prte_setop_ft_record_t *rec);

/************************
 * Server Functions 
*************************/
void prte_setop_server_init(){
    prte_pset_t *pset;

    if (initialized) {
        return;
    }
    initialized = true;

    highest_rank_ever_list = PMIX_NEW(pmix_list_t);
    delayed_requests = PMIX_NEW(pmix_list_t);

    /* register a verbosity */
    prte_setop_server_verbosity = -1;
    (void) pmix_mca_base_var_register("prte", "prte", "setop", "server_verbose",
                                      "Debug verbosity for PRTE setop server",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &prte_setop_server_verbosity);
    if (0 <= prte_setop_server_verbosity) {
        prte_setop_server_output = pmix_output_open(NULL);
        pmix_output_set_verbosity(prte_setop_server_output, prte_setop_server_verbosity);
    }

    /* Create the NULL PSet for job launches */
    pset = PMIX_NEW(prte_pset_t);
    pset->name = strdup("");
    strcpy(pset->range_specifier, prte_default_session->alloc_refid);
    PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_RANGE_SESSION);
    PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_NULL);
    if(PRTE_SUCCESS != prte_set_pset_object(pset)){
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
    }
    PMIx_server_define_process_set(NULL, 0, "");
}

bool prte_setop_server_initialized(){
    return initialized;
}

void prte_setop_server_close(){

    if (!initialized) {
        return;
    }
    initialized = false;

    PMIX_RELEASE(highest_rank_ever_list);
    PMIX_RELEASE(delayed_requests);
    free(removed_failed_procs);
    removed_failed_procs = NULL;
    num_removed_failed_procs = 0;
    while (0 < num_ft_records) {
        ft_record_free(ft_records[--num_ft_records]);
    }
    free(ft_records);
    ft_records = NULL;
}

pmix_status_t prte_setop_server_record_failed_proc(const pmix_proc_t *proc){
    pmix_proc_t *procs;

    procs = realloc(removed_failed_procs, (num_removed_failed_procs + 1) * sizeof(pmix_proc_t));
    if(NULL == procs){
        return PMIX_ERR_NOMEM;
    }
    removed_failed_procs = procs;
    PMIX_XFER_PROCID(&removed_failed_procs[num_removed_failed_procs], proc);
    ++num_removed_failed_procs;
    return PMIX_SUCCESS;
}

static bool prte_setop_server_is_removed_failed_proc(const pmix_proc_t *proc){
    size_t n;

    for(n = 0; n < num_removed_failed_procs; n++){
        if(PMIX_CHECK_PROCID(&removed_failed_procs[n], proc)){
            return true;
        }
    }
    return false;
}

static void prte_setop_server_delay_request(prte_pmix_server_req_t *req){
    pmix_list_append(delayed_requests, &req->super);
}

/******************************
 * FT records
 *
 * Every member of an FT op's input PSet may request the op, also after it was
 * finalized, and all of them get the same outputs. The first request is
 * applied and leaves a record on its input PSet. Later requests on that PSet
 * are answered from the record instead of being applied again. The record
 * outlives the op, so no member has to learn the outputs from another.
 ******************************/
static const char *prte_setop_ft_policy(prte_setop_t *setop)
{
    size_t n;

    for (n = 0; n < setop->n_col; ++n) {
        if (PMIX_CHECK_KEY(&setop->col[n], PMIX_PSETOP_FT_POLICY)
            && PMIX_STRING == setop->col[n].value.type) {
            return setop->col[n].value.data.string;
        }
    }
    return NULL;
}

static prte_setop_ft_record_t *ft_record_by_input(const char *input)
{
    size_t n;

    for (n = 0; n < num_ft_records; ++n) {
        if (0 == strcmp(ft_records[n]->input, input)) {
            return ft_records[n];
        }
    }
    return NULL;
}

static prte_setop_ft_record_t *ft_record_by_alloc_id(const char *alloc_id)
{
    size_t n;

    for (n = 0; NULL != alloc_id && n < num_ft_records; ++n) {
        if (0 == strcmp(ft_records[n]->alloc_id, alloc_id)) {
            return ft_records[n];
        }
    }
    return NULL;
}

static void ft_record_free(prte_setop_ft_record_t *rec)
{
    if (NULL == rec) {
        return;
    }
    free(rec->input);
    free(rec->policy);
    free(rec->alloc_id);
    PMIx_Argv_free(rec->outputs);
    free(rec->output_list);
    PMIX_LIST_DESTRUCT(&rec->waiting);
    free(rec);
}

static void ft_record_remove(prte_setop_ft_record_t *rec)
{
    size_t n;

    for (n = 0; n < num_ft_records; ++n) {
        if (ft_records[n] == rec) {
            ft_records[n] = ft_records[--num_ft_records];
            return;
        }
    }
}

/* Record an FT op once its outputs are defined */
static pmix_status_t ft_record_add(prte_setop_t *setop)
{
    prte_setop_ft_record_t *rec, **tmp;
    const char *policy = prte_setop_ft_policy(setop);
    pmix_status_t rc;
    size_t n;

    if (NULL == policy || NULL == setop->alloc_id || 1 != setop->n_input_names
        || 0 == setop->n_output_names) {
        return PMIX_ERR_BAD_PARAM;
    }
    rec = calloc(1, sizeof(*rec));
    if (NULL == rec) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_CONSTRUCT(&rec->waiting, pmix_list_t);
    rec->input = strdup(setop->input_names[0]);
    rec->policy = strdup(policy);
    rec->alloc_id = strdup(setop->alloc_id);
    for (n = 0; n < setop->n_output_names; ++n) {
        PMIx_Argv_append_nosize(&rec->outputs, setop->output_names[n]);
    }
    rc = prte_setops_get_ouput_list(setop, 1, &rec->output_list);
    tmp = realloc(ft_records, (num_ft_records + 1) * sizeof(*ft_records));
    if (PMIX_SUCCESS != rc || NULL == tmp || NULL == rec->input || NULL == rec->policy
        || NULL == rec->alloc_id || NULL == rec->outputs) {
        if (NULL != tmp) {
            ft_records = tmp;
        }
        ft_record_free(rec);
        return PMIX_SUCCESS != rc ? rc : PMIX_ERR_NOMEM;
    }
    ft_records = tmp;
    ft_records[num_ft_records++] = rec;
    pmix_output_verbose(5, prte_setop_server_output,
        "%s ft_record_add: FT op %s on PSet '%s' recorded with outputs %s",
        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), rec->alloc_id, rec->input, rec->output_list);
    return PMIX_SUCCESS;
}

/* Answer a request that was not applied and release it. On success it gets
 * the outputs of `rec`, as the requester of that op did. */
static void ft_request_answer(prte_pmix_server_req_t *req, pmix_status_t status,
                              prte_setop_ft_record_t *rec)
{
    prte_pmix_server_op_caddy_t *caddy;

    if (NULL != req->infocbfunc) {
        if (PMIX_SUCCESS == status) {
            caddy = PMIX_NEW(prte_pmix_server_op_caddy_t);
            caddy->ninfo = 2;
            PMIX_INFO_CREATE(caddy->info, 2);
            PMIX_INFO_LOAD(&caddy->info[0], PMIX_ALLOC_ID, rec->alloc_id, PMIX_STRING);
            PMIX_INFO_LOAD(&caddy->info[1], PMIX_PSETOP_OUTPUT, rec->output_list, PMIX_STRING);
            req->infocbfunc(PMIX_SUCCESS, caddy->info, caddy->ninfo, req->cbdata,
                            info_cb_release, (void *) caddy);
        } else {
            req->infocbfunc(status, NULL, 0, req->cbdata, NULL, NULL);
        }
    }
    prte_setops_free((prte_setop_t *) req->data, req->sz);
    req->data = NULL;
    req->sz = 0;
    PMIX_RELEASE(req);
}

/* Decide whether an FT request is applied. A request on a PSet without a
 * record is applied (return false). Otherwise it has to ask for the recorded
 * op: the same policy, and the same output names if it gives any. If it gives
 * none, the records are followed from its input to the newest result (IGNORE
 * keeps its input as result, which ends the chain):
 * - The newest result has failed members: they are new failures, so the
 *   request becomes an FT op on that result (return false).
 * - Otherwise it gets the outputs of the last op on the way: right away if
 *   that op reached PENDING, else once it does (prte_setop_ft_progress).
 * Returns true if the request was answered or waits. */
static bool prte_setop_ft_resolve(prte_pmix_server_req_t *req)
{
    prte_setop_t *setop = (prte_setop_t *) req->data;
    prte_setop_ft_record_t *rec, *next;
    pmix_proc_t *dead = NULL;
    prte_pset_t *pset;
    const char *policy;
    size_t n, ndead = 0;
    pmix_status_t rc;
    char *input;

    if (1 != req->sz || PMIX_PSETOP_FT != setop->op || 1 != setop->n_input_names
        || NULL == (policy = prte_setop_ft_policy(setop))
        || NULL == (rec = ft_record_by_input(setop->input_names[0]))) {
        return false;
    }

    if (0 != strcmp(policy, rec->policy)) {
        pmix_output_verbose(5, prte_setop_server_output,
            "%s prte_setop_ft_resolve: FT op %s on PSet '%s' has policy %s, request asks for %s",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), rec->alloc_id, rec->input, rec->policy, policy);
        ft_request_answer(req, PMIX_ERR_BAD_PARAM, NULL);
        return true;
    }

    if (0 < setop->n_output_names) {
        /* Explicit names ask for exactly the recorded op */
        if ((size_t) PMIx_Argv_count(rec->outputs) != setop->n_output_names) {
            ft_request_answer(req, PMIX_ERR_BAD_PARAM, NULL);
            return true;
        }
        for (n = 0; n < setop->n_output_names; ++n) {
            if (0 != strcmp(rec->outputs[n], setop->output_names[n])) {
                ft_request_answer(req, PMIX_ERR_BAD_PARAM, NULL);
                return true;
            }
        }
    } else {
        while (0 != strcmp(rec->outputs[0], rec->input)
               && NULL != (next = ft_record_by_input(rec->outputs[0]))) {
            rec = next;
        }
        if (0 != strcmp(rec->outputs[0], rec->input)
            && NULL != (pset = prte_get_pset_object(rec->outputs[0]))) {
            rc = psetop_ft_get_dead(pset, setop->col, setop->n_col, &dead, &ndead);
            free(dead);
            if (PMIX_SUCCESS != rc) {
                ft_request_answer(req, rc, NULL);
                return true;
            }
            if (0 < ndead) {
                pmix_output_verbose(5, prte_setop_server_output,
                    "%s prte_setop_ft_resolve: FT request on PSet '%s' applied to its newest result '%s', which has %ld failed procs",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setop->input_names[0], rec->outputs[0], ndead);
                if (NULL == (input = strdup(rec->outputs[0]))) {
                    ft_request_answer(req, PMIX_ERR_NOMEM, NULL);
                    return true;
                }
                free(setop->input_names[0]);
                setop->input_names[0] = input;
                return false;
            }
        }
    }

    pmix_output_verbose(5, prte_setop_server_output,
        "%s prte_setop_ft_resolve: FT request on PSet '%s' gets the outputs %s of FT op %s (%s)",
        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setop->input_names[0], rec->output_list,
        rec->alloc_id, rec->ready ? "now" : "once it is pending");
    if (rec->ready) {
        ft_request_answer(req, PMIX_SUCCESS, rec);
    } else {
        pmix_list_append(&rec->waiting, &req->super);
    }
    return true;
}

/* Called when an FT op reaches PENDING, FINALIZED or ERROR. Once it is
 * pending, the requests waiting for it get its outputs. If it failed, its
 * record goes and the waiting requests are applied anew: the first becomes
 * the new op, the others wait for that one. */
static void prte_setop_ft_progress(prte_setop_t *setop)
{
    prte_setop_ft_record_t *rec;
    prte_pmix_server_req_t *req;

    if (PMIX_PSETOP_FT != setop->op || NULL == (rec = ft_record_by_alloc_id(setop->alloc_id))) {
        return;
    }
    if (PRTE_SETOP_STATE_ERROR == setop->state) {
        ft_record_remove(rec);
        while (NULL != (req = (prte_pmix_server_req_t *) pmix_list_remove_first(&rec->waiting))) {
            prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE,
                           prte_setop_alloc_request_apply, req);
            PMIX_POST_OBJECT(req);
            prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
        }
        ft_record_free(rec);
        return;
    }
    if (PRTE_SETOP_STATE_PENDING != setop->state
        && PRTE_SETOP_STATE_IN_FINALIZATION != setop->state
        && PRTE_SETOP_STATE_FINALIZED != setop->state) {
        return;
    }
    rec->ready = true;
    while (NULL != (req = (prte_pmix_server_req_t *) pmix_list_remove_first(&rec->waiting))) {
        ft_request_answer(req, PMIX_SUCCESS, rec);
    }
}


/* Send request reponses, start delayed requests or delete finished reqs if possible */
void prte_setop_server_progress(prte_setop_t *setops, size_t num_setops){
    prte_pmix_server_req_t *req, *req_delayed, *req2;
    prte_setop_t *req_setops;
    pmix_status_t rc;
    prte_pmix_server_op_caddy_t *caddy;
    int i, j, n_deps;
    size_t n, k;
    bool found, done, error, pending;
    char *tmp;
    char ** deps, **new_deps;

    for(n = 0; n < num_setops; n++){
        /* Requests that asked for this FT op after it was applied */
        prte_setop_ft_progress(&setops[n]);
    pmix_output_verbose(10, prte_setop_server_output,
                            "%s setop_server_progress: SetOp %s state %d\n",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setops[n].alloc_id,
                            setops[n].state);
        /* Check if we need to send a response for the request */
        for(i = 0; i < prte_pmix_server_globals.local_reqs.size; i++){
            req = pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, i);
            if(NULL == req || 0 == req->sz){
                continue;
            }
            req_setops = (prte_setop_t *) req->data;

            error = false;
            found = false;
            pending = false;
            done = true;
            for(k = 0; k < req->sz; k++){
                if(0 == strcmp(req_setops[k].alloc_id, setops[n].alloc_id)){
                    found = true;
                }
                if( req_setops[k].state != PRTE_SETOP_STATE_PENDING &&
                    req_setops[k].state != PRTE_SETOP_STATE_ERROR && 
                    req_setops[k].state != PRTE_SETOP_STATE_FINALIZED )
                {
                    done = false;
                }
                if(req_setops[k].state == PRTE_SETOP_STATE_ERROR){
                    error = true;
                }
                if(req_setops[k].state == PRTE_SETOP_STATE_PENDING){
                    pending = true;
                }
            }

            pmix_output_verbose(101, prte_setop_server_output, 
                            "%s setop_server_progress: SetOp %s found %d done %d error %d\n",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setops[n].alloc_id, found, done, error);
            /* Request does not contain setop or is not yet done */
            if(!found || !done){
                continue;
            }

            /* Req is done. Flag for deletion */
            if(!pending){
                req->flag = true;
            }

            /* Setop request has not yet been answered */
            if(!req->inprogress){
                /* Report an error */
                if(error){
                    if(NULL != req->infocbfunc){
                        req->inprogress = true;
                        /* TODO: store error code in setop */
                        req->infocbfunc(setops[n].error_code, NULL, 0, req->cbdata, NULL, NULL);
                    }
                    continue;
                /* Report results */
                }else{
                    rc = prte_setops_get_ouput_list(req_setops, req->sz, &tmp);
                    if(rc != PMIX_SUCCESS){
                        if(NULL != req->infocbfunc){
                            req->infocbfunc(rc, NULL, 0, req->cbdata, NULL, NULL);
                        }
                        return;
                    }

                    /* Send the response */
                    if(NULL != req->infocbfunc){
                        caddy = PMIX_NEW(prte_pmix_server_op_caddy_t);
                        caddy->ninfo = 2;
                        PMIX_INFO_CREATE(caddy->info, 2);
                        PMIX_INFO_LOAD(&caddy->info[0], PMIX_ALLOC_ID, setops[0].alloc_id, PMIX_STRING);
                        PMIX_INFO_LOAD(&caddy->info[1], PMIX_PSETOP_OUTPUT, tmp, PMIX_STRING);
                        free(tmp);
                    
                        pmix_output_verbose(10, prte_setop_server_output, 
                            "%s setop_server_progress: Sending response alloc_id=%s, output=%s\n",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), caddy->info[0].value.data.string,
                            caddy->info[1].value.data.string);
                        /* req will be released during setop finalization */
                        req->inprogress = true;
                        req->infocbfunc(PMIX_SUCCESS, caddy->info, caddy->ninfo, req->cbdata, info_cb_release, (void*) caddy);
                    }
                }
            }
        }
    }

    /* Delete all reqs that were flagged for deletion */
    for(i = 0; i < prte_pmix_server_globals.local_reqs.size; i++){
        req = pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, i);
        if(NULL == req || 0 == req->sz || !req->flag){
            continue;
        }

        req_setops = (prte_setop_t *) req->data;

        /* Update delayed requests that depend on this setop */
        PMIX_LIST_FOREACH_SAFE(req_delayed, req2, delayed_requests, prte_pmix_server_req_t){
            deps = PMIx_Argv_split(req_delayed->cmdline, ',');
            n_deps = PMIx_Argv_count(deps);
            new_deps = NULL;
            found = false;
            for(j = 0; j < n_deps; j++){
                if(0 == strcmp(deps[j], req_setops[0].alloc_id)){
                    found = true;
                }else{
                    PMIx_Argv_append_nosize(&new_deps, deps[j]);
                }
            }
            if(found){
                if(NULL == new_deps){
                    pmix_output_verbose(10, prte_setop_server_output, 
                        "%s setop_server_progress: Starting delayed request \n",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
                    pmix_list_remove_item(delayed_requests, &req_delayed->super);
                    prte_event_set(prte_event_base, &req_delayed->ev, -1, PRTE_EV_WRITE, prte_setop_alloc_request_apply, req_delayed);
                    PMIX_POST_OBJECT(req_delayed);
                    prte_event_active(&req_delayed->ev, PRTE_EV_WRITE, 1);
                }else{
                    /* the delayed request's dependency list shrinks, not ours */
                    free(req_delayed->cmdline);
                    req_delayed->cmdline = PMIx_Argv_join(new_deps, ',');
                }
            }
            PMIX_ARGV_FREE(new_deps);
        }
        

        pmix_output_verbose(10, prte_setop_server_output, 
            "%s setop_server_progress: Releasing request with alloc_id=%s\n",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req_setops[0].alloc_id);

        /* Release the request and associated setops */
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        for(n = 0; n < req->sz; n++){
            (void*)prte_remove_setop_object(req_setops[n].alloc_id);
            PMIX_DESTRUCT(&req_setops[n]);
        }
        free(req->data);
        req->data = NULL;
        PMIX_RELEASE(req);
    }
}

/************************
 * JOB UTILITIES 
*************************/
static int get_available_slots(prte_node_t *node, char ** nodes_add, int num_nodes_add, char ** ppr, char *allocation_granularity){
    bool found = false;
    int i, slots_allowed = node->slots;

    /* Check if node is contained in nodes_add if provided */
    if(0 < num_nodes_add){
        for(i = 0; i < num_nodes_add; i++){
            if(0 == strcmp(nodes_add[i], node->name)){
                found = true;
                /* Did they specify procs per node? */
                if(NULL != ppr){
                    slots_allowed = atoi(ppr[i]);
                }
                break;
            }
        }
        if(!found){
            return 0;
        }
    }
    if(0 == strcmp("node", allocation_granularity)){
        if(node->slots_inuse == 0){
            return MIN(node->slots, slots_allowed);
        }
    }else if(0 == strcmp("slot", allocation_granularity)){
        if(node->slots != node->slots_inuse){
            return MIN(node->slots - node->slots_inuse, slots_allowed);
        }
    }
    return 0;
}

/* TODO: This should be a job attribute */
pmix_status_t set_highest_job_rank(pmix_nspace_t nspace, pmix_rank_t highest_rank){
    prte_info_item_t *info = NULL;

    if(NULL == highest_rank_ever_list){
        return PMIX_ERR_INIT;
    }
    PMIX_LIST_FOREACH(info, highest_rank_ever_list, prte_info_item_t){
        if(PMIX_CHECK_KEY(&info->info, nspace)){
            PMIX_VALUE_LOAD(&info->info.value, &highest_rank, PMIX_PROC_RANK);
            return PMIX_SUCCESS;
        }
    }

    info = PMIX_NEW(prte_info_item_t);

    PMIX_INFO_LOAD(&info->info, nspace, &highest_rank, PMIX_PROC_RANK);
    pmix_list_append(highest_rank_ever_list, &info->super);
    return PMIX_SUCCESS;
}

static pmix_status_t get_highest_job_rank(pmix_nspace_t nspace, pmix_rank_t *highest_rank){
    prte_info_item_t *info = NULL;

    if(NULL == highest_rank_ever_list){
        return PMIX_ERR_INIT;
    }
    PMIX_LIST_FOREACH(info, highest_rank_ever_list, prte_info_item_t){
        if(PMIX_CHECK_KEY(&info->info, nspace)){
            *highest_rank = info->info.value.data.rank;
            return PMIX_SUCCESS;
        }
    }
    return PMIX_ERR_NOT_FOUND;
}


/****************************
 * PSet Functions 
 ****************************/
pmix_alloc_directive_t prte_pset_get_op(prte_pset_t *pset){
    if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_ADD)){
        return PMIX_PSETOP_ADD;
    }
    else if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_SUB)){
        return PMIX_PSETOP_SUB;
    }
    else if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_REPLACE)){
        return PMIX_PSETOP_REPLACE;
    }
    else if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_UNION)){
        return PMIX_PSETOP_UNION;
    }
    else if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_DIFFERENCE)){
        return PMIX_PSETOP_DIFFERENCE;
    }
    else if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_INTERSECTION)){
        return PMIX_PSETOP_INTERSECTION;
    }
    else if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_DEFINE)){
        return PMIX_PSETOP_DEFINE;
    }
    else if(PRTE_FLAG_TEST(pset, PRTE_PSET_FLAG_SPLIT)){
        return PMIX_PSETOP_SPLIT;
    }

    return PMIX_PSETOP_NULL;
}

static void prte_pset_set_flags(prte_pset_t *pset, pmix_alloc_directive_t op){
    switch(op){
        case PMIX_PSETOP_NULL:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_ORIGIN);
            return;
        case PMIX_PSETOP_ADD:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_ADD);
            return;
        case PMIX_PSETOP_SUB:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_SUB);
            return;
        case PMIX_PSETOP_REPLACE:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_REPLACE);
            return;
        case PMIX_PSETOP_UNION:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_UNION);
            return;
        case PMIX_PSETOP_DIFFERENCE:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_DIFFERENCE);
            return;
        case PMIX_PSETOP_INTERSECTION:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_INTERSECTION);
            return;
        case PMIX_PSETOP_DEFINE:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_DEFINE);
            return;
        case PMIX_PSETOP_SPLIT:
            PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_SPLIT);
            return;
    }
}

pmix_status_t prte_pset_define( char * pset_name, pmix_proc_t *procs, size_t nprocs, 
                                pmix_alloc_directive_t op, pmix_nspace_t nspace, size_t index){
    
    prte_pset_t *pset;
    prte_daemon_cmd_flag_t cmmnd;
    pmix_data_buffer_t *buf;
    pmix_status_t rc;

    pmix_output_verbose(5, prte_setop_server_output, 
        "%s Defining PSet '%s' in nspace '%s' with %ld procs for op %d index %ld",
        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), pset_name, nspace, nprocs, op, index);
    
    /* add the pset to our server globals */
    if(NULL == (pset = prte_get_pset_object(pset_name))){
        
        pset = PMIX_NEW(prte_pset_t);
        pset->name = strdup(pset_name);
        pset->num_members = nprocs;
        /* Set the range for this PSet to the clients namespace*/
        strcpy(pset->range_specifier, nspace);

        PRTE_FLAG_SET(pset, PRTE_PSET_FLAG_RANGE_NAMESPACE);
        /* Set the flag to indicate the operation that created this PSet */
        if(PMIX_PSETOP_GROW == op){
            prte_pset_set_flags(pset, 0 == index ? PMIX_PSETOP_ADD : PMIX_PSETOP_UNION);
        }else if(PMIX_PSETOP_SHRINK == op){
            prte_pset_set_flags(pset, 0 == index ? PMIX_PSETOP_SUB : PMIX_PSETOP_DIFFERENCE);
        }else if(PMIX_PSETOP_REPLACE == op){
            prte_pset_set_flags(pset, 1 > index ? PMIX_PSETOP_SUB : 2 > index ? PMIX_PSETOP_ADD :  PMIX_PSETOP_REPLACE);
        }else if(PMIX_PSETOP_FT == op && 1 == index){
            prte_pset_set_flags(pset, PMIX_PSETOP_SUB);
        }else if(PMIX_PSETOP_FT == op && 2 == index){
            /* FT output order is result, dead, added. Newcomers discover their
             * launch PSet through its ADD flag and source operation. */
            prte_pset_set_flags(pset, PMIX_PSETOP_ADD);
        }else{
            prte_pset_set_flags(pset, op);
        }


        /* insert the membership */
        PMIX_PROC_CREATE(pset->members, pset->num_members);
        memcpy(pset->members, procs, nprocs * sizeof(pmix_proc_t));
        pmix_pointer_array_add(prte_psets, pset);
        /* also pass it down to the pmix_server */
        PMIx_server_define_process_set(procs, nprocs, pset_name);
    }

    // goes to all daemons
    PMIX_DATA_BUFFER_CREATE(buf);
    cmmnd = PRTE_DAEMON_DEFINE_PSET;
    /* pack the command */
    rc = PMIx_Data_pack(NULL, buf, &cmmnd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }
    // pack the pset name
    rc = PMIx_Data_pack(NULL, buf, &pset->name, 1, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }
    // pack the #targets
    rc = PMIx_Data_pack(NULL, buf, &pset->num_members, 1, PMIX_INT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }
    // pack the targets
    if(0 < pset->num_members){
        rc = PMIx_Data_pack(NULL, buf, (void*)pset->members, pset->num_members, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            return rc;
        }
    }
    /* pack the PSet flags */
    if(PMIX_SUCCESS != (rc = PMIx_Data_pack(NULL, buf, &pset->flags, 1, PMIX_UINT16))){
        PMIX_DATA_BUFFER_RELEASE(buf);
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    /* pack the PSet range specifier */
    if(PMIX_SUCCESS != (rc = PMIx_Data_pack(NULL, buf, &pset->range_specifier, 1, PMIX_PROC_NSPACE))){
        PMIX_DATA_BUFFER_RELEASE(buf);
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    /* goes to all daemons */
    if (PRTE_SUCCESS != (rc = prte_grpcomm_xcast(PRTE_RML_TAG_DAEMON, buf))) {
        PRTE_ERROR_LOG(rc);
    }
    PMIX_DATA_BUFFER_RELEASE(buf);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    return PRTE_SUCCESS;
    
}
/******************************
 * PSet Operation Utility 
 ******************************/
static pmix_status_t prte_setops_add_scheduling_decision(prte_setop_t *setops, size_t num_setops, pmix_info_t *info, size_t ninfo){
    int new_col_size;
    size_t n, i;
    pmix_info_t *new_col;

    prte_setop_t *setop;
    pmix_output_verbose(20, prte_setop_server_output, 
        "%s prte_setops_add_scheduling_decision: adding %ld infos to the %ld infos of setop",
        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), ninfo, setops[0].n_col);
    if(0 == ninfo || NULL == info){
        return PMIX_SUCCESS;
    }

    for(n = 0; n < num_setops; n++){
        setop = &setops[n];
        new_col_size = setop->n_col + ninfo;
        PMIX_INFO_CREATE(new_col, new_col_size);

        /* Copy old COL */
        for(i = 0; i < setop->n_col; i++){
            PMIX_INFO_XFER(&new_col[i], &setop->col[i]);
        }
        /* Add new COL */
        for(i = 0; i < ninfo; i++){
            /* If they provided output names assign them to the PSet Op */
            if(PMIX_CHECK_KEY(&info[i], PMIX_PSETOP_OUTPUT) && 0 == setop->n_output_names){
                setop->output_names = prte_dpp_split_names(info[i].value.data.string);
                setop->n_output_names = pmix_argv_count(setop->output_names);
            };
            PMIX_INFO_XFER(&new_col[setop->n_col + i], &info[i]);
        }
        PMIX_INFO_FREE(setop->col, setop->n_col);
        setop->col = new_col;
        setop->n_col = new_col_size;
    }

    return PMIX_SUCCESS;
}

static pmix_status_t prte_setop_set_default_names(prte_setop_t *setop, size_t n_output, size_t *pset_sizes){
    char *suffix;
    char *tmp;
    int str_len;
    size_t i;

    setop->n_output_names = n_output;
    for(i = 0; i < n_output; i++){

        /* Account for empty set */
        if(0 == pset_sizes[i]){
            PMIx_Argv_append_nosize(&setop->output_names,"");
        }else{
            str_len = snprintf( NULL, 0, "%d", dummy_name_ctr);
            suffix = (char *) malloc( str_len + 1 );   
            snprintf( suffix, str_len + 1, "%d", dummy_name_ctr);
            dummy_name_ctr++;
            tmp = malloc(str_len + strlen(prte_pset_base_name)+ 1);
            strcpy(tmp, prte_pset_base_name);
            strcat(tmp, suffix);
            free(suffix);

            PMIx_Argv_append_nosize(&setop->output_names,tmp);
            free(tmp);
        }
        
    }


    return PMIX_SUCCESS;
}

static void do_nothing(pmix_status_t status, void * nothing){
    PRTE_HIDE_UNUSED_PARAMS(status, nothing);
}

static pmix_status_t prte_setop_publish_pset_info(prte_setop_t *setop){
    int rc;
    size_t n;
    size_t ninfo, k;
    pmix_info_t *info, *pinfo;
    prte_job_t *jdata;
    uint32_t uid, gid;

    /* We publish on behalf of the job's processes, so the data has to be
     * owned by the job's user - the data server only lets a requestor see
     * data whose owner uid/gid match its own (or that names it in an access
     * list), and data published without any identity matches nobody. */
    uid = (uint32_t) geteuid();
    gid = (uint32_t) getegid();
    jdata = prte_get_job_data_object(setop->nspace);
    if(NULL != jdata && PRTE_INVALID_UID != jdata->uid){
        uid = (uint32_t) jdata->uid;
        gid = (uint32_t) jdata->gid;
    }

    /* publish the PSet data */
    if(0 < setop->nset_info_arrays){
        for(n = 0; n < setop->nset_info_arrays; n++){
            info = (pmix_info_t *) setop->set_info_arrays[n].array;
            ninfo = setop->set_info_arrays[n].size;
            if(0 < ninfo){
                PMIX_INFO_CREATE(pinfo, ninfo + 2);
                for(k = 0; k < ninfo; k++){
                    PMIX_INFO_XFER(&pinfo[k], &info[k]);
                }
                PMIX_INFO_LOAD(&pinfo[ninfo], PMIX_USERID, &uid, PMIX_UINT32);
                PMIX_INFO_LOAD(&pinfo[ninfo + 1], PMIX_GRPID, &gid, PMIX_UINT32);
                rc = pmix_server_publish_fn(PRTE_PROC_MY_NAME, pinfo, ninfo + 2, do_nothing, NULL);
                PMIX_INFO_FREE(pinfo, ninfo + 2);
                if(PMIX_SUCCESS != rc){
                    return rc;
                }
            }
        }
    }
    return PMIX_SUCCESS;    
}

/* Returns a comma seperated list of alloc_ids the given setops depend on - NULL*/
static pmix_status_t prte_setops_check_dependencies(prte_setop_t *setops, size_t num_setops, char **deps){
    size_t i, n, j, k;
    int m;
    char **deps_argv = NULL;
    bool dep_found = false, done;

    prte_pmix_server_req_t * req;
    prte_setop_t *setop, *setop_to_check, *req_setops;

    if(NULL == setops || 0 == num_setops){
        return PMIX_ERR_BAD_PARAM;
    }

    *deps = NULL;
    /* We do not allow any PSetOps that involve PSet from any pending PSetOp.
     * FT ops are left out on purpose: recovery must not wait for a pending op
     * on the failed PSet, and repeated FT requests are answered from the FT
     * records (prte_setop_ft_resolve) */
    for(n = 0; n < num_setops; n++){
        setop_to_check = &setops[n];
        if(PMIX_PSETOP_ADD == setop_to_check->op || PMIX_PSETOP_SUB == setop_to_check->op || 
            PMIX_PSETOP_REPLACE == setop_to_check->op ||
            PMIX_PSETOP_GROW == setop_to_check->op  || PMIX_PSETOP_SHRINK == setop_to_check->op ||
            PMIX_PSETOP_UNION == setop_to_check->op || PMIX_PSETOP_DIFFERENCE == setop_to_check->op)
        {   
            for(m = 0; m < prte_pmix_server_globals.local_reqs.size; m++){
                if( NULL == (req = pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, m))
                    || 0 == req->sz){
                    continue;
                }

                req_setops = (prte_setop_t *)req->data;

                dep_found = false;
                done = true;
                for(i = 0; i < req->sz; i++){
                    setop = &req_setops[i];
                    if(setop->state != PRTE_SETOP_STATE_FINALIZED){
                        done = false;
                    }
                    for(k = 0; k < setop_to_check->n_input_names; k++){
                        if(0 == strcmp(setop_to_check->input_names[k], "")){
                            continue;
                        }
                        for(j = 0; j < setop->n_input_names; j++){
                            if(0 == strcmp(setop_to_check->input_names[k], setop->input_names[j])){
                                dep_found = true;
                            }
                        }
                    }
                    for(k = 0; k < setop_to_check->n_input_names; k++){
                        if(0 == strcmp(setop_to_check->input_names[k], "")){
                            continue;
                        }
                        for(j = 0; j < setop->n_output_names; j++){
                            if(0 == strcmp(setop_to_check->input_names[k], setop->output_names[j])){
                                dep_found = true;
                            }
                        }
                    }
                    
                }
                if(!done && dep_found){
                    PMIx_Argv_append_nosize(&deps_argv, req_setops[0].alloc_id);
                }
            }
        }
    }
    if(deps_argv){
        *deps = PMIx_Argv_join(deps_argv, ',');
        PMIx_Argv_free(deps_argv);
    }
    return PMIX_SUCCESS;
}

static pmix_status_t prte_setops_validate_ft(prte_setop_t *setops, size_t num_setops)
{
    prte_setop_t *setop;
    const char *policy = NULL;
    size_t i, n, nft = 0, npolicies = 0, noutputs;

    for (n = 0; n < num_setops; ++n) {
        if (PMIX_PSETOP_FT == setops[n].op) {
            ++nft;
        }
    }
    if (0 == nft) {
        return PMIX_SUCCESS;
    }
    if (1 != num_setops || 1 != nft) {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    setop = &setops[0];
    if (1 != setop->n_input_names || NULL == setop->input_names
        || NULL == setop->input_names[0] || '\0' == setop->input_names[0][0]
        || NULL == prte_get_pset_object(setop->input_names[0])) {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    for (n = 0; n < setop->n_col; ++n) {
        if (PMIX_CHECK_KEY(&setop->col[n], PMIX_PSETOP_FT_POLICY)) {
            ++npolicies;
            if (PMIX_STRING != setop->col[n].value.type
                || NULL == setop->col[n].value.data.string) {
                PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }
            policy = setop->col[n].value.data.string;
        }
    }
    if (1 != npolicies || NULL == policy) {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_REPLACE)) {
        noutputs = 3;
    } else if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_IGNORE)
               || 0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_SHRINK)) {
        noutputs = 2;
    } else {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    if (0 != setop->n_output_names && noutputs != setop->n_output_names) {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 == setop->n_output_names) {
        return PMIX_SUCCESS;
    }
    if (NULL == setop->output_names) {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    for (n = 0; n < noutputs; ++n) {
        if (NULL == setop->output_names[n] || '\0' == setop->output_names[n][0]) {
            PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            return PMIX_ERR_BAD_PARAM;
        }
        for (i = n + 1; i < noutputs; ++i) {
            if (0 == strcmp(setop->output_names[n], setop->output_names[i])) {
                PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }
        }
    }

    if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_IGNORE)) {
        if (0 != strcmp(setop->output_names[0], setop->input_names[0])) {
            PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            return PMIX_ERR_BAD_PARAM;
        }
        n = 1;
    } else {
        n = 0;
    }
    for (; n < noutputs; ++n) {
        if (0 == strcmp(setop->output_names[n], setop->input_names[0])
            || NULL != prte_get_pset_object(setop->output_names[n])) {
            PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            return PMIX_ERR_BAD_PARAM;
        }
    }
    return PMIX_SUCCESS;
}

static pmix_status_t psetop_ft_get_dead(prte_pset_t *input, pmix_info_t *info, size_t ninfo,
                                        pmix_proc_t **dead, size_t *ndead);

/* Whether the failures in the input PSets of a setop make it fail early: the
 * client requested it with PMIX_PSETOP_FT_FAIL_ON_DEAD. The FT op handles the
 * failures, so it is never blocked by them and ignores the key. */
static bool prte_setop_ft_check_applies(prte_setop_t *setop)
{
    size_t n;

    if (PMIX_PSETOP_NULL == setop->op || PMIX_PSETOP_CANCEL == setop->op
        || PMIX_PSETOP_UPDATE == setop->op || PMIX_PSETOP_FT == setop->op) {
        return false;
    }
    for (n = 0; n < setop->n_col; ++n) {
        if (PMIX_CHECK_KEY(&setop->col[n], PMIX_PSETOP_FT_FAIL_ON_DEAD)) {
            return PMIX_INFO_TRUE(&setop->col[n]);
        }
    }
    return false;
}

/* Fail the setops early with PMIX_ERR_PSET_PROC_FAILED if one that requested
 * it has an input PSet with failed procs. Only the status is returned, not the
 * failures. */
static pmix_status_t prte_setops_check_ft(prte_setop_t *setops, size_t num_setops)
{
    prte_setop_t *setop;
    prte_pset_t *pset;
    pmix_proc_t *dead = NULL;
    size_t n, i, ndead = 0;
    pmix_status_t rc;

    for (n = 0; n < num_setops; ++n) {
        setop = &setops[n];
        if (!prte_setop_ft_check_applies(setop)) {
            continue;
        }
        for (i = 0; i < setop->n_input_names; ++i) {
            /* Inputs may be outputs of earlier setops of this request */
            pset = prte_get_pset_object(setop->input_names[i]);
            if (NULL == pset) {
                continue;
            }
            rc = psetop_ft_get_dead(pset, setop->col, setop->n_col, &dead, &ndead);
            free(dead);
            dead = NULL;
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            if (0 < ndead) {
                pmix_output_verbose(5, prte_setop_server_output,
                    "%s prte_setops_check_ft: Input PSet '%s' of setop %d has %ld failed procs",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), pset->name, setop->op, ndead);
                return PMIX_ERR_PSET_PROC_FAILED;
            }
        }
    }
    return PMIX_SUCCESS;
}

/******************************
 * FT node level helpers
 ******************************/
static prte_proc_t *psetop_ft_get_proc(const pmix_proc_t *name)
{
    return prte_get_proc_object_by_rank(prte_get_job_data_object(name->nspace), name->rank);
}

static bool psetop_ft_has_proc(const pmix_proc_t *procs, size_t nprocs, const pmix_proc_t *name)
{
    size_t n;

    for (n = 0; n < nprocs; ++n) {
        if (PMIX_CHECK_PROCID(&procs[n], name)) {
            return true;
        }
    }
    return false;
}

/* The HNP never flags daemons (itself included) as alive, so look at the state */
static bool psetop_ft_daemon_alive(prte_node_t *node)
{
    return NULL != node && NULL != node->daemon
           && PRTE_PROC_STATE_UNTERMINATED > node->daemon->state;
}

bool prte_setop_server_proc_running(prte_proc_t *proc)
{
    /* A lost daemon cannot kill the proc or report its termination */
    if (NULL == proc || !psetop_ft_daemon_alive(proc->node)) {
        return false;
    }
    /* Both flags set means the TERMINATED state was activated */
    return !(PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_WAITPID)
             && PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_IOF_COMPLETE));
}

/* FT policies that clear the whole node of a failed proc instead of only the
 * failed proc. Starting a proc on a node that still runs procs of its job does
 * not work: the old procs do not know it as a local peer and the shared memory
 * BTLs cannot attach it, so the job hangs. Hence
 * - replace must not respawn next to survivors, and
 * - shrink must not leave partially used nodes that a later grow would fill. */
static bool psetop_ft_node_level(const char *policy)
{
    return 0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_REPLACE)
           || 0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_SHRINK);
}

/* Expand the failed members of the input PSet to node granularity: all procs
 * of the job on a node that hosts a failed member go as well.
 * - victims: the input members among them (failed or not), in member order.
 *   The FT op removes them from the job (and replaces them).
 * - others: running procs of the job on those nodes that are not input members.
 *   They are killed too, but stay in the job as failed procs until an FT op on
 *   a PSet that contains them handles them.
 * A failed member without a proc object (already removed) has no node; it is
 * a victim on its own. */
static pmix_status_t psetop_ft_get_node_victims(pmix_nspace_t nspace, prte_pset_t *input,
                                                pmix_proc_t *dead, size_t ndead,
                                                pmix_proc_t **victims, size_t *nvictims,
                                                pmix_proc_t **others, size_t *nothers)
{
    prte_node_t **nodes = NULL;
    prte_proc_t *proc;
    pmix_proc_t *tmp;
    size_t m, k, n, nnodes = 0;
    int i;
    bool victim;

    *victims = NULL;
    *nvictims = 0;
    *others = NULL;
    *nothers = 0;
    if (0 == ndead) {
        return PMIX_SUCCESS;
    }

    nodes = malloc(ndead * sizeof(prte_node_t *));
    *victims = malloc(input->num_members * sizeof(pmix_proc_t));
    if (NULL == nodes || NULL == *victims) {
        free(nodes);
        free(*victims);
        *victims = NULL;
        return PMIX_ERR_NOMEM;
    }

    /* The nodes that host failed members */
    for (k = 0; k < ndead; ++k) {
        if (NULL == (proc = psetop_ft_get_proc(&dead[k])) || NULL == proc->node) {
            continue;
        }
        for (n = 0; n < nnodes && nodes[n] != proc->node; ++n);
        if (n == nnodes) {
            nodes[nnodes++] = proc->node;
        }
    }

    for (m = 0; m < input->num_members; ++m) {
        victim = psetop_ft_has_proc(dead, ndead, &input->members[m]);
        if (!victim && NULL != (proc = psetop_ft_get_proc(&input->members[m]))) {
            for (n = 0; n < nnodes && !victim; ++n) {
                victim = nodes[n] == proc->node;
            }
        }
        if (victim) {
            PMIX_XFER_PROCID(&(*victims)[(*nvictims)++], &input->members[m]);
        }
    }

    for (n = 0; n < nnodes; ++n) {
        for (i = 0; i < nodes[n]->procs->size; ++i) {
            if (NULL == (proc = pmix_pointer_array_get_item(nodes[n]->procs, i))
                || !PMIX_CHECK_NSPACE(proc->name.nspace, nspace)
                || psetop_ft_has_proc(input->members, input->num_members, &proc->name)
                || !prte_setop_server_proc_running(proc)) {
                continue;
            }
            tmp = realloc(*others, (*nothers + 1) * sizeof(pmix_proc_t));
            if (NULL == tmp) {
                free(nodes);
                free(*victims);
                free(*others);
                *victims = *others = NULL;
                *nvictims = *nothers = 0;
                return PMIX_ERR_NOMEM;
            }
            *others = tmp;
            PMIX_XFER_PROCID(&(*others)[(*nothers)++], &proc->name);
        }
    }

    pmix_output_verbose(5, prte_setop_server_output,
        "%s psetop_ft: %ld failed procs on %ld nodes -> %ld procs of input PSet '%s' and %ld other procs go",
        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), ndead, nnodes, *nvictims, input->name, *nothers);

    free(nodes);
    return PMIX_SUCCESS;
}

static pmix_status_t prte_setops_validate(prte_setop_t * setops, size_t num_setops, bool empty_nodes){

    pmix_status_t ret = PMIX_SUCCESS;
    int num_procs_add, num_procs_sub, num_nodes_add, num_nodes_sub, num_nodes_added;
    int slots, slots_avail;
    bool found, add_nodes, already_added, coscheduling = false;
    int n, i;
    size_t k, l, nreported_dead = 0;
    pmix_info_t *info;
    pmix_proc_t *reported_dead = NULL;
    prte_setop_t *setop;
    prte_pset_t *pset;
    prte_job_t *jdata;
    prte_node_t *node;
    prte_job_map_t *map;
    char ** nodes_add = NULL, **nodes_sub = NULL, **ppr = NULL, *tmp, buf[64];
    char **nodes_added = NULL, **ppr_added = NULL;
    char allocation_granularity[64] = "node";

    setop = &setops[0];

    pmix_output_verbose(5, prte_setop_server_output, 
            "%s prte_setops_validate: Called for setop of type %d",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setop->op);

    /* If the setop does not require changing resources we can serve it immediately */
    if( setop->op != PMIX_PSETOP_ADD && setop->op != PMIX_PSETOP_SUB && 
        setop->op != PMIX_PSETOP_GROW && setop->op != PMIX_PSETOP_SHRINK && 
        setop->op != PMIX_PSETOP_REPLACE && setop->op != PMIX_PSETOP_FT)
    {        
        return PMIX_SUCCESS;
    }

    pset = prte_get_pset_object(setop->input_names[0]);
    if(NULL == pset){
        return PMIX_ERR_NOT_FOUND;
    }

    num_procs_add = 0;
    num_procs_sub = 0;
    num_nodes_add = 0;
    num_nodes_sub = 0;
    num_nodes_added = 0;

    for(k = 0; k < setop->n_col; k++){
        if(PMIX_CHECK_KEY(&setop->col[k], "mpi_num_procs_add")){
            sscanf(setop->col[k].value.data.string, "%d", &num_procs_add);
        }else if(PMIX_CHECK_KEY(&setop->col[k], "mpi_num_procs_sub")){
            sscanf(setop->col[k].value.data.string, "%d", &num_procs_sub);
        }else if(PMIX_CHECK_KEY(&setop->col[k], PMIX_NODE_LIST)){
            nodes_add = pmix_argv_split(setop->col[k].value.data.string, ',');
            num_nodes_add = pmix_argv_count(nodes_add);
        }else if(PMIX_CHECK_KEY(&setop->col[k], PMIX_PPR)){
            ppr = pmix_argv_split(setop->col[k].value.data.string, ',');
        /**/
        }else if(PMIX_CHECK_KEY(&setop->col[k], PMIX_NODE_LIST_SUB)){
            nodes_sub = pmix_argv_split(setop->col[k].value.data.string, ',');
            num_nodes_sub = pmix_argv_count(nodes_sub);
        }else if(PMIX_CHECK_KEY(&setop->col[k], "shrink_dvm")){
            setop->shrink_dvm = true;
            pmix_output_verbose(20, prte_setop_server_output, 
                "prte_setops shrink_dvm");
        }else if(PMIX_CHECK_KEY(&setop->col[k], "allocation_granularity")){
            strncpy(allocation_granularity, setop->col[k].value.data.string, sizeof(allocation_granularity));
        }
    }

    /* FT: resource deltas follow from the policy and the reported failures */
    if(PMIX_PSETOP_FT == setop->op){
        const char *policy = NULL;

        /* Nothing to place unless the replace policy has failures to respawn */
        slots = 0;
        add_nodes = false;

        if(PMIX_SUCCESS != (ret = prte_setops_validate_ft(setops, num_setops))){
            goto DONE;
        }
        for(k = 0; k < setop->n_col; k++){
            if(PMIX_CHECK_KEY(&setop->col[k], PMIX_PSETOP_FT_POLICY)){
                policy = setop->col[k].value.data.string;
                break;
            }
        }
        if(PMIX_SUCCESS != (ret = psetop_ft_get_dead(pset, setop->col, setop->n_col,
                                                     &reported_dead, &nreported_dead))){
            goto DONE;
        }
        if(0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_IGNORE) || 0 == nreported_dead){
            num_procs_add = 0;
            goto DONE;
        }
        if(psetop_ft_node_level(policy)){
            pmix_proc_t *victims = NULL, *others = NULL;
            size_t nvictims = 0, nothers = 0;
            prte_proc_t *jproc;
            int nleft = 0;

            /* Replacements never join a node next to old procs */
            if(0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_REPLACE) &&
               0 != strcmp(allocation_granularity, "node")){
                pmix_output_verbose(5, prte_setop_server_output,
                    "%s prte_setops_validate: FT policy %s requires allocation granularity 'node', got '%s'",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), policy, allocation_granularity);
                ret = PMIX_ERR_BAD_PARAM;
                goto DONE;
            }
            if(PMIX_SUCCESS != (ret = psetop_ft_get_node_victims(setop->nspace, pset, reported_dead, nreported_dead,
                                                                 &victims, &nvictims, &others, &nothers))){
                goto DONE;
            }
            free(reported_dead);
            reported_dead = victims;
            nreported_dead = nvictims;

            /* Killing every proc of the job would terminate it */
            if(NULL != (jdata = prte_get_job_data_object(setop->nspace))){
                for(n = 0; n < jdata->procs->size; n++){
                    if(NULL != (jproc = pmix_pointer_array_get_item(jdata->procs, n)) &&
                       prte_setop_server_proc_running(jproc) &&
                       !psetop_ft_has_proc(victims, nvictims, &jproc->name) &&
                       !psetop_ft_has_proc(others, nothers, &jproc->name)){
                        ++nleft;
                    }
                }
            }
            free(others);
            if(0 == nleft){
                pmix_output_verbose(5, prte_setop_server_output,
                    "%s prte_setops_validate: FT op would kill all procs of job %s",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setop->nspace);
                ret = PMIX_ERR_OUT_OF_RESOURCE;
                goto DONE;
            }
        }
        num_procs_sub = (int) nreported_dead;
        num_procs_add = 0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_REPLACE) ? (int) nreported_dead : 0;
    }

    pmix_output_verbose(20, prte_setop_server_output,
        "%s prte_setops_validate: Setop of type %d: Requested adding %d and removing %d procs",
        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setop->op, num_procs_add, num_procs_sub);

    add_nodes = (NULL == nodes_add) && !(PMIX_PSETOP_FT == setop->op && 0 == num_procs_add);

    /* TODO: Do more analysis. E.g. go over all set operations and aggregate the required resources */
    jdata = prte_get_job_data_object(setop->nspace);
    
    /* At least 1 process needs to be left after the operation */
    if( num_procs_sub >= num_procs_add + (int) jdata->num_procs ||
        num_nodes_sub > jdata->map->num_nodes){
        pmix_output_verbose(5, prte_setop_server_output, 
            "%s Requested removing %d procs / %d nodes, but there are only %d procs / %d nodes in this job",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num_procs_sub, num_procs_sub, (int) jdata->num_procs, (int)jdata->map->num_nodes);        
        ret = PMIX_ERR_OUT_OF_RESOURCE;
        goto DONE;
    }
    
    /* Step 4: If they requested additional resources check if we can provide them from our own node pool 
     * If yes: proceed to execute the res change (alloc_cb). We do not need to communicate with the scheduler
     * If no, possibly reserve some nodes (include reservation number in cbdata) and goto Step 5
     */
    /* Count the free slots in the job */
    map = jdata->map;
    slots = 0;

    /* FT replace: first reuse the nodes of the procs that go. A node qualifies
     * if all procs on it go, which leaves it empty once SUB_PROCS ran (the FT
     * state machine runs it before ADD_PROCS), and if its daemon is alive. The
     * remaining replacements go to empty nodes (node granularity) below. */
    if(PMIX_PSETOP_FT == setop->op && 0 < num_procs_add && NULL == nodes_add){
        prte_proc_t *dproc, *nproc;
        int nvictims_on_node;

        for(l = 0; l < nreported_dead && slots < num_procs_add; l++){
            if(NULL == (dproc = psetop_ft_get_proc(&reported_dead[l])) ||
               !psetop_ft_daemon_alive(node = dproc->node)){
                continue; /* node lost: placed by the search below */
            }
            for(i = 0; i < num_nodes_added; i++){
                if(0 == strcmp(nodes_added[i], node->name)){
                    break;
                }
            }
            if(i < num_nodes_added){
                continue; /* already reused */
            }
            nvictims_on_node = 0;
            for(i = 0; i < node->procs->size; i++){
                if(NULL == (nproc = pmix_pointer_array_get_item(node->procs, i))){
                    continue;
                }
                if(!psetop_ft_has_proc(reported_dead, nreported_dead, &nproc->name)){
                    nvictims_on_node = 0; /* stays occupied */
                    break;
                }
                ++nvictims_on_node;
            }
            if(0 == nvictims_on_node){
                continue;
            }
            nvictims_on_node = MIN(nvictims_on_node, num_procs_add - slots);
            PMIx_Argv_append_nosize(&nodes_added, node->name);
            snprintf(buf, 64, "%d", nvictims_on_node);
            PMIx_Argv_append_nosize(&ppr_added, buf);
            num_nodes_added++;
            slots += nvictims_on_node;

            pmix_output_verbose(5, prte_setop_server_output,
                "%s prte_setops_validate: FT reuses node %s for %d procs",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, nvictims_on_node);
        }
        if(slots >= num_procs_add){
            goto DONE;
        }
    }

    for (n = 0; n < map->nodes->size && slots < num_procs_add; n++){
        if (NULL == (node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, n))) {
            continue;
        }
        already_added = false;
        for(i = 0; i < num_nodes_added; i++){
            if(0 == strcmp(node->name, nodes_added[i])){
                already_added = true;
            }
        }
        if(already_added){
            continue;
        }

        /* If we coschedule we just fill up the free slots of the nodes even if other jobs are running on them */
        if(coscheduling){
            slots_avail = get_available_slots(node, nodes_add, num_nodes_add, ppr, allocation_granularity);
        }else{
            slots_avail = get_available_slots(node, nodes_add, num_nodes_add, ppr, allocation_granularity);
        }
        if(0 == slots_avail){
            continue;
        }

        PMIx_Argv_append_nosize(&nodes_added, node->name);
        snprintf(buf, 64, "%d", MIN(slots_avail, num_procs_add - slots));
        PMIx_Argv_append_nosize(&ppr_added, buf);

        slots += slots_avail;
        num_nodes_added++;
        if(slots >= num_procs_add){
            goto DONE;
        }    
    }
    
    /* Count free slots in the node pool */
    /* TODO: Need to decide how to set this as user/scheduler */
    for (n = 0; n < prte_node_pool->size && slots < num_procs_add; n++) {
        if (NULL == (node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, n))) {
            continue;
        }
        already_added = false;
        for(i = 0; i < num_nodes_added; i++){
            if(0 == strcmp(node->name, nodes_added[i])){
                already_added = true;
            }
        }
        if(already_added){
            continue;
        }

        /* If we coschedule we just fill up the free slots of the nodes even if other jobs are running on them */
        if(coscheduling){
            slots_avail = get_available_slots(node, nodes_add, num_nodes_add, ppr, allocation_granularity);
        }else{
            slots_avail = get_available_slots(node, nodes_add, num_nodes_add, ppr, allocation_granularity);
        }
        if(0 == slots_avail){
            continue;
        }
        PMIx_Argv_append_nosize(&nodes_added, node->name);
        snprintf(buf, 64, "%d", MIN(slots_avail, num_procs_add - slots));
        PMIx_Argv_append_nosize(&ppr_added, buf);
        
        slots += slots_avail;
        num_nodes_added++;
        if(slots >= num_procs_add){
            goto DONE;
        }
    }

    /* Count the slots of any nodes that are added to the node pool */
    for(n = 0; n < num_nodes_add; n++){
        found = false;
        for(i = 0; i < prte_node_pool->size; i++){
            if (NULL == (node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i))) {
                continue;
            }
            if(node->name == nodes_add[n]){
                found = true;
                break;
            }            
        }
        if(!found){
            slots += atoi(ppr[n]);
        }
    }

DONE:
    if(ret == PMIX_SUCCESS){
        if(slots >= num_procs_add){
            if(add_nodes){

                PMIX_INFO_CREATE(info, 2);

                tmp = PMIx_Argv_join(nodes_added, ',');
                PMIX_INFO_LOAD(&info[0], PMIX_NODE_LIST, tmp, PMIX_STRING);
                free(tmp);

                tmp = PMIx_Argv_join(ppr_added, ',');
                PMIX_INFO_LOAD(&info[1], PMIX_PPR, tmp, PMIX_STRING);
                free(tmp);

                prte_setops_add_scheduling_decision(setops, num_setops, info, 2);

                PMIX_INFO_FREE(info, 2);
            }
        }else{
            pmix_output_verbose(5, prte_setop_server_output, 
                "%s Not enough slots: %d requested but only %d available",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num_procs_add, slots);
            ret = PMIX_ERR_OUT_OF_RESOURCE;
        }
    }
    pmix_argv_free(nodes_add);
    pmix_argv_free(nodes_sub);
    pmix_argv_free(ppr);
    free(reported_dead);

    return ret;
}

pmix_status_t prte_setops_get_ouput_list(prte_setop_t *setops, size_t num_setops, char **outputlist){
    char ** output_argv = NULL;
    size_t n, i;
    for(n = 0; n < num_setops; n++){
        for(i = 0; i < setops[n].n_output_names; i++){
            PMIx_Argv_append_nosize(&output_argv, setops[n].output_names[i]);
        }
        
    }
    if(NULL == output_argv){
        return PMIX_ERR_BAD_PARAM;
    }

    *outputlist = PMIx_Argv_join(output_argv, ',');

    return PMIX_SUCCESS;
}

/****************************
 * PSet Operation Creation 
 ****************************/
prte_setop_t * prte_setop_create(  pmix_alloc_directive_t op, char *input_names, 
                        char *output_names, 
                        pmix_info_t *col, size_t n_col, 
                        pmix_value_t *set_infos, size_t n_set_infos)
{
    prte_setop_t *setop;
    prte_pset_t *pset;
    pmix_info_t *info, *info2;
    size_t ninfo;

    size_t n,i;

    if(NULL == input_names){
        return NULL;
    }

    setop = PMIX_NEW(prte_setop_t);
    
    /* Set the Setop type*/
    setop->op = op;

    /* Copy the input names*/
    setop->input_names = prte_dpp_split_names(input_names);
    setop->n_input_names = PMIx_Argv_count(setop->input_names);
    
    pset = prte_get_pset_object(setop->input_names[0]);
    if(NULL != pset){
        PMIX_LOAD_NSPACE(setop->nspace, pset->range_specifier);
    }

    /* Copy the output names*/
    if(NULL != output_names){
        setop->output_names = prte_dpp_split_names(output_names);
        setop->n_output_names = PMIx_Argv_count(setop->output_names);
    }

    /* Transfer the COL infos */
    if(NULL != col && 0 < n_col){
        setop->n_col = n_col;
        PMIX_INFO_CREATE(setop->col, n_col);
        for(n = 0; n < n_col; n++){
            PMIX_INFO_XFER(&setop->col[n], &col[n]);
        }
    }

    /* Transfer the set info arrays */
    if(NULL != set_infos && 0 < n_set_infos){
        setop->nset_info_arrays = n_set_infos;
        setop->set_info_arrays = malloc(n_set_infos * sizeof(pmix_data_array_t));
        for(n = 0; n < n_set_infos; n++){
            /* an empty per-set info list arrives as a value without an
             * array (PMIx_Info_list_convert returns PMIX_ERR_EMPTY) */
            if(PMIX_DATA_ARRAY != set_infos[n].type || NULL == set_infos[n].data.darray){
                PMIX_DATA_ARRAY_CONSTRUCT(&setop->set_info_arrays[n], 0, PMIX_INFO);
                continue;
            }
            info = (pmix_info_t *) set_infos[n].data.darray->array;
            ninfo = set_infos[n].data.darray->size;
            PMIX_DATA_ARRAY_CONSTRUCT(&setop->set_info_arrays[n], ninfo, PMIX_INFO);
            info2 = (pmix_info_t *) setop->set_info_arrays[n].array;
            for(i = 0; i < ninfo; i++){
                PMIX_INFO_XFER(&info2[i], &info[i]);
            }
        } 
    }

    return setop;
}

static pmix_status_t prte_setop_construct(  pmix_alloc_directive_t op, char *input_names, 
                        char *output_names, 
                        pmix_info_t *col, size_t n_col, 
                        pmix_value_t *set_infos, size_t n_set_infos, prte_setop_t *setop)
{
    prte_pset_t *pset;
    pmix_info_t *info, *info2;
    size_t ninfo;

    size_t n,i;

    if(NULL == input_names){
        return PMIX_ERR_BAD_PARAM;
    }

    PMIX_CONSTRUCT(setop, prte_setop_t);
    
    /* Set the Setop type*/
    setop->op = op;

    /* Copy the input names*/
    setop->input_names = prte_dpp_split_names(input_names);
    setop->n_input_names = PMIx_Argv_count(setop->input_names);
    pset = prte_get_pset_object(setop->input_names[0]);
    /* Input names come from the client, so this is a bad request */
    if(NULL == pset){
        PMIX_DESTRUCT(setop);
        return PMIX_ERR_BAD_PARAM;
    }
    PMIX_LOAD_NSPACE(setop->nspace, pset->range_specifier);

    /* Copy the output names*/
    if(NULL != output_names){
        setop->output_names = prte_dpp_split_names(output_names);
        setop->n_output_names = PMIx_Argv_count(setop->output_names);
    }
    /* Transfer the COL infos */
    if(NULL != col && 0 < n_col){
        setop->n_col = n_col;
        PMIX_INFO_CREATE(setop->col, n_col);
        for(n = 0; n < n_col; n++){
            PMIX_INFO_XFER(&setop->col[n], &col[n]);
        }
    }
    /* Transfer the set info arrays */
    if(NULL != set_infos && 0 < n_set_infos){
        setop->nset_info_arrays = n_set_infos;
        setop->set_info_arrays = malloc(n_set_infos * sizeof(pmix_data_array_t ));
        for(n = 0; n < n_set_infos; n++){
            /* an empty per-set info list arrives as a value without an
             * array (PMIx_Info_list_convert returns PMIX_ERR_EMPTY) */
            if(PMIX_DATA_ARRAY != set_infos[n].type || NULL == set_infos[n].data.darray){
                PMIX_DATA_ARRAY_CONSTRUCT(&setop->set_info_arrays[n], 0, PMIX_INFO);
                continue;
            }
            info = (pmix_info_t *) set_infos[n].data.darray->array;
            ninfo = set_infos[n].data.darray->size;
            PMIX_DATA_ARRAY_CONSTRUCT(&setop->set_info_arrays[n], ninfo, PMIX_INFO);
            info2 = (pmix_info_t *) setop->set_info_arrays[n].array;
            for(i = 0; i < ninfo; i++){
                PMIX_INFO_XFER(&info2[i], &info[i]);
            }
        } 
    }

    return PMIX_SUCCESS;
}

/* Creates a setop to track the dvm shrinking */
pmix_status_t prte_setop_create_dvm_shrink_op(prte_job_t *jdata, prte_setop_t *user_setop){
    int n, i = 0;
    pmix_proc_t * procs_in, *procs_out_1, *procs_out_2;
    prte_proc_t *pptr;
    char *input_name, *output_name_1, *output_name_2, *output_names, *tmp;
    size_t input_size, output_size_1, output_size_2;
    prte_setop_t *setop;
    prte_pmix_server_req_t *req;

    pmix_output_verbose(5, prte_setop_server_output, 
                        "%s prte_setop_create_dvm_shrink_op: Creating dvm shrink setop for seto %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), user_setop->alloc_id);

    input_name = malloc(strlen(user_setop->alloc_id) + strlen("/in") + 1);
    sprintf(input_name, "%s/in", user_setop->alloc_id);
    output_names = malloc(  2 * strlen(user_setop->output_names[0]) + strlen("/dvm_shrink1") + strlen("/dvm_shrink2") + 2);
    sprintf(output_names, "%s/dvm_shrink1,%s/dvm_shrink2", user_setop->output_names[0], user_setop->output_names[0]);

    pmix_output_verbose(5, prte_setop_server_output, 
                        "%s prte_setop_create_dvm_shrink_op: Creating setop [%s]->[%s]",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), input_name, output_names);
    if (NULL == (setop = prte_setop_create(PMIX_PSETOP_SHRINK, input_name, output_names, NULL, 0, NULL, 0))){
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        PMIX_RELEASE(setop);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    strcpy(setop->nspace, PRTE_PROC_MY_NAME->nspace);

    setop->alloc_id = malloc(strlen(user_setop->output_names[0]) + strlen("/dvm_shrink") + 1);
    sprintf(setop->alloc_id, "%s/dvm_shrink", user_setop->output_names[0]);

    procs_in = malloc(jdata->num_procs * sizeof(pmix_proc_t));
    procs_out_1 = malloc(jdata->num_procs * sizeof(pmix_proc_t));
    procs_out_2 = malloc(jdata->num_procs * sizeof(pmix_proc_t));
    input_size = output_size_1 = output_size_2 = 0;
    for(n = 0; n < jdata->procs->size; n++){
        if(NULL == (pptr = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, n))){
            continue;
        }

        PMIX_LOAD_PROCID(&procs_in[input_size++], pptr->name.nspace, pptr->name.rank);
        if(prte_get_attribute(&pptr->attributes, PRTE_PROC_SUB_SETOP, (void **)&tmp, PMIX_STRING)
            && 0 == strcmp(tmp, user_setop->alloc_id)){
            PMIX_LOAD_PROCID(&procs_out_1[output_size_1++], pptr->name.nspace, pptr->name.rank);
            prte_remove_attribute(&pptr->attributes, PRTE_PROC_SUB_SETOP);
            prte_set_attribute(&pptr->attributes, PRTE_PROC_SUB_SETOP, PRTE_ATTR_LOCAL, (void *) setop->alloc_id, PMIX_STRING);
        }else{
            PMIX_LOAD_PROCID(&procs_out_2[output_size_2++], pptr->name.nspace, pptr->name.rank);
        }
    }

    prte_pset_define(setop->input_names[0], procs_in, input_size, PMIX_PSETOP_ADD, jdata->nspace, 0);
    prte_pset_define(setop->output_names[0], procs_out_1, output_size_1, PMIX_PSETOP_SHRINK, jdata->nspace, 0); 
    prte_pset_define(setop->output_names[1], procs_out_2, output_size_2, PMIX_PSETOP_SHRINK, jdata->nspace, 1);

    free(procs_in);
    free(procs_out_1);
    free(procs_out_2);
    free(input_name); 
    free(output_names);


    /* Launch is pending */
    PRTE_ACTIVATE_SETOP_STATE(setop, PRTE_SETOP_STATE_INIT);  

    return PRTE_SUCCESS;
}

/* Creates a setop to track the initial job launch */
pmix_status_t prte_setop_create_launch_op(prte_job_t *jdata){
    int n, i = 0;
    pmix_proc_t * procs;
    prte_proc_t *pptr;
    char *pset_name, *setop_id;
    prte_setop_t *setop;
    prte_pmix_server_req_t *req;

    pmix_output_verbose(5, prte_setop_server_output, 
                        "%s prte_setop_create_launch_op: Creating launch setop for job %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), jdata->nspace);

    /* Store the highest rank of the job */
    set_highest_job_rank(jdata->nspace, jdata->num_procs - 1);

    /* Now create the origin PSetOp */
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_PSET_NAME, (void **) &pset_name, PMIX_STRING)) {
        pset_name = malloc(strlen(jdata->nspace) + strlen("/launch_set") + 1);
        strcpy(pset_name, jdata->nspace);
        strcat(pset_name, "/launch_set");
    }
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_PSETOP_ID, (void **) &setop_id, PMIX_STRING)) {
        setop_id = malloc(strlen(jdata->nspace) + strlen("/launch_setop") + 1);
        strcpy(setop_id, jdata->nspace);
        strcat(setop_id, "/launch_setop");
    }

    if (NULL == (setop = prte_setop_create(PMIX_PSETOP_ADD, "", pset_name, NULL, 0, NULL, 0))){
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        PMIX_RELEASE(setop);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    setop->alloc_id = strdup(setop_id);
    setop->n_procs_launch = jdata->num_procs;
    free(setop_id);

    procs = malloc(jdata->num_procs * sizeof(pmix_proc_t));
    for(n = 0; n < jdata->procs->size; n++){
        if(NULL == (pptr = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, n))){
            continue;
        }
        prte_set_attribute(&pptr->attributes, PRTE_PROC_ADD_SETOP, PRTE_ATTR_LOCAL, setop->alloc_id, PMIX_STRING);
        PMIX_PROC_LOAD(&procs[i++], pptr->name.nspace, pptr->name.rank);
    }

    prte_pset_define(pset_name, procs, jdata->num_procs, PMIX_PSETOP_NULL, jdata->nspace, 0); 
    free(procs);
    free(pset_name); 

    /* add a request to our local request tracker array */
    req = PMIX_NEW(prte_pmix_server_req_t); 
    /* upstream's constructor sets flag, which the setop server reads as
     * 'all setops of this request are done - release it' */
    req->flag = false;
    req->allocdir = PMIX_ALLOC_SETOP;
    req->data = (char *) setop;
    req->sz = 1;
    req->setops = true;
    req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.local_reqs, req);
    
    /* Launch is pending */
    PRTE_ACTIVATE_SETOP_STATE((prte_setop_t *) req->data, PRTE_SETOP_STATE_INIT);  

    return PRTE_SUCCESS;
}

static int prte_ophandle_get_nth_op(pmix_info_t *rc_handle, size_t index, prte_setop_t *setop){
    size_t n, k, i, ninfo, nsetop_info, ninfo2, n_col = 0, n_set_info_arrays = 0;

    pmix_value_t *set_info_arrays = NULL;
    pmix_info_t *setop_info, *info, *info2, *col = NULL;

    pmix_alloc_directive_t op = PMIX_ALLOC_EXTERNAL;
    char *output_names = NULL, *input_names = NULL;

    for(n = 0; n < rc_handle[0].value.data.darray->size; n++){
        if(0 == index){
            setop_info = (pmix_info_t *) rc_handle[0].value.data.darray->array;
            nsetop_info = rc_handle[0].value.data.darray->size;
        }else{
            info = (pmix_info_t *) rc_handle[0].value.data.darray->array;
            ninfo = rc_handle[0].value.data.darray->size; 

            for(i = 0; i < ninfo; i++){
                if(PMIX_CHECK_KEY(&info[i], "mpi.set_op_handles")){

                    /*set op handles */
                    info2 = (pmix_info_t *) info[i].value.data.darray->array;

                    if(index - 1 >= info[i].value.data.darray->size){
                        return PMIX_ERR_BAD_PARAM;
                    }

                    setop_info = (pmix_info_t *) info2[index - 1].value.data.darray->array;
                    nsetop_info = info2[index - 1].value.data.darray->size;
                }
            }
        }
    }

    for(n = 0; n < nsetop_info; n++){
        
        /* Get the op type */
        if(PMIX_CHECK_KEY(&setop_info[n], PMIX_PSETOP_TYPE)){
            op = setop_info[n].value.data.uint8;
        }else if(PMIX_CHECK_KEY(&setop_info[n], "mpi.op_info")){            
            info2 = (pmix_info_t *) setop_info[n].value.data.darray->array;
            ninfo2 = setop_info[n].value.data.darray->size;
            for(k = 0; k < ninfo2; k++){
                if(PMIX_CHECK_KEY(&info2[k], "mpi.op_info.info")){                   
                    n_col = info2[k].value.data.darray->size;
                    col = (pmix_info_t *) info2[k].value.data.darray->array;
                }
                /* Get the input sets */
                else if(PMIX_CHECK_KEY(&info2[k], "mpi.op_info.input")){                    
                    input_names = info2[k].value.data.string;
                }
                /* Get the output sets */
                else if(PMIX_CHECK_KEY(&info2[k], "mpi.op_info.output")){
                    output_names = info2[k].value.data.string;
                }
                /* Get the set infos */
                else if(PMIX_CHECK_KEY(&info2[k], "mpi.op_info.set_info")){
                    set_info_arrays = (pmix_value_t *) info2[k].value.data.darray->array;
                    n_set_info_arrays = info2[k].value.data.darray->size;
                }
            }
        }
    }
    return prte_setop_construct(op, input_names, output_names, col, n_col, set_info_arrays, n_set_info_arrays, setop);
}

static int prte_ophandle_get_num_ops(pmix_info_t *rc_handle, size_t *num_ops){
    size_t n, i, ninfo;
    
    pmix_info_t  *info;

    for(n = 0; n < rc_handle[0].value.data.darray->size; n++){

        info = (pmix_info_t *) rc_handle[0].value.data.darray->array;
        ninfo = rc_handle[0].value.data.darray->size; 
        for(i = 0; i < ninfo; i++){
            if(PMIX_CHECK_KEY(&info[i], "mpi.set_op_handles")){
                *num_ops = 1 + info[i].value.data.darray->size;
                return PMIX_SUCCESS;
            }
        }        
    }
    return PMIX_ERR_BAD_PARAM;
}


/* Creates an array of prte_setop_t from PMIx_Allocation_request infos */
static int prte_setops_create(pmix_info_t *info, size_t ninfo, prte_setop_t **setops, size_t * num_setops){
    size_t n, i, _num_setops, ncol = 0;
    pmix_info_t *col = NULL, *rc_op_handle;
    pmix_alloc_directive_t op = PMIX_PSETOP_EXTERNAL;
    pmix_status_t rc;

    char *output_names = NULL, *input_names = NULL;

    rc_op_handle = NULL;
    for(n = 0; n < ninfo; n++){
        if(PMIX_CHECK_KEY(&info[n], "mpi.rc_op_handle")){
            rc_op_handle = &info[n];
            prte_ophandle_get_num_ops(rc_op_handle, &_num_setops);
        }        
    }

    /* They've sent a single PSetOp */
    if(NULL == rc_op_handle){
        for(n = 0; n < ninfo; n++){
            if(PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_TYPE)){
                op = info[n].value.data.adir;
            }else if(PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_INPUT)){
                input_names = info[n].value.data.string;
            }else if(PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_OUTPUT)){
                output_names = info[n].value.data.string;
            }else if(PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_COL)){
                col = info[n].value.data.darray->array;
                ncol = info[n].value.data.darray->size;
            }        
        }
        if(op != PMIX_PSETOP_EXTERNAL && input_names != NULL){
            *setops = malloc(sizeof(prte_setop_t));
            if(PMIX_SUCCESS != (rc = prte_setop_construct(op, input_names, output_names, col, ncol, NULL, 0, &(*setops)[0]))){
                PMIX_ERROR_LOG(rc);
                free(*setops);
                return rc;
            }
            *num_setops = 1;
            return PMIX_SUCCESS;
        }
        return PMIX_ERR_BAD_PARAM;
    }else{
        /* They've sent multiple setops serialized as an mpi_rc_op_handle */
        *setops = (prte_setop_t *) malloc(_num_setops * sizeof(prte_setop_t));
        for(n = 0; n < _num_setops; n++){
            printf("Op %ld\n", n);
            if(PMIX_SUCCESS != (rc = prte_ophandle_get_nth_op(rc_op_handle, n, &(*setops)[n]))){
                for(i = 0; i < n; i++){
                    PMIX_DESTRUCT(&(*setops)[i]);
                }
                PMIX_ERROR_LOG(rc);
                free(*setops);
                return rc;
            }
        }
        *num_setops = _num_setops;
        return PMIX_SUCCESS;
    }
}

static void prte_setops_free( prte_setop_t *setops, size_t num_setops){
    size_t n;

    if(NULL == setops || 0 == num_setops){
        return;
    }

    for(n = 0; n < num_setops; n++){
        PMIX_DESTRUCT(&setops[n]);
    }
    free(setops);
}
/****************************
 * PSet Operation Execution 
 ****************************/
static pmix_status_t psetop_intersection(prte_pset_t **psets, size_t npsets, pmix_proc_t **result, size_t *nmembers){
    size_t n, k, i;
    size_t res_ptr = 0;
    size_t nprocs_max = 0;

    for(n = 0; n < npsets; n++){
        nprocs_max = MAX(nprocs_max, psets[n]->num_members); 
    }
    *result = (pmix_proc_t *) malloc(nprocs_max * sizeof(pmix_proc_t));

    for(n = 0; n < psets[0]->num_members; n++){
        /* keep the proc only if it is a member of ALL other psets */
        bool in_all = true;
        for (i = 1; i < npsets && in_all; i++) {
            bool found = false;
            for (k = 0; k < psets[i]->num_members; k++) {
                if (PMIX_CHECK_NAMES(&psets[i]->members[k], &psets[0]->members[n])) {
                    found = true;
                    break;
                }
            }
            in_all = found;
        }
        if (in_all) {
            PMIX_PROC_LOAD(&(*result)[res_ptr], psets[0]->members[n].nspace, psets[0]->members[n].rank);
            res_ptr++;
        }
    }
    *nmembers=res_ptr;
    *result = realloc(*result, *nmembers * sizeof(pmix_proc_t));

    return PMIX_SUCCESS;

}

static pmix_status_t psetop_difference(prte_pset_t **psets, size_t npsets, pmix_proc_t **result, size_t *nmembers){
    size_t n, k, i;
    size_t res_ptr = 0;
    size_t nprocs_max = 0;

    /* Allocate enough memory for worst case */
    for(n = 0; n < npsets; n++){
        nprocs_max = MAX(nprocs_max, psets[n]->num_members); 
    }
    *result = (pmix_proc_t *) malloc(nprocs_max * sizeof(pmix_proc_t));

    /* Fill in the procs */
    for(n = 0; n < psets[0]->num_members; n++){
        /* keep the proc only if it is a member of NONE of the other psets */
        bool in_any = false;
        for (i = 1; i < npsets && !in_any; i++) {
            bool found = false;
            for (k = 0; k < psets[i]->num_members; k++) {
                if (PMIX_CHECK_NAMES(&psets[i]->members[k], &psets[0]->members[n])) {
                    found = true;
                    break;
                }
            }
            in_any = found;
        }
        if (!in_any) {
            PMIX_PROC_LOAD(&(*result)[res_ptr], psets[0]->members[n].nspace, psets[0]->members[n].rank);
            res_ptr++;
        }
    }
    *nmembers = res_ptr;

    /* Realloc to actual size */
    *result = realloc(*result, *nmembers * sizeof(pmix_proc_t));

    return PMIX_SUCCESS;

}

static pmix_status_t psetop_union(prte_pset_t **psets, size_t npsets, pmix_proc_t **result, size_t *nmembers){
    size_t n, k, i;
    size_t res_ptr = 0;
    size_t nprocs_max = 0;

    for(n = 0; n < npsets; n++){
        nprocs_max += psets[n]->num_members; 
    }
    *result = (pmix_proc_t *) malloc(nprocs_max * sizeof(pmix_proc_t));

    /* fill in all procs from p1 */
    for(n = 0; n < psets[0]->num_members; n++){
        PMIX_PROC_LOAD(&(*result)[res_ptr], psets[0]->members[n].nspace, psets[0]->members[n].rank);
        res_ptr++;
    }
    for(i = 1; i < npsets; i++){
        /* Greedily fill in all procs from p2 which are not in p1 (b.c. procs from p1 were already added) */
        for(n = 0; n < psets[i]->num_members; n++){
            int found=0;
            for(k = 0; k < res_ptr; k++){
                found += PMIX_CHECK_NAMES(&(*result)[k], &psets[i]->members[n]);
                if(0 < found){
                    break;
                }
            }
            if(0 == found){
                PMIX_PROC_LOAD(&(*result)[res_ptr], psets[i]->members[n].nspace, psets[i]->members[n].rank);
                res_ptr++;
            }
        }
    }
    *nmembers = res_ptr;
    *result = realloc(*result, *nmembers * sizeof(pmix_proc_t));

    return PMIX_SUCCESS;

}

static pmix_status_t psetop_add(pmix_nspace_t nspace, prte_pset_t **psets, size_t npsets, pmix_info_t *info, size_t ninfo, pmix_proc_t **result, size_t *nmembers){
    size_t n;
    size_t num_procs = 0;
    pmix_status_t rc;
    pmix_rank_t highest_rank = 0;

    PRTE_HIDE_UNUSED_PARAMS(psets, npsets);

    for(n = 0; n < ninfo; n++){
        if(PMIX_CHECK_KEY(&info[n], "mpi_num_procs_add")){
            sscanf(info[n].value.data.string, "%zu", &num_procs);
            break;
        }
    }

    rc = get_highest_job_rank(nspace, &highest_rank);
    if(PMIX_SUCCESS != rc){
        PRTE_ERROR_LOG(rc);
        return rc;
    }

    *result = (pmix_proc_t *) malloc(num_procs * sizeof(pmix_proc_t));
    *nmembers = num_procs;

    if(0 == num_procs){
        return PMIX_SUCCESS;
    }

    pmix_rank_t offset = 1;
    for(n = 0; n < num_procs; n++, offset++){
        PMIX_PROC_LOAD(&(*result)[n], nspace, highest_rank + offset);
    }
    rc = set_highest_job_rank(nspace, highest_rank + num_procs);

    return rc;
}

static pmix_status_t psetop_sub(prte_pset_t **psets, size_t npsets, pmix_info_t *info, size_t ninfo, pmix_proc_t **result, size_t *nmembers){
    size_t n, u, num_spec_nodes = 0, num_ppr = 0, count = 0, num_procs = 0;
    int i, j, node_idx;
    bool dup;
    char **nodes = NULL, **ppr = NULL;
    size_t *quota = NULL, *taken = NULL, quota_sum = 0;
    prte_proc_t *proc;
    pmix_status_t rc = PMIX_SUCCESS;

    *result = NULL;
    *nmembers = 0;

    if(npsets == 0 || NULL == psets){
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    /* read all keys: the order of the info entries is not defined */
    for(n = 0; n < ninfo; n++){
        if(PMIX_CHECK_KEY(&info[n], "mpi_num_procs_sub")){
            sscanf(info[n].value.data.string, "%zu", &num_procs);
        }
        /* Did they specify specific nodes? */
        else if(PMIX_CHECK_KEY(&info[n], PMIX_NODE_LIST_SUB) && NULL == nodes){
            nodes = pmix_argv_split(info[n].value.data.string, ',');
            num_spec_nodes = pmix_argv_count(nodes);
        }
        /* ... and how many procs to remove on each of them? */
        else if(PMIX_CHECK_KEY(&info[n], PMIX_PPR_SUB) && NULL == ppr){
            ppr = pmix_argv_split(info[n].value.data.string, ',');
            num_ppr = pmix_argv_count(ppr);
        }
    }

    /* Nothing to do */
    if(0 == num_procs){
        goto done;
    }

    /* per-node counts only make sense together with the node list */
    if(0 < num_ppr){
        if(num_ppr != num_spec_nodes){
            pmix_output_verbose(5, prte_setop_server_output,
                "%s psetop_sub: %zu per-node counts (%s) for %zu nodes (%s)",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num_ppr, PMIX_PPR_SUB,
                num_spec_nodes, PMIX_NODE_LIST_SUB);
            rc = PMIX_ERR_BAD_PARAM;
            goto done;
        }
        quota = (size_t *) calloc(num_ppr, sizeof(size_t));
        taken = (size_t *) calloc(num_ppr, sizeof(size_t));
        if(NULL == quota || NULL == taken){
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        for(u = 0; u < num_ppr; u++){
            quota[u] = (size_t) strtoul(ppr[u], NULL, 10);
            quota_sum += quota[u];
        }
        if(quota_sum != num_procs){
            pmix_output_verbose(5, prte_setop_server_output,
                "%s psetop_sub: per-node counts add up to %zu, but %zu procs are to be removed",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), quota_sum, num_procs);
            rc = PMIX_ERR_BAD_PARAM;
            goto done;
        }
    }

    *result = (pmix_proc_t *) malloc(num_procs * sizeof(pmix_proc_t));
    if(NULL == *result){
        rc = PMIX_ERR_NOMEM;
        goto done;
    }

    /* Take the highest ranks first (the most recently added procs), restricted to
     * the specified nodes and, if given, to the number of procs per node */
    for(j = (int) npsets - 1; j >= 0 && count < num_procs; j--){
        for(i = (int) psets[j]->num_members - 1; i >= 0 && count < num_procs; i--){
            dup = false;
            for(u = 0; u < count; u++){
                if(PMIX_CHECK_PROCID(&(*result)[u], &psets[j]->members[i])){
                    dup = true;
                    break;
                }
            }
            if(dup){
                continue;
            }
            node_idx = -1;
            if(0 < num_spec_nodes){
                proc = (prte_proc_t *) prte_get_proc_object_by_rank(prte_get_job_data_object(psets[j]->members[i].nspace), psets[j]->members[i].rank);
                if(NULL == proc || NULL == proc->node){
                    continue;
                }
                for(u = 0; u < num_spec_nodes; u++){
                    if(0 == strcmp(proc->node->name, nodes[u])){
                        node_idx = (int) u;
                        break;
                    }
                }
                if(node_idx < 0){
                    continue;
                }
                if(NULL != quota){
                    if(taken[node_idx] >= quota[node_idx]){
                        continue;
                    }
                    taken[node_idx]++;
                }
            }
            PMIX_PROC_LOAD(&(*result)[count], psets[j]->members[i].nspace, psets[j]->members[i].rank);
            count++;
        }
    }

    if(count < num_procs){
        pmix_output_verbose(5, prte_setop_server_output,
            "%s psetop_sub: found only %zu of %zu procs to remove on the requested nodes",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), count, num_procs);
        free(*result);
        *result = NULL;
        rc = PMIX_ERR_BAD_PARAM;
        goto done;
    }
    *nmembers = num_procs;

done:
    pmix_argv_free(nodes);
    pmix_argv_free(ppr);
    free(quota);
    free(taken);
    return rc;
}

static pmix_status_t psetop_shrink(prte_pset_t *input,
                                   pmix_proc_t *removed,
                                   size_t nremoved,
                                   pmix_proc_t **result,
                                   size_t *nmembers)
{
    prte_pset_t *removed_pset;
    prte_pset_t *psets[2];
    pmix_status_t rc;

    if (NULL == input || NULL == result || NULL == nmembers
        || (0 < nremoved && NULL == removed)) {
        return PMIX_ERR_BAD_PARAM;
    }

    removed_pset = PMIX_NEW(prte_pset_t);
    if (NULL == removed_pset) {
        return PMIX_ERR_NOMEM;
    }
    removed_pset->members = removed;
    removed_pset->num_members = nremoved;
    psets[0] = input;
    psets[1] = removed_pset;

    rc = psetop_difference(psets, 2, result, nmembers);

    /* The removed membership is owned by the caller. */
    removed_pset->members = NULL;
    removed_pset->num_members = 0;
    PMIX_RELEASE(removed_pset);
    return rc;
}

static pmix_status_t psetop_replace(prte_pset_t *pset, pmix_proc_t *sub_procs, size_t n_sub, pmix_proc_t *add_procs, size_t n_add, pmix_proc_t **result, size_t *nmembers){

    size_t n, k, index;
    pmix_proc_t * proc1, *proc2;
    bool found;

    *nmembers = pset->num_members + n_add - n_sub; 
    *result = (pmix_proc_t *) malloc(*nmembers * sizeof(pmix_proc_t));

    index = 0;
    for(n = 0; n < pset->num_members; n++) {
        proc1 = &pset->members[n];
        found = false;
        
        for(k = 0; k < n_sub; k++){
            proc2 = &sub_procs[k];
            if(PMIX_CHECK_PROCID(proc1, proc2)){         
                found = true;
                break;
            }
        }

        if(!found){
            PMIX_PROC_LOAD(&(*result)[index], proc1->nspace, proc1->rank);
            index++;
        }
    }

    for(n = 0; n < n_add; n++){
        PMIX_PROC_LOAD(&(*result)[index], add_procs[n].nspace, add_procs[n].rank);
        index++;
    }

    return PMIX_SUCCESS;

}

static pmix_status_t psetop_define(pmix_info_t *info, size_t ninfo, pmix_proc_t **result, size_t *nmembers){
    size_t n, nprocs;
    pmix_proc_t *procs = NULL;

    for(n = 0; n < ninfo; n++){
        if(PMIX_CHECK_KEY(&info[n], PMIX_PSET_MEMBERS)) {
            procs = (pmix_proc_t*) info[n].value.data.darray->array;
            nprocs = info[n].value.data.darray->size;
        }
    }

    if(NULL == procs){
        return PMIX_ERR_BAD_PARAM;
    }

    *nmembers = nprocs;
    *result = (pmix_proc_t *) malloc(nprocs * sizeof(pmix_proc_t));
    for(n = 0; n < nprocs; n++){
        PMIX_PROC_LOAD(&(*result)[n], procs[n].nspace, procs[n].rank);
    }

    return PMIX_SUCCESS;
}

static pmix_status_t psetop_split(prte_setop_t *setop, pmix_info_t *info, size_t ninfo, size_t *noutput, pmix_proc_t ***result, size_t **nmembers){
    size_t n, m, index, total_size = 0;
    int i_part_size;
    pmix_proc_t **procs = NULL;
    prte_pset_t * input_pset = NULL;
    char ** c_part_sizes;
    size_t *_nmembers;

    /* Get the partition sizes as argv array */
    for(n = 0; n < ninfo; n++){
        if(PMIX_CHECK_KEY(&info[n], "mpi_part_sizes")) {
            c_part_sizes = pmix_argv_split(info[n].value.data.string, ',');
        }
    }
    if(NULL == c_part_sizes){
        return PMIX_ERR_BAD_PARAM;
    }

    /* Get the number of partitions*/
    if (0 >= (*noutput = pmix_argv_count(c_part_sizes))){
        pmix_argv_free(c_part_sizes);
        return PMIX_ERR_BAD_PARAM;
    }

    /* Get the input Pset*/
    if(setop->n_input_names > 0){
        input_pset = prte_get_pset_object(setop->input_names[0]);
    }
    if(NULL == input_pset){
        pmix_argv_free(c_part_sizes);
        return PMIX_ERR_BAD_PARAM;
    }


    /* Get the partition/ output_pset sizes */
    *nmembers = malloc(*noutput * sizeof(size_t));
    _nmembers = *nmembers;

    for(n = 0; n < *noutput; n++){
       i_part_size = atoi(c_part_sizes[n]);

       if(0 > i_part_size){
            pmix_argv_free(c_part_sizes);
            free(*nmembers);
            *nmembers = NULL;
            return PMIX_ERR_BAD_PARAM;
       }

       _nmembers[n] = (size_t) i_part_size;
       total_size += _nmembers[n];
    }

    if(total_size > input_pset->num_members){
        pmix_argv_free(c_part_sizes);
        free(*nmembers);
        *nmembers = NULL;
        return PMIX_ERR_BAD_PARAM;
    }

    
    /* Create the member arrays */
    *result = malloc(*noutput * sizeof(pmix_proc_t *));
    procs = *result;

    index = 0;
    for(n = 0; n < *noutput; n++){
        procs[n] = (pmix_proc_t *) malloc(_nmembers[n] * sizeof(pmix_proc_t));
        for(m = 0; m < _nmembers[n]; m++){
            PMIX_PROC_LOAD(&procs[n][m], input_pset->members[index].nspace, input_pset->members[index].rank);
            index++;
        }
    }    

    pmix_argv_free(c_part_sizes);
    return PMIX_SUCCESS;
}

static pmix_status_t psetop_ft_dead_members(prte_pset_t *input,
                                            pmix_proc_t **result,
                                            size_t *nmembers)
{
    prte_job_t *jdata;
    prte_proc_t *proc;
    pmix_proc_t *dead = NULL;
    size_t n, ndead = 0;

    *result = NULL;
    *nmembers = 0;
    if (0 < input->num_members) {
        dead = malloc(input->num_members * sizeof(pmix_proc_t));
        if (NULL == dead) {
            return PMIX_ERR_NOMEM;
        }
    }

    for (n = 0; n < input->num_members; ++n) {
        jdata = prte_get_job_data_object(input->members[n].nspace);
        if (NULL == jdata) {
            free(dead);
            return PMIX_ERR_NOT_FOUND;
        }
        proc = prte_get_proc_object_by_rank(jdata, input->members[n].rank);
        if (NULL == proc || !PMIX_CHECK_PROCID(&proc->name, &input->members[n])) {
            free(dead);
            return PMIX_ERR_NOT_FOUND;
        }
        if (PRTE_PROC_STATE_ERROR <= proc->state) {
            PMIX_LOAD_PROCID(&dead[ndead], input->members[n].nspace,
                             input->members[n].rank);
            ++ndead;
        }
    }

    if (0 == ndead) {
        free(dead);
        dead = NULL;
    }
    *result = dead;
    *nmembers = ndead;
    return PMIX_SUCCESS;
}

/* Collect the failed members of the input PSet: those reported by the client,
 * those the runtime observed in an error state, and failed procs that a setop
 * already removed from the job. The client only reports failures it has
 * recorded, which may be none (e.g. no communicator with the failed proc was
 * alive when it died).
 * Shared by validation (resource count) and psetop_ft (output PSets). */
static pmix_status_t psetop_ft_get_dead(prte_pset_t *input, pmix_info_t *info, size_t ninfo,
                                        pmix_proc_t **dead, size_t *ndead)
{
    pmix_data_array_t *darray;
    pmix_proc_t *procs = NULL;
    prte_job_t *jdata;
    prte_proc_t *proc;
    size_t i, k, m, nreported = 0;
    bool failed;

    *dead = NULL;
    *ndead = 0;
    for (i = 0; i < ninfo; i++) {
        if (!PMIX_CHECK_KEY(&info[i], PMIX_PSETOP_FT_FAILED_PROCS)) {
            continue;
        }
        if (PMIX_DATA_ARRAY != info[i].value.type
            || NULL == (darray = info[i].value.data.darray)
            || PMIX_PROC != darray->type) {
            PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            return PMIX_ERR_BAD_PARAM;
        }
        procs = (pmix_proc_t *) darray->array;
        nreported = darray->size;
        break;
    }

    if (0 == input->num_members) {
        return PMIX_SUCCESS;
    }
    *dead = malloc(input->num_members * sizeof(pmix_proc_t));
    if (NULL == *dead) {
        return PMIX_ERR_NOMEM;
    }

    /* Walk the input PSet so the result is filtered, duplicate free and in member order */
    for (m = 0; m < input->num_members; m++) {
        failed = false;
        for (k = 0; k < nreported && !failed; k++) {
            failed = PMIX_CHECK_PROCID(&procs[k], &input->members[m]);
        }
        if (!failed) {
            failed = prte_setop_server_is_removed_failed_proc(&input->members[m]);
        }
        if (!failed && NULL != (jdata = prte_get_job_data_object(input->members[m].nspace))
            && NULL != (proc = prte_get_proc_object_by_rank(jdata, input->members[m].rank))) {
            failed = PRTE_PROC_STATE_ERROR <= proc->state;
        }
        if (failed) {
            PMIX_XFER_PROCID(&(*dead)[(*ndead)++], &input->members[m]);
        }
    }
    if (0 == *ndead) {
        free(*dead);
        *dead = NULL;
    }
    return PMIX_SUCCESS;
}

/* Order the daemons hosting the given procs to kill them. Procs that already
 * terminated or whose daemon is lost are skipped. */
pmix_status_t prte_setop_server_kill_procs(pmix_proc_t *procs, size_t nprocs)
{
    prte_daemon_cmd_flag_t command = PRTE_DAEMON_KILL_LOCAL_PROCS;
    pmix_data_buffer_t *cmd;
    prte_proc_t *proc;
    pmix_rank_t *owner;
    size_t i, k;
    int rc;

    if (0 == nprocs || NULL == procs) {
        return PMIX_SUCCESS;
    }
    owner = malloc(nprocs * sizeof(pmix_rank_t));
    if (NULL == owner) {
        return PMIX_ERR_NOMEM;
    }

    /* Resolve the daemon each proc is attached to. */
    for (i = 0; i < nprocs; ++i) {
        owner[i] = PMIX_RANK_INVALID;
        proc = psetop_ft_get_proc(&procs[i]);
        if (!prte_setop_server_proc_running(proc)) {
            continue;
        }
        owner[i] = proc->node->daemon->name.rank;
    }

    /* One kill command per daemon, carrying only that daemon's procs. An
     * empty list would make the daemon kill all of its children. */
    for (i = 0; i < nprocs; ++i) {
        if (PMIX_RANK_INVALID == owner[i]) {
            continue;
        }
        for (k = 0; k < i; ++k) {
            if (owner[k] == owner[i]) {
                break;
            }
        }
        if (k < i) {
            continue; /* daemon already handled */
        }

        PMIX_DATA_BUFFER_CREATE(cmd);
        rc = PMIx_Data_pack(NULL, cmd, &command, 1, PMIX_UINT8);
        for (k = i; PMIX_SUCCESS == rc && k < nprocs; ++k) {
            if (owner[k] == owner[i]) {
                rc = PMIx_Data_pack(NULL, cmd, &procs[k], 1, PMIX_PROC);
            }
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(cmd);
            continue;
        }
        PRTE_RML_SEND(rc, owner[i], cmd, PRTE_RML_TAG_DAEMON);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(cmd);
        }
    }

    free(owner);
    return PMIX_SUCCESS;
}


static pmix_status_t psetop_ft(prte_setop_t *setop, pmix_info_t *info, size_t ninfo, size_t *noutput, pmix_proc_t ***result, size_t **nmembers){
    const char *policy = NULL;
    prte_pset_t *input;
    prte_pset_t *inputs[1];
    pmix_info_t add_info;
    pmix_proc_t *reported_dead = NULL, *victims = NULL, *others = NULL;
    pmix_status_t rc = PMIX_SUCCESS;
    char count[32];
    size_t i, npolicies = 0, nreported_dead = 0, nvictims = 0, nothers = 0;
    bool add_info_constructed = false;

    if (NULL == setop || NULL == noutput || NULL == result || NULL == nmembers
        || 1 != setop->n_input_names || NULL == setop->input_names
        || NULL == setop->input_names[0] || '\0' == setop->input_names[0][0]
        || (0 < ninfo && NULL == info)) {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    *noutput = 0;
    *result = NULL;
    *nmembers = NULL;

    input = prte_get_pset_object(setop->input_names[0]);
    if (NULL == input) {
        PRTE_ERROR_LOG(PMIX_ERR_NOT_FOUND);
        return PMIX_ERR_NOT_FOUND;
    }

    for (i = 0; i < ninfo; ++i) {
        if (PMIX_CHECK_KEY(&info[i], PMIX_PSETOP_FT_POLICY)) {
            ++npolicies;
            if (PMIX_STRING != info[i].value.type
                || NULL == info[i].value.data.string) {
                PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }
            policy = info[i].value.data.string;
        }
    }
    if (1 != npolicies || NULL == policy) {
        printf("ninfo: %zu, npolicies: %zu, policy: %s\n", ninfo, npolicies, policy);
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_REPLACE)) {
        *noutput = 3;
    } else if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_IGNORE)
               || 0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_SHRINK)) {
        *noutput = 2;
    } else {
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    rc = psetop_ft_get_dead(input, info, ninfo, &reported_dead, &nreported_dead);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    /* Node level: every proc on the node of a failed proc goes as well */
    if (psetop_ft_node_level(policy)) {
        rc = psetop_ft_get_node_victims(setop->nspace, input, reported_dead, nreported_dead,
                                        &victims, &nvictims, &others, &nothers);
        free(reported_dead);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        reported_dead = victims;
        nreported_dead = nvictims;
    }

    *result = calloc(*noutput, sizeof(pmix_proc_t *));
    *nmembers = malloc(*noutput * sizeof(size_t));
    if (NULL == *result || NULL == *nmembers) {
        PRTE_ERROR_LOG(PMIX_ERR_NOMEM);
        free(reported_dead);
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }

    /* Output one holds the procs that go: the failed ones, or at node level
     * all input members on their nodes. The state machine removes them. */
    (*result)[1] = reported_dead;
    (*nmembers)[1] = nreported_dead;

    /* Kill the procs this op does not remove. The procs it removes are killed
     * by the state machine once it tracks their termination: killed earlier,
     * one could terminate before being tracked or be removed while running. */
    if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_IGNORE)) {
        /* e.g. hung procs the client reported */
        rc = prte_setop_server_kill_procs(reported_dead, nreported_dead);
    } else {
        rc = prte_setop_server_kill_procs(others, nothers);
    }
    if (PMIX_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }

    if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_IGNORE)) {
        (*result)[0] = input->members;
        (*nmembers)[0] = input->num_members;
    } else if (0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_SHRINK)) {
        rc = psetop_shrink(input, (*result)[1], (*nmembers)[1],
                           &(*result)[0], &(*nmembers)[0]);
    } else {
        /* Replacement adds one fresh process identity for every member that
         * goes, then constructs the new PSet from survivors plus those identities. */
        PMIX_INFO_CONSTRUCT(&add_info);
        add_info_constructed = true;
        snprintf(count, sizeof(count), "%zu", (*nmembers)[1]);
        PMIX_INFO_LOAD(&add_info, "mpi_num_procs_add", count, PMIX_STRING);
        inputs[0] = input;
        rc = psetop_add(setop->nspace, inputs, 1, &add_info, 1,
                        &(*result)[2], &(*nmembers)[2]);
        if (PMIX_SUCCESS == rc) {
            rc = psetop_replace(input, (*result)[1], (*nmembers)[1],
                                (*result)[2], (*nmembers)[2],
                                &(*result)[0], &(*nmembers)[0]);
        }
    }

cleanup:
    free(others);
    if (add_info_constructed) {
        PMIX_INFO_DESTRUCT(&add_info);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        if (NULL != *result) {
            for (i = 0; i < *noutput; ++i) {
                /* The ignore policy returns the input membership itself */
                if ((*result)[i] != input->members) {
                    free((*result)[i]);
                }
            }
            free(*result);
            *result = NULL;
        }
        free(*nmembers);
        *nmembers = NULL;
        *noutput = 0;
    }
    return rc;
}

static pmix_status_t prte_setop_create_ouput_psets(prte_setop_t *setop, size_t *noutput, pmix_proc_t ***result, size_t **nmembers){
    
    pmix_status_t ret;
    size_t n;
    prte_pset_t *pset_list_iter;
    prte_pset_t **psets;
    
    /* Lookup the psets in our pset list */
    psets = malloc(setop->n_input_names * sizeof(prte_pset_t *));
    for(n = 0; n < setop->n_input_names; n++){
        /* Lookup if the specified psets exist */
        psets[n] = prte_get_pset_object(setop->input_names[n]);
        /* Pset not found */
        if(NULL == psets[n]){
            PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            free(psets);
            return PMIX_ERR_BAD_PARAM;
        }
    }
    ret = PMIX_SUCCESS;

    /* Execute the operation */    
    switch(setop->op){
        case PMIX_PSETOP_ADD:{
            *noutput = 1;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_add(setop->nspace, psets, setop->n_input_names, setop->col, setop->n_col, &(*result)[0], *nmembers);
            break;
        }
        case PMIX_PSETOP_SUB:{
            *noutput = 1;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_sub(psets, setop->n_input_names, setop->col, setop->n_col, &(*result)[0], *nmembers);
            break;
        }
        case PMIX_PSETOP_GROW:{
            *noutput = 2;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_add(setop->nspace, psets, setop->n_input_names, setop->col, setop->n_col, &(*result)[0], &(*nmembers)[0]);
            if(PMIX_SUCCESS != ret){
                break;
            }

            pset_list_iter = PMIX_NEW(prte_pset_t);
            pset_list_iter->members = (*result[0]);
            pset_list_iter->num_members = (*nmembers)[0];

            psets = realloc(psets, 2 * sizeof(prte_pset_t *));
            psets[1] = pset_list_iter;
            ret = psetop_union(psets, setop->n_input_names + 1, &(*result)[1], &(*nmembers)[1]);
            pset_list_iter->members = NULL;
            PMIX_RELEASE(pset_list_iter);

            break;
        }
        case PMIX_PSETOP_SHRINK:{
            *noutput = 2;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_sub(psets, setop->n_input_names, setop->col, setop->n_col, &(*result)[0], &(*nmembers)[0]);
            if(PMIX_SUCCESS != ret){
                break;
            }
            ret = psetop_shrink(psets[0], (*result)[0], (*nmembers)[0],
                                &(*result)[1], &(*nmembers)[1]);
            break;
        }
        case PMIX_PSETOP_REPLACE:{
            *noutput = 3;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));

            ret = psetop_sub(psets, setop->n_input_names, setop->col, setop->n_col, &(*result)[0], &(*nmembers)[0]);
            if(PMIX_SUCCESS != ret){
                break;
            }
            ret = psetop_add(setop->nspace, psets, setop->n_input_names, setop->col, setop->n_col, &(*result)[1], &(*nmembers)[1]);
            if(PMIX_SUCCESS != ret){
                break;
            }
            ret = psetop_replace(psets[0], (*result)[0], (*nmembers)[0], (*result)[1], (*nmembers)[1], &(*result)[2], &(*nmembers)[2]);
            break;
        }
        case PMIX_PSETOP_UNION: {
            *noutput = 1;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_union(psets, setop->n_input_names, &(*result)[0], *nmembers);
            break;
        }
        case PMIX_PSETOP_DIFFERENCE:{
            *noutput = 1;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_difference(psets, setop->n_input_names, &(*result)[0], *nmembers);
            break;
        }
        case PMIX_PSETOP_INTERSECTION:{
            *noutput = 1;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_intersection(psets, setop->n_input_names, &(*result)[0], *nmembers);
            break;
        }
        case PMIX_PSETOP_DEFINE:{
            *noutput = 1;
            *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
            *nmembers = malloc(*noutput * sizeof(size_t));
            ret = psetop_define(setop->col, setop->n_col, &(*result)[0], *nmembers);
            break;
        }
        case PMIX_PSETOP_SPLIT:{
            ret = psetop_split(setop, setop->col, setop->n_col, noutput, result, nmembers);
            break;
        }
        case PMIX_PSETOP_FT:{
            ret = psetop_ft(setop, setop->col, setop->n_col, noutput, result, nmembers);
            break;
        }
        default:
            printf("Unknown op: %d\n", setop->op); 
            ret = PMIX_ERR_BAD_PARAM;
    }

    if(PMIX_SUCCESS != ret){
        PRTE_ERROR_LOG(ret);
        if(NULL != *result){
            free(*result);
        }
        if(NULL != *nmembers){
            free(*nmembers);
        }
    }

    free(psets);

    return ret;
}

static pmix_status_t prte_setops_define_output_psets(prte_setop_t *setops, size_t num_setops, size_t op_index_start, size_t *op_index_end){
    size_t n;
    int ret;

    size_t n_op_output;
    
    size_t *pset_sizes;
    pmix_proc_t **member_arrays = NULL;

    prte_setop_t *setop;
    prte_pset_t *input_pset;

    *op_index_end = op_index_start;
    for(; *op_index_end < num_setops; (*op_index_end)++){

        setop = &setops[*op_index_end];
        /* noop */
        if(PMIX_PSETOP_NULL == setop->op || PMIX_PSETOP_CANCEL == setop->op || PMIX_PSETOP_UPDATE == setop->op){
            continue;
        }

        /* Execute the specified operation */
        n_op_output = 0;
        ret = prte_setop_create_ouput_psets(setop, &n_op_output, &member_arrays, &pset_sizes);
        if(PMIX_SUCCESS != ret){
            PRTE_ERROR_LOG(ret);
            goto ERROR;
        }

        /* Assign output names if none were given */
        if(0 == setop->n_output_names){
            if(PMIX_SUCCESS != (ret = prte_setop_set_default_names(setop, n_op_output, pset_sizes))){
                PRTE_ERROR_LOG(ret);
                goto ERROR;
            }
            if (PMIX_PSETOP_FT == setop->op
                && 0 < setop->n_output_names
                && NULL != setop->output_names[0]) {
                size_t i;
                const char *policy = NULL;

                for (i = 0; i < setop->n_col; ++i) {
                    if (PMIX_CHECK_KEY(&setop->col[i], PMIX_PSETOP_FT_POLICY)) {
                        policy = setop->col[i].value.data.string;
                        break;
                    }
                }
                if (NULL != policy
                    && 0 == strcmp(policy, PMIX_PSETOP_FT_POLICY_IGNORE)) {
                    free(setop->output_names[0]);
                    setop->output_names[0] = strdup(setop->input_names[0]);
                    if (NULL == setop->output_names[0]) {
                        ret = PMIX_ERR_NOMEM;
                        goto ERROR;
                    }
                }
            }
        }
        if (setop->n_output_names != n_op_output) {
            ret = PMIX_ERR_BAD_PARAM;
            goto ERROR;
        }
        
        /* define any new PSets across the DVM */
        for(n = 0; n < n_op_output; n++){
            if (PMIX_PSETOP_FT == setop->op
                && 0 == n
                && 0 == strcmp(setop->output_names[n], setop->input_names[0])) {
                continue;
            }
            if(PMIX_SUCCESS != (ret = prte_pset_define(setop->output_names[n], member_arrays[n], pset_sizes[n], setop->op, setop->nspace, n))){
                PRTE_ERROR_LOG(ret);
                goto ERROR;
            }
        }

        if(PMIX_SUCCESS != (ret = prte_setop_publish_pset_info(setop))){
                PRTE_ERROR_LOG(ret);
                goto ERROR;
        }

        input_pset = PMIX_PSETOP_FT == setop->op
                         ? prte_get_pset_object(setop->input_names[0])
                         : NULL;
        for(n = 0; n < n_op_output; n++){
            if (0 == n && NULL != input_pset
                && member_arrays[n] == input_pset->members) {
                continue;
            }
            free(member_arrays[n]);
        }
        free(member_arrays);
        free(pset_sizes);
    }

    return PMIX_SUCCESS;

ERROR:
    input_pset = PMIX_PSETOP_FT == setop->op
                     ? prte_get_pset_object(setop->input_names[0])
                     : NULL;
    if (NULL != member_arrays) {
        for(n = 0; n < n_op_output; n++){
            if (0 == n && NULL != input_pset
                && member_arrays[n] == input_pset->members) {
                continue;
            }
            free(member_arrays[n]);
        }
    }
    free(member_arrays);
    free(pset_sizes);
    return ret;

} 


/****************************
 * SETOP REQUEST PROCESSING *
*****************************/
static void prte_setop_alloc_request_apply(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req;
    prte_setop_t *setops;
    pmix_status_t rc;
    size_t n, num_setops, end_index;

    PRTE_HIDE_UNUSED_PARAMS(sd, args);
    
    req = (prte_pmix_server_req_t *) cbdata;
    setops = (prte_setop_t *) req->data;
    num_setops = req->sz;

    pmix_output_verbose(5, prte_setop_server_output, 
                    "%s prte_setop_alloc_request_apply: called with %ld setops and %ld infos",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num_setops, req->ninfo);

    /* bozo check */
    if(1 > num_setops){
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        if(NULL != req->infocbfunc){
            req->infocbfunc(PMIX_ERR_BAD_PARAM, NULL, 0, req->cbdata, NULL, NULL);
        }
        return;
    }

    /* An FT request on a PSet whose FT op was already applied gets that op's
     * outputs instead. FT requests are never delayed below, so this runs in
     * the same event as the define and record of the op it asks for. */
    if(prte_setop_ft_resolve(req)){
        return;
    }

    /* Update the setops with the scheduling decision */
    if(PMIX_SUCCESS != (rc = prte_setops_add_scheduling_decision(setops, num_setops, req->info, req->ninfo))){
        PRTE_ERROR_LOG(rc);
        if(NULL != req->infocbfunc){
            req->infocbfunc(rc, NULL, 0, req->cbdata, NULL, NULL);
        }
        return;
    }
    PMIX_INFO_FREE(req->info, req->ninfo);
    req->ninfo = 0;
    
    /* Check dependencies and delay request if required */
    if(PMIX_SUCCESS != (rc = prte_setops_check_dependencies(setops, num_setops, &req->cmdline))){
        PRTE_ERROR_LOG(rc);
        if(NULL != req->infocbfunc){
            req->infocbfunc(rc, NULL, 0, req->cbdata, NULL, NULL);
        }
        return;
    }
    if(NULL != req->cmdline){
        pmix_output_verbose(10, prte_setop_server_output, 
                "%s prte_setop_alloc_request_apply: Delaying request with alloc_ids %s-%s until setops %s are finalized",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setops[0].alloc_id, setops[num_setops-1].alloc_id, req->cmdline);
        prte_setop_server_delay_request(req);
        return;
    }

    /* Terminate early if a setop requested it and one of its input PSets has
     * failed procs. Repeated here since procs may have failed while the
     * request was scheduled or delayed */
    if(PMIX_SUCCESS != (rc = prte_setops_check_ft(setops, num_setops))){
        if(PMIX_ERR_PSET_PROC_FAILED != rc){
            PRTE_ERROR_LOG(rc);
        }
        if(NULL != req->infocbfunc){
            req->infocbfunc(rc, NULL, 0, req->cbdata, NULL, NULL);
        }
        return;
    }

    /* Check if these setops can be applied */
    if(PMIX_SUCCESS != (rc = prte_setops_validate(setops, num_setops, true))){
        if(rc != PMIX_ERR_OUT_OF_RESOURCE){
            PRTE_ERROR_LOG(rc);
        }
        if(NULL != req->infocbfunc){
            req->infocbfunc(rc, NULL, 0, req->cbdata, NULL, NULL);
        }
        return;
    }


    pmix_output_verbose(5, prte_setop_server_output, 
                    "%s prte_setop_alloc_request_apply: validate returned %d",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), rc);

    /* Execute the set operations: Creates the new PSets */
    rc = prte_setops_define_output_psets(setops, num_setops, 0, &end_index);
    if(rc != PMIX_SUCCESS){
        PRTE_ERROR_LOG(rc);
        if(NULL != req->infocbfunc){
            req->infocbfunc(rc, NULL, 0, req->cbdata, NULL, NULL);
        }
        return;
    }

    /* Later FT requests on this input get these outputs. Without the record
     * the op still works, only repeated requests would be applied again. */
    if(PMIX_PSETOP_FT == setops[0].op && PMIX_SUCCESS != (rc = ft_record_add(&setops[0]))){
        PMIX_ERROR_LOG(rc);
    }

    /* add this request to our local request tracker array */
    req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.local_reqs, req);

    /* Start the state machine of the setops */
    for(n = 0; n < num_setops; n++){
        PRTE_ACTIVATE_SETOP_STATE(&setops[n], PRTE_SETOP_STATE_INIT);
    }
}

void prte_setop_alloc_request_cbfunc(pmix_status_t status, pmix_info_t info[], size_t ninfo, void *cbdata, pmix_release_cbfunc_t release_fn, void *release_cbdata){

    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    prte_setop_t *setops = (prte_setop_t *) req->data;
    size_t num_setops = req->sz;

    char ** alloc_ids = NULL; 
    size_t n;

    pmix_output_verbose(5, prte_setop_server_output, 
        "%s prte_setop_alloc_request_cbfunc: called with status %d and %ld infos for setop input %s",
        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), status, ninfo, setops[0].input_names[0]);

    /* If the allocation wasn't successful respond immediately */
    if(PMIX_SUCCESS != status){
        req->infocbfunc(status, NULL, 0, req->cbdata, NULL, NULL);
        if(NULL != release_fn){
            release_fn(release_cbdata);
        }
        return;
    }

    /* Xfer the scheduler results */
    if(0 < ninfo){
        req->ninfo = ninfo;
        PMIX_INFO_CREATE(req->info, ninfo);
        for(n = 0; n < ninfo; n++){
            PMIX_INFO_XFER(&req->info[n], &info[n]);
            if(PMIX_CHECK_KEY(&info[n], PMIX_ALLOC_ID)){
                alloc_ids = PMIx_Argv_split(info[n].value.data.string, ',');
            }
        }
        req->copy = true;
    }

    /* The scheduler didn't assign alloc_ids. That's an error! */
    if(NULL == setops[0].alloc_id && (size_t) PMIx_Argv_count(alloc_ids) != num_setops){
        req->infocbfunc(PMIX_ERR_NOT_FOUND, NULL, 0, req->cbdata, NULL, NULL);
        if(NULL != release_fn){
            release_fn(release_cbdata);
        }
        return;
    }

    /* Assign alloc ids */
    for(n = 0; n < num_setops; n++){
        setops[n].alloc_id = strdup(alloc_ids[n]);
        pmix_output_verbose(10, prte_setop_server_output, 
            "%s prte_setop_alloc_request_cbfunc: Assigned alloc_id %s to setop %ld/%ld in request",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setops[n].alloc_id, n + 1, num_setops);
    }
    PMIx_Argv_free(alloc_ids); 

    /* Apply the setop alloc request */
    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, prte_setop_alloc_request_apply, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
    
    if(NULL != release_fn){
        release_fn(release_cbdata);
    }
}

pmix_status_t prte_setop_alloc_request_nb(  pmix_alloc_directive_t directive,
                                pmix_info_t *info, size_t ninfo,
                                pmix_info_cbfunc_t cbfunc, void *cbdata){	
    int rc;
    size_t n;
    size_t num_setops;
    prte_pmix_server_req_t *req;
    prte_setop_t *setops;
    char tmp[256];

    pmix_output_verbose(2, prte_setop_server_output, 
                        "%s prte_setop_alloc_request_nb: Received setop alloc request of type %d and %ld infos",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directive, ninfo);

    if(!initialized){
        PRTE_ERROR_LOG(PRTE_ERR_NOT_INITIALIZED);
        return PRTE_ERR_NOT_INITIALIZED;
    }

    req = PMIX_NEW(prte_pmix_server_req_t); 
    /* upstream's constructor sets flag, which the setop server reads as
     * 'all setops of this request are done - release it' */
    req->flag = false;
    req->infocbfunc = cbfunc;
    req->cbdata = cbdata;
    req->allocdir = directive;

    /* Create the array of setops. We will apply them later based on the scheduling decision */
    if(PMIX_SUCCESS != (rc = prte_setops_create(info, ninfo, (prte_setop_t **) &req->data, &req->sz))){
        /* the setops array is not ours to free here (see prte_setops_create) */
        req->data = NULL;
        PMIX_RELEASE(req);
        return rc;
    }

    setops = (prte_setop_t *) req->data;
    num_setops = req->sz;
    req->setops = true;

    /* Terminate early if a setop requested it and one of its input PSets has
     * failed procs */
    if(PMIX_SUCCESS != (rc = prte_setops_check_ft(setops, num_setops))){
        if(PMIX_ERR_PSET_PROC_FAILED != rc){
            PRTE_ERROR_LOG(rc);
        }
        prte_setops_free(setops, num_setops);
        PMIX_RELEASE(req);
        /* respond through the callback, like any other result */
        if(NULL != cbfunc){
            cbfunc(rc, NULL, 0, cbdata, NULL, NULL);
        }
        return PMIX_SUCCESS;
    }

    /* If we have a scheduler connected just forward everything. It will take care of it and call us back if we need to do something */
    if( prte_pmix_server_globals.scheduler_connected){
        pmix_output_verbose(5, prte_setop_server_output, 
                    "%s prte_setop_alloc_request_nb: Forward request type %u and %ld infos to scheduler (input pset = %s)",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directive, ninfo, setops[0].input_names[0]);
        
        /* start by ensuring the scheduler is connected to us */
        rc = prte_pmix_set_scheduler();
        if (PMIX_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            prte_setops_free(setops, num_setops);
            req->data = NULL;
            PMIX_RELEASE(req);
            return rc;
        }        
        /* pass the request to the scheduler */
        rc = PMIx_Allocation_request_nb(directive, info, ninfo,
                                        prte_setop_alloc_request_cbfunc, req);
        if (PMIX_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            prte_setops_free(setops, num_setops);
            req->data = NULL;
            PMIX_RELEASE(req);
        }
        return rc;
        /*
        &&
        NULL != prte_ras_base.active_module && 
        NULL != prte_ras_base.active_module->pmix_allocate){
        
        pmix_output_verbose(5, prte_setop_server_output, 
                    "%s prte_setop_alloc_request_nb: Forward request type %u and %ld infos to scheduler",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directive, ninfo);
        if(PRTE_SUCCESS != (rc = prte_ras_base.active_module->pmix_allocate(directive, info, ninfo, prte_setop_alloc_request_cbfunc, req))){
            prte_setops_free((prte_setop_t *) req->data, req->sz);
            req->data = NULL;
            PMIX_RELEASE(req);
            return rc;            
        }
        return PMIX_SUCCESS;
        */
    }

    pmix_output_verbose(5, prte_setop_server_output, 
            "%s prte_setop_alloc_request_nb: Process request type %d and %ld infos locally",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directive, ninfo);
    
    /* Assign alloc ids*/
    for(n = 0; n < num_setops; n++){
        ++alloc_counter;
        snprintf(tmp, 255, "%d", alloc_counter);
        setops[n].alloc_id = strdup(tmp);
        pmix_output_verbose(10, prte_setop_server_output, 
            "%s prte_setop_alloc_request_nb: Assigned alloc_id %s to setop %ld/%ld in request",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setops[n].alloc_id, n + 1, num_setops);
    }    
    
    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, prte_setop_alloc_request_apply, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}
