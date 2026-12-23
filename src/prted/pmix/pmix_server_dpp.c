/*
 * Copyright (c) 2022-2026 Technical University of Munich.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Set operations on process sets (Dynamic Processes with PSets, DPP).
 *
 * An application offers a change of a part of itself with
 * PMIx_Allocation_request(PMIX_ALLOC_SETOP): the operation's type
 * (PMIX_PSETOP_TYPE), its input process sets (PMIX_PSETOP_INPUT) and a
 * description of what it can accept (PMIX_PSETOP_COL). The request reaches
 * the master through the ordinary allocation path (prte_ras_base_modify).
 *
 * Who decides: a scheduler attached to the DVM gets the request and answers
 * it with its decision - the nodes and process counts to add and to remove
 * and the names of the output psets. Without a scheduler the master decides
 * itself from the free slots it knows of.
 *
 * How it is carried out - with the DVM's ordinary machinery, never by
 * changing a running job:
 *   - processes are added as a NEW job, launched like any spawn
 *     (prte_pmix_server_launch_job), one app per node with the decided
 *     count. Its name is chosen before it is launched, so the output psets
 *     can name its procs. A namespace never changes once it is running;
 *   - processes are removed by letting them exit: the application learns
 *     from the result which of its procs go, and they leave by themselves.
 *     Their slots are recovered as they terminate;
 *   - the output psets are defined on every daemon (PRTE_DAEMON_DEFINE_PSET).
 *
 * The requester is answered (PMIX_ALLOC_ID, PMIX_PSETOP_OUTPUT) once the
 * added procs have all registered. The operation is over once the removed
 * procs have also terminated: the master then raises PMIX_PSETOP_FINALIZED
 * on every daemon and to the scheduler.
 *
 * Every job's launch is an operation too: ADD with the empty input "",
 * producing the job's launch pset. It is finalized as soon as the job has
 * registered, which tells a scheduler that launched the job that it runs.
 *
 * All state lives on the master and is touched only on the PRRTE progress
 * thread. A daemon answers the queries it cannot answer by deferring them
 * to the master.
 */

#include "prte_config.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/rmaps/base/base.h"
#include "src/mca/schizo/base/base.h"
#include "src/mca/state/state.h"
#include "src/mca/state/base/base.h"
#include "src/grpcomm/grpcomm.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/attr.h"
#include "src/prted/pmix/pmix_server_internal.h"

/****    LOOKUPS OF PSETS (also without DPP)    ****/

prte_pmix_server_pset_t *prte_pmix_server_dpp_get_pset(const char *name)
{
    prte_pmix_server_pset_t *ps;

    if (NULL == name) {
        return NULL;
    }
    PMIX_LIST_FOREACH (ps, &prte_pmix_server_globals.psets, prte_pmix_server_pset_t) {
        if (NULL != ps->name && 0 == strcmp(ps->name, name)) {
            return ps;
        }
    }
    return NULL;
}

bool prte_pmix_server_dpp_pset_has_nspace(prte_pmix_server_pset_t *ps, const char *nspace)
{
    size_t n;

    for (n = 0; n < ps->num_members; n++) {
        if (PMIX_CHECK_NSPACE(ps->members[n].nspace, nspace)) {
            return true;
        }
    }
    return false;
}

/* answer an offered set operation that is not carried out: DPP is not
 * built or not enabled (prte_pmix_dpp) */
static void dpp_refuse(prte_pmix_server_req_t *req)
{
    if (NULL != req->infocbfunc) {
        req->infocbfunc(PMIX_ERR_NOT_SUPPORTED, NULL, 0, req->cbdata,
                        prte_pmix_server_req_release, req);
        return;
    }
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
    PMIX_RELEASE(req);
}

#if PRTE_HAVE_DPP

/* the states of a set operation */
#define DPP_STATE_INIT       0
#define DPP_STATE_LAUNCHING  1   // waiting for the added procs to register
#define DPP_STATE_PENDING    2   // answered, waiting for the application
#define DPP_STATE_FINALIZED  3
#define DPP_STATE_ERROR      4

typedef struct {
    pmix_list_item_t super;
    pmix_alloc_directive_t op;
    char *alloc_id;
    char **input_names;
    size_t n_input_names;
    char **output_names;
    size_t n_output_names;
    pmix_info_t *col;
    size_t n_col;
    pmix_nspace_t nspace;       // job of the first member of the first input
    int state;
    pmix_status_t error_code;
    /* the job that runs the added procs, if any */
    pmix_nspace_t child;
    bool launching;
    /* removed procs that have not terminated yet */
    pmix_proc_t *sub;
    size_t nsub;
    size_t nsub_left;
    /* a job launch, finalized once the job has registered */
    bool launch_op;
    struct dpp_request_t *dreq;
} dpp_setop_t;

static void sop_con(dpp_setop_t *p)
{
    p->op = PMIX_PSETOP_NULL;
    p->alloc_id = NULL;
    p->input_names = NULL;
    p->n_input_names = 0;
    p->output_names = NULL;
    p->n_output_names = 0;
    p->col = NULL;
    p->n_col = 0;
    PMIX_LOAD_NSPACE(p->nspace, NULL);
    p->state = DPP_STATE_INIT;
    p->error_code = PMIX_SUCCESS;
    PMIX_LOAD_NSPACE(p->child, NULL);
    p->launching = false;
    p->sub = NULL;
    p->nsub = 0;
    p->nsub_left = 0;
    p->launch_op = false;
    p->dreq = NULL;
}
static void sop_des(dpp_setop_t *p)
{
    free(p->alloc_id);
    PMIx_Argv_free(p->input_names);
    PMIx_Argv_free(p->output_names);
    if (NULL != p->col) {
        PMIX_INFO_FREE(p->col, p->n_col);
    }
    free(p->sub);
}
static PMIX_CLASS_INSTANCE(dpp_setop_t, pmix_list_item_t, sop_con, sop_des);

/* one PMIx_Allocation_request: a set operation, or a job's launch */
typedef struct dpp_request_t {
    pmix_list_item_t super;
    prte_event_t ev;
    prte_pmix_server_req_t *req;    // NULL for a job launch
    pmix_list_t setops;
    pmix_info_t *decision;          // the scheduler's answer
    size_t ndecision;
    char **deps;                    // alloc ids of operations we wait for
    bool answered;
} dpp_request_t;

static void dreq_con(dpp_request_t *p)
{
    p->req = NULL;
    PMIX_CONSTRUCT(&p->setops, pmix_list_t);
    p->decision = NULL;
    p->ndecision = 0;
    p->deps = NULL;
    p->answered = false;
}
static void dreq_des(dpp_request_t *p)
{
    PMIX_LIST_DESTRUCT(&p->setops);
    if (NULL != p->decision) {
        PMIX_INFO_FREE(p->decision, p->ndecision);
    }
    PMIx_Argv_free(p->deps);
    if (NULL != p->req) {
        PMIX_RELEASE(p->req);
    }
}
static PMIX_CLASS_INSTANCE(dpp_request_t, pmix_list_item_t, dreq_con, dreq_des);

/* what the master knows of a pset beyond its membership */
typedef struct {
    pmix_list_item_t super;
    char *name;
    pmix_alloc_directive_t op;  // the operation that created it
} dpp_pset_t;
static void dps_con(dpp_pset_t *p)
{
    p->name = NULL;
    p->op = PMIX_PSETOP_NULL;
}
static void dps_des(dpp_pset_t *p)
{
    free(p->name);
}
static PMIX_CLASS_INSTANCE(dpp_pset_t, pmix_list_item_t, dps_con, dps_des);

/* a job whose termination is held back until the jobs that set
 * operations launched for it have also ended */
typedef struct {
    pmix_list_item_t super;
    pmix_nspace_t root;
    int nalive;                     // live jobs of the family, root included
    pmix_data_buffer_t *jobend;     // the root's held job-end notification
} dpp_family_t;
static void fam_con(dpp_family_t *p)
{
    PMIX_LOAD_NSPACE(p->root, NULL);
    p->nalive = 0;
    p->jobend = NULL;
}
static void fam_des(dpp_family_t *p)
{
    if (NULL != p->jobend) {
        PMIX_DATA_BUFFER_RELEASE(p->jobend);
    }
}
static PMIX_CLASS_INSTANCE(dpp_family_t, pmix_list_item_t, fam_con, fam_des);

static pmix_list_t dpp_requests;    // requests being carried out
static pmix_list_t dpp_delayed;     // requests waiting for another operation
static pmix_list_t dpp_psets;
static pmix_list_t dpp_families;
static bool dpp_initialized = false;
static int dpp_name_ctr = 0;
static int dpp_alloc_ctr = 0;
static const char *dpp_pset_base_name = "prrte://base_name/";

static void apply_request(int sd, short args, void *cbdata);
static void progress(void);

/****    UTILITIES    ****/

void prte_pmix_server_dpp_init(void)
{
    if (dpp_initialized) {
        return;
    }
    PMIX_CONSTRUCT(&dpp_requests, pmix_list_t);
    PMIX_CONSTRUCT(&dpp_delayed, pmix_list_t);
    PMIX_CONSTRUCT(&dpp_psets, pmix_list_t);
    PMIX_CONSTRUCT(&dpp_families, pmix_list_t);
    dpp_initialized = true;
}

void prte_pmix_server_dpp_finalize(void)
{
    if (!dpp_initialized) {
        return;
    }
    PMIX_LIST_DESTRUCT(&dpp_requests);
    PMIX_LIST_DESTRUCT(&dpp_delayed);
    PMIX_LIST_DESTRUCT(&dpp_psets);
    PMIX_LIST_DESTRUCT(&dpp_families);
    dpp_initialized = false;
}

/* split a comma-separated list of pset names. An empty string is one
 * empty name - the empty set - never no name at all */
static char **split_names(const char *names)
{
    char **argv = NULL, *copy, *p, *c;

    if (NULL == names) {
        return NULL;
    }
    copy = strdup(names);
    p = copy;
    while (NULL != (c = strchr(p, ','))) {
        *c = '\0';
        PMIx_Argv_append_nosize(&argv, p);
        p = c + 1;
    }
    PMIx_Argv_append_nosize(&argv, p);
    free(copy);
    return argv;
}

static bool name_in(char **names, const char *name)
{
    int n;

    for (n = 0; NULL != names && NULL != names[n]; n++) {
        if (0 == strcmp(names[n], name)) {
            return true;
        }
    }
    return false;
}

static dpp_pset_t *find_dpp_pset(const char *name)
{
    dpp_pset_t *dp;

    PMIX_LIST_FOREACH (dp, &dpp_psets, dpp_pset_t) {
        if (0 == strcmp(dp->name, name)) {
            return dp;
        }
    }
    return NULL;
}

static void record_pset_op(const char *name, pmix_alloc_directive_t op)
{
    dpp_pset_t *dp;

    if (NULL == name || 0 == strlen(name)) {
        return;
    }
    if (NULL == (dp = find_dpp_pset(name))) {
        dp = PMIX_NEW(dpp_pset_t);
        dp->name = strdup(name);
        pmix_list_append(&dpp_psets, &dp->super);
    }
    dp->op = op;
}

/* The operation an output pset of op stands for: the outputs of GROW are
 * the added procs and the result, those of SHRINK the removed procs and
 * the result, those of REPLACE the removed, the added and the result */
static pmix_alloc_directive_t output_op(pmix_alloc_directive_t op, size_t index)
{
    if (PMIX_PSETOP_GROW == op) {
        return 0 == index ? PMIX_PSETOP_ADD : PMIX_PSETOP_UNION;
    } else if (PMIX_PSETOP_SHRINK == op) {
        return 0 == index ? PMIX_PSETOP_SUB : PMIX_PSETOP_DIFFERENCE;
    } else if (PMIX_PSETOP_REPLACE == op) {
        return 0 == index ? PMIX_PSETOP_SUB : (1 == index ? PMIX_PSETOP_ADD : PMIX_PSETOP_REPLACE);
    }
    return op;
}

/* Record a pset in the master's list only: later operations of the same
 * request may use it as input before anyone else knows it */
static void record_pset(const char *name, pmix_proc_t *procs, size_t nprocs)
{
    prte_pmix_server_pset_t *ps;

    if (NULL == name || 0 == strlen(name) ||
        NULL != prte_pmix_server_dpp_get_pset(name)) {
        return;
    }
    ps = PMIX_NEW(prte_pmix_server_pset_t);
    ps->name = strdup(name);
    ps->num_members = nprocs;
    if (0 < nprocs) {
        ps->members = (pmix_proc_t *) malloc(nprocs * sizeof(pmix_proc_t));
        memcpy(ps->members, procs, nprocs * sizeof(pmix_proc_t));
    }
    pmix_list_append(&prte_pmix_server_globals.psets, &ps->super);
}

static pmix_status_t define_pset(const char *name, pmix_proc_t *procs, size_t nprocs)
{
    pmix_data_buffer_t *buf;
    prte_daemon_cmd_flag_t cmd = PRTE_DAEMON_DEFINE_PSET;
    int32_t n32;
    pmix_status_t rc;
    int prc;

    if (NULL == name || 0 == strlen(name)) {
        return PMIX_SUCCESS;
    }
    if (NULL != prte_pmix_server_dpp_get_pset(name)) {
        return PMIX_SUCCESS;
    }
    record_pset(name, procs, nprocs);
    rc = PMIx_server_define_process_set(procs, nprocs, (char *) name);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }

    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &cmd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, (void *) &name, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS == rc) {
        n32 = (int32_t) nprocs;
        rc = PMIx_Data_pack(NULL, buf, &n32, 1, PMIX_INT32);
    }
    if (PMIX_SUCCESS == rc && 0 < nprocs) {
        rc = PMIx_Data_pack(NULL, buf, procs, nprocs, PMIX_PROC);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }
    prc = prte_grpcomm_xcast(PRTE_RML_TAG_DAEMON, buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    if (PRTE_SUCCESS != prc) {
        PRTE_ERROR_LOG(prc);
        return prte_pmix_convert_rc(prc);
    }
    return PMIX_SUCCESS;
}

static void release_info(void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;

    if (NULL != cd->info) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
    }
    PMIX_RELEASE(cd);
}

static void answer_error(dpp_request_t *dreq, pmix_status_t status)
{
    prte_pmix_server_req_t *req = dreq->req;

    if (dreq->answered || NULL == req) {
        return;
    }
    dreq->answered = true;
    if (NULL != req->infocbfunc) {
        req->infocbfunc(status, NULL, 0, req->cbdata, NULL, NULL);
    }
}

/* the answer to a request: its first operation's id and the output psets
 * of all its operations, in order */
static void answer_success(dpp_request_t *dreq)
{
    prte_pmix_server_req_t *req = dreq->req;
    prte_pmix_server_op_caddy_t *cd;
    dpp_setop_t *sop, *first;
    char **outputs = NULL, *tmp;
    size_t n;

    if (dreq->answered || NULL == req) {
        return;
    }
    dreq->answered = true;
    first = (dpp_setop_t *) pmix_list_get_first(&dreq->setops);
    PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
        for (n = 0; n < sop->n_output_names; n++) {
            PMIx_Argv_append_nosize(&outputs, sop->output_names[n]);
        }
    }
    tmp = (NULL == outputs) ? strdup("") : PMIx_Argv_join(outputs, ',');
    PMIx_Argv_free(outputs);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s dpp: answering set operation %s: outputs %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        (NULL == first->alloc_id) ? "NULL" : first->alloc_id, tmp);
    if (NULL == req->infocbfunc) {
        free(tmp);
        return;
    }
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->ninfo = 2;
    PMIX_INFO_CREATE(cd->info, cd->ninfo);
    PMIX_INFO_LOAD(&cd->info[0], PMIX_ALLOC_ID, first->alloc_id, PMIX_STRING);
    PMIX_INFO_LOAD(&cd->info[1], PMIX_PSETOP_OUTPUT, tmp, PMIX_STRING);
    free(tmp);
    req->infocbfunc(PMIX_SUCCESS, cd->info, cd->ninfo, req->cbdata, release_info, cd);
}

/****    PARSING A REQUEST    ****/

static pmix_status_t setop_construct(dpp_setop_t *sop, pmix_alloc_directive_t op,
                                     char *input_names, char *output_names,
                                     pmix_info_t *col, size_t n_col)
{
    prte_pmix_server_pset_t *ps;
    size_t n;

    if (NULL == input_names) {
        return PMIX_ERR_BAD_PARAM;
    }
    sop->op = op;
    sop->input_names = split_names(input_names);
    sop->n_input_names = PMIx_Argv_count(sop->input_names);
    ps = prte_pmix_server_dpp_get_pset(sop->input_names[0]);
    if (NULL == ps || 0 == ps->num_members) {
        /* input names come from the client */
        return PMIX_ERR_BAD_PARAM;
    }
    PMIX_LOAD_NSPACE(sop->nspace, ps->members[0].nspace);
    if (NULL != output_names) {
        sop->output_names = split_names(output_names);
        sop->n_output_names = PMIx_Argv_count(sop->output_names);
    }
    if (NULL != col && 0 < n_col) {
        sop->n_col = n_col;
        PMIX_INFO_CREATE(sop->col, n_col);
        for (n = 0; n < n_col; n++) {
            PMIX_INFO_XFER(&sop->col[n], &col[n]);
        }
    }
    return PMIX_SUCCESS;
}

/* a request is one set operation: PMIX_PSETOP_TYPE, _INPUT, _COL and,
 * optionally, the names of the outputs in PMIX_PSETOP_OUTPUT */
static pmix_status_t parse_request(pmix_info_t *info, size_t ninfo, dpp_request_t *dreq)
{
    pmix_info_t *col = NULL;
    size_t n, ncol = 0;
    pmix_alloc_directive_t op = PMIX_PSETOP_EXTERNAL;
    char *output_names = NULL, *input_names = NULL;
    dpp_setop_t *sop;
    pmix_status_t rc;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_TYPE)) {
            op = info[n].value.data.adir;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_INPUT) &&
                   PMIX_STRING == info[n].value.type) {
            input_names = info[n].value.data.string;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_OUTPUT) &&
                   PMIX_STRING == info[n].value.type) {
            output_names = info[n].value.data.string;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_PSETOP_COL) &&
                   PMIX_DATA_ARRAY == info[n].value.type &&
                   NULL != info[n].value.data.darray) {
            col = (pmix_info_t *) info[n].value.data.darray->array;
            ncol = info[n].value.data.darray->size;
        }
    }
    if (PMIX_PSETOP_EXTERNAL == op || NULL == input_names) {
        return PMIX_ERR_BAD_PARAM;
    }
    sop = PMIX_NEW(dpp_setop_t);
    sop->dreq = dreq;
    rc = setop_construct(sop, op, input_names, output_names, col, ncol);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(sop);
        return rc;
    }
    pmix_list_append(&dreq->setops, &sop->super);
    return PMIX_SUCCESS;
}

/* merge a scheduling decision into the COL of every setop of a request */
static void add_decision(dpp_request_t *dreq, pmix_info_t *info, size_t ninfo)
{
    dpp_setop_t *sop;
    pmix_info_t *newcol;
    size_t i;

    if (NULL == info || 0 == ninfo) {
        return;
    }
    PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
        PMIX_INFO_CREATE(newcol, sop->n_col + ninfo);
        for (i = 0; i < sop->n_col; i++) {
            PMIX_INFO_XFER(&newcol[i], &sop->col[i]);
        }
        for (i = 0; i < ninfo; i++) {
            /* output names the decision gives are those of the setop */
            if (PMIX_CHECK_KEY(&info[i], PMIX_PSETOP_OUTPUT) && 0 == sop->n_output_names &&
                PMIX_STRING == info[i].value.type) {
                sop->output_names = split_names(info[i].value.data.string);
                sop->n_output_names = PMIx_Argv_count(sop->output_names);
            }
            PMIX_INFO_XFER(&newcol[sop->n_col + i], &info[i]);
        }
        if (NULL != sop->col) {
            PMIX_INFO_FREE(sop->col, sop->n_col);
        }
        sop->col = newcol;
        sop->n_col += ninfo;
    }
}

static const char *col_string(dpp_setop_t *sop, const char *key)
{
    size_t n;

    for (n = 0; n < sop->n_col; n++) {
        if (PMIX_CHECK_KEY(&sop->col[n], key) && PMIX_STRING == sop->col[n].value.type) {
            return sop->col[n].value.data.string;
        }
    }
    return NULL;
}

static size_t col_count(dpp_setop_t *sop, const char *key)
{
    const char *s = col_string(sop, key);
    size_t cnt = 0;

    if (NULL != s) {
        sscanf(s, "%zu", &cnt);
    }
    return cnt;
}

/****    DEPENDENCIES    ****/

static bool setop_involves(dpp_setop_t *pending, const char *name)
{
    size_t j;

    for (j = 0; j < pending->n_input_names; j++) {
        if (0 == strcmp(name, pending->input_names[j])) {
            return true;
        }
    }
    for (j = 0; j < pending->n_output_names; j++) {
        if (0 == strcmp(name, pending->output_names[j])) {
            return true;
        }
    }
    return false;
}

/* An operation that changes resources waits for every operation not yet
 * finalized that involves one of its inputs */
static void check_dependencies(dpp_request_t *dreq)
{
    dpp_request_t *other;
    dpp_setop_t *sop, *osop;
    size_t k;
    bool dep;

    PMIx_Argv_free(dreq->deps);
    dreq->deps = NULL;
    PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
        if (PMIX_PSETOP_ADD != sop->op && PMIX_PSETOP_SUB != sop->op &&
            PMIX_PSETOP_REPLACE != sop->op && PMIX_PSETOP_GROW != sop->op &&
            PMIX_PSETOP_SHRINK != sop->op && PMIX_PSETOP_UNION != sop->op &&
            PMIX_PSETOP_DIFFERENCE != sop->op) {
            continue;
        }
        PMIX_LIST_FOREACH (other, &dpp_requests, dpp_request_t) {
            if (other == dreq) {
                continue;
            }
            PMIX_LIST_FOREACH (osop, &other->setops, dpp_setop_t) {
                if (DPP_STATE_FINALIZED == osop->state || DPP_STATE_ERROR == osop->state) {
                    continue;
                }
                dep = false;
                for (k = 0; k < sop->n_input_names && !dep; k++) {
                    if (0 == strlen(sop->input_names[k])) {
                        continue;
                    }
                    dep = setop_involves(osop, sop->input_names[k]);
                }
                if (dep && NULL != osop->alloc_id) {
                    PMIx_Argv_append_unique_nosize(&dreq->deps, osop->alloc_id);
                }
            }
        }
    }
}

/****    DECIDING LOCALLY    ****/

/* the slots of a node new procs may take: all of an unused node, or with
 * "slot" granularity the node's free slots */
static int available_slots(prte_node_t *node, const char *granularity)
{
    if (0 == strcmp("node", granularity)) {
        if (0 == node->slots_inuse) {
            return node->slots;
        }
    } else if (0 == strcmp("slot", granularity)) {
        if (node->slots > node->slots_inuse) {
            return node->slots - node->slots_inuse;
        }
    }
    return 0;
}

/* Check that a request can be carried out and, without a scheduler, decide
 * where processes are added: on the nodes with free slots, whole nodes
 * unless "allocation_granularity" says "slot" */
static pmix_status_t validate(dpp_request_t *dreq)
{
    dpp_setop_t *sop = (dpp_setop_t *) pmix_list_get_first(&dreq->setops);
    prte_pmix_server_pset_t *ps;
    prte_node_t *node;
    char **nodes_add = NULL, **ppr = NULL, **nodes_added = NULL, **ppr_added = NULL;
    char granularity[64] = "node", buf[64], *tmp;
    int num_procs_add, num_procs_sub;
    int n, slots = 0, avail, k;
    pmix_info_t *info;
    pmix_status_t ret = PMIX_SUCCESS;

    if (PMIX_PSETOP_ADD != sop->op && PMIX_PSETOP_SUB != sop->op &&
        PMIX_PSETOP_GROW != sop->op && PMIX_PSETOP_SHRINK != sop->op &&
        PMIX_PSETOP_REPLACE != sop->op) {
        return PMIX_SUCCESS;
    }
    if (NULL == (ps = prte_pmix_server_dpp_get_pset(sop->input_names[0]))) {
        return PMIX_ERR_NOT_FOUND;
    }
    num_procs_add = (int) col_count(sop, "mpi_num_procs_add");
    num_procs_sub = (int) col_count(sop, "mpi_num_procs_sub");
    for (k = 0; k < (int) sop->n_col; k++) {
        if (PMIX_STRING != sop->col[k].value.type) {
            continue;
        }
        if (PMIX_CHECK_KEY(&sop->col[k], PMIX_NODE_LIST) && NULL == nodes_add) {
            nodes_add = PMIx_Argv_split(sop->col[k].value.data.string, ',');
        } else if (PMIX_CHECK_KEY(&sop->col[k], PMIX_PPR) && NULL == ppr) {
            ppr = PMIx_Argv_split(sop->col[k].value.data.string, ',');
        } else if (PMIX_CHECK_KEY(&sop->col[k], "allocation_granularity")) {
            pmix_strncpy(granularity, sop->col[k].value.data.string, sizeof(granularity) - 1);
        }
    }

    /* at least one process must be left */
    if (num_procs_sub >= num_procs_add + (int) ps->num_members) {
        pmix_output_verbose(5, prte_pmix_server_globals.output,
                            "%s dpp: removing %d procs leaves none of the %d of %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num_procs_sub,
                            (int) ps->num_members, ps->name);
        ret = PMIX_ERR_OUT_OF_RESOURCE;
        goto done;
    }
    /* a decision that names the nodes is taken as it is */
    if (0 == num_procs_add || NULL != nodes_add) {
        goto done;
    }

    for (n = 0; n < prte_node_pool->size && slots < num_procs_add; n++) {
        if (NULL == (node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, n))) {
            continue;
        }
        avail = available_slots(node, granularity);
        if (0 == avail) {
            continue;
        }
        PMIx_Argv_append_nosize(&nodes_added, node->name);
        snprintf(buf, sizeof(buf), "%d", MIN(avail, num_procs_add - slots));
        PMIx_Argv_append_nosize(&ppr_added, buf);
        slots += avail;
    }
    if (slots < num_procs_add) {
        pmix_output_verbose(5, prte_pmix_server_globals.output,
                            "%s dpp: not enough slots: %d requested but only %d available",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num_procs_add, slots);
        ret = PMIX_ERR_OUT_OF_RESOURCE;
        goto done;
    }
    PMIX_INFO_CREATE(info, 2);
    tmp = PMIx_Argv_join(nodes_added, ',');
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_LIST, tmp, PMIX_STRING);
    free(tmp);
    tmp = PMIx_Argv_join(ppr_added, ',');
    PMIX_INFO_LOAD(&info[1], PMIX_PPR, tmp, PMIX_STRING);
    free(tmp);
    add_decision(dreq, info, 2);
    PMIX_INFO_FREE(info, 2);

done:
    PMIx_Argv_free(nodes_add);
    PMIx_Argv_free(ppr);
    PMIx_Argv_free(nodes_added);
    PMIx_Argv_free(ppr_added);
    return ret;
}

/****    THE SET ALGEBRA    ****/

static void members_union(prte_pmix_server_pset_t **psets, size_t npsets,
                          pmix_proc_t **result, size_t *nmembers)
{
    size_t n, k, i, max = 0, cnt = 0;
    bool found;

    for (n = 0; n < npsets; n++) {
        max += psets[n]->num_members;
    }
    *result = (pmix_proc_t *) malloc((0 == max ? 1 : max) * sizeof(pmix_proc_t));
    for (i = 0; i < npsets; i++) {
        for (n = 0; n < psets[i]->num_members; n++) {
            found = false;
            for (k = 0; k < cnt && !found; k++) {
                found = PMIX_CHECK_PROCID(&(*result)[k], &psets[i]->members[n]);
            }
            if (!found) {
                PMIX_LOAD_PROCID(&(*result)[cnt], psets[i]->members[n].nspace,
                                 psets[i]->members[n].rank);
                cnt++;
            }
        }
    }
    *nmembers = cnt;
}

/* every member of the input psets */
static pmix_status_t input_members(dpp_setop_t *sop, pmix_proc_t **result, size_t *nmembers)
{
    prte_pmix_server_pset_t **psets;
    size_t n;

    *result = NULL;
    *nmembers = 0;
    if (0 == sop->n_input_names) {
        return PMIX_SUCCESS;
    }
    psets = (prte_pmix_server_pset_t **) calloc(sop->n_input_names, sizeof(*psets));
    if (NULL == psets) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < sop->n_input_names; n++) {
        psets[n] = prte_pmix_server_dpp_get_pset(sop->input_names[n]);
        if (NULL == psets[n]) {
            free(psets);
            return PMIX_ERR_NOT_FOUND;
        }
    }
    members_union(psets, sop->n_input_names, result, nmembers);
    free(psets);
    if (0 == *nmembers) {
        free(*result);
        *result = NULL;
    }
    return PMIX_SUCCESS;
}

/* the members of the first pset that are (intersection) or are not
 * (difference) in all/any of the others */
static void members_filter(prte_pmix_server_pset_t **psets, size_t npsets, bool intersect,
                           pmix_proc_t **result, size_t *nmembers)
{
    size_t n, k, i, cnt = 0;
    bool found, keep;

    *result = (pmix_proc_t *) malloc((0 == psets[0]->num_members ? 1 : psets[0]->num_members)
                                     * sizeof(pmix_proc_t));
    for (n = 0; n < psets[0]->num_members; n++) {
        keep = true;
        for (i = 1; i < npsets; i++) {
            found = false;
            for (k = 0; k < psets[i]->num_members && !found; k++) {
                found = PMIX_CHECK_PROCID(&psets[i]->members[k], &psets[0]->members[n]);
            }
            if (intersect && !found) {
                keep = false;
                break;
            }
            if (!intersect && found) {
                keep = false;
                break;
            }
        }
        if (keep) {
            PMIX_LOAD_PROCID(&(*result)[cnt], psets[0]->members[n].nspace,
                             psets[0]->members[n].rank);
            cnt++;
        }
    }
    *nmembers = cnt;
}

/* The procs to add: ranks 0..n-1 of a job named now, launched later */
static pmix_status_t members_add(dpp_setop_t *sop, pmix_proc_t **result, size_t *nmembers)
{
    size_t n, num = col_count(sop, "mpi_num_procs_add");
    int rc;

    *result = NULL;
    *nmembers = num;
    if (0 == num) {
        return PMIX_SUCCESS;
    }
    rc = prte_plm_base_next_jobid(sop->child);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        return prte_pmix_convert_rc(rc);
    }
    *result = (pmix_proc_t *) malloc(num * sizeof(pmix_proc_t));
    for (n = 0; n < num; n++) {
        PMIX_LOAD_PROCID(&(*result)[n], sop->child, (pmix_rank_t) n);
    }
    return PMIX_SUCCESS;
}

/* The procs to remove: the last members of the inputs, newest first,
 * restricted to the nodes PMIX_NODE_LIST_SUB names and, with
 * PMIX_PPR_SUB, to that many per node */
static pmix_status_t members_sub(dpp_setop_t *sop, prte_pmix_server_pset_t **psets,
                                 size_t npsets, pmix_proc_t **result, size_t *nmembers)
{
    size_t u, nspec = 0, nppr = 0, count = 0, num = col_count(sop, "mpi_num_procs_sub");
    size_t *quota = NULL, *taken = NULL, qsum = 0;
    char **nodes = NULL, **ppr = NULL;
    const char *s;
    int i, j, idx;
    bool dup;
    prte_proc_t *proc;
    pmix_status_t rc = PMIX_SUCCESS;

    *result = NULL;
    *nmembers = 0;
    if (0 == num) {
        return PMIX_SUCCESS;
    }
    if (NULL != (s = col_string(sop, PMIX_NODE_LIST_SUB)) && 0 < strlen(s)) {
        nodes = PMIx_Argv_split(s, ',');
        nspec = PMIx_Argv_count(nodes);
    }
    if (NULL != (s = col_string(sop, PMIX_PPR_SUB)) && 0 < strlen(s)) {
        ppr = PMIx_Argv_split(s, ',');
        nppr = PMIx_Argv_count(ppr);
    }
    if (0 < nppr) {
        if (nppr != nspec) {
            rc = PMIX_ERR_BAD_PARAM;
            goto done;
        }
        quota = (size_t *) calloc(nppr, sizeof(size_t));
        taken = (size_t *) calloc(nppr, sizeof(size_t));
        for (u = 0; u < nppr; u++) {
            quota[u] = (size_t) strtoul(ppr[u], NULL, 10);
            qsum += quota[u];
        }
        if (qsum != num) {
            rc = PMIX_ERR_BAD_PARAM;
            goto done;
        }
    }
    *result = (pmix_proc_t *) malloc(num * sizeof(pmix_proc_t));
    for (j = (int) npsets - 1; j >= 0 && count < num; j--) {
        for (i = (int) psets[j]->num_members - 1; i >= 0 && count < num; i--) {
            dup = false;
            for (u = 0; u < count && !dup; u++) {
                dup = PMIX_CHECK_PROCID(&(*result)[u], &psets[j]->members[i]);
            }
            if (dup) {
                continue;
            }
            if (0 < nspec) {
                proc = prte_get_proc_object(&psets[j]->members[i]);
                if (NULL == proc || NULL == proc->node) {
                    continue;
                }
                idx = -1;
                for (u = 0; u < nspec; u++) {
                    if (0 == strcmp(proc->node->name, nodes[u])) {
                        idx = (int) u;
                        break;
                    }
                }
                if (0 > idx) {
                    continue;
                }
                if (NULL != quota) {
                    if (taken[idx] >= quota[idx]) {
                        continue;
                    }
                    taken[idx]++;
                }
            }
            PMIX_LOAD_PROCID(&(*result)[count], psets[j]->members[i].nspace,
                             psets[j]->members[i].rank);
            count++;
        }
    }
    if (count < num) {
        pmix_output_verbose(5, prte_pmix_server_globals.output,
                            "%s dpp: found only %zu of %zu procs to remove",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), count, num);
        free(*result);
        *result = NULL;
        rc = PMIX_ERR_BAD_PARAM;
        goto done;
    }
    *nmembers = num;
done:
    PMIx_Argv_free(nodes);
    PMIx_Argv_free(ppr);
    free(quota);
    free(taken);
    return rc;
}

/* the input with the removed procs taken out and the added appended */
static void members_replace(prte_pmix_server_pset_t *ps, pmix_proc_t *sub, size_t nsub,
                            pmix_proc_t *add, size_t nadd, pmix_proc_t **result,
                            size_t *nmembers)
{
    size_t n, k, cnt = 0;
    bool found;

    *result = (pmix_proc_t *) malloc((ps->num_members + nadd + 1) * sizeof(pmix_proc_t));
    for (n = 0; n < ps->num_members; n++) {
        found = false;
        for (k = 0; k < nsub && !found; k++) {
            found = PMIX_CHECK_PROCID(&ps->members[n], &sub[k]);
        }
        if (!found) {
            PMIX_LOAD_PROCID(&(*result)[cnt], ps->members[n].nspace, ps->members[n].rank);
            cnt++;
        }
    }
    for (n = 0; n < nadd; n++) {
        PMIX_LOAD_PROCID(&(*result)[cnt], add[n].nspace, add[n].rank);
        cnt++;
    }
    *nmembers = cnt;
}

static pmix_status_t members_split(dpp_setop_t *sop, prte_pmix_server_pset_t *ps,
                                   size_t *noutput, pmix_proc_t ***result, size_t **nmembers)
{
    const char *s = col_string(sop, "mpi_part_sizes");
    char **parts;
    size_t n, m, idx = 0, total = 0;
    int sz;

    if (NULL == s || NULL == (parts = PMIx_Argv_split(s, ','))) {
        return PMIX_ERR_BAD_PARAM;
    }
    *noutput = PMIx_Argv_count(parts);
    if (0 == *noutput) {
        PMIx_Argv_free(parts);
        return PMIX_ERR_BAD_PARAM;
    }
    *nmembers = (size_t *) malloc(*noutput * sizeof(size_t));
    for (n = 0; n < *noutput; n++) {
        sz = atoi(parts[n]);
        if (0 > sz) {
            PMIx_Argv_free(parts);
            free(*nmembers);
            *nmembers = NULL;
            return PMIX_ERR_BAD_PARAM;
        }
        (*nmembers)[n] = (size_t) sz;
        total += (size_t) sz;
    }
    PMIx_Argv_free(parts);
    if (total > ps->num_members) {
        free(*nmembers);
        *nmembers = NULL;
        return PMIX_ERR_BAD_PARAM;
    }
    *result = (pmix_proc_t **) malloc(*noutput * sizeof(pmix_proc_t *));
    for (n = 0; n < *noutput; n++) {
        (*result)[n] = (pmix_proc_t *) malloc((0 == (*nmembers)[n] ? 1 : (*nmembers)[n])
                                              * sizeof(pmix_proc_t));
        for (m = 0; m < (*nmembers)[n]; m++) {
            PMIX_LOAD_PROCID(&(*result)[n][m], ps->members[idx].nspace, ps->members[idx].rank);
            idx++;
        }
    }
    return PMIX_SUCCESS;
}

/* compute the members of the output psets of a setop. GROW: added,
 * result. SHRINK: removed, result. REPLACE: removed, added, result */
static pmix_status_t compute_outputs(dpp_setop_t *sop, size_t *noutput,
                                     pmix_proc_t ***result, size_t **nmembers)
{
    prte_pmix_server_pset_t **psets, tmp;
    size_t n;
    pmix_status_t ret = PMIX_SUCCESS;

    *noutput = 0;
    *result = NULL;
    *nmembers = NULL;
    psets = (prte_pmix_server_pset_t **) calloc(sop->n_input_names + 1,
                                                sizeof(prte_pmix_server_pset_t *));
    for (n = 0; n < sop->n_input_names; n++) {
        psets[n] = prte_pmix_server_dpp_get_pset(sop->input_names[n]);
        if (NULL == psets[n]) {
            free(psets);
            return PMIX_ERR_BAD_PARAM;
        }
    }

#define DPP_OUTPUTS(c)                                                      \
    do {                                                                    \
        *noutput = (c);                                                     \
        *result = (pmix_proc_t **) calloc((c), sizeof(pmix_proc_t *));      \
        *nmembers = (size_t *) calloc((c), sizeof(size_t));                 \
    } while (0)

    switch (sop->op) {
    case PMIX_PSETOP_ADD:
        DPP_OUTPUTS(1);
        ret = members_add(sop, &(*result)[0], &(*nmembers)[0]);
        break;
    case PMIX_PSETOP_SUB:
        DPP_OUTPUTS(1);
        ret = members_sub(sop, psets, sop->n_input_names, &(*result)[0], &(*nmembers)[0]);
        break;
    case PMIX_PSETOP_GROW:
        DPP_OUTPUTS(2);
        ret = members_add(sop, &(*result)[0], &(*nmembers)[0]);
        if (PMIX_SUCCESS != ret) {
            break;
        }
        PMIX_CONSTRUCT(&tmp, prte_pmix_server_pset_t);
        tmp.members = (*result)[0];
        tmp.num_members = (*nmembers)[0];
        psets[sop->n_input_names] = &tmp;
        members_union(psets, sop->n_input_names + 1, &(*result)[1], &(*nmembers)[1]);
        tmp.members = NULL;
        tmp.num_members = 0;
        PMIX_DESTRUCT(&tmp);
        break;
    case PMIX_PSETOP_SHRINK:
        DPP_OUTPUTS(2);
        ret = members_sub(sop, psets, sop->n_input_names, &(*result)[0], &(*nmembers)[0]);
        if (PMIX_SUCCESS != ret) {
            break;
        }
        PMIX_CONSTRUCT(&tmp, prte_pmix_server_pset_t);
        tmp.members = (*result)[0];
        tmp.num_members = (*nmembers)[0];
        {
            prte_pmix_server_pset_t *two[2] = {psets[0], &tmp};
            members_filter(two, 2, false, &(*result)[1], &(*nmembers)[1]);
        }
        tmp.members = NULL;
        tmp.num_members = 0;
        PMIX_DESTRUCT(&tmp);
        break;
    case PMIX_PSETOP_REPLACE:
        DPP_OUTPUTS(3);
        ret = members_sub(sop, psets, sop->n_input_names, &(*result)[0], &(*nmembers)[0]);
        if (PMIX_SUCCESS != ret) {
            break;
        }
        ret = members_add(sop, &(*result)[1], &(*nmembers)[1]);
        if (PMIX_SUCCESS != ret) {
            break;
        }
        members_replace(psets[0], (*result)[0], (*nmembers)[0], (*result)[1], (*nmembers)[1],
                        &(*result)[2], &(*nmembers)[2]);
        break;
    case PMIX_PSETOP_UNION:
        DPP_OUTPUTS(1);
        members_union(psets, sop->n_input_names, &(*result)[0], &(*nmembers)[0]);
        break;
    case PMIX_PSETOP_DIFFERENCE:
        DPP_OUTPUTS(1);
        members_filter(psets, sop->n_input_names, false, &(*result)[0], &(*nmembers)[0]);
        break;
    case PMIX_PSETOP_INTERSECTION:
        DPP_OUTPUTS(1);
        members_filter(psets, sop->n_input_names, true, &(*result)[0], &(*nmembers)[0]);
        break;
    case PMIX_PSETOP_SPLIT:
        ret = members_split(sop, psets[0], noutput, result, nmembers);
        break;
    default:
        ret = PMIX_ERR_BAD_PARAM;
        break;
    }
#undef DPP_OUTPUTS
    free(psets);
    return ret;
}

static void free_outputs(size_t noutput, pmix_proc_t **result, size_t *nmembers)
{
    size_t n;

    if (NULL != result) {
        for (n = 0; n < noutput; n++) {
            free(result[n]);
        }
        free(result);
    }
    free(nmembers);
}

/* compute, name and define the output psets of every setop of a request */
static pmix_status_t define_outputs(dpp_request_t *dreq)
{
    dpp_setop_t *sop;
    pmix_proc_t **result;
    size_t *nmembers, noutput, n;
    char name[256];
    pmix_status_t rc;

    PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
        if (PMIX_PSETOP_NULL == sop->op || PMIX_PSETOP_CANCEL == sop->op ||
            PMIX_PSETOP_UPDATE == sop->op) {
            continue;
        }
        rc = compute_outputs(sop, &noutput, &result, &nmembers);
        if (PMIX_SUCCESS != rc) {
            free_outputs(noutput, result, nmembers);
            return rc;
        }
        if (0 == sop->n_output_names) {
            for (n = 0; n < noutput; n++) {
                if (0 == nmembers[n]) {
                    PMIx_Argv_append_nosize(&sop->output_names, "");
                } else {
                    snprintf(name, sizeof(name), "%s%d", dpp_pset_base_name, dpp_name_ctr++);
                    PMIx_Argv_append_nosize(&sop->output_names, name);
                }
            }
            sop->n_output_names = noutput;
        }
        if (sop->n_output_names != noutput) {
            free_outputs(noutput, result, nmembers);
            return PMIX_ERR_BAD_PARAM;
        }
        for (n = 0; n < noutput; n++) {
            record_pset_op(sop->output_names[n], output_op(sop->op, n));
            /* the added procs' pset is their job's launch pset, which their
             * job defines when it is registered */
            if (!PMIX_NSPACE_INVALID(sop->child) && 0 < nmembers[n] &&
                PMIX_CHECK_NSPACE(result[n][0].nspace, sop->child) &&
                ((PMIX_PSETOP_ADD == sop->op && 0 == n) ||
                 (PMIX_PSETOP_GROW == sop->op && 0 == n) ||
                 (PMIX_PSETOP_REPLACE == sop->op && 1 == n))) {
                record_pset(sop->output_names[n], result[n], nmembers[n]);
                continue;
            }
            rc = define_pset(sop->output_names[n], result[n], nmembers[n]);
            if (PMIX_SUCCESS != rc) {
                free_outputs(noutput, result, nmembers);
                return rc;
            }
        }
        /* remember the procs to remove: they are waited for */
        if ((PMIX_PSETOP_SUB == sop->op || PMIX_PSETOP_SHRINK == sop->op ||
             PMIX_PSETOP_REPLACE == sop->op) && 0 < nmembers[0]) {
            sop->nsub = nmembers[0];
            sop->sub = (pmix_proc_t *) malloc(sop->nsub * sizeof(pmix_proc_t));
            memcpy(sop->sub, result[0], sop->nsub * sizeof(pmix_proc_t));
        } else if (PMIX_PSETOP_SUB == sop->op && 0 == col_count(sop, "mpi_num_procs_sub")) {
            /* a SUB that names no procs to remove ends its input: the
             * application leaves, and its resources are free only once
             * all of its procs have exited */
            rc = input_members(sop, &sop->sub, &sop->nsub);
            if (PMIX_SUCCESS != rc) {
                free_outputs(noutput, result, nmembers);
                return rc;
            }
        }
        free_outputs(noutput, result, nmembers);
    }
    return PMIX_SUCCESS;
}

/****    CARRYING AN OPERATION OUT    ****/

static dpp_family_t *find_family(const char *root)
{
    dpp_family_t *fam;

    PMIX_LIST_FOREACH (fam, &dpp_families, dpp_family_t) {
        if (PMIX_CHECK_NSPACE(fam->root, root)) {
            return fam;
        }
    }
    return NULL;
}

/* the root of the family a job belongs to: the job a set operation
 * launched procs for, or the job itself */
static void family_root(prte_job_t *jdata, pmix_nspace_t root)
{
    char *tmp = NULL;

    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_DPP_ROOT, (void **) &tmp, PMIX_STRING) &&
        NULL != tmp) {
        PMIX_LOAD_NSPACE(root, tmp);
        free(tmp);
        return;
    }
    PMIX_LOAD_NSPACE(root, jdata->nspace);
}

static void launch_cbfunc(pmix_status_t status, pmix_nspace_t nspace, void *cbdata)
{
    dpp_setop_t *sop = (dpp_setop_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(nspace);

    /* we are on the progress thread: the launch answers through the
     * request tracker the master's own launch path completes */
    if (PMIX_SUCCESS != status) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dpp: launch for set operation %s failed: %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sop->alloc_id,
                            PMIx_Error_string(status));
        sop->launching = false;
        sop->state = DPP_STATE_ERROR;
        sop->error_code = status;
        progress();
    }
    /* success is acted on once the job's procs have registered */
}

/* Is the node part of the DVM's allocation, with a daemon on it? The
 * HNP's node is in the pool without being allocated when the DVM was
 * started on other hosts, and a node shrunk out of the DVM stays in the
 * pool without a daemon: both have to be added like a new node. */
static bool node_allocated(const char *name)
{
    prte_node_t *node;
    int n;

    for (n = 0; n < prte_node_pool->size; n++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, n);
        if (NULL == node || 0 != strcmp(node->name, name)) {
            continue;
        }
        if (0 == n && !prte_hnp_is_allocated) {
            return false;
        }
        return (NULL != node->daemon);
    }
    return false;
}

static pmix_status_t launch_added(dpp_setop_t *sop)
{
    prte_job_t *parent, *jdata;
    prte_app_context_t *papp;
    prte_proc_t *first;
    prte_pmix_server_pset_t *ps;
    pmix_app_t app;
    pmix_info_t *jinfo = NULL;
    prte_rmaps_options_t options;
    prte_schizo_base_module_t *schizo;
    char **nodes = NULL, **ppr = NULL, *cmd, *argv, *tmp, *name;
    pmix_nspace_t root;
    dpp_family_t *fam;
    const char *s;
    size_t n, njinfo = 0;
    uint32_t id;
    int rc;

    ps = prte_pmix_server_dpp_get_pset(sop->input_names[0]);
    if (NULL == ps || 0 == ps->num_members) {
        return PMIX_ERR_NOT_FOUND;
    }
    first = prte_get_proc_object(&ps->members[0]);
    parent = prte_get_job_data_object(ps->members[0].nspace);
    if (NULL == parent || NULL == first) {
        return PMIX_ERR_NOT_FOUND;
    }
    papp = (prte_app_context_t *) pmix_pointer_array_get_item(parent->apps, first->app_idx);
    if (NULL == papp) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (NULL != (s = col_string(sop, PMIX_NODE_LIST))) {
        nodes = PMIx_Argv_split(s, ',');
    }
    if (NULL != (s = col_string(sop, PMIX_PPR))) {
        ppr = PMIx_Argv_split(s, ',');
    }
    if (NULL == nodes || PMIx_Argv_count(nodes) != PMIx_Argv_count(ppr)) {
        PMIx_Argv_free(nodes);
        PMIx_Argv_free(ppr);
        return PMIX_ERR_BAD_PARAM;
    }
    /* the name of the added procs' pset */
    name = NULL;
    if (PMIX_PSETOP_REPLACE == sop->op) {
        name = sop->output_names[1];
    } else {
        name = sop->output_names[0];
    }

    jdata = PMIX_NEW(prte_job_t);
    jdata->map = PMIX_NEW(prte_job_map_t);
    PMIX_LOAD_NSPACE(jdata->nspace, sop->child);
    if (NULL != parent->personality) {
        jdata->personality = PMIx_Argv_copy(parent->personality);
    }
    tmp = (NULL == jdata->personality) ? NULL : PMIx_Argv_join(jdata->personality, ',');
    jdata->schizo = (struct prte_schizo_base_module_t *) prte_schizo_base_detect_proxy(tmp);
    free(tmp);
    if (NULL == jdata->schizo) {
        rc = PRTE_ERR_NOT_FOUND;
        goto error;
    }

    /* a different command may be asked for in the COL */
    cmd = (char *) col_string(sop, "PMIX_APP_COMMAND");
    argv = (char *) col_string(sop, "PMIX_APP_ARGV");
    for (n = 0; NULL != nodes[n]; n++) {
        PMIX_APP_CONSTRUCT(&app);
        if (NULL != cmd) {
            app.cmd = strdup(cmd);
            PMIx_Argv_append_nosize(&app.argv, cmd);
            if (NULL != argv) {
                char **av = PMIx_Argv_split(argv, ',');
                int k;
                for (k = 0; NULL != av && NULL != av[k]; k++) {
                    PMIx_Argv_append_nosize(&app.argv, av[k]);
                }
                PMIx_Argv_free(av);
            }
        } else {
            app.cmd = strdup(papp->app);
            app.argv = PMIx_Argv_copy(papp->argv);
        }
        app.env = PMIx_Argv_copy(papp->env);
        if (NULL != papp->cwd) {
            app.cwd = strdup(papp->cwd);
        }
        app.maxprocs = atoi(ppr[n]);
        app.ninfo = 2;
        PMIX_INFO_CREATE(app.info, app.ninfo);
        /* the node and the slots the procs take on it */
        pmix_asprintf(&tmp, "%s:%s", nodes[n], ppr[n]);
        PMIX_INFO_LOAD(&app.info[0], PMIX_HOST, tmp, PMIX_STRING);
        free(tmp);
        PMIX_INFO_LOAD(&app.info[1], PMIX_PSET_NAME, name, PMIX_STRING);
        if (NULL == prte_node_pool || !node_allocated(nodes[n])) {
            /* a node the DVM does not hold yet - bring it in */
            pmix_info_t *ninfo;
            PMIX_INFO_CREATE(ninfo, 3);
            PMIX_INFO_XFER(&ninfo[0], &app.info[0]);
            PMIX_INFO_XFER(&ninfo[1], &app.info[1]);
            PMIX_INFO_LOAD(&ninfo[2], PMIX_ADD_HOST, ninfo[0].value.data.string, PMIX_STRING);
            PMIX_INFO_FREE(app.info, app.ninfo);
            app.info = ninfo;
            app.ninfo = 3;
        }
        rc = prte_pmix_xfer_app(jdata, &app);
        PMIX_APP_DESTRUCT(&app);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            goto error;
        }
    }
    memset(&options, 0, sizeof(prte_rmaps_options_t));
    options.stream = prte_rmaps_base_framework.framework_output;
    options.verbosity = 5;
    schizo = (prte_schizo_base_module_t *) jdata->schizo;
    rc = schizo->set_default_rto(jdata, &options);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        goto error;
    }
    /* each app runs on its node only, by slot */
    njinfo = 1;
    PMIX_INFO_CREATE(jinfo, njinfo);
    PMIX_INFO_LOAD(&jinfo[0], PMIX_MAPBY, "slot", PMIX_STRING);
    rc = prte_pmix_xfer_job_info(jdata, jinfo, njinfo);
    PMIX_INFO_FREE(jinfo, njinfo);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        goto error;
    }
    /* bound like the job the input runs in */
    if (NULL != parent->map && PRTE_BINDING_POLICY_IS_SET(parent->map->binding)) {
        jdata->map->binding = parent->map->binding;
    }

    /* the procs' parent is the first member of the input - so that they run
     * in its session and spawn tree and inherit its output forwarding - but
     * they are not connected to it: they are part of the same application */
    PMIX_LOAD_PROCID(&jdata->originator, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY, PRTE_ATTR_GLOBAL,
                       &ps->members[0], PMIX_PROC);
    prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_CHILD_SEP, PRTE_ATTR_GLOBAL, true);
    /* the parent job's user owns them */
    if (PRTE_INVALID_UID != parent->uid) {
        id = (uint32_t) parent->uid;
        prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL,
                           &id, PMIX_UINT32);
        if (PRTE_INVALID_GID != parent->gid) {
            id = (uint32_t) parent->gid;
            prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL,
                               &id, PMIX_UINT32);
        }
    }
    prte_set_attribute(&jdata->attributes, PRTE_JOB_PSET_NAME, PRTE_ATTR_GLOBAL,
                       name, PMIX_STRING);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_PSETOP_ID, PRTE_ATTR_GLOBAL,
                       sop->alloc_id, PMIX_STRING);
    family_root(parent, root);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_DPP_ROOT, PRTE_ATTR_GLOBAL,
                       root, PMIX_STRING);
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_FORWARD_OUTPUT);

    /* the family of the parent job lives as long as this job does */
    if (NULL == (fam = find_family(root))) {
        fam = PMIX_NEW(dpp_family_t);
        PMIX_LOAD_NSPACE(fam->root, root);
        fam->nalive = 1;
        pmix_list_append(&dpp_families, &fam->super);
    }
    fam->nalive++;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s dpp: set operation %s launches %s on %s (%s procs per node) as pset %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sop->alloc_id, sop->child,
                        col_string(sop, PMIX_NODE_LIST), col_string(sop, PMIX_PPR), name);
    PMIx_Argv_free(nodes);
    PMIx_Argv_free(ppr);
    sop->launching = true;
    prte_pmix_server_launch_job(jdata, launch_cbfunc, sop);
    return PMIX_SUCCESS;

error:
    PMIx_Argv_free(nodes);
    PMIx_Argv_free(ppr);
    PMIX_RELEASE(jdata);
    return prte_pmix_convert_rc(rc);
}

/* Carry the setops of a request out once their psets are defined */
static void execute(dpp_request_t *dreq)
{
    dpp_setop_t *sop;
    prte_pmix_server_pset_t *ps;
    prte_proc_t *proc;
    size_t n;
    pmix_status_t rc;

    PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
        if (PMIX_PSETOP_CANCEL == sop->op || PMIX_PSETOP_UPDATE == sop->op) {
            if (!prte_pmix_server_globals.scheduler_connected) {
                /* nothing to cancel or update without a scheduler */
                sop->state = DPP_STATE_ERROR;
                sop->error_code = PMIX_ERR_ALLOC_CANCELED;
            } else {
                sop->state = DPP_STATE_FINALIZED;
            }
            continue;
        }
        /* the procs to wait for: those still running */
        sop->nsub_left = 0;
        for (n = 0; n < sop->nsub; n++) {
            proc = prte_get_proc_object(&sop->sub[n]);
            if (NULL != proc && PRTE_PROC_STATE_UNTERMINATED > proc->state) {
                sop->nsub_left++;
            } else {
                PMIX_LOAD_NSPACE(sop->sub[n].nspace, NULL);
            }
        }
        if (!PMIX_NSPACE_INVALID(sop->child)) {
            ps = prte_pmix_server_dpp_get_pset(sop->input_names[0]);
            if (NULL == ps) {
                sop->state = DPP_STATE_ERROR;
                sop->error_code = PMIX_ERR_NOT_FOUND;
                continue;
            }
            rc = launch_added(sop);
            if (PMIX_SUCCESS != rc) {
                sop->state = DPP_STATE_ERROR;
                sop->error_code = rc;
                continue;
            }
            sop->state = DPP_STATE_LAUNCHING;
            continue;
        }
        if (PMIX_PSETOP_ADD == sop->op || PMIX_PSETOP_SUB == sop->op ||
            PMIX_PSETOP_GROW == sop->op || PMIX_PSETOP_SHRINK == sop->op ||
            PMIX_PSETOP_REPLACE == sop->op) {
            /* waits for the application */
            sop->state = DPP_STATE_PENDING;
        } else {
            /* a relation of psets is done once its outputs exist */
            sop->state = DPP_STATE_FINALIZED;
        }
    }
}

/****    FINALIZING    ****/

static void notify_release(pmix_status_t status, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(status);

    if (NULL != cd->info) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
    }
    PMIX_RELEASE(cd);
}

/* PMIX_PSETOP_FINALIZED to the local clients of every daemon - the
 * application's procs and, on the master, the scheduler */
static void notify_finalized(dpp_setop_t *sop)
{
    prte_pmix_server_op_caddy_t *cd;
    pmix_data_buffer_t pbkt, *reply;
    pmix_status_t code = PMIX_PSETOP_FINALIZED, rc;
    pmix_data_range_t range = PMIX_RANGE_LOCAL;
    pmix_info_t *info;
    size_t ninfo = 5;
    char *tmp;
    bool flag = true;
    int prc;

    tmp = (NULL == sop->output_names) ? strdup("") : PMIx_Argv_join(sop->output_names, ',');
    PMIX_INFO_CREATE(info, ninfo);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_NON_DEFAULT, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_PSET_NAME, sop->input_names[0], PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_ALLOC_ID, sop->alloc_id, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_PSETOP_OUTPUT, tmp, PMIX_STRING);
    PMIX_INFO_LOAD(&info[4], "prte.notify.donotloop", NULL, PMIX_BOOL);
    free(tmp);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s dpp: set operation %s finalized",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sop->alloc_id);

    /* the other daemons, through the notification relay */
    PMIX_DATA_BUFFER_CONSTRUCT(&pbkt);
    rc = PMIx_Data_pack(NULL, &pbkt, &code, 1, PMIX_STATUS);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &pbkt, PRTE_PROC_MY_NAME, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &pbkt, &range, 1, PMIX_DATA_RANGE);
    }
    /* the relay adds its own loop marker */
    ninfo = 4;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &pbkt, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &pbkt, info, ninfo, PMIX_INFO);
    }
    ninfo = 5;
    if (PMIX_SUCCESS == rc) {
        PMIX_DATA_BUFFER_CREATE(reply);
        /* from us - our own clients are told below */
        rc = PMIx_Data_pack(NULL, reply, &PRTE_PROC_MY_NAME->rank, 1, PMIX_PROC_RANK);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Data_copy_payload(reply, &pbkt);
        }
        if (PMIX_SUCCESS == rc) {
            prc = prte_grpcomm_xcast(PRTE_RML_TAG_NOTIFICATION, reply);
            if (PRTE_SUCCESS != prc) {
                PRTE_ERROR_LOG(prc);
            }
        } else {
            PMIX_ERROR_LOG(rc);
        }
        PMIX_DATA_BUFFER_RELEASE(reply);
    } else {
        PMIX_ERROR_LOG(rc);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&pbkt);

    /* our own clients and the scheduler */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->info = info;
    cd->ninfo = ninfo;
    rc = PMIx_Notify_event(code, PRTE_PROC_MY_NAME, range, cd->info, cd->ninfo,
                           notify_release, cd);
    if (PMIX_SUCCESS != rc) {
        if (PMIX_OPERATION_SUCCEEDED != rc) {
            PMIX_ERROR_LOG(rc);
        }
        notify_release(PMIX_SUCCESS, cd);
    }
}

static void finalize_setop(dpp_setop_t *sop)
{
    if (DPP_STATE_FINALIZED == sop->state || DPP_STATE_ERROR == sop->state) {
        return;
    }
    sop->state = DPP_STATE_FINALIZED;
    notify_finalized(sop);
}

/* answer requests whose setops are all past their launch, release those
 * whose setops are all finalized, and start the requests that waited for
 * them */
static void progress(void)
{
    dpp_request_t *dreq, *next, *dly, *dnext;
    dpp_setop_t *sop;
    bool done, error, launching;
    pmix_status_t ecode = PMIX_SUCCESS;
    char **released = NULL, **deps;
    int n;

    PMIX_LIST_FOREACH_SAFE (dreq, next, &dpp_requests, dpp_request_t) {
        done = true;
        error = false;
        launching = false;
        PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
            if (DPP_STATE_ERROR == sop->state) {
                error = true;
                ecode = sop->error_code;
            } else if (DPP_STATE_LAUNCHING == sop->state || DPP_STATE_INIT == sop->state) {
                launching = true;
            }
            if (DPP_STATE_FINALIZED != sop->state && DPP_STATE_ERROR != sop->state) {
                done = false;
            }
        }
        if (!dreq->answered && !launching) {
            if (error) {
                answer_error(dreq, ecode);
            } else {
                answer_success(dreq);
            }
        }
        /* Once its requestor has the answer, an operation is over when
         * the procs it removes have exited. A launch op finalizes at once. */
        if (!launching) {
            done = true;
            PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
                if (DPP_STATE_PENDING == sop->state &&
                    (sop->launch_op || 0 == sop->nsub_left)) {
                    finalize_setop(sop);
                }
                if (DPP_STATE_FINALIZED != sop->state && DPP_STATE_ERROR != sop->state) {
                    done = false;
                }
            }
        }
        if (!done || launching) {
            continue;
        }
        PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
            if (NULL != sop->alloc_id) {
                PMIx_Argv_append_nosize(&released, sop->alloc_id);
            }
        }
        pmix_list_remove_item(&dpp_requests, &dreq->super);
        PMIX_RELEASE(dreq);
    }

    if (NULL == released) {
        return;
    }
    PMIX_LIST_FOREACH_SAFE (dly, dnext, &dpp_delayed, dpp_request_t) {
        deps = NULL;
        for (n = 0; NULL != dly->deps && NULL != dly->deps[n]; n++) {
            if (!name_in(released, dly->deps[n])) {
                PMIx_Argv_append_nosize(&deps, dly->deps[n]);
            }
        }
        PMIx_Argv_free(dly->deps);
        dly->deps = deps;
        if (NULL == deps) {
            pmix_list_remove_item(&dpp_delayed, &dly->super);
            prte_event_set(prte_event_base, &dly->ev, -1, PRTE_EV_WRITE, apply_request, dly);
            PMIX_POST_OBJECT(dly);
            prte_event_active(&dly->ev, PRTE_EV_WRITE, 1);
        }
    }
    PMIx_Argv_free(released);
}

/****    THE REQUEST PATH    ****/

static void apply_request(int sd, short args, void *cbdata)
{
    dpp_request_t *dreq = (dpp_request_t *) cbdata;
    dpp_setop_t *sop;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(dreq);

    /* the scheduler's decision */
    if (NULL != dreq->decision) {
        add_decision(dreq, dreq->decision, dreq->ndecision);
        PMIX_INFO_FREE(dreq->decision, dreq->ndecision);
        dreq->decision = NULL;
        dreq->ndecision = 0;
    }

    check_dependencies(dreq);
    if (NULL != dreq->deps) {
        pmix_output_verbose(5, prte_pmix_server_globals.output,
                            "%s dpp: set operation waits for %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), dreq->deps[0]);
        pmix_list_append(&dpp_delayed, &dreq->super);
        return;
    }

    rc = validate(dreq);
    if (PMIX_SUCCESS != rc) {
        answer_error(dreq, rc);
        PMIX_RELEASE(dreq);
        return;
    }
    rc = define_outputs(dreq);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        answer_error(dreq, rc);
        PMIX_RELEASE(dreq);
        return;
    }
    pmix_list_append(&dpp_requests, &dreq->super);
    execute(dreq);
    PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
        pmix_output_verbose(5, prte_pmix_server_globals.output,
                            "%s dpp: set operation %s of type %u is in state %d",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sop->alloc_id, sop->op,
                            sop->state);
    }
    progress();
}

/* the scheduler answered - on the PMIx progress thread */
static void sched_cbfunc(pmix_status_t status, pmix_info_t info[], size_t ninfo, void *cbdata,
                         pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    dpp_request_t *dreq = (dpp_request_t *) cbdata;
    dpp_setop_t *sop;
    char **ids = NULL;
    size_t n;
    int k = 0;

    if (PMIX_SUCCESS == status && 0 < ninfo) {
        dreq->ndecision = ninfo;
        PMIX_INFO_CREATE(dreq->decision, ninfo);
        for (n = 0; n < ninfo; n++) {
            PMIX_INFO_XFER(&dreq->decision[n], &info[n]);
            if (PMIX_CHECK_KEY(&info[n], PMIX_ALLOC_ID) && PMIX_STRING == info[n].value.type) {
                ids = PMIx_Argv_split(info[n].value.data.string, ',');
            }
        }
    }
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    if (PMIX_SUCCESS == status) {
        /* the scheduler names the operations */
        if (PMIx_Argv_count(ids) != (int) pmix_list_get_size(&dreq->setops)) {
            status = PMIX_ERR_NOT_FOUND;
        } else {
            PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
                sop->alloc_id = strdup(ids[k++]);
            }
        }
    }
    PMIx_Argv_free(ids);
    if (PMIX_SUCCESS != status) {
        /* refused - answered on our own thread */
        if (NULL != dreq->decision) {
            PMIX_INFO_FREE(dreq->decision, dreq->ndecision);
            dreq->decision = NULL;
            dreq->ndecision = 0;
        }
        dreq->answered = true;
        if (NULL != dreq->req->infocbfunc) {
            dreq->req->infocbfunc(status, NULL, 0, dreq->req->cbdata, NULL, NULL);
        }
        PMIX_RELEASE(dreq);
        return;
    }
    prte_event_set(prte_event_base, &dreq->ev, -1, PRTE_EV_WRITE, apply_request, dreq);
    PMIX_POST_OBJECT(dreq);
    prte_event_active(&dreq->ev, PRTE_EV_WRITE, 1);
}

/* The entry point: a PMIX_ALLOC_SETOP request on the master, from
 * prte_ras_base_modify(). The request is answered through its info
 * callback in every case. */
void prte_pmix_server_dpp_request(prte_pmix_server_req_t *req)
{
    dpp_request_t *dreq;
    dpp_setop_t *sop;
    char tmp[64];
    pmix_status_t rc;
    if (!prte_pmix_server_globals.dpp) {
        dpp_refuse(req);
        return;
    }

    prte_pmix_server_dpp_init();
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s dpp: set operation request from %s with %" PRIsize_t " infos",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&req->tproc),
                        req->ninfo);

    dreq = PMIX_NEW(dpp_request_t);
    PMIX_RETAIN(req);
    dreq->req = req;
    rc = parse_request(req->info, req->ninfo, dreq);
    if (PMIX_SUCCESS != rc) {
        answer_error(dreq, rc);
        PMIX_RELEASE(dreq);
        return;
    }

    if (prte_pmix_server_globals.scheduler_connected) {
        /* the scheduler decides, and names the operations */
        rc = prte_pmix_set_scheduler();
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Allocation_request_nb(PMIX_ALLOC_SETOP, req->info, req->ninfo,
                                            sched_cbfunc, dreq);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            answer_error(dreq, rc);
            PMIX_RELEASE(dreq);
        }
        return;
    }

    /* we decide */
    PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
        snprintf(tmp, sizeof(tmp), "%d", ++dpp_alloc_ctr);
        sop->alloc_id = strdup(tmp);
    }
    apply_request(0, 0, dreq);
}

/****    EVENTS FROM THE REST OF THE DVM    ****/

/* A proc terminated. On the master, from the proc state machine. */
void prte_pmix_server_dpp_proc_terminated(prte_job_t *jdata, prte_proc_t *proc)
{
    dpp_request_t *dreq;
    dpp_setop_t *sop;
    size_t n;
    bool ours = false, again = false;

    if (!dpp_initialized) {
        return;
    }
    PMIX_LIST_FOREACH (dreq, &dpp_requests, dpp_request_t) {
        PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
            for (n = 0; n < sop->nsub; n++) {
                if (!PMIX_NSPACE_INVALID(sop->sub[n].nspace) &&
                    PMIX_CHECK_PROCID(&sop->sub[n], &proc->name)) {
                    PMIX_LOAD_NSPACE(sop->sub[n].nspace, NULL);
                    sop->nsub_left--;
                    ours = true;
                    if (0 == sop->nsub_left && DPP_STATE_PENDING == sop->state) {
                        finalize_setop(sop);
                        again = true;
                    }
                }
            }
        }
    }
    if (ours) {
        /* a removed proc gives its slots back while its job goes on */
        prte_state_base_recover_resources(jdata, proc);
    }
    if (again) {
        progress();
    }
}

/****    EVERY JOB'S LAUNCH    ****/

/* A job is set up: name its launch pset and record its launch as an
 * operation. On the master, before the job is launched. */
void prte_pmix_server_dpp_job_setup(prte_job_t *jdata)
{
    prte_app_context_t *app;
    dpp_request_t *dreq;
    dpp_setop_t *sop;
    char *name = NULL, *id = NULL;
    int n;

    if (!prte_pmix_server_globals.dpp ||
        PMIX_CHECK_NSPACE(jdata->nspace, PRTE_PROC_MY_NAME->nspace) ||
        PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        return;
    }
    prte_pmix_server_dpp_init();
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_PSET_NAME, (void **) &name, PMIX_STRING) ||
        NULL == name) {
        pmix_asprintf(&name, "%s/launch_set", jdata->nspace);
        prte_set_attribute(&jdata->attributes, PRTE_JOB_PSET_NAME, PRTE_ATTR_GLOBAL,
                           name, PMIX_STRING);
    }
    /* the job's procs make up its launch pset */
    for (n = 0; n < jdata->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
        if (NULL == app) {
            continue;
        }
        if (!prte_get_attribute(&app->attributes, PRTE_APP_PSET_NAME, NULL, PMIX_STRING)) {
            prte_set_attribute(&app->attributes, PRTE_APP_PSET_NAME, PRTE_ATTR_GLOBAL,
                               name, PMIX_STRING);
        }
    }
    /* procs a set operation added have their pset from that operation */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_DPP_ROOT, NULL, PMIX_STRING)) {
        free(name);
        return;
    }
    record_pset_op(name, PMIX_PSETOP_NULL);
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_PSETOP_ID, (void **) &id, PMIX_STRING) ||
        NULL == id) {
        pmix_asprintf(&id, "%s/launch_setop", jdata->nspace);
    }
    dreq = PMIX_NEW(dpp_request_t);
    sop = PMIX_NEW(dpp_setop_t);
    sop->dreq = dreq;
    sop->op = PMIX_PSETOP_ADD;
    sop->launch_op = true;
    sop->alloc_id = id;
    PMIx_Argv_append_nosize(&sop->input_names, "");
    sop->n_input_names = 1;
    PMIx_Argv_append_nosize(&sop->output_names, name);
    sop->n_output_names = 1;
    PMIX_LOAD_NSPACE(sop->nspace, jdata->nspace);
    PMIX_LOAD_NSPACE(sop->child, jdata->nspace);
    sop->state = DPP_STATE_LAUNCHING;
    pmix_list_append(&dreq->setops, &sop->super);
    pmix_list_append(&dpp_requests, &dreq->super);
    free(name);
}

/* All procs of a job have registered with their PMIx servers. On the
 * master. */
void prte_pmix_server_dpp_job_registered(prte_job_t *jdata)
{
    dpp_request_t *dreq;
    dpp_setop_t *sop;
    bool found = false;

    if (!dpp_initialized) {
        return;
    }
    PMIX_LIST_FOREACH (dreq, &dpp_requests, dpp_request_t) {
        PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
            if (DPP_STATE_LAUNCHING == sop->state &&
                PMIX_CHECK_NSPACE(sop->child, jdata->nspace)) {
                sop->launching = false;
                sop->state = DPP_STATE_PENDING;
                found = true;
            }
        }
    }
    if (found) {
        progress();
    }
}

/* A job has ended. Hold the job-end notification of a job that set
 * operations launched procs for until those jobs have ended too, and
 * notify for the family when its last job ends. Returns true when the
 * caller is not to send the notification now. */
bool prte_pmix_server_dpp_hold_job_end(prte_job_t *jdata, pmix_data_buffer_t *jobend)
{
    dpp_family_t *fam;
    pmix_nspace_t root;
    dpp_request_t *dreq;
    dpp_setop_t *sop;
    pmix_status_t rc;
    bool child, again = false;
    int prc;

    if (!dpp_initialized) {
        return false;
    }
    /* a set operation the job's procs requested that was carried out but
     * not finalized is over: no proc of the job is left to finalize it, or
     * to leave, and its requestor - the scheduler - would wait for it
     * forever. This happens when the procs of a job exit right after a SUB
     * of all of them. */
    PMIX_LIST_FOREACH (dreq, &dpp_requests, dpp_request_t) {
        PMIX_LIST_FOREACH (sop, &dreq->setops, dpp_setop_t) {
            if (DPP_STATE_PENDING == sop->state && !sop->launch_op &&
                PMIX_CHECK_NSPACE_STRICT(sop->nspace, jdata->nspace)) {
                finalize_setop(sop);
                again = true;
            }
        }
    }
    if (again) {
        progress();
    }
    family_root(jdata, root);
    child = !PMIX_CHECK_NSPACE(root, jdata->nspace);
    fam = find_family(root);
    if (NULL == fam) {
        return false;
    }
    fam->nalive--;
    if (!child && 0 < fam->nalive) {
        /* the root goes first - its notification waits */
        if (NULL != jobend) {
            PMIX_DATA_BUFFER_CREATE(fam->jobend);
            rc = PMIx_Data_copy_payload(fam->jobend, jobend);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(fam->jobend);
                fam->jobend = NULL;
                return false;
            }
        }
        return true;
    }
    if (0 == fam->nalive) {
        if (NULL != fam->jobend) {
            prc = prte_grpcomm_xcast(PRTE_RML_TAG_NOTIFICATION, fam->jobend);
            if (PRTE_SUCCESS != prc) {
                PRTE_ERROR_LOG(prc);
            }
        }
        pmix_list_remove_item(&dpp_families, &fam->super);
        PMIX_RELEASE(fam);
    }
    /* the jobs a set operation launched end without notice of their own */
    return child;
}

/****    QUERIES    ****/


int prte_pmix_server_dpp_launch_pset(const pmix_proc_t *proc, char **name)
{
    prte_job_t *jdata;
    if (!prte_pmix_server_globals.dpp) {
        *name = NULL;
        return PRTE_ERR_NOT_SUPPORTED;
    }

    *name = NULL;
    jdata = prte_get_job_data_object(proc->nspace);
    if (NULL == jdata) {
        return PRTE_PROC_IS_MASTER ? PRTE_ERR_NOT_FOUND : PRTE_ERR_NOT_AUTHORITATIVE;
    }
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_PSET_NAME, (void **) name, PMIX_STRING) ||
        NULL == *name) {
        pmix_asprintf(name, "%s/launch_set", jdata->nspace);
    }
    return PRTE_SUCCESS;
}

int prte_pmix_server_dpp_pset_op(const char *name, pmix_alloc_directive_t *op)
{
    dpp_pset_t *dp;
    if (!prte_pmix_server_globals.dpp) {
        return PRTE_ERR_NOT_SUPPORTED;
    }

    if (!PRTE_PROC_IS_MASTER) {
        return PRTE_ERR_NOT_AUTHORITATIVE;
    }
    if (NULL == prte_pmix_server_dpp_get_pset(name)) {
        return PRTE_ERR_NOT_FOUND;
    }
    *op = PMIX_PSETOP_NULL;
    if (dpp_initialized && NULL != (dp = find_dpp_pset(name))) {
        *op = dp->op;
    }
    return PRTE_SUCCESS;
}

#else /* PRTE_HAVE_DPP */

/* DPP is not built: no set operation is carried out, and no job has a
 * launch pset of its own */

void prte_pmix_server_dpp_init(void)
{
}

void prte_pmix_server_dpp_finalize(void)
{
}

void prte_pmix_server_dpp_request(prte_pmix_server_req_t *req)
{
    dpp_refuse(req);
}

void prte_pmix_server_dpp_proc_terminated(prte_job_t *jdata, prte_proc_t *proc)
{
    PRTE_HIDE_UNUSED_PARAMS(jdata, proc);
}

void prte_pmix_server_dpp_job_setup(prte_job_t *jdata)
{
    PRTE_HIDE_UNUSED_PARAMS(jdata);
}

void prte_pmix_server_dpp_job_registered(prte_job_t *jdata)
{
    PRTE_HIDE_UNUSED_PARAMS(jdata);
}

bool prte_pmix_server_dpp_hold_job_end(prte_job_t *jdata, pmix_data_buffer_t *jobend)
{
    PRTE_HIDE_UNUSED_PARAMS(jdata, jobend);
    return false;
}

int prte_pmix_server_dpp_launch_pset(const pmix_proc_t *proc, char **name)
{
    PRTE_HIDE_UNUSED_PARAMS(proc);
    *name = NULL;
    return PRTE_ERR_NOT_SUPPORTED;
}

int prte_pmix_server_dpp_pset_op(const char *name, pmix_alloc_directive_t *op)
{
    PRTE_HIDE_UNUSED_PARAMS(name, op);
    return PRTE_ERR_NOT_SUPPORTED;
}

#endif /* PRTE_HAVE_DPP */
