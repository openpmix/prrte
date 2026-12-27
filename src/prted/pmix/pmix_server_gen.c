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

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "src/hwloc/hwloc-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/iof/base/base.h"
#include "src/mca/iof/iof.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/plm/plm.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/rml/rml.h"
#include "src/mca/schizo/schizo.h"
#include "src/mca/state/state.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_locks.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"

#include "src/prted/prted.h"
#include "src/prted/pmix/pmix_server_internal.h"

static void pmix_server_stdin_push(int sd, short args, void *cbdata);

static void _client_conn(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    prte_proc_t *p = NULL, *p2;
    prte_job_t *jdata;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;
    uid_t euid, runas_uid;
    gid_t egid, runas_gid;
    pid_t pid;
    bool singleton = false;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    if (NULL != cd->server_object) {
        /* we were passed back the prte_proc_t */
        p = (prte_proc_t *) cd->server_object;
    }

    // since this is a client of mine, look it up
    p2 = prte_get_proc_object(&cd->proc);
    if (NULL == p2) {
        // not one of our clients!
        rc = PMIX_ERR_NOT_SUPPORTED;
       goto complete;
    }
    if (NULL != p && p2 != p) {
        // bogus!
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto complete;
    }
    /* A singleton is the one client we did not fork, so it is the one
     * whose pid we cannot know until it tells us here - prep_singleton()
     * built its proc object before the process existed.  Recognize it by
     * identity rather than by how we came to hold its proc object: PMIx
     * hands us the server_object for it now that it adopts our
     * registration of a proc that had already connected, so "we were
     * passed no object" no longer means "this is the singleton". */
    if (NULL != prte_pmix_server_globals.singleton) {
        pmix_nspace_t sgltn;
        pmix_rank_t sgrank;

        if (PRTE_SUCCESS == prte_parse_singleton_id(prte_pmix_server_globals.singleton,
                                                    sgltn, &sgrank)
            && PMIX_CHECK_NSPACE(sgltn, cd->proc.nspace) && sgrank == cd->proc.rank) {
            singleton = true;
        }
    }
    if (NULL == p) {
        if (singleton) {
            // use the retrieved proc object
            p = p2;
        } else {
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto complete;
        }
    }

    /* The user and group the client must have connected as: the ones its
     * job's processes are started as here, which is the user and group its
     * registration named (prte_pmix_server_job_run_as) - our own, or the
     * job's owner when we start its processes as the owner */
    jdata = prte_get_job_data_object(cd->proc.nspace);
    {
        bool change;

        if (NULL == jdata ||
            PRTE_SUCCESS != prte_pmix_server_job_run_as(jdata, &runas_uid, &runas_gid, &change)) {
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto complete;
        }
    }

    // check if the uid, gid, and pid match
    for (n=0; n < cd->ninfo; n++) {
        if (PMIx_Check_key(cd->info[n].key, PMIX_USERID)) {
            rc = PMIx_Value_get_number(&cd->info[n].value, (void*)&euid, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto complete;
            }
            if (runas_uid != euid) {
                rc = PMIX_ERR_NOT_SUPPORTED;
                PMIX_ERROR_LOG(rc);
                goto complete;
            }
            continue;
        }
        if (PMIx_Check_key(cd->info[n].key, PMIX_GRPID)) {
            rc = PMIx_Value_get_number(&cd->info[n].value, (void*)&egid, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto complete;
            }
            if (runas_gid != egid) {
                rc = PMIX_ERR_NOT_SUPPORTED;
                PMIX_ERROR_LOG(rc);
                goto complete;
            }
            continue;
        }
        if (PMIx_Check_key(cd->info[n].key, PMIX_PROC_PID)) {
            rc = PMIx_Value_get_number(&cd->info[n].value, (void*)&pid, PMIX_PID);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto complete;
            }
            if (singleton) {
                /* we did not start it, so this is where we learn its pid */
                p->pid = pid;
            } else if (!prte_pid_descends_from(pid, p->pid)) {
                /* neither the process we started nor one that it did - a
                 * script we started runs the client as its child */
                rc = PMIX_ERR_NOT_SUPPORTED;
                PMIX_ERROR_LOG(rc);
                goto complete;
            }
            continue;
        }
    }

    /* a job a tool has connected in is a job of tools until it ends */
    if (!prte_job_note_conn(jdata, p, PRTE_CONN_CLIENT)) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s refusing client %s: its job is a job of tools",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&cd->proc));
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto complete;
    }

    /* Only now is it one of ours: a proc marked as registered is expected
     * to finalize, and is counted toward its job's having registered -
     * once, though it may finalize and then initialize again */
    if (NULL != cd->server_object && !PRTE_FLAG_TEST(p, PRTE_PROC_FLAG_REG)) {
        PRTE_FLAG_SET(p, PRTE_PROC_FLAG_REG);
        PRTE_ACTIVATE_PROC_STATE(&p->name, PRTE_PROC_STATE_REGISTERED);
    }

complete:
    if (NULL != cd->cbfunc) {
        cd->cbfunc(rc, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_client_connected2_fn(const pmix_proc_t *proc,
                                               void *server_object,
                                               pmix_info_t *info, size_t ninfo,
                                               pmix_op_cbfunc_t cbfunc,
                                               void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    PRTE_HIDE_UNUSED_PARAMS(info, ninfo);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s Client connected2 received for %s with %d info",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PMIX_NAME_PRINT(proc), (int)ninfo);

    /* need to thread-shift this request as we are going
     * to access our global data */

    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    memcpy(&cd->proc, proc, sizeof(pmix_proc_t));
    cd->server_object = server_object;
    cd->info = info;
    cd->ninfo = ninfo;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _client_conn, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);

    return PMIX_SUCCESS;
}

/* Report that a tool has left us.
 *
 * On the DVM master the tool's job object is right here, so drive its proc
 * into TERMINATED and let the state machine retire the namespace. Anywhere
 * else there is nothing local to drive: a daemon relays a tool connection to
 * the master and keeps no job object of its own, so the departure has to
 * travel the same way the connection did. It goes as its own command rather
 * than as a proc-state update because only the master can tell a tool from
 * anything else it holds - it checks the job's TOOL flag before acting on
 * this, and an update naming a namespace it could not vet would be a way to
 * terminate somebody else's job.
 *
 * Getting this wrong is quiet rather than loud: the master is told the tool
 * arrived and never told it left, so the tool's job object - and any
 * allocation it reserved - outlives it by the life of the DVM.
 */
void prte_pmix_server_tool_departed(pmix_proc_t *tool)
{
    pmix_data_buffer_t *alert;
    prte_plm_cmd_flag_t cmd = PRTE_PLM_TOOL_DEPARTED_CMD;
    prte_job_t *jdata;
    pmix_status_t ret;
    int rc;

    if (PRTE_PROC_IS_MASTER) {
        if (prte_pmix_server_is_scheduler(tool)) {
            /* the scheduler has gone - forget it, so the DVM stops
             * deferring to it */
            PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, NULL, PMIX_RANK_INVALID);
            prte_pmix_server_globals.scheduler_connected = false;
            if (prte_pmix_server_globals.primary_server_set &&
                PMIX_CHECK_PROCID_STRICT(tool, &prte_pmix_server_globals.primary_server)) {
                prte_pmix_server_globals.primary_server = *PRTE_NAME_INVALID;
                prte_pmix_server_globals.primary_server_set = false;
            }
        }
        jdata = prte_get_job_data_object(tool->nspace);
        if (NULL != jdata && PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
            PRTE_ACTIVATE_PROC_STATE(tool, PRTE_PROC_STATE_TERMINATED);
        }
        return;
    }

    PMIX_DATA_BUFFER_CREATE(alert);
    ret = PMIx_Data_pack(NULL, alert, &cmd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(alert);
        return;
    }
    ret = PMIx_Data_pack(NULL, alert, tool, 1, PMIX_PROC);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(alert);
        return;
    }
    PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, alert, PRTE_RML_TAG_PLM);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(alert);
    }
}

static void _client_finalized(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    prte_proc_t *p;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* client or tool, end the monitors it has running on other nodes */
    prte_pmix_server_monitor_departed(&cd->proc);

    if (NULL != cd->server_object) {
        /* we were passed back the prte_proc_t - so this is a process we
         * launched, and the ODLS will see it go away. Nothing more to do:
         * its termination is driven by waitpid and IOF completion, and
         * declaring it terminated here would do so before either. */
        p = (prte_proc_t *) cd->server_object;
        PRTE_FLAG_SET(p, PRTE_PROC_FLAG_HAS_DEREG);
        goto release;
    }

    /* No server object means we did not register this peer as a client of
     * ours - it attached as a tool. A tool that finalized cleanly gets us
     * here and nowhere else: it is not a child, so no waitpid fires for it,
     * and the connection drop that follows raises no lost-connection event
     * either, because PMIx has already marked the peer finalized. Nothing
     * else would ever retire the tool's job object - and with it the
     * inheritance disposition that hangs off the owning namespace
     * terminating, which is what hands the nodes of an allocation the tool
     * reserved back to the general pool. */
    prte_pmix_server_tool_departed(&cd->proc);

release:
    /* release the caller */
    if (NULL != cd->cbfunc) {
        cd->cbfunc(PMIX_SUCCESS, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_client_finalized_fn(const pmix_proc_t *proc, void *server_object,
                                              pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    /* need to thread-shift this request as we are going
     * to access our global list of registered events */
    PRTE_SERVER_PMIX_THREADSHIFT(proc, server_object, PRTE_SUCCESS,
                          NULL, NULL, 0, _client_finalized,
                          cbfunc, cbdata);
    return PMIX_SUCCESS;
}

/* Abort one process. The master decides what becomes of the job, wherever the
 * process is. It is told by the process's own daemon, which reports on it -
 * and as nobody else's report on it is taken, any other daemon passes the
 * request on to the master instead. */
static pmix_status_t abort_proc(prte_proc_t *p, int status)
{
    pmix_data_buffer_t *req;
    prte_plm_cmd_flag_t cmd = PRTE_PLM_ABORT_PROC_CMD;
    int32_t code = status;
    pmix_status_t ret;
    int rc;

    if (PRTE_PROC_IS_MASTER || PRTE_FLAG_TEST(p, PRTE_PROC_FLAG_LOCAL)) {
        p->exit_code = status;
        PRTE_ACTIVATE_PROC_STATE(&p->name, PRTE_PROC_STATE_CALLED_ABORT);
        return PMIX_SUCCESS;
    }

    PMIX_DATA_BUFFER_CREATE(req);
    ret = PMIx_Data_pack(NULL, req, &cmd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS == ret) {
        ret = PMIx_Data_pack(NULL, req, &p->name, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == ret) {
        ret = PMIx_Data_pack(NULL, req, &code, 1, PMIX_INT32);
    }
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(req);
        return ret;
    }
    PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, req, PRTE_RML_TAG_PLM);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(req);
        return prte_pmix_convert_rc(rc);
    }
    return PMIX_SUCCESS;
}

/* the fields being passed include:
 *
 * cd->proc: the process that called "abort". Note that this isn't
 *           the process to be aborted!
 *
 * server_object: object PRRTE passed down to PMIx server when
 *            registering the process returned in cd->proc. Note
 *            that this will be non-NULL only if the requesting
 *            process is a local client - i.e., it will be NULL
 *            if abort was called by a tool.
 *
 * cd->procs: the processes that actually are to be aborted. This
 *            can include specific process IDs, wildcard ranks to
 *            indicate termination of an entire job, or any combination
 *            of the two. A NULL value indicates that the job of the
 *            requesting process (i.e., the process in cd->proc) is
 *            to be terminated.
 *
 * cd->nprocs: number of procs in the cd->procs array
 *
 * cd->status: the status we were given. This is to be returned upon
 *             termination of the procs.
 *
 * msg: string message to be output to user
 *
 * cbfunc/cbdata: callback for when abort is complete
 */
static void _client_abort(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    prte_job_t *jdata;
    pmix_proc_t pname;
    prte_proc_t *p, *target;
    /* the loop below is what normally sets this, and an empty procs array
     * skips it entirely - release: reads it either way and hands it to the
     * caller's completion */
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    if (NULL != cd->server_object) {
        p = (prte_proc_t *) cd->server_object;
    } else {
        p = prte_get_proc_object(&cd->proc);
    }

    // if they didn't specify procs to abort, then we abort
    // the entire job of the requestor
    if (NULL == cd->procs) {
        if (NULL == p) {
            PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
            rc = PMIX_ERR_NOT_FOUND;
        } else {
            rc = abort_proc(p, cd->status);
        }
        goto release;
    }

    /* Aborting another job's processes is acting on that job. The abort
     * up-call names no requester identity, so the requester is the owner
     * of the calling process's job - the user its clients are registered
     * as, which PMIx checks when they connect. A process may always abort
     * its own job. Checked for every target before any is touched */
    jdata = prte_get_job_data_object(cd->proc.nspace);
    for (n = 0; n < cd->nprocs; n++) {
        if (PMIX_CHECK_NSPACE_STRICT(cd->procs[n].nspace, cd->proc.nspace)) {
            continue;
        }
        if (NULL == jdata ||
            !prte_pmix_server_job_permitted(prte_pmix_server_job_owner(jdata),
                                            prte_get_job_data_object(cd->procs[n].nspace))) {
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s abort refused: %s may not abort %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&cd->proc),
                                PRTE_NAME_PRINT(&cd->procs[n]));
            rc = PMIX_ERR_NO_PERMISSIONS;
            goto release;
        }
    }

    // otherwise, we need to abort the specified procs
    for (n=0; n < cd->nprocs; n++) {
        if (PMIX_RANK_WILDCARD == cd->procs[n].rank) {
            // one proc speaks for the job
            jdata = prte_get_job_data_object(cd->procs[n].nspace);
            if (NULL == jdata) {
                PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
                rc = PMIX_ERR_NOT_FOUND;
                goto release;
            }
            jdata->exit_code = cd->status;
            if (NULL != p && PMIX_CHECK_NSPACE_STRICT(cd->procs[n].nspace, cd->proc.nspace)) {
                /* the caller's own job, so the caller does - the same as
                 * naming no procs at all */
                target = p;
            } else {
                PMIx_Load_procid(&pname, cd->procs[n].nspace, 0);
                target = prte_get_proc_object(&pname);
            }
        } else {
            target = prte_get_proc_object(&cd->procs[n]);
        }
        if (NULL == target) {
            PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
            rc = PMIX_ERR_NOT_FOUND;
            goto release;
        }
        rc = abort_proc(target, cd->status);
        if (PMIX_SUCCESS != rc) {
            goto release;
        }
    }

release:
    /* release the caller */
    if (NULL != cd->cbfunc) {
        cd->cbfunc(rc, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_abort_fn(const pmix_proc_t *proc, void *server_object, int status,
                                   const char msg[], pmix_proc_t procs[], size_t nprocs,
                                   pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    /* need to thread-shift this request as we are going
     * to access our global list of registered events */
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "Abort request %s received",
                        (NULL == msg) ? "NULL" : msg);

    PRTE_SERVER_PMIX_THREADSHIFT(proc, server_object, status,
                                 msg, procs, nprocs, _client_abort,
                                 cbfunc, cbdata);
    return PMIX_SUCCESS;
}

void pmix_server_tconn_return(int status, pmix_proc_t *sender,
                              pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                              void *cbdata)
{
    prte_pmix_server_req_t *req;
    int rc, room;
    int32_t ret, cnt;
    pmix_nspace_t jobid;
    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    /* Only the master decides whether a tool may attach (see _toolconn).
     * PMIx reads nothing from the tool until this answer is given, so an
     * answer from anyone else must not be taken - the master's still comes */
    if (!PMIX_CHECK_PROCID_STRICT(sender, PRTE_PROC_MY_HNP)) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s ignoring a tool-attach answer from %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender));
        return;
    }

    /* unpack the status - this is already a PMIx value */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ret, &cnt, PMIX_INT32);
    if (PMIX_SUCCESS != rc) {
        /* without the room there is no request to find, and so nobody we
         * can answer: the master sent something we cannot read */
        PMIX_ERROR_LOG(rc);
        return;
    }

    /* unpack our tracking room number */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &room, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    /* retrieve the request - only one that is waiting for a tool's answer:
     * the array is shared by every kind of request */
    req = (prte_pmix_server_req_t*)pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, room);
    if (NULL == req || NULL == req->toolcbfunc) {
        /* we are hosed - note that the jobid has not been unpacked yet,
         * so it must not be reported here */
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        pmix_output(0, "UNABLE TO RETRIEVE TOOL CONNECTION REQ [room=%d]", room);
        return;
    }
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, room, NULL);

    if (PMIX_SUCCESS == ret) {
        /* unpack the jobid */
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &jobid, &cnt, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != rc) {
            /* the master accepted a name we cannot read: refuse the tool
             * rather than leave it waiting */
            PMIX_ERROR_LOG(rc);
            ret = rc;
        } else {
            PMIX_LOAD_NSPACE(req->target.nspace, jobid);
            /* the tool is not a client of ours, but we track its job */
            rc = prte_pmix_server_register_tool(req);
            if (PRTE_SUCCESS != rc) {
                PRTE_ERROR_LOG(rc);
                // we can live without it
            }
        }
    }

    req->toolcbfunc(ret, &req->target, req->cbdata);

    /* cleanup */
    PMIX_RELEASE(req);
}

/* A tool on a rank of an application job is there as the tool a job script
 * started, so it is the process we started for that rank or a descendant of
 * it, and no client of the job has connected. Only the daemon hosting the
 * process can tell the one, and it is the first to know of the other, so
 * both are asked where the tool connected, before the master is. Whether it
 * may have the rank otherwise - one that is not on this node included - is
 * prte_pmix_server_tool_may_join()'s to say. PMIx gives no pid where the
 * kernel reports none for the connection. */
static bool tool_may_stand_in(const pmix_proc_t *tool, bool pid_given, pid_t pid)
{
    prte_job_t *jdata = prte_get_job_data_object(tool->nspace);
    prte_proc_t *proc;

    if (NULL == jdata || PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        return true;
    }
    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, tool->rank);
    if (NULL == proc || NULL == proc->node || NULL == proc->node->daemon ||
        PRTE_PROC_MY_NAME->rank != proc->node->daemon->name.rank) {
        return true;
    }
    if (PRTE_CONN_CLIENT == jdata->conn_type) {
        return false;
    }
    return !pid_given || prte_pid_descends_from(pid, proc->pid);
}

static void _toolconn(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *cd = (prte_pmix_server_req_t *) cbdata;
    int rc;
    uint32_t u32;
    size_t n;
    pmix_data_buffer_t *buf;
    prte_plm_cmd_flag_t command = PRTE_PLM_TOOL_ATTACHED_CMD;
    pmix_status_t xrc = PMIX_SUCCESS, trc;
    bool primary = false;
    bool nspace_given = false;
    bool rank_given = false;
    bool uid_given = false;
    bool pid_given = false;
    prte_job_t *holder;
    prte_proc_t *hproc;
    pid_t hpid;
    int i;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s PROCESSING TOOL CONNECTION",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    /* check for directives */
    if (NULL != cd->info) {
        for (n = 0; n < cd->ninfo; n++) {
            if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_SILENT_TERMINATION)) {
                cd->flag = PMIX_INFO_TRUE(&cd->info[n]);

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_VERSION_INFO)) {
                /* we ignore this for now */

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_USERID)) {
                trc = PMIx_Value_get_number(&cd->info[n].value, (void*)&cd->uid, PMIX_UINT32);
                if (PMIX_SUCCESS == xrc && PMIX_SUCCESS != trc) {
                    xrc = trc;
                } else if (PMIX_SUCCESS == trc) {
                    uid_given = true;
                }

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_GRPID)) {
                trc = PMIx_Value_get_number(&cd->info[n].value, (void*)&cd->gid, PMIX_UINT32);
                if (PMIX_SUCCESS == xrc && PMIX_SUCCESS != trc) {
                    xrc = trc;
                }

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_NSPACE)) {
                if (PMIX_STRING != cd->info[n].value.type || NULL == cd->info[n].value.data.string) {
                    if (PMIX_SUCCESS == xrc) {
                        xrc = PMIX_ERR_BAD_PARAM;
                    }
                    continue;
                }
                PMIX_LOAD_NSPACE(cd->target.nspace, cd->info[n].value.data.string);
                nspace_given = true;

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_RANK)) {
                trc = PMIx_Value_get_number(&cd->info[n].value, (void*)&cd->target.rank,
                                            PMIX_PROC_RANK);
                if (PMIX_SUCCESS != trc) {
                    if (PMIX_SUCCESS == xrc) {
                        xrc = trc;
                    }
                } else {
                    rank_given = true;
                }

                /* These two are strings the connecting tool composed, and a
                 * PMIX_STRING carrying no string survives the wire as a NULL
                 * (the packer writes a zero length, the unpacker hands back
                 * NULL), and PMIx does not check that a value has the type
                 * its key implies - so both are checked before the string
                 * is used.  A tool may also send the same key
                 * twice; keep the first rather than stranding it. */
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_HOSTNAME)) {
                if (PMIX_STRING == cd->info[n].value.type &&
                    NULL != cd->info[n].value.data.string && NULL == cd->operation) {
                    cd->operation = strdup(cd->info[n].value.data.string);
                }

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_CMD_LINE)) {
                if (PMIX_STRING == cd->info[n].value.type &&
                    NULL != cd->info[n].value.data.string && NULL == cd->cmdline) {
                    cd->cmdline = strdup(cd->info[n].value.data.string);
                }

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_LAUNCHER)) {
                cd->launcher = PMIX_INFO_TRUE(&cd->info[n]);

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_SERVER_SCHEDULER)) {
                cd->scheduler = PMIX_INFO_TRUE(&cd->info[n]);

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_PRIMARY_SERVER)) {
                primary = PMIX_INFO_TRUE(&cd->info[n]);

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_PROC_PID)) {
                trc = PMIx_Value_get_number(&cd->info[n].value, (void*)&cd->pid, PMIX_PID);
                if (PMIX_SUCCESS == xrc && PMIX_SUCCESS != trc) {
                    xrc = trc;
                } else if (PMIX_SUCCESS == trc) {
                    pid_given = true;
                }
            }
        }
    }

    /* The PMIx server names the user it established for every connection.
     * A tool it named no user for is one we cannot judge anything it asks
     * by, so it is not accepted. */
    if (PMIX_SUCCESS == xrc && !uid_given) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s refusing a tool connection that names no user",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        xrc = PMIX_ERR_NO_PERMISSIONS;
    }

    if (prte_pmix_server_globals.no_foreign_tools) {
        // the PMIx "uid" is the effective uid of the tool,
        // so compare it to our effective  uid
        if (cd->uid != prte_process_info.euid) {
            // this should be handled by the PMIx library,
            // but we back it up here just to be safe
            xrc = PMIX_ERR_NOT_SUPPORTED;
        }
    }

    if (PMIX_SUCCESS != xrc) {
        if (NULL != cd->toolcbfunc) {
            cd->toolcbfunc(xrc, &cd->target, cd->cbdata);
        }
        PMIX_RELEASE(cd);
        return;
    }

    /* the tool's user is a user we now know - see pmix_server_access.c */
    prte_pmix_server_access_user(cd->uid);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s %s CONNECTION FROM UID %d GID %d NSPACE %s PID %d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        cd->launcher ? "LAUNCHER" : (cd->scheduler ? "SCHEDULER" : "TOOL"),
                        cd->uid, cd->gid, cd->target.nspace, cd->pid);

    /* if this is the scheduler and we are not the DVM master, then
     * this is not allowed */
    if (cd->scheduler) {
        if (!PRTE_PROC_IS_MASTER) {
            if (NULL != cd->toolcbfunc) {
                cd->toolcbfunc(PMIX_ERR_NOT_SUPPORTED, NULL, cd->cbdata);
            }
            PMIX_RELEASE(cd);
            return;
        } else if (!uid_given || !prte_pmix_server_scheduler_permitted(cd->uid)) {
            /* the scheduler decides every session and receives every
             * allocation request, so it has to run as root, as the user
             * this DVM runs as, or as one prte_pmix_scheduler_uids names.
             * (cd->uid is the one PMIx authenticated for the connection.) */
            prte_show_help_proc(&cd->target, "help-prte-runtime.txt",
                                "scheduler-refused", true, cd->target.nspace,
                                uid_given ? (unsigned) cd->uid : 0, uid_given ? "" : " (not given)");
            if (NULL != cd->toolcbfunc) {
                cd->toolcbfunc(PMIX_ERR_NO_PERMISSIONS, NULL, cd->cbdata);
            }
            PMIX_RELEASE(cd);
            return;
        } else {
            // the scheduler always self-assigns its ID
            if (!nspace_given || !rank_given) {
                if (NULL != cd->toolcbfunc) {
                    cd->toolcbfunc(PMIX_ERR_NOT_SUPPORTED, NULL, cd->cbdata);
                }
                PMIX_RELEASE(cd);
                return;
            }
            /* and its namespace becomes its alone - a request in it is
             * taken for the scheduler's - so it may not be one a job or a
             * tool already holds */
            holder = prte_get_job_data_object(cd->target.nspace);
            if (NULL != holder) {
                /* say who holds it, as the DVM's own message: the
                 * scheduler is not connected, and a message about its
                 * namespace would go to the holder, not to it */
                hpid = 0;
                for (i = 0; 0 == hpid && i < holder->procs->size; i++) {
                    hproc = (prte_proc_t *) pmix_pointer_array_get_item(holder->procs, i);
                    if (NULL != hproc) {
                        hpid = hproc->pid;
                    }
                }
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt",
                               "scheduler-name-held", true, cd->target.nspace,
                               (unsigned) cd->uid,
                               PRTE_FLAG_TEST(holder, PRTE_JOB_FLAG_TOOL) ? "tool" : "job",
                               (unsigned) prte_pmix_server_job_owner(holder), (int) hpid);
                if (NULL != cd->toolcbfunc) {
                    cd->toolcbfunc(PMIX_ERR_EXISTS, NULL, cd->cbdata);
                }
                PMIX_RELEASE(cd);
                return;
            }
            /* mark that the scheduler has attached to us */
            prte_pmix_server_globals.scheduler_connected = true;
            PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler,
                             cd->target.nspace, cd->target.rank);
            rc = PMIX_SUCCESS;

            if (!primary) {
                /* we cannot immediately set the scheduler to be our
                 * PMIx server as the PMIx library hasn't finished
                 * recording it */
                goto complete;
            }
            // it has been recorded in the library, so record it here
            PMIX_XFER_PROCID(&prte_pmix_server_globals.primary_server,
                             &prte_pmix_server_globals.scheduler);
            prte_pmix_server_globals.primary_server_set = true;
            goto complete;
        }
    }

    /* if they gave us a namespace but not a rank, then assume rank=0 */
    if (!rank_given) {
        cd->target.rank = 0;
    }

    if (nspace_given && !tool_may_stand_in(&cd->target, pid_given, cd->pid)) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s refusing tool %s: pid %d is not of the process we started, "
                            "or its job is a job of clients",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PRTE_NAME_PRINT(&cd->target), (int) cd->pid);
        /* one that took the name from its environment is connected again
         * under a namespace of its own */
        rc = PMIX_ERR_EXISTS;
        goto complete;
    }

    /* if we are the HNP, we can handle this ourselves */
    if (PRTE_PROC_IS_MASTER) {
        if (!nspace_given) {
            /* the next "@N" of our base nspace that nothing holds - a
             * tool that named itself may have taken the next in line */
            rc = prte_plm_base_next_jobid(cd->target.nspace);
            if (PRTE_SUCCESS != rc) {
                rc = prte_pmix_convert_rc(rc);
                goto complete;
            }
        } else {
            /* a name of the DVM's own family only to join a job there */
            rc = prte_pmix_server_tool_may_name(cd->target.nspace,
                                                prte_get_job_data_object(cd->target.nspace));
            if (PRTE_SUCCESS != rc) {
                pmix_output_verbose(2, prte_pmix_server_globals.output,
                                    "%s refusing tool %s: the DVM has not handed that name out",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    PRTE_NAME_PRINT(&cd->target));
                rc = prte_pmix_convert_rc(rc);
                goto complete;
            }
        }
        // record this job - will add to our array of jobs
        rc = prte_pmix_server_register_tool(cd);
        rc = prte_pmix_convert_rc(rc);
        goto complete;
    }

    /* not the DVM master, so we have to alert the HNP that
     * a tool has connected to a daemon so the DVM doesn't
     * shut down until the tool has disconnected */
    /* Every pack below used to log its failure and carry on, which sends the
     * master a buffer it cannot read: the master then has no index to answer
     * under, so the tool waits for the life of the DVM.  A relay that cannot
     * build its request has to fail the request, not ship a truncated one. */
    PMIX_DATA_BUFFER_CREATE(buf);
    xrc = PMIx_Data_pack(NULL, buf, &command, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }
    // record the request and pass the location along
    prte_pmix_server_req_track(cd, PRTE_PMIX_SERVER_REQ_TOOL);
    xrc = PMIx_Data_pack(NULL, buf, &cd->local_index, 1, PMIX_INT);
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }
    // flag if we need a jobid assigned
    xrc = PMIx_Data_pack(NULL, buf, &nspace_given, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }
    // if we do, then pass along the rank so they have it
    if (!nspace_given) {
        xrc = PMIx_Data_pack(NULL, buf, &cd->target.rank, 1, PMIX_PROC_RANK);
    } else {
        // if not, then pass along the full procID
        xrc = PMIx_Data_pack(NULL, buf, &cd->target, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }
    // pass along the cmd line
    xrc = PMIx_Data_pack(NULL, buf, &cd->cmdline, 1, PMIX_STRING);
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }
    // and the pid
    xrc = PMIx_Data_pack(NULL, buf, &cd->pid, 1, PMIX_PID);
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }
    // and who is running it - the master records this on the tool's job so a
    // reservation the tool creates can be reached by another command the same
    // user runs. Only the master keeps a job object for a tool, so this is the
    // only chance to tell it.
    u32 = (uint32_t) cd->uid;
    xrc = PMIx_Data_pack(NULL, buf, &u32, 1, PMIX_UINT32);
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }
    u32 = (uint32_t) cd->gid;
    xrc = PMIx_Data_pack(NULL, buf, &u32, 1, PMIX_UINT32);
    if (PMIX_SUCCESS != xrc) {
        goto packfail;
    }

    /* send it to the HNP for processing - might be myself! */
    PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank,
                  buf, PRTE_RML_TAG_PLM);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        xrc = prte_pmix_convert_rc(rc);
        goto packfail;
    }
    return;

packfail:
    PMIX_ERROR_LOG(xrc);
    PMIX_DATA_BUFFER_RELEASE(buf);
    /* the slot is only ours from the add above; the constructor leaves it -1 */
    if (0 <= cd->local_index) {
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                    cd->local_index, NULL);
    }
    if (NULL != cd->toolcbfunc) {
        cd->toolcbfunc(xrc, NULL, cd->cbdata);
    }
    PMIX_RELEASE(cd);
    return;


complete:
    if (NULL != cd->toolcbfunc) {
        cd->toolcbfunc(rc, &cd->target, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

void pmix_tool_connected_fn(pmix_info_t *info, size_t ninfo,
                            pmix_tool_connection_cbfunc_t cbfunc,
                            void *cbdata)
{
    prte_pmix_server_req_t *cd;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s TOOL CONNECTION REQUEST RECVD",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    /* need to threadshift this request */
    cd = PMIX_NEW(prte_pmix_server_req_t);
    cd->toolcbfunc = cbfunc;
    cd->cbdata = cbdata;
    cd->target.rank = 0; // set default for tool
    cd->info = info;
    cd->ninfo = ninfo;

    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _toolconn, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
}

#if PRTE_PMIX_SERVER2_UPCALLS

pmix_status_t pmix_tool_connected2_fn(pmix_info_t *info, size_t ninfo,
                                      pmix_tool_connection_cbfunc_t cbfunc,
                                      void *cbdata)
{
    prte_pmix_server_req_t *cd;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s TOOL CONNECTION2 REQUEST RECVD",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    /* need to threadshift this request */
    cd = PMIX_NEW(prte_pmix_server_req_t);
    cd->toolcbfunc = cbfunc;
    cd->cbdata = cbdata;
    cd->target.rank = 0; // set default for tool
    cd->info = info;
    cd->ninfo = ninfo;

    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _toolconn, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);

    return PMIX_SUCCESS;
}
#endif

void pmix_server_logging_resp(int status, pmix_proc_t *sender,
                              pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                              void *cbdata)
{
    prte_pmix_server_req_t *req;
    int32_t cnt;
    int local_index;
    pmix_status_t rc, lstat;
    PRTE_HIDE_UNUSED_PARAMS(status, sender, tg, cbdata);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s LOGGING RESPONSE RECVD",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    // unpack our local index
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &local_index, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    // lookup our req - only a log request: the index came off the wire,
    // and the table holds every kind of request
    req = prte_pmix_server_req_find(local_index, PRTE_PMIX_SERVER_REQ_LOG);
    if (NULL == req) {
        // nothing we can do
        PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
        return;
    }
    // clear the local tracker
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, local_index, NULL);

    // unpack the returned status
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &lstat, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        lstat = rc;
    }

    // execute the callback
    if (NULL != req->opcbfunc) {
        req->opcbfunc(lstat, req->cbdata);
    }

    // cleanup
    PMIX_RELEASE(req);
}

static void lgcbfn(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    if (NULL != cd->cbfunc) {
        cd->cbfunc(cd->status, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

static void process_log(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t*)cbdata;
    pmix_data_buffer_t *buf;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);

    PMIX_DATA_BUFFER_CREATE(buf);

    // cache the operation
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOG);
    // pack the local index
    rc = PMIx_Data_pack(NULL, buf, &req->local_index, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto done;
    }

    /* pack the source of this log request */
    rc = PMIx_Data_pack(NULL, buf, (void*)&req->proxy, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto done;
    }
    /* pack number of info provided */
    rc = PMIx_Data_pack(NULL, buf, &req->ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto done;
    }
    // pack the info
    if (0 < req->ninfo) {
        rc = PMIx_Data_pack(NULL, buf, req->info, req->ninfo, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            goto done;
        }
    }
    /* pack number of directives given */
    rc = PMIx_Data_pack(NULL, buf, &req->ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto done;
    }
    if (0 < req->ndirs) {
        // pack directives
        rc = PMIx_Data_pack(NULL, buf, req->directives, req->ndirs, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            goto done;
        }
    }

    /* send the result to the HNP */
    PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, buf,
                  PRTE_RML_TAG_LOGGING);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        rc = prte_pmix_convert_rc(rc);
    }

done:
    if (PMIX_SUCCESS != rc) {
        // must complete the callback to release the PMIx server
        if (NULL != req->opcbfunc) {
            req->opcbfunc(rc, req->cbdata);
        }
        // cleanup the local tracker
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        // cleanup memory
        PMIX_RELEASE(req);
    }
}

void pmix_server_log_fn(const pmix_proc_t *client, const pmix_info_t data[], size_t ndata,
                        const pmix_info_t directives[], size_t ndirs, pmix_op_cbfunc_t cbfunc,
                        void *cbdata)
{
    prte_pmix_server_req_t *req;
    size_t n;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s logging info",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    if (0 == ndata) {
        goto done;
    }

    /* if we are the one that passed it down, then we don't pass it back */
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], "prte.log.noloop")) {
            if (PMIX_INFO_TRUE(&directives[n])) {
                goto done;
            }
        }
    }

    // need to threadshift this to process
    req = PMIX_NEW(prte_pmix_server_req_t);
    memcpy(&req->proxy, client, sizeof(pmix_proc_t));
    req->info = (pmix_info_t*)data;
    req->ninfo = ndata;
    req->directives = (pmix_info_t*)directives;
    req->ndirs = ndirs;
    req->opcbfunc = cbfunc;
    req->cbdata = cbdata;
    PRTE_PMIX_THREADSHIFT(req, prte_event_base, process_log);
    return;

done:
    /* we cannot directly execute the callback here
     * as it would threadlock - so shift to somewhere
     * safe */
    PRTE_SERVER_PMIX_THREADSHIFT(PRTE_NAME_WILDCARD, NULL, PMIX_OPERATION_SUCCEEDED,
                                 NULL, NULL, 0, lgcbfn, cbfunc, cbdata);
}

#if PRTE_PMIX_SERVER2_UPCALLS
pmix_status_t pmix_server_log2_fn(const pmix_proc_t *client, const pmix_info_t data[], size_t ndata,
                                  const pmix_info_t directives[], size_t ndirs, pmix_op_cbfunc_t cbfunc,
                                  void *cbdata)
{
    prte_pmix_server_req_t *req;
    size_t n;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s logging2 info",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    if (0 == ndata) {
        return PMIX_OPERATION_SUCCEEDED;
    }

    /* if we are the one that passed it down, then we don't pass it back */
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], "prte.log.noloop")) {
            if (PMIX_INFO_TRUE(&directives[n])) {
                return PMIX_OPERATION_SUCCEEDED;
            }
        }
    }

    // need to threadshift this to process
    req = PMIX_NEW(prte_pmix_server_req_t);
    memcpy(&req->proxy, client, sizeof(pmix_proc_t));
    req->info = (pmix_info_t*)data;
    req->ninfo = ndata;
    req->directives = (pmix_info_t*)directives;
    req->ndirs = ndirs;
    req->opcbfunc = cbfunc;
    req->cbdata = cbdata;
    PRTE_PMIX_THREADSHIFT(req, prte_event_base, process_log);
    return PMIX_SUCCESS;
}
#endif

/* Tell the HNP that somebody attached to US wants this job's output.
 *
 * A tool's IOF subscription is held by the PMIx server of the daemon it
 * attached to, and only that server can deliver to it - so for output
 * produced anywhere else to reach that tool, the HNP has to relay a copy
 * here. It cannot know to do that unless we say so: this up-call is the
 * only notice anyone gets, and it arrives HERE, at the daemon the tool
 * attached to, which is precisely the daemon that needs recording. The
 * requesting tool's own identity is not needed and is not supplied.
 *
 * The counterpart is the PRTE_IOF_PULL arm of prte_iof_hnp_recv().
 */
static void record_interest(const pmix_proc_t *proc)
{
    prte_job_t *jdata;
    pmix_data_buffer_t *buf;
    prte_iof_tag_t stream = PRTE_IOF_PULL;
    pmix_proc_t job;
    int rc;

    /* name the job, not the rank: what gets relayed is a job's output */
    PMIX_LOAD_PROCID(&job, proc->nspace, PMIX_RANK_WILDCARD);

    if (PRTE_PROC_IS_MASTER) {
        /* we are the HNP - record it directly */
        jdata = prte_get_job_data_object(job.nspace);
        if (NULL != jdata) {
            pmix_bitmap_set_bit(&jdata->iof_daemons, (int) PRTE_PROC_MY_NAME->rank);
        }
        return;
    }

    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &stream, 1, PMIX_UINT16);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    rc = PMIx_Data_pack(NULL, buf, &job, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    /* PRTE_RML_TAG_IOF_HNP is the UPSTREAM tag - the one prte_iof_hnp_recv
     * is registered on, and the one a prted forwards its own output to the
     * HNP with. PRTE_RML_TAG_IOF_PROXY is the other direction: the HNP
     * relaying down to a daemon. Sending this upstream on the downstream
     * tag delivers it to the HNP and then drops it, with the reliable send
     * still reporting success. */
    PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_IOF_HNP);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }
}

/* May the process that asked for this pull receive the output of these
 * sources? The PMIx server gives us the requester's uid in the directives,
 * and the requester must be allowed every source job - its owner, a user
 * or group its access list names, root, or the user this DVM runs as. */
static bool iof_pull_permitted(const pmix_info_t *dirs, size_t ndirs,
                               const pmix_proc_t *procs, size_t nprocs)
{
    size_t n;

    for (n = 0; n < nprocs; n++) {
        if (!prte_pmix_server_request_permitted(NULL, dirs, ndirs,
                                                prte_get_job_data_object(procs[n].nspace))) {
            return false;
        }
    }
    return true;
}

static void _iof_pull(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    prte_iof_sink_t *sink;
    size_t i;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* a request to start forwarding needs the requester to be allowed the
     * output - a request to stop is always honored */
    if (!cd->flag && !iof_pull_permitted(cd->directives, cd->ndirs, cd->procs, cd->nprocs)) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s IOF pull refused: requester may not receive this output",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        if (NULL != cd->cbfunc) {
            cd->cbfunc(PMIX_ERR_NO_PERMISSIONS, cd->cbdata);
        }
        PMIX_RELEASE(cd);
        return;
    }

    /* Set up I/O forwarding sinks and handlers for stdout and stderr for each proc
     * requesting I/O forwarding */
    for (i = 0; i < cd->nprocs; i++) {
        /* whoever asked is attached to us, so record us as interested in
         * this job before setting the sinks up - a stop request is the
         * one case that must not, since it is asking for the opposite */
        if (!cd->flag) {
            record_interest(&cd->procs[i]);
        }
        if (cd->channels & PMIX_FWD_STDOUT_CHANNEL) {
            if (cd->flag) {
                /* ask the IOF to stop forwarding this channel */
            } else {
                PRTE_IOF_SINK_DEFINE(&sink, &cd->procs[i], fileno(stdout), PRTE_IOF_STDOUT,
                                     prte_iof_base_write_handler);
                PRTE_IOF_SINK_ACTIVATE(sink->wev);
            }
        }
        if (cd->channels & PMIX_FWD_STDERR_CHANNEL) {
            if (cd->flag) {
                /* ask the IOF to stop forwarding this channel */
            } else {
                PRTE_IOF_SINK_DEFINE(&sink, &cd->procs[i], fileno(stderr), PRTE_IOF_STDERR,
                                     prte_iof_base_write_handler);
                PRTE_IOF_SINK_ACTIVATE(sink->wev);
            }
        }
    }
    if (NULL != cd->cbfunc) {
        cd->cbfunc(PMIX_SUCCESS, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_iof_pull_fn(const pmix_proc_t procs[], size_t nprocs,
                                      const pmix_info_t directives[], size_t ndirs,
                                      pmix_iof_channel_t channels, pmix_op_cbfunc_t cbfunc,
                                      void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    size_t i;
    bool stop = false;

    /* no really good way to do this - we have to search the directives to
     * see if we are being asked to stop the specified channels before
     * we can process them */
    for (i = 0; i < ndirs; i++) {
        if (PMIX_CHECK_KEY(&directives[i], PMIX_IOF_STOP)) {
            stop = PMIX_INFO_TRUE(&directives[i]);
            break;
        }
    }

    /* this upcall arrives on the PMIx progress thread, and setting up
     * IOF sinks manipulates framework state and arms events on our
     * event base - shift it. The procs array remains valid until we
     * invoke the callback, which happens at the end of the shifted
     * handler */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->procs = (pmix_proc_t *) procs;
    cd->nprocs = nprocs;
    /* borrowed like the procs - PMIx keeps them valid until the callback */
    cd->directives = (pmix_info_t *) directives;
    cd->ndirs = ndirs;
    cd->channels = channels;
    cd->flag = stop;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _iof_pull, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}

static void pmix_server_stdin_push(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    pmix_byte_object_t *bo = (pmix_byte_object_t *) cd->server_object;
    uint8_t *bytes;
    size_t nbytes, n;
    prte_job_t *jdata;
    bool backed_up = false;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* a client that pushed no data at all leaves us no byte object - PMIx
     * frees it rather than handing us an empty one - and that is precisely
     * how a tool signals end-of-input, so treat it as the zero-length push
     * it is rather than dereferencing it */
    if (NULL == bo) {
        bytes = NULL;
        nbytes = 0;
    } else {
        bytes = (uint8_t *) bo->bytes;
        nbytes = bo->size;
    }

    /* the vtable slot is optional, so a module that left it unset would
     * otherwise be called through a NULL pointer - which is what used to
     * happen on every daemon but the master, faulting the daemon the
     * requesting tool was attached to */
    if (NULL == prte_iof.push_stdin) {
        cd->cbfunc(PMIX_ERR_NOT_SUPPORTED, cd->cbdata);
        PMIX_RELEASE(cd);
        return;
    }

    /* the requester must be allowed every job it is feeding - checked
     * before any of the data goes anywhere */
    for (n = 0; n < cd->nprocs; n++) {
        if (!prte_pmix_server_request_permitted(&cd->proc, cd->directives, cd->ndirs,
                                                prte_get_job_data_object(cd->procs[n].nspace))) {
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s stdin refused: requester may not access %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                PRTE_NAME_PRINT(&cd->procs[n]));
            cd->cbfunc(PMIX_ERR_NO_PERMISSIONS, cd->cbdata);
            PMIX_RELEASE(cd);
            return;
        }
    }

    for (n = 0; n < cd->nprocs; n++) {
        PMIX_OUTPUT_VERBOSE((1, prte_pmix_server_globals.output,
                             "%s pmix_server_stdin_push to dest %s: size %zu",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_NAME_PRINT(&cd->procs[n]),
                             nbytes));
        /* whoever feeds a job is who has to be paused when it falls behind.
         * End-of-input needs no pausing */
        if (0 < nbytes) {
            jdata = prte_get_job_data_object(cd->procs[n].nspace);
            if (NULL != jdata) {
                prte_iof_base_stdin_producer(jdata, &cd->proc);
            }
        }
        if (PRTE_ERR_OUT_OF_RESOURCE == prte_iof.push_stdin(&cd->procs[n], bytes, nbytes)) {
            /* a sink here has passed PRTE_IOF_MAX_INPUT_BUFFERS. The data
             * was still queued - the module refuses nothing - so this is
             * "taken, now slow down", not a failure. One backed-up target
             * is enough to hold the whole push: we have no way to tell the
             * producer to keep feeding the other targets and not this one,
             * and the alternative is to keep taking data for a sink that is
             * already unbounded. Keep pushing to the remaining targets
             * first, so no target is starved by the order of this loop */
            backed_up = true;
        }
    }

    if (NULL == bytes || 0 == nbytes) {
        cd->cbfunc(PMIX_ERR_IOF_COMPLETE, cd->cbdata);
    } else if (backed_up) {
        /* PMIx reads this as "I have the data, suspend the stream" and
         * stops the producer at its source. It is not reported to the
         * tool as an error, and nothing has been dropped. What releases it
         * is prte_iof_base_stdin_resume(), when the job catches up */
        cd->cbfunc(PMIX_ERR_IOF_XOFF, cd->cbdata);
    } else {
        cd->cbfunc(PMIX_SUCCESS, cd->cbdata);
    }

    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_stdin_fn(const pmix_proc_t *source, const pmix_proc_t targets[],
                                   size_t ntargets, const pmix_info_t directives[], size_t ndirs,
                                   const pmix_byte_object_t *bo, pmix_op_cbfunc_t cbfunc,
                                   void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;

    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    if (NULL != source) {
        PMIX_LOAD_PROCID(&cd->proc, source->nspace, source->rank);
    }
    cd->procs = (pmix_proc_t *) targets;
    cd->nprocs = ntargets;
    cd->server_object = (void *) bo;
    /* borrowed, like the rest - PMIx keeps them until we call back. They
     * name the requester, whom the push checks */
    cd->directives = (pmix_info_t *) directives;
    cd->ndirs = ndirs;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, pmix_server_stdin_push, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);

    // Do not send PMIX_OPERATION_SUCCEEDED since the op hasn't completed yet.
    // We will send it back when we are done by calling the cbfunc.
    return PMIX_SUCCESS;
}
