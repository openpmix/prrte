/*
 * Copyright (c) 2025-2026 DynRes project.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* DPP PSet monitoring: a client asks its PMIx server to monitor a PSet (or a
 * proc); the request goes to the master, which sets up a tracker, asks every
 * daemon hosting members to collect their local metrics, aggregates the
 * contributions, and sends the result back to the requestor's daemon, which
 * hands it to its PMIx server (PMIX_MONITOR_PSET_ALERT). The generic PMIx
 * monitor requests are handled by pmix_server_monitor.c, which passes the
 * PMIX_MONITOR_PSET and PMIX_SEND_PSET_MONITOR requests here. */

#include "prte_config.h"
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <string.h>

#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_output.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/prted/pmix/pmix_server_internal.h"


static prte_pmix_server_req_t* find_server_req_by_id(const char *id, pmix_pointer_array_t *array) {
    prte_pmix_server_req_t *req = NULL;
    for (int i = 0; i < array->size; ++i) {
        req = (prte_pmix_server_req_t*) pmix_pointer_array_get_item(array, i);
        if (NULL == req || NULL == req->id) {
            continue;
        }
        if (strcmp(req->id, id) == 0) {
            return req; // Found
        }
    }
    return NULL; // Not found
}

static void monitor_cb(pmix_status_t status,
                pmix_info_t *info, size_t ninfo,
                void *cbdata,
                pmix_release_cbfunc_t cbfunc, void *release_cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(cbdata, cbfunc, release_cbdata);

    pmix_output(0, "[%s] monitor_cb triggered with status: %d and %zu info items",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), status, ninfo);

    for (size_t i = 0; i < ninfo; ++i) {
        pmix_output(0, "[%s] Info[%zu]: key = %s, type = %d",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                    i, info[i].key, info[i].value.type);
    }
}

/* Struct to hold the contributions of a particular proc */
typedef struct{
    pmix_list_item_t super;
    pmix_proc_t proc;
    pmix_list_t contributions; // list of prte_info_item_t
    size_t n_local_procs; // Number of local procs this contribution refers to
}prte_monitor_contribution_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(prte_monitor_contribution_t);

static void lc_constructor(prte_monitor_contribution_t *lc){
    PMIX_PROC_CONSTRUCT(&lc->proc);
    PMIX_CONSTRUCT(&lc->contributions, pmix_list_t);
    lc->n_local_procs = 0;
}
static void lc_destructor(prte_monitor_contribution_t *lc){
    PMIX_PROC_DESTRUCT(&lc->proc);
    PMIX_LIST_DESTRUCT(&lc->contributions);
}
PMIX_CLASS_INSTANCE(prte_monitor_contribution_t, pmix_list_item_t, lc_constructor, lc_destructor);


/* Struct to track the contributions for a monitor request */
typedef struct{
    pmix_object_t super;
    prte_proc_t *requestor; /* Daemon that sent the request */
    pmix_info_t *req_info; /* Requested monitoring info */
    size_t n_req_info;
    pmix_list_t local_contributions; /* List of local contributions for this request */
    int n_recvd;
    prte_pset_t *pset; /* PSet to be monitored */
    prte_proc_t *proc; /* Proc to be monitored */
    prte_monitor_contribution_t *global_contribution; /* The global contribution for this request */ // COLLECTION OF ALL CONTRIBUTION AS PACK AS PROCESSED VERSION (AVG)

}prte_monitor_tracker_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(prte_monitor_tracker_t);

static void mt_constructor(prte_monitor_tracker_t *mt){
    PMIX_CONSTRUCT(&mt->local_contributions, pmix_list_t);
    mt->global_contribution = (prte_monitor_contribution_t *) PMIX_NEW(prte_monitor_contribution_t);
    mt->pset = NULL;
    mt->proc = NULL;
    mt->requestor = NULL;
    mt->n_recvd = 0;
    mt->req_info = NULL;
    mt->n_req_info = 0;
}
static void mt_destructor(prte_monitor_tracker_t *mt){
    PMIX_CONSTRUCT(&mt->local_contributions, pmix_list_t);
    PMIX_RELEASE(mt->global_contribution);
}
PMIX_CLASS_INSTANCE(prte_monitor_tracker_t, pmix_object_t, mt_constructor, mt_destructor);



const char * SUPPORTED_METRICS[] = 
{
    "PMIX_CPU_CYCLES",
    "PMIX_INSTRUCTIONS",
    "PMIX_BRANCH_MISSES",
    "PMIX_TASK_CLOCK",
    "PMIX_CPU_USAGE_PERCENT",
    PMIX_PROC_OS_STATE,
    PMIX_PROC_TIME,
    PMIX_PROC_PERCENT_CPU,
    PMIX_PROC_PRIORITY,      
    PMIX_PROC_NUM_THREADS,
    PMIX_PROC_PSS,
    PMIX_PROC_VSIZE,
    PMIX_PROC_RSS,
    PMIX_PROC_PEAK_VSIZE,
    PMIX_PROC_CPU,
    PMIX_PROC_SAMPLE_TIME
};

#define AGG_INIT 0
#define AGG_AVG 1
#define AGG_MIN 2
#define AGG_MAX 3

#define AGG(op, in, out, nlocal, num)  \
    do {                        \
        if ((op) == AGG_MIN) {   \
            if ((in) < (out)) (out) = (in); \
        } else if ((op) == AGG_MAX) { \
            if ((in) > (out)) (out) = (in); \
        } else if ((op) == AGG_AVG) { \
            (out) += ((in) * nlocal); /* Sum for averaging */ \
        } else if ((op) == AGG_INIT){ \
            (out) = (in); \
        }                         \
        (num) += (nlocal); \
    } while(0)

static bool is_metric_supported(char * metric){
    for(int i = 0; i < sizeof(SUPPORTED_METRICS)/sizeof(char *); i++){
        if(0 == strcmp(metric, SUPPORTED_METRICS[i])){
            return true;
        }
    }
    return false;
}

static void aggregate_contributions(prte_monitor_tracker_t *trk, int agg_mode){
    prte_monitor_contribution_t *mc;
    prte_info_item_t *info_ctr, *info_itm;
    int num;
    
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s monitor aggregate %ld req",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        trk->n_req_info);

    for(size_t i = 0; i < trk->n_req_info; i++){
        pmix_output_verbose(20, prte_pmix_server_globals.output,
                        "%s monitor aggregate check %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        trk->req_info[i].key);
        if( !is_metric_supported(trk->req_info[i].key)){
            continue;
        }

        info_ctr = (prte_info_item_t *) PMIX_NEW(prte_info_item_t);
        strcpy(info_ctr->info.key, trk->req_info[i].key);

        bool first = true;
        num = 0;
        PMIX_LIST_FOREACH(mc, &trk->local_contributions, prte_monitor_contribution_t){
            pmix_output_verbose(30, prte_pmix_server_globals.output,
                        "%s monitor aggregate num infos in local contribution %d %d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        pmix_list_get_size(&mc->contributions));
            PMIX_LIST_FOREACH(info_itm, &mc->contributions, prte_info_item_t){
                if(NULL == info_itm){
                    continue;
                }
                if(NULL == &info_itm->info){
                    continue;
                }
                if(NULL == info_itm->info.key){
                    continue;
                }
                if(NULL == info_ctr->info.key){
                    continue;
                }

                if(PMIX_CHECK_KEY(&info_itm->info, info_ctr->info.key)){
                    info_ctr->info.value.type = info_itm->info.value.type;
                    switch(info_itm->info.value.type){
                        case PMIX_INT:
                            if(first){
                                AGG(AGG_INIT, info_itm->info.value.data.integer, info_ctr->info.value.data.integer, mc->n_local_procs, num);
                            }else{
                                AGG(agg_mode, info_itm->info.value.data.integer, info_ctr->info.value.data.integer, mc->n_local_procs, num);
                            }
                            break;
                        case PMIX_UINT64:
                            if(first){
                                AGG(AGG_INIT, info_itm->info.value.data.uint64, info_ctr->info.value.data.uint64, mc->n_local_procs, num);
                            }else{
                                AGG(agg_mode, info_itm->info.value.data.uint64, info_ctr->info.value.data.uint64, mc->n_local_procs, num);
                            }
                            break;
                        case PMIX_DOUBLE:
                            if(first){
                                AGG(AGG_INIT, info_itm->info.value.data.dval, info_ctr->info.value.data.dval, mc->n_local_procs, num);
                            }else{
                                AGG(agg_mode, info_itm->info.value.data.dval, info_ctr->info.value.data.dval, mc->n_local_procs, num);
                            }
                            break;
                        case PMIX_FLOAT:
                            if(first){
                                pmix_output_verbose(40, prte_pmix_server_globals.output,
                                    "%s monitor aggregate init local contr %s %s, %f",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    info_itm->info.key, info_ctr->info.key,  info_itm->info.value.data.fval);

                                AGG(AGG_INIT, info_itm->info.value.data.fval, info_ctr->info.value.data.fval, mc->n_local_procs, num);
                            }else{
                                pmix_output_verbose(40, prte_pmix_server_globals.output,
                                    "%s monitor aggregate combine local contr %s %s, %f %f",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    info_itm->info.key, info_ctr->info.key,  info_itm->info.value.data.fval, info_ctr->info.value.data.fval);
                                AGG(agg_mode, info_itm->info.value.data.fval, info_ctr->info.value.data.fval, mc->n_local_procs, num);
                            }
                            break;
                    }
                }
            }
            first = false;
        }
        pmix_output_verbose(30, prte_pmix_server_globals.output,
                    "%s monitor aggregate NUM = %d",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num);

        if(num > 0){
            if(agg_mode == AGG_AVG){
                switch(info_ctr->info.value.type){
                    case PMIX_INT:
                        info_ctr->info.value.data.integer /= num;
                        break;
                    case PMIX_DOUBLE:
                        info_ctr->info.value.data.dval /= num;
                        break;
                    case PMIX_FLOAT:
                    pmix_output_verbose(30, prte_pmix_server_globals.output,
                    "%s monitor aggregate avg devide %f by %d",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                    info_ctr->info.value.data.fval, num);
                        info_ctr->info.value.data.fval /= num;
                        break;
                }
            }
            pmix_output_verbose(30, prte_pmix_server_globals.output,
                    "%s monitor aggregate append %s",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                    info_ctr->info.key);
            pmix_list_append(&trk->global_contribution->contributions, &info_ctr->super);
        }

        if(0 == (trk->req_info[i].key, PMIX_PROC_PSS))
            pmix_output_verbose(20, prte_pmix_server_globals.output,
                    "%s monitor aggregate check %s",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                    trk->req_info[i].key);
    }
    
}

/*  TODO: This function receives updates from monitor_update_handler
    a) if Master: 
        - add local contribution to tracker for this request
        - if all local contributions received:
            - forward update to initial requestor (daemon who's pmix_server_monitor was triggered)
                - if it is ourself do b)
    b) call PMIX_Process_Monitor with PSET_UPDATE to provide the update to the PMIx server. The PMIx server might then find this update in the check_perfevent function and forward it to the requestor 
*/
void prte_pmix_server_process_pset_monitor_update(int status, pmix_proc_t *sender,
                                               pmix_data_buffer_t *buffer,
                                               prte_rml_tag_t tg, void *cbdata)
{

    pmix_proc_t source, *procs_to_monitor = NULL;
    pmix_info_t monitor;
    prte_monitor_tracker_t *mt, *monitor_req;
    prte_monitor_contribution_t *lc_item, *lc;
    prte_pset_t *pset = NULL;
    pmix_info_t *info, *directives = NULL;
    prte_info_item_t *info_itm, *info_itm2;
    size_t ninfo, n_procs_to_monitor, ndirs = 0;
    prte_proc_t *proc, *requestor_daemon;
    prte_job_t *jdata;
    int ret, cnt, idx;
    bool found;
    char *monitor_id;

    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s MONITOR UPDATE received from %s:%d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        sender->nspace, sender->rank);

    // Unpack the requestor TODO: source
    cnt = 1;
    ret = PMIx_Data_unpack(NULL, buffer, &source, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    // Unpack the number of directives included in this update
    ret = PMIx_Data_unpack(NULL, buffer, &ndirs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    // Allocate and unpack the array of directives
    PMIX_INFO_CREATE(directives, ndirs);
    cnt = (int)ndirs;
    ret = PMIx_Data_unpack(NULL, buffer, directives, &cnt, PMIX_INFO);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_INFO_FREE(directives, ndirs);
        return;
    }

    // Unpack the request ID
    cnt = 1;
    int req_id;
    ret = PMIx_Data_unpack(NULL, buffer, &req_id, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_INFO_FREE(directives, ndirs);
        return;
    }

    PMIX_INFO_LOAD(&monitor, PMIX_SEND_PSET_MONITOR, NULL, PMIX_POINTER);

    if (PRTE_PROC_IS_MASTER) {
        // Find the corresponding server-side tracker using the request ID
        prte_pmix_server_req_t *req = pmix_pointer_array_get_item(&prte_pmix_server_globals.remote_reqs, req_id);
        
        /* No tracker: Some proc just sent us **GLOBAL** monitoring info for a remote object (remote process or global PSet info) 
            We check if someone is interested in this info, i.e. if we have a tracker for this PSet / Proc
        */
        if (NULL == req) {

            pmix_output_verbose(2, prte_pmix_server_globals.output,
                    "%s: MONITOR UPDATE [NO active tracker]: Find interested trackers",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

            /* Find pset / proc */
            for (size_t i = 0; i < ndirs; ++i) {
                /* TODO: Move outside master */
                if (PMIX_CHECK_KEY(&directives[i], PMIX_MONITOR_PSET_NAME)) {
                    pset = prte_get_pset_object(directives[i].value.data.string);
                    procs_to_monitor = pset->members;
                    n_procs_to_monitor = pset->num_members;
                }else if (PMIX_CHECK_KEY(&directives[i], PMIX_MONITOR_PROC_NAME)) {
                    procs_to_monitor = (pmix_proc_t *)directives[i].value.data.proc;
                    n_procs_to_monitor = 1;
                }else if (PMIX_CHECK_KEY(&directives[i], PMIX_MONITOR_ID)){
                    monitor_id = directives[i].value.data.string;
                }
            }

            
            for(int i = 0; i < prte_pmix_server_globals.remote_reqs.size; i++){
                req = pmix_pointer_array_get_item(&prte_pmix_server_globals.remote_reqs, i);
                if(NULL == req){
                    continue;
                }

                if(NULL == req->key || 0 != strcmp(req->key, "monitor")){
                    continue;
                }

                monitor_req = (prte_monitor_tracker_t *) req->pset_monitor;

                if( (NULL != pset && NULL == monitor_req->pset) ||
                    (NULL != pset && NULL != monitor_req->pset && 0 != strcmp(pset->name, monitor_req->pset->name)) ||
                    (NULL != procs_to_monitor && NULL != monitor_req->proc && !PMIX_CHECK_PROCID(procs_to_monitor, &monitor_req->proc->name))){
                    continue;
                }

                pmix_output_verbose(2, prte_pmix_server_globals.output,
                                    "%s: MONITOR UPDATE [NO active tracker]: Appending global contribution to req %d: %s",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), i, req->id);

                /* Append the metric */
                for (size_t j = 0; j < ndirs; ++j) {

                    /* TODO: Move outside master */
                    if (PMIX_CHECK_KEY(&directives[j], PMIX_PSET_NAME) ||
                        PMIX_CHECK_KEY(&directives[j], PMIX_MONITOR_PROC_NAME) ||
                        PMIX_CHECK_KEY(&directives[j], PMIX_MONITOR_ID)
                    ) {
                        continue;
                    }

                    pmix_output_verbose(11, prte_pmix_server_globals.output,
                                        "%s: MONITOR UPDATE [NO active tracker]: Appending: %s:%d",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directives[j].key, directives[j].value.type);

                    prte_info_item_t *info_itm = (prte_info_item_t *) PMIX_NEW(prte_info_item_t);
                    PMIX_INFO_XFER(&info_itm->info, &directives[j]);

                    pmix_list_append(&monitor_req->global_contribution->contributions, &info_itm->super);
                }

                /* If they provided data we can send it to the PMIx server hosting the procs */
                if(NULL != procs_to_monitor && NULL != (jdata = prte_get_job_data_object(procs_to_monitor[0].nspace))){
                    requestor_daemon = monitor_req->requestor->node->daemon;
                    if(requestor_daemon->name.rank == PRTE_PROC_MY_NAME->rank) {
                    
                        pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s: MONITOR UPDATE [NO active tracker]: Sending update to LOCAL server (master) ",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
                        PMIx_Process_monitor_nb(&monitor, PMIX_MONITOR_PSET_ALERT,
                                    directives, ndirs, monitor_cb, NULL);
                    }else{
                        // Prepare and pack the monitor request message
                        pmix_data_buffer_t *forward_buf;
                        PMIX_DATA_BUFFER_CREATE(forward_buf);
                    
                        // Pack requestor info, monitor info, directives, and tracking id
                        PMIx_Data_pack(NULL, forward_buf, &source, 1, PMIX_PROC);
                        PMIx_Data_pack(NULL, forward_buf, &ndirs, 1, PMIX_SIZE);
                        PMIx_Data_pack(NULL, forward_buf, directives, ndirs, PMIX_INFO);
                        int idx = -1; 
                        PMIx_Data_pack(NULL, forward_buf, &idx, 1, PMIX_INT);
                    
                        pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s: MONITOR UPDATE [NO active tracker]: Sending update to remote server (daemon): %d",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), requestor_daemon->name.rank);
                    
                        // Send the packed buffer to the target daemon
                        PRTE_RML_SEND(ret, requestor_daemon->name.rank, forward_buf, PRTE_RML_TAG_PSET_MONITOR_UPDATE);
                    }
                }
            
            }
            return;
        }

        /* If we have a tracker we need to add the **LOCAL** contribtion.
           If all contributions have been received we need to inform the requestor
        */
        mt = (prte_monitor_tracker_t *) req->pset_monitor;

        pmix_output_verbose(2, prte_pmix_server_globals.output,
                "%s: MONITOR UPDATE [Active tracker]: BEFORE: got %ld of %ld local contributions",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), mt->n_recvd, pmix_list_get_size(&mt->local_contributions));

        requestor_daemon = mt->requestor->node->daemon;
        PMIX_LIST_FOREACH(lc_item, &mt->local_contributions, prte_monitor_contribution_t){
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                "%s: MONITOR UPDATE [Active tracker]: DURING: got %ld of %ld local contributions %s:%d vs. %s:%d",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), mt->n_recvd, pmix_list_get_size(&mt->local_contributions),
                lc_item->proc.nspace, lc_item->proc.rank, source.nspace, source.rank);
            if(!PMIX_CHECK_PROCID(&lc_item->proc, &source)){
                continue;
            }
            if(0 == pmix_list_get_size(&lc_item->contributions)){
                ++mt->n_recvd;
            }
            for(int i = 0; i < ndirs; i++){
                found = false;
                PMIX_LIST_FOREACH_SAFE(info_itm, info_itm2, &lc_item->contributions, prte_info_item_t){
                    if(PMIX_CHECK_KEY(&info_itm->info, directives[i].key)){
                    pmix_output_verbose(40, prte_pmix_server_globals.output,
                            "%s: MONITOR UPDATE [Active tracker]: DURING: update local contributions: %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directives[i].key);
                        PMIX_INFO_DESTRUCT(&info_itm->info);
                        PMIX_INFO_CONSTRUCT(&info_itm->info);
                        PMIX_INFO_XFER(&info_itm->info, &directives[i]);
                        found = true;
                        break;
                    }
                }
                if(!found){
                    info_itm = (prte_info_item_t *) PMIX_NEW(prte_info_item_t);
                    PMIX_INFO_XFER(&info_itm->info, &directives[i]);
                    pmix_output_verbose(40, prte_pmix_server_globals.output,
                            "%s: MONITOR UPDATE [Active tracker]: DURING: add local contributions: %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directives[i].key);
                    pmix_list_append(&lc_item->contributions, &info_itm->super);
                }
            }
        }
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                "%s: MONITOR UPDATE [Active tracker]: AFTER got %ld of %ld local contributions",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), mt->n_recvd, pmix_list_get_size(&mt->local_contributions));
        if(mt->n_recvd == pmix_list_get_size(&mt->local_contributions)){
            
            aggregate_contributions(mt, AGG_AVG); // TODO: Check directives
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                "%s: MONITOR UPDATE [Active tracker]: After aggregate _> %d global contributions",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), pmix_list_get_size(&mt->global_contribution->contributions));  
            ninfo = pmix_list_get_size(&mt->global_contribution->contributions) + 1;
            PMIX_INFO_CREATE(info, ninfo);
            int i = 0;
            PMIX_LIST_FOREACH(info_itm, &mt->global_contribution->contributions, prte_info_item_t){
                PMIX_INFO_XFER(&info[i], &info_itm->info);
                ++i;
            }
            if(NULL != mt->pset){
                PMIX_INFO_LOAD(&info[i], PMIX_MONITOR_PSET_NAME, mt->pset->name, PMIX_STRING);
            }else if(NULL != mt->proc){
                PMIX_INFO_LOAD(&info[i], PMIX_MONITOR_PROC_NAME, &mt->proc->name, PMIX_PROC);
            }else{
                PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            }
            i++;  
            if(mt->requestor->node->daemon->name.rank == PRTE_PROC_MY_NAME->rank){
                pmix_output_verbose(2, prte_pmix_server_globals.output,
                    "%s: MONITOR UPDATE [Active tracker]: After aggregate -> Sending update to LOCAL server (master)",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));  
                PMIx_Process_monitor_nb(&monitor, PMIX_MONITOR_PSET_ALERT,
                           info, ninfo, monitor_cb, NULL);
                PMIX_INFO_FREE(info, ninfo);
            }else{
                // Prepare and pack the monitor request message
                pmix_data_buffer_t *forward_buf;
                PMIX_DATA_BUFFER_CREATE(forward_buf);
                // Pack requestor info, monitor info, directives, and tracking id
                PMIx_Data_pack(NULL, forward_buf, &mt->requestor, 1, PMIX_PROC);
                PMIx_Data_pack(NULL, forward_buf, &ninfo, 1, PMIX_SIZE);
                PMIx_Data_pack(NULL, forward_buf, info, ninfo, PMIX_INFO);
                PMIX_INFO_FREE(info, ninfo);
                int idx = -1;
                PMIx_Data_pack(NULL, forward_buf, &idx, 1, PMIX_INT);
                pmix_output_verbose(2, prte_pmix_server_globals.output,
                    "%s: MONITOR UPDATE [Active tracker]: After aggregate -> Sending update to REMOTE server (daemon): %d",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), requestor_daemon->name.rank); 
                // Send the packed buffer to the requestor daemon
                PRTE_RML_SEND(ret, requestor_daemon->name.rank, forward_buf, PRTE_RML_TAG_PSET_MONITOR_UPDATE);
            }

            /* Reset contributions */
            PMIX_LIST_DESTRUCT(&mt->global_contribution->contributions);
            PMIX_CONSTRUCT(&mt->global_contribution->contributions, pmix_list_t);
            PMIX_LIST_FOREACH(lc_item, &mt->local_contributions, prte_monitor_contribution_t){
                PMIX_LIST_DESTRUCT(&lc_item->contributions);
                PMIX_CONSTRUCT(&lc_item->contributions, pmix_list_t);
                mt->n_recvd = 0;
            }

        }
    }else{
        /* Non-master just provides the update to their local PMIx Server */
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s:  MONITOR UPDATE [daemon] Passing down update to local PMIx Server",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        
        PMIx_Process_monitor_nb(&monitor, PMIX_MONITOR_PSET_ALERT,
                                directives, ndirs, monitor_cb, NULL);

    }
     

    PMIX_INFO_FREE(directives, ndirs);
}

/*  TODO: This function triggers 
    a) if PRTE_MASTER, setup a tracker object for this request. 
        - The tracker needs to track the contributions from the different daemons (done in recv of PRTE_RML_MONITOR_UPDATE)
        - Forward PRTE_RML_MONTOR_REQ messages to all daemons that host processes of the PSet
        - If PRTE_MASTER host processes also do b)
    b) - setup tracker and call PMIx_Process_monitor_nb to start collecting local contribution to monitoring data (will be delivered to notification callback)
        -  In notification callback: send monitoring update to Master */
void prte_pmix_server_process_pset_monitor_request(int status, pmix_proc_t *sender,
                                                pmix_data_buffer_t *buffer,
                                                prte_rml_tag_t tg, void *cbdata)
{
    pmix_proc_t requestor;
    pmix_info_t monitor;
    pmix_info_t *directives, *info, *range = NULL;
    size_t ninfo, ndirs;
    int cnt, idx;
    pmix_status_t ret;
    prte_monitor_tracker_t *mt;
    prte_monitor_contribution_t *lc_item, *lc;
    prte_pset_t *pset = NULL;
    pmix_proc_t *target = NULL;
    pmix_proc_t *procs_to_monitor = NULL;
    prte_job_t *jdata;
    prte_proc_t *proc, *requestor_proc, *proc_daemon;
    char *monitor_id;
    size_t n_procs_to_monitor;
    pmix_data_range_t data_range;

    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s MONITOR REQUEST received from %s:%d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        sender->nspace, sender->rank);

    // Unpack requestor
    cnt = 1;
    ret = PMIx_Data_unpack(NULL, buffer, &requestor, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s MONITOR REQUEST received from [%s:%d], requestor: [%s:%d] ",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        sender->nspace, sender->rank, requestor.nspace, requestor.rank);

    // Unpack the number of directives included in this update
    ret = PMIx_Data_unpack(NULL, buffer, &ndirs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    cnt = (int) ndirs;
    // Allocate and unpack the array of directives
    PMIX_INFO_CREATE(directives, ndirs);
    ret = PMIx_Data_unpack(NULL, buffer, directives, &cnt, PMIX_INFO);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_INFO_FREE(directives, ndirs);
        return;
    }

    /* Unpack remote index */
    cnt = 1;
    ret = PMIx_Data_unpack(NULL, buffer, &idx, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_INFO_FREE(directives, ndirs);
        return;
    }

    for (size_t i = 0; i < ndirs; ++i) {
        pmix_output_verbose(30, prte_pmix_server_globals.output,
                            "%s: MONITOR REQUEST: directive recieved in monitor_request: %s:%d",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), directives[i].key, directives[i].value.type);
        /* TODO: Move outside master */
        if (PMIX_CHECK_KEY(&directives[i], PMIX_MONITOR_PSET_NAME)) {
            pset = prte_get_pset_object(directives[i].value.data.string);
            procs_to_monitor = pset->members;
            n_procs_to_monitor = pset->num_members;
        }else if (PMIX_CHECK_KEY(&directives[i], PMIX_MONITOR_PROC_NAME)) {
            procs_to_monitor = (pmix_proc_t *)directives[i].value.data.proc;
            n_procs_to_monitor = 1;
        }else if (PMIX_CHECK_KEY(&directives[i], PMIX_MONITOR_ID)){
            monitor_id = directives[i].value.data.string;
        }else if (PMIX_CHECK_KEY(&directives[i], PMIX_RANGE)){
            range = &directives[i];
            range->value.data.range = PMIX_RANGE_LOCAL;
        }
    }

    bool is_requestor_deamon = false;
    // Forward to other daemons that includes specific psets.
    if (PRTE_PROC_IS_MASTER) {

        if(NULL == procs_to_monitor || NULL == monitor_id){
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            PMIX_INFO_FREE(directives, ndirs);
            return;
        }

        jdata = prte_get_job_data_object(requestor.nspace);
        if (NULL == jdata) {
            PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
            PMIX_INFO_FREE(directives, ndirs);
            return;
        }
        requestor_proc = prte_get_proc_object_by_rank(jdata, requestor.rank);

        // create a global tracker object 
        prte_pmix_server_req_t *global_req;
        global_req = PMIX_NEW(prte_pmix_server_req_t);
        global_req->key = strdup("monitor");
        global_req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.remote_reqs, global_req);
        mt = PMIX_NEW(prte_monitor_tracker_t);
        mt->requestor = requestor_proc;
        global_req->pset_monitor = mt;
        global_req->id = strdup(monitor_id);

        if(NULL != pset){
            mt->pset = pset;
        }else{
            jdata = prte_get_job_data_object(procs_to_monitor[0].nspace);
            mt->proc = prte_get_proc_object_by_rank(jdata, procs_to_monitor[0].rank);
        }

        if(NULL == mt->pset && NULL == mt->proc){
            PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        }

        PMIX_INFO_CREATE(mt->req_info, ndirs);
        mt->n_req_info = ndirs; 
        for(size_t j = 0; j < ndirs; j++){
            PMIX_INFO_XFER(&mt->req_info[j], &directives[j]);
        }

        /* Request local contributions */
        for (size_t j = 0; j < n_procs_to_monitor; ++j) {
            pmix_proc_t *pmix_member = &procs_to_monitor[j];
            // Get the job data for the given namespace
            jdata = prte_get_job_data_object(pmix_member->nspace);
            if (NULL == jdata) {
                continue;
            }
            // Get the proc object by its rank
            proc = prte_get_proc_object_by_rank(jdata, pmix_member->rank);
            if (NULL == proc || NULL == proc->node || NULL == proc->node->daemon) {
                continue;
            }
            proc_daemon = proc->node->daemon;
            lc = NULL;
            
            /* Check if we already have a contribution item for this daemon */
            PMIX_LIST_FOREACH(lc_item, &mt->local_contributions, prte_monitor_contribution_t){
                if(PMIX_CHECK_PROCID(&proc_daemon->name, &lc_item->proc)){
                    lc = lc_item;
                    break;
                }
            }
            
            if(NULL != lc){
                lc->n_local_procs++;
                continue;
            }
            
            /* Need to create a new contribution tracker for this daemon */
            lc = PMIX_NEW(prte_monitor_contribution_t);
            lc->n_local_procs++;
            PMIX_PROC_LOAD(&lc->proc, proc_daemon->name.nspace, proc_daemon->name.rank);
            pmix_list_append(&mt->local_contributions, &lc->super);

            /* Tell server that we are only interested in local contribution */
            int i = 0;
            if(NULL == range){
                i = 1;
                ninfo = ndirs + 1;
                PMIX_INFO_CREATE(info, ninfo);
                data_range = PMIX_RANGE_LOCAL;
                PMIX_INFO_LOAD(&info[0], PMIX_RANGE, &data_range, PMIX_DATA_RANGE);
            }else{
                ninfo = ndirs;
                PMIX_INFO_CREATE(info, ninfo);
            }
            for(size_t k = 0; k < ndirs; k++){
                PMIX_INFO_XFER(&info[i], &directives[k]);
                i++;
            }

            /* If we are the target daemon start the monitor request*/
            if(proc_daemon->name.rank == PRTE_PROC_MY_PROCID->rank){

                // create a local tracker object 
                prte_pmix_server_req_t *local_req;
                local_req = PMIX_NEW(prte_pmix_server_req_t);
                local_req->id = strdup(monitor_id);
                local_req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.local_reqs, local_req);
                local_req->remote_index = global_req->local_index;

                PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_PSET, NULL, PMIX_POINTER);

                pmix_output_verbose(2, prte_pmix_server_globals.output,
                    "%s MONITOR REQUEST: Requesting local contribution from MASTER",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
             
                /* Start the request */
                PMIx_Process_monitor_nb(&monitor, PMIX_MONITOR_PSET_ALERT, info, ninfo, monitor_cb, NULL);
                continue;
            }
            
            // Prepare and pack the monitor request message
            pmix_data_buffer_t *dbuf;
            PMIX_DATA_BUFFER_CREATE(dbuf);
            // Pack and send the message
            PMIx_Data_pack(NULL, dbuf, &requestor, 1, PMIX_PROC);
            PMIx_Data_pack(NULL, dbuf, &ninfo, 1, PMIX_SIZE);
            PMIx_Data_pack(NULL, dbuf, info, ninfo, PMIX_INFO);
            PMIx_Data_pack(NULL, dbuf, &global_req->local_index, 1, PMIX_INT);
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                "%s MONITOR REQUEST: Sending request for local contribution to DAEMON [%d]",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), proc_daemon->name.rank);
            // Send the packed buffer to the target daemon
            PRTE_RML_SEND(status, proc_daemon->name.rank, dbuf, PRTE_RML_TAG_PSET_MONITOR_REQ);
        }
    }else{
        // Worker daemon starts local monitoring request in server
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s: MONITOR REQUEST: [DAEMON] passing down monitor request to local PMIx Server",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

        // create a local tracker object 
        prte_pmix_server_req_t *local_req;
        local_req = PMIX_NEW(prte_pmix_server_req_t);
        local_req->id = strdup(monitor_id);
        local_req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.local_reqs, local_req);
        local_req->remote_index = idx;
        
        PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_PSET, NULL, PMIX_POINTER);
        PMIx_Process_monitor_nb(&monitor, PMIX_MONITOR_PSET_ALERT, directives, ndirs, monitor_cb, NULL);
    }

    PMIX_INFO_FREE(directives, ndirs);
}


static void _monitor_threadshift(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_ACQUIRE_OBJECT(cd);

    if (NULL != cd->infocbfunc) {
        cd->infocbfunc(PMIX_SUCCESS, NULL, 0, cd->cbdata, NULL, NULL);
    }

    PMIX_RELEASE(cd);
}

/*  TODO: The PMIx server reqests help to monitor remote processes.
    - Forward the request to the PRRTE master (see pmix_server_log_fn for reference)
    - Use a new RML TAG for this, e.g. PRTE_RML_TAG_PSET_MONITOR_REQ */
pmix_status_t prte_pmix_server_pset_monitor_fn(const pmix_proc_t *requestor,
                                      const pmix_info_t *monitor, pmix_status_t error,
                                      const pmix_info_t directives[], size_t ndirs,
                                      pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_data_buffer_t *buf;
    int rc;

    PRTE_HIDE_UNUSED_PARAMS(error);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s [pmix_server_monitor_fn] monitor request received from %s:%d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        requestor->nspace, requestor->rank);

    PMIX_DATA_BUFFER_CREATE(buf);

    // Pack the requestor
    rc = PMIx_Data_pack(NULL, buf, (void *)requestor, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }

    rc = PMIx_Data_pack(NULL, buf, &ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }

    // Pack the directives array
    rc = PMIx_Data_pack(NULL, buf, (void *)directives, ndirs, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }

    // Pack a dummy local req index directives array
    int idx = -1;
    rc = PMIx_Data_pack(NULL, buf, &idx, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }

    if (PMIX_CHECK_KEY(monitor, PMIX_MONITOR_PSET)) {
        // Send monitor request to PRTE master
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s: [pmix_server_monitor_fn] Sending monitor request to MASTER",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

        PRTE_RML_SEND(rc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_PSET_MONITOR_REQ);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
        }
    }
    else if (PMIX_CHECK_KEY(monitor, PMIX_SEND_PSET_MONITOR)) {
        // Send monitor update to PRTE master
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s: [pmix_server_monitor_fn] Sending monitor update to MASTER",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));


        PRTE_RML_SEND(rc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_PSET_MONITOR_UPDATE);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
        }
    }

    prte_pmix_server_op_caddy_t *cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->infocbfunc = cbfunc;
    cd->cbdata = cbdata;

    PRTE_SERVER_PMIX_THREADSHIFT(PRTE_NAME_WILDCARD, NULL, rc,
                             NULL, NULL, 0,
                             _monitor_threadshift, NULL, cd);

    return PMIX_SUCCESS;
}

void prte_pmix_server_pset_monitor_update_handler(size_t evhdlr_registration_id, pmix_status_t status,
                            const pmix_proc_t *source,
                            pmix_info_t info[], size_t ninfo,
                            pmix_info_t results[], size_t nresults,
                            pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    int rc = PMIX_SUCCESS;
    pmix_data_buffer_t *buf;
    char *req_id = NULL;
    prte_pmix_server_req_t *req;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s [monitor_update_handler] called on behalf of proc %s:%u with %" PRIsize_t " infos",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), source->nspace, source->rank, ninfo);

    PRTE_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, results, nresults);

    for(size_t i = 0; i < ninfo; i++){
        if(PMIX_CHECK_KEY(&info[i], PMIX_MONITOR_ID)){
            req_id = info[i].value.data.string;
        }
    }

    if(NULL == req_id){
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s monitor_update_handler req_id is NULL",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        rc = PMIX_ERR_BAD_PARAM;
        goto callback;
    }

    // Find the corresponding server-side tracker using the request ID
    req = find_server_req_by_id(req_id, &prte_pmix_server_globals.local_reqs);
    if (NULL == req) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s [monitor_update_handler] no req found for id %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req_id);
        PRTE_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        rc = PMIX_ERR_NOT_FOUND;
        goto callback;
    }

    PMIX_DATA_BUFFER_CREATE(buf);

    PMIx_Data_pack(NULL, buf, (void *)source, 1, PMIX_PROC);
    PMIx_Data_pack(NULL, buf, &ninfo, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, buf, info, ninfo, PMIX_INFO);
    PMIx_Data_pack(NULL, buf, &req->remote_index, 1, PMIX_INT);


    pmix_output_verbose(2, prte_pmix_server_globals.output,
                    "%s [monitor_update_handler] forward update to MASTER for monitor_id %s",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req_id);
    PRTE_RML_SEND(rc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_PSET_MONITOR_UPDATE);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }

callback:
    if (NULL != cbfunc) {
        cbfunc(rc, NULL, 0, NULL, NULL, cbdata);
    }
}
