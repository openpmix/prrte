/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2017 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#include "prte_config.h"

#include <stdlib.h>

#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_output.h"

#include "src/grpcomm/grpcomm.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/odls/odls_types.h"
#include "src/mca/plm/plm.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"

#include "src/prted/pmix/pmix_server_internal.h"

/* Record that a job is ending because someone asked for it to, rather than
 * because it finished or failed.
 *
 * state/dvm reads PRTE_JOB_CANCELLED in the two places that decide what
 * status a terminating job carries - check_complete_resume() and
 * dvm_notify() - and answers PMIX_ERR_JOB_CANCELED there instead of the
 * job's exit code.  Without it the tool is told whatever the processes
 * happened to exit with when we killed them, which it cannot tell from the
 * job having failed on its own.
 *
 * Both readers run on the DVM master, against the master's own copy of the
 * job, so any other daemon tells the master rather than mark its own.
 *
 * The daemon job is not a job anybody cancelled, and a tool's job object
 * never reaches those readers; skip both. */
static void mark_cancelled(prte_job_t *jdata)
{
    prte_plm_cmd_flag_t cmd = PRTE_PLM_JOB_CANCELLED_CMD;
    pmix_data_buffer_t *msg = NULL;
    pmix_status_t rc = PMIX_SUCCESS;
    int ret = PRTE_SUCCESS;

    if (NULL == jdata ||
        PMIX_CHECK_NSPACE_STRICT(jdata->nspace, PRTE_PROC_MY_NAME->nspace) ||
        PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        return;
    }
    if (PRTE_PROC_IS_MASTER) {
        prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_CANCELLED, PRTE_ATTR_LOCAL, true);
        return;
    }
    PMIX_DATA_BUFFER_CREATE(msg);
    rc = PMIx_Data_pack(NULL, msg, &cmd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, msg, &jdata->nspace, 1, PMIX_PROC_NSPACE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(msg);
        return;
    }
    PRTE_RML_RELIABLE_SEND(ret, PRTE_PROC_MY_HNP->rank, msg, PRTE_RML_TAG_PLM);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(msg);
    }
}

/* The jobs a request with no targets reaches when its requester may not
 * act on every job: those it may access, leaving out our own daemon job
 * and tools, which a DVM-wide request never meant */
static bool untargeted_job(prte_job_t *jdata, const pmix_proc_t *requestor,
                           const pmix_info_t directives[], size_t ndirs)
{
    return (NULL != jdata &&
            !PMIX_CHECK_NSPACE_STRICT(jdata->nspace, PRTE_PROC_MY_NAME->nspace) &&
            !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL) &&
            prte_pmix_server_request_permitted(requestor, directives, ndirs, jdata));
}

/* every job a request names must be one its requester may act on */
static bool targets_permitted(const pmix_proc_t *requestor, const pmix_proc_t targets[],
                              size_t ntargets, const pmix_info_t directives[], size_t ndirs)
{
    size_t n;

    for (n = 0; NULL != targets && n < ntargets; n++) {
        if (!prte_pmix_server_request_permitted(requestor, directives, ndirs,
                                                prte_get_job_data_object(targets[n].nspace))) {
            return false;
        }
    }
    return true;
}

/* Every daemon has been told of the change to a process set, so whoever asked
 * for it can be answered: from here on the members, wherever they are, find the
 * set as it now is. */
static void pset_announced(void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;

    if (req->cbdata == req) {
        /* relayed to us: sending the answer lets the request go */
        req->infocbfunc(PMIX_SUCCESS, NULL, 0, req->cbdata, NULL, NULL);
        return;
    }
    req->infocbfunc(PMIX_SUCCESS, NULL, 0, req->cbdata, prte_pmix_server_req_release, req);
}

/* see pmix_server_internal.h */
pmix_status_t prte_pmix_server_pset_request(prte_pmix_server_req_t *req)
{
    prte_pmix_server_pset_t set, *pst = NULL;
    pmix_info_t *dir = NULL;
    pmix_data_buffer_t *cmd;
    prte_daemon_cmd_flag_t cmmnd = PRTE_DAEMON_DEFINE_PSET;
    pmix_status_t rc;
    char *name;
    bool ok;
    size_t n;
    int prc;

    for (n = 0; n < req->ninfo && NULL == dir; n++) {
        if (PMIX_CHECK_KEY(&req->info[n], PMIX_JOB_CTRL_DEFINE_PSET)) {
            dir = &req->info[n];
        } else if (PMIX_CHECK_KEY(&req->info[n], PMIX_JOB_CTRL_DELETE_PSET)) {
            dir = &req->info[n];
            cmmnd = PRTE_DAEMON_DELETE_PSET;
        }
    }
    /* The directive is the client's, and nothing before here checks what it
     * holds. The name is read out of the value union, so check that a string
     * is what is there. */
    if (NULL == dir || PMIX_STRING != dir->value.type || NULL == dir->value.data.string ||
        '\0' == dir->value.data.string[0]) {
        return PMIX_ERR_BAD_PARAM;
    }
    name = dir->value.data.string;

    if (PRTE_DAEMON_DEFINE_PSET == cmmnd) {
        /* PMIx refuses a set with no members, on every daemon */
        if (NULL == req->procs || 0 == req->nprocs) {
            return PMIX_ERR_BAD_PARAM;
        }
        /* like any other job-control request, it may name only procs of jobs
         * the requester may act on */
        if (!targets_permitted(&req->tproc, req->procs, req->nprocs, req->info, req->ninfo)) {
            return PMIX_ERR_NO_PERMISSIONS;
        }
        /* a set lasts for as long as the job of any member, so one with no
         * such job would be gone already */
        PMIX_CONSTRUCT(&set, prte_pmix_server_pset_t);
        set.members = req->procs;
        set.num_members = req->nprocs;
        ok = prte_pmix_server_pset_live(&set);
        set.members = NULL;
        PMIX_DESTRUCT(&set);
        if (!ok) {
            return PMIX_ERR_NOT_FOUND;
        }
        if (prte_plm_base_pset_in_use(NULL, name)) {
            return PMIX_ERR_EXISTS;
        }
    } else {
        pst = prte_pmix_server_pset_find(name);
        if (NULL == pst || !prte_pmix_server_pset_live(pst)) {
            return PMIX_ERR_NOT_FOUND;
        }
        /* whoever could have defined it may delete it */
        ok = (NULL != pst->jdata)
                 ? prte_pmix_server_request_permitted(&req->tproc, req->info, req->ninfo,
                                                      pst->jdata)
                 : targets_permitted(&req->tproc, pst->members, pst->num_members, req->info,
                                     req->ninfo);
        if (!ok) {
            return PMIX_ERR_NO_PERMISSIONS;
        }
    }

    PMIX_DATA_BUFFER_CREATE(cmd);
    rc = PMIx_Data_pack(NULL, cmd, &cmmnd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS == rc) {
        if (PRTE_DAEMON_DEFINE_PSET == cmmnd) {
            rc = prte_pmix_server_pset_pack(cmd, name, req->procs, req->nprocs);
        } else {
            rc = PMIx_Data_pack(NULL, cmd, &name, 1, PMIX_STRING);
        }
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(cmd);
        return rc;
    }
    prc = prte_grpcomm_xcast_nb(PRTE_RML_TAG_DAEMON, cmd, pset_announced, req);
    PMIX_DATA_BUFFER_RELEASE(cmd);
    if (PRTE_SUCCESS != prc) {
        PRTE_ERROR_LOG(prc);
        return prte_pmix_convert_rc(prc);
    }

    /* Here it is done now, so the next request finds the name taken, or free.
     * The others get the broadcasts in the order we make them. */
    if (PRTE_DAEMON_DEFINE_PSET == cmmnd) {
        prte_pmix_server_pset_define(name, req->procs, req->nprocs);
    } else {
        prte_pmix_server_pset_delete(name);
    }
    return PMIX_SUCCESS;
}

/* Pass a request to define or delete a process set to the master, which holds
 * every set and every name in use. We may be the master.
 *
 * On PMIX_SUCCESS this has taken over the caddy and will answer the request;
 * the caller must do neither. Any other return means the caller owns both. */
static pmix_status_t change_pset(prte_pmix_server_op_caddy_t *cd)
{
    prte_pmix_server_req_t *req;
    pmix_status_t rc;

    if (NULL == cd->infocbfunc) {
        /* there would be nobody to tell when it is done */
        return PMIX_ERR_NOT_SUPPORTED;
    }
    req = PMIX_NEW(prte_pmix_server_req_t);
    if (NULL == req) {
        return PMIX_ERR_NOMEM;
    }
    pmix_asprintf(&req->operation, "PSET");
    PMIX_PROC_LOAD(&req->tproc, cd->proc.nspace, cd->proc.rank);
    if (NULL != cd->procs && 0 < cd->nprocs) {
        PMIX_PROC_CREATE(req->procs, cd->nprocs);
        if (NULL == req->procs) {
            PMIX_RELEASE(req);
            return PMIX_ERR_NOMEM;
        }
        memcpy(req->procs, cd->procs, cd->nprocs * sizeof(pmix_proc_t));
        req->nprocs = cd->nprocs;
    }
    /* the caller's, and good until it is answered */
    req->info = cd->directives;
    req->ninfo = cd->ndirs;
    req->infocbfunc = cd->infocbfunc;
    req->cbdata = cd->cbdata;
    if (PRTE_PROC_IS_MASTER) {
        prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);
        rc = prte_pmix_server_pset_request(req);
    } else {
        prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_SCHED);
        rc = prte_server_send_request(PRTE_PMIX_PSET, req);
    }
    if (PMIX_SUCCESS != rc) {
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        PMIX_RELEASE(req);
        return rc;
    }
    PMIX_RELEASE(cd);
    return PMIX_SUCCESS;
}

/* Process a job control request - runs on the PRRTE progress thread, since it
 * accesses proc objects and drives the PLM and daemon-command xcasts. On
 * PMIX_SUCCESS the request has been taken over, caddy and all, and is answered
 * when it is done; any other return is the answer. */
static pmix_status_t process_job_ctrl(prte_pmix_server_op_caddy_t *cd)
{
    const pmix_proc_t *requestor = &cd->proc, *targets = cd->procs;
    const pmix_info_t *directives = cd->directives;
    size_t ntargets = cd->nprocs, ndirs = cd->ndirs;
    pmix_status_t rc;
    int prc, j, nkill;
    int32_t signum;
    size_t m, n;
    prte_proc_t *proc;
    pmix_pointer_array_t parray, *ptrarray;
    pmix_data_buffer_t *cmd;
    prte_daemon_cmd_flag_t cmmnd;
    prte_job_t *jdata;
    bool all;

    /* May the requester act on every job - root, our own user, or a
     * request we made ourselves? If not, it may act only on the jobs it
     * may access: a request naming others is refused, and one naming
     * none reaches only those */
    all = prte_pmix_server_request_permitted(requestor, directives, ndirs, NULL);

    for (m = 0; m < ndirs; m++) {
        if (PMIX_CHECK_KEY(&directives[m], PMIX_JOB_CTRL_KILL)) {
            if (!targets_permitted(requestor, targets, ntargets, directives, ndirs)) {
                return PMIX_ERR_NO_PERMISSIONS;
            }
            /* convert the list of targets to a pointer array */
            nkill = 0;
            if (NULL == targets && all) {
                ptrarray = NULL;
                for (n = 0; n < (size_t) prte_job_data->size; n++) {
                    mark_cancelled((prte_job_t *) pmix_pointer_array_get_item(prte_job_data, (int) n));
                }
            } else if (NULL == targets) {
                /* every job the requester may access, whole */
                PMIX_CONSTRUCT(&parray, pmix_pointer_array_t);
                for (n = 0; n < (size_t) prte_job_data->size; n++) {
                    jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, (int) n);
                    if (!untargeted_job(jdata, requestor, directives, ndirs)) {
                        continue;
                    }
                    mark_cancelled(jdata);
                    prte_pmix_server_connection_teardown(jdata->nspace);
                    proc = PMIX_NEW(prte_proc_t);
                    if (NULL == proc) {
                        continue;
                    }
                    PMIX_LOAD_PROCID(&proc->name, jdata->nspace, PMIX_RANK_WILDCARD);
                    pmix_pointer_array_add(&parray, proc);
                    ++nkill;
                }
                ptrarray = &parray;
            } else {
                PMIX_CONSTRUCT(&parray, pmix_pointer_array_t);
                for (n = 0; n < ntargets; n++) {
                    /* whatever we are about to kill, its job did not end of
                     * its own accord */
                    mark_cancelled(prte_get_job_data_object(targets[n].nspace));
                    if (PMIX_RANK_WILDCARD == targets[n].rank) {
                        prte_pmix_server_connection_teardown(targets[n].nspace);
                        /* create an object */
                        proc = PMIX_NEW(prte_proc_t);
                        if (NULL == proc) {
                            continue;
                        }
                        PMIX_LOAD_PROCID(&proc->name, targets[n].nspace, PMIX_RANK_WILDCARD);
                    } else {
                        /* get the proc object for this proc */
                        if (NULL == (proc = prte_get_proc_object(&targets[n]))) {
                            PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                            continue;
                        }
                        PMIX_RETAIN(proc);
                    }
                    pmix_pointer_array_add(&parray, proc);
                    ++nkill;
                }
                ptrarray = &parray;
            }
            if (NULL != ptrarray && 0 == nkill) {
                /* None is none - not every proc, which is what a kill that
                 * names no one means to the daemons. Either no proc that was
                 * named exists, or none was named and the requester has no
                 * job to end */
                PMIX_DESTRUCT(&parray);
                return (NULL == targets) ? PMIX_OPERATION_SUCCEEDED : PMIX_ERR_NOT_FOUND;
            }
            prc = prte_plm.terminate_procs(ptrarray);
            if (PRTE_SUCCESS != prc) {
                PRTE_ERROR_LOG(prc);
            }
            if (NULL != ptrarray) {
                /* cleanup the array */
                for (j = 0; j < parray.size; j++) {
                    if (NULL != (proc = (prte_proc_t *) pmix_pointer_array_get_item(&parray, j))) {
                        PMIX_RELEASE(proc);
                    }
                }
                PMIX_DESTRUCT(&parray);
            }
            if (PRTE_SUCCESS != prc) {
                return prte_pmix_convert_rc(prc);
            }
            return PMIX_OPERATION_SUCCEEDED;
        }

        if (PMIX_CHECK_KEY(&directives[m], PMIX_JOB_CTRL_TERMINATE)) {
            if (NULL == targets && !all) {
                /* halting the DVM is for root and our own user alone */
                return PMIX_ERR_NO_PERMISSIONS;
            }
            if (NULL == targets) {
                /* terminate the daemons and all running jobs.  This is the
                 * pterm path - it sends exactly this directive with no
                 * targets - so every job still running in the DVM is being
                 * cancelled, and each should say so rather than report the
                 * status its processes happened to die with. */
                for (n = 0; n < (size_t) prte_job_data->size; n++) {
                    mark_cancelled((prte_job_t *) pmix_pointer_array_get_item(prte_job_data, n));
                }
                PMIX_DATA_BUFFER_CREATE(cmd);
                /* pack the command */
                cmmnd = PRTE_DAEMON_HALT_VM_CMD;
                rc = PMIx_Data_pack(NULL, cmd, &cmmnd, 1, PMIX_UINT8);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(cmd);
                    return rc;
                }
                prc = prte_grpcomm_xcast(PRTE_RML_TAG_DAEMON, cmd);
                PMIX_DATA_BUFFER_RELEASE(cmd);
                if (PRTE_SUCCESS != prc) {
                    PRTE_ERROR_LOG(prc);
                    return prte_pmix_convert_rc(prc);
                }
                return PMIX_OPERATION_SUCCEEDED;
            }
            /* Terminating a named set of procs is PMIX_JOB_CTRL_KILL's job
             * here; this directive only ever means the whole DVM, and with
             * targets there is nothing for it to do.  Say so rather than
             * falling through, which left the refusal conditional on what
             * else happened to be in the array - a request carrying both
             * this and a SIGNAL was answered by signalling the job and
             * reporting success. */
            return PMIX_ERR_NOT_SUPPORTED;
        }

        if (PMIX_CHECK_KEY(&directives[m], PMIX_JOB_CTRL_SIGNAL)) {
            if (!targets_permitted(requestor, targets, ntargets, directives, ndirs)) {
                return PMIX_ERR_NO_PERMISSIONS;
            }
            rc = PMIx_Value_get_number(&directives[m].value, &signum, PMIX_INT32);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            /* Every target, each by its job and rank, in one broadcast. Only
             * the first target's job used to be signalled - the rest were
             * passed over and the request reported success - and a target
             * naming one rank signalled the whole of its job. */
            if (NULL != targets && 0 < ntargets) {
                prc = prte_plm_base_prted_signal_targets(targets, ntargets, signum);
            } else if (all) {
                /* every job */
                prc = prte_plm_base_prted_signal_targets(NULL, 0, signum);
            } else {
                /* every job the requester may access, as a whole */
                pmix_proc_t *jobs;
                size_t njobs = 0;

                jobs = (pmix_proc_t *) calloc((size_t) prte_job_data->size + 1,
                                              sizeof(pmix_proc_t));
                if (NULL == jobs) {
                    return PMIX_ERR_NOMEM;
                }
                for (n = 0; n < (size_t) prte_job_data->size; n++) {
                    jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, (int) n);
                    if (untargeted_job(jdata, requestor, directives, ndirs)) {
                        PMIX_LOAD_PROCID(&jobs[njobs], jdata->nspace, PMIX_RANK_WILDCARD);
                        ++njobs;
                    }
                }
                /* none is none - not every job, which is what no targets
                 * means to the daemons */
                prc = (0 == njobs) ? PRTE_SUCCESS
                                   : prte_plm_base_prted_signal_targets(jobs, njobs, signum);
                free(jobs);
            }
            if (PRTE_SUCCESS != prc) {
                return prte_pmix_convert_rc(prc);
            }
            return PMIX_OPERATION_SUCCEEDED;
        }

        if (PMIX_CHECK_KEY(&directives[m], PMIX_JOB_CTRL_DEFINE_PSET) ||
            PMIX_CHECK_KEY(&directives[m], PMIX_JOB_CTRL_DELETE_PSET)) {
            return change_pset(cd);
        }
    }

    return PMIX_ERR_NOT_SUPPORTED;
}

/* release the one-element context-id result once it has been packed */
static void ctxid_relfn(void *cbdata)
{
    pmix_info_t *results = (pmix_info_t *) cbdata;

    PMIX_INFO_FREE(results, 1);
}

/* Answer a PMIX_GROUP_ASSIGN_CONTEXT_ID directive.
 *
 * This arrives as a job-control request because the group it is for is being
 * formed by PMIx_Group_invite, which runs no server collective - so unlike
 * PMIx_Group_construct there is no group up-call to carry the request, and
 * the PMIx library asks this way instead.
 *
 * Only the DVM master holds the id pool, and the leader of an invited group
 * is an application process that may sit anywhere, so this usually has to be
 * relayed. Nothing about the id depends on the directives, so the relay
 * carries none of them.
 *
 * On PMIX_SUCCESS this has taken over the caddy and answered (or will
 * answer) the request; the caller must do neither. Any other return means it
 * did neither and the caller still owns both. */
static pmix_status_t assign_group_ctxid(prte_pmix_server_op_caddy_t *cd)
{
    prte_pmix_server_req_t *req;
    pmix_info_t *results;
    size_t ctxid;
    int rc;

    if (PRTE_PROC_IS_MASTER) {
        rc = prte_grpcomm_assign_context_id(&ctxid);
        if (PRTE_SUCCESS != rc) {
            return prte_pmix_convert_rc(rc);
        }
        PMIX_INFO_CREATE(results, 1);
        if (NULL == results) {
            return PMIX_ERR_NOMEM;
        }
        PMIX_INFO_LOAD(&results[0], PMIX_GROUP_CONTEXT_ID, &ctxid, PMIX_SIZE);
        /* the reply is packed after a thread shift, so hand the array over
         * with a release function rather than freeing it here */
        cd->infocbfunc(PMIX_SUCCESS, results, 1, cd->cbdata, ctxid_relfn, results);
        PMIX_RELEASE(cd);
        return PMIX_SUCCESS;
    }

    req = PMIX_NEW(prte_pmix_server_req_t);
    if (NULL == req) {
        return PMIX_ERR_NOMEM;
    }
    pmix_asprintf(&req->operation, "GROUPCTXID");
    PMIX_PROC_LOAD(&req->tproc, cd->proc.nspace, cd->proc.rank);
    req->infocbfunc = cd->infocbfunc;
    req->cbdata = cd->cbdata;
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_SCHED);
    rc = prte_server_send_request(PRTE_PMIX_GROUP_CTXID, req);
    if (PMIX_SUCCESS != rc) {
        /* nothing will answer it, so take it back off the tracker and let the
         * caller report the failure - which is a PMIx status already */
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                    req->local_index, NULL);
        PMIX_RELEASE(req);
        return rc;
    }
    PMIX_RELEASE(cd);
    return PMIX_SUCCESS;
}

static void _job_ctrl(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    pmix_status_t rc;
    size_t n;
    bool ctxid_req = false;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* A context-id request is the one directive here that produces a result
     * rather than a status, and it may have to be relayed to the master, so
     * it is handled ahead of process_job_ctrl() - which can express neither.
     * It takes over the caddy when it succeeds. */
    for (n = 0; n < cd->ndirs; n++) {
        if (PMIX_CHECK_KEY(&cd->directives[n], PMIX_GROUP_ASSIGN_CONTEXT_ID) &&
            PMIX_INFO_TRUE(&cd->directives[n])) {
            ctxid_req = true;
            break;
        }
    }
    if (ctxid_req) {
        if (NULL == cd->infocbfunc) {
            /* there would be nowhere to put the answer */
            rc = PMIX_ERR_NOT_SUPPORTED;
        } else {
            rc = assign_group_ctxid(cd);
            if (PMIX_SUCCESS == rc) {
                return;
            }
        }
        if (NULL != cd->infocbfunc) {
            cd->infocbfunc(rc, NULL, 0, cd->cbdata, NULL, NULL);
        }
        PMIX_RELEASE(cd);
        return;
    }

    rc = process_job_ctrl(cd);
    if (PMIX_SUCCESS == rc) {
        return;
    }
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    if (NULL != cd->infocbfunc) {
        cd->infocbfunc(rc, NULL, 0, cd->cbdata, NULL, NULL);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_job_ctrl_fn(const pmix_proc_t *requestor, const pmix_proc_t targets[],
                                      size_t ntargets, const pmix_info_t directives[], size_t ndirs,
                                      pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s job control request from %s:%d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        requestor->nspace, requestor->rank);

    /* this upcall arrives on the PMIx progress thread - the request
     * requires access to proc objects, the PLM, and the daemon
     * command channel, so shift it to our progress thread. The
     * targets and directives arrays remain valid until we invoke
     * the callback, which happens at the end of the shifted
     * handler */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    memcpy(&cd->proc, requestor, sizeof(pmix_proc_t));
    cd->procs = (pmix_proc_t *) targets;
    cd->nprocs = ntargets;
    cd->directives = (pmix_info_t *) directives;
    cd->ndirs = ndirs;
    cd->infocbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _job_ctrl, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}
