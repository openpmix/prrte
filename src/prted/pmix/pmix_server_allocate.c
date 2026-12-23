/*
 * Copyright (c) 2022-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"

#include "src/pmix/pmix-internal.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/rml/rml.h"
#include "src/util/dash_host/dash_host.h"
#include "src/mca/ras/base/base.h"
#include "src/util/name_fns.h"

void pmix_server_alloc_request_resp(int status, pmix_proc_t *sender,
                                    pmix_data_buffer_t *buffer,
                                    prte_rml_tag_t tg,
                                    void *cbdata)
{

    int req_index;
    int32_t cnt;
    pmix_status_t ret, rc;
    prte_pmix_server_req_t *req;

    PRTE_HIDE_UNUSED_PARAMS(status, sender, tg, cbdata);

    /* unpack the status - this is already a PMIx value */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ret, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        /* an unpack status is ALREADY a PMIx status, and this is the one we
         * report to the client.  Running it through prte_pmix_convert_rc -
         * the PRRTE-to-PMIx direction - matches no PRRTE constant and lands
         * on the default, so every failure here reached the requestor as a
         * bare PMIX_ERROR instead of saying what went wrong */
        ret = rc;
    }

    /* we let the above errors fall thru in the vain hope that the req number can
     * be successfully unpacked, thus allowing us to respond to the requestor */

    /* unpack our tracking room number */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &req_index, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        /* we are hosed */
        return;
    }

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s sched response received for local req %d: %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req_index,
                        PMIx_Error_string(ret));

    /* only a request we relayed to the scheduler: the table holds every
     * kind of request */
    req = prte_pmix_server_req_find(req_index, PRTE_PMIX_SERVER_REQ_SCHED);
    if (NULL == req) {
        /* The index arrived on the wire, so it is unchecked - but it is also
         * OUR index, echoed back, so a miss means the request was retired
         * early and whoever is waiting on it will wait forever. There is
         * nothing to complete, so say so rather than returning in silence. */
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s sched response names local req %d, which is gone",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req_index);
        return;
    }

    /* Report the error */
    if (ret != PMIX_SUCCESS) {
        goto ANSWER;
    }

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &req->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
        req->ninfo = 0;
        goto ANSWER;
    }
    if (!prte_pmix_count_fits_type(buffer, req->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        ret = rc;
        req->ninfo = 0;
        goto ANSWER;
    }

    if (0 < req->ninfo) {
        PMIX_INFO_CREATE(req->info, req->ninfo);
        /* the request now owns this array - without this its destructor
         * leaves the whole unpacked result behind */
        req->copy = true;

        cnt = req->ninfo;
        rc = PMIx_Data_unpack(NULL, buffer, req->info, &cnt, PMIX_INFO);

        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            ret = rc;
            /* free the array rather than just forgetting its size: the
             * destructor frees req->ninfo entries, so zeroing the count
             * while leaving the pointer in place loses the whole thing */
            PMIX_INFO_FREE(req->info, req->ninfo);
            req->ninfo = 0;
            req->copy = false;
            goto ANSWER;
        }
    }

ANSWER:
    if (NULL != req->infocbfunc) {
        /* Pass the response back to the requestor.  The callback's cbdata is
         * the one the ORIGINAL caller gave us (req->cbdata) - PMIx uses it to
         * find the request it is completing.  Handing it the tracker instead
         * meant every allocation and every session-control request issued
         * from a non-master daemon was answered into the void: the client sat
         * in its PMIx call until it timed out, or the library faulted on the
         * unrecognized pointer. */
        req->infocbfunc(ret, req->info, req->ninfo, req->cbdata,
                        prte_pmix_server_req_release, req);
    } else {
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                    req->local_index, NULL);
        PMIX_RELEASE(req);
    }
}

void prte_pmix_set_scheduler_directives(pmix_info_t *directives, size_t ndirs)
{
    if (NULL != prte_pmix_server_globals.scheduler_directives) {
        PMIX_INFO_FREE(prte_pmix_server_globals.scheduler_directives,
                       prte_pmix_server_globals.nscheddirs);
    }
    prte_pmix_server_globals.scheduler_directives = directives;
    prte_pmix_server_globals.nscheddirs = (NULL == directives) ? 0 : ndirs;
}

pmix_status_t prte_pmix_set_scheduler(void)
{
    pmix_status_t rc;
    pmix_info_t *info;
    size_t n, m, ninfo;
    pmix_proc_t found;
    char *uids = NULL;

    if (!prte_pmix_server_globals.scheduler_connected) {
        /* Look for a scheduler to attach to - ONCE.
         *
         * PMIx_tool_attach_to_server is a BLOCKING call, and this runs on the
         * PRRTE progress thread, which is the only thread driving the DVM. It
         * hunts for a rendezvous and tries to connect to what it finds, so
         * repeating it per request puts a filesystem scan and a connect
         * attempt in front of every allocation and every session-control
         * request. Against a DVM with no scheduler - the ordinary case, where
         * it can only ever fail - that is pure cost on the one thread that
         * must not be spent.
         *
         * Nothing is lost by looking only once. A scheduler that appears
         * later announces itself by attaching to US, and the tool-connect
         * upcall (pmix_server_gen.c) sets scheduler_connected from there. */
        if (prte_pmix_server_globals.scheduler_lookup_done) {
            return PMIX_ERR_UNREACH;
        }
        /* Whatever the allocator told us about where the scheduler is, plus
         * the two directives that are ours in every case.  Built before the
         * search is latched as done: an array we could not allocate is not a
         * search that happened. */
        ninfo = prte_pmix_server_globals.nscheddirs + 2;
#if PRTE_PMIX_HAVE_SERVER_UID_LIST
        /* and the users the scheduler may run as, as for one attaching to
         * us (_toolconn) - in place of any the allocator gave */
        uids = prte_pmix_server_scheduler_uid_list();
        if (NULL == uids) {
            return PMIX_ERR_NOMEM;
        }
        ++ninfo;
#endif
        PMIX_INFO_CREATE(info, ninfo);
        if (NULL == info) {
            free(uids);
            return PMIX_ERR_NOMEM;
        }
        m = 0;
        for (n = 0; n < prte_pmix_server_globals.nscheddirs; n++) {
#if PRTE_PMIX_HAVE_SERVER_UID_LIST
            if (PMIx_Check_key(prte_pmix_server_globals.scheduler_directives[n].key,
                               PMIX_SERVER_UID)) {
                continue;
            }
#endif
            PMIX_INFO_XFER(&info[m], &prte_pmix_server_globals.scheduler_directives[n]);
            ++m;
        }
        /* make it optional so we don't hang if there is no scheduler */
        PMIX_INFO_LOAD(&info[m++], PMIX_CONNECT_TO_SCHEDULER, NULL, PMIX_BOOL);
        PMIX_INFO_LOAD(&info[m++], PMIX_TOOL_CONNECT_OPTIONAL, NULL, PMIX_BOOL);
#if PRTE_PMIX_HAVE_SERVER_UID_LIST
        PMIX_INFO_LOAD(&info[m++], PMIX_SERVER_UID, uids, PMIX_STRING);
        free(uids);
        uids = NULL;
#endif
        ninfo = m;
        prte_pmix_server_globals.scheduler_lookup_done = true;
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s looking for a scheduler to attach to with %"
                            PRIsize_t " directives",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), ninfo);
        PMIX_LOAD_PROCID(&found, NULL, PMIX_RANK_INVALID);
        rc = PMIx_tool_attach_to_server(NULL, &found, info, ninfo);
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s scheduler attach returned %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PMIx_Error_string(rc));
        PMIX_INFO_FREE(info, ninfo);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        /* The scheduler's namespace becomes its alone - a request in it is
         * taken for the scheduler's - so, as when it attaches to us
         * (_toolconn), it may not be one a job or a tool already holds.
         * Nothing is recorded, and the scheduler may still attach to us
         * once the namespace is free. */
        if (PMIX_NSPACE_INVALID(found.nspace) ||
            NULL != prte_get_job_data_object(found.nspace)) {
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s not using scheduler %s: its namespace is held",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&found));
            (void) PMIx_tool_disconnect(&found);
            return PMIX_ERR_EXISTS;
        }
        PMIX_XFER_PROCID(&prte_pmix_server_globals.scheduler, &found);
        prte_pmix_server_globals.scheduler_connected = true;
    }

    /* direct our client-side calls at the scheduler.  This is not a
     * once-only step: an external data server is a second connection we may
     * hold, and whichever of the two was used last is the one PMIx would
     * otherwise send this request to. */
    return prte_pmix_set_primary_server(&prte_pmix_server_globals.scheduler);
}

pmix_status_t prte_pmix_set_primary_server(const pmix_proc_t *target)
{
    pmix_status_t rc;
#if PRTE_PMIX_HAVE_SERVER_UID_LIST
    pmix_info_t info;
    char *uids;
#endif

    /* STRICT: PMIX_CHECK_PROCID answers "true" for an empty nspace, so it
     * would call an undesignated primary server the same process as whoever
     * is being designated now.  The flag still says whether we have ever
     * designated one - it is set on paths that do not come through here */
    if (prte_pmix_server_globals.primary_server_set &&
        PMIX_CHECK_PROCID_STRICT(&prte_pmix_server_globals.primary_server, target)) {
        return PMIX_SUCCESS;
    }

#if PRTE_PMIX_HAVE_SERVER_UID_LIST
    if (prte_pmix_server_is_scheduler(target)) {
        /* One that attached to us is a tool of ours as far as PMIx knows,
         * and PMIx takes a tool as a server only from a user it would
         * connect to. Name the users our scheduler may run as, as when we
         * are the one attaching (prte_pmix_set_scheduler) */
        uids = prte_pmix_server_scheduler_uid_list();
        if (NULL == uids) {
            return PMIX_ERR_NOMEM;
        }
        PMIX_INFO_LOAD(&info, PMIX_SERVER_UID, uids, PMIX_STRING);
        free(uids);
        rc = PMIx_tool_set_server(target, &info, 1);
        PMIX_INFO_DESTRUCT(&info);
    } else
#endif
    {
        rc = PMIx_tool_set_server(target, NULL, 0);
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_XFER_PROCID(&prte_pmix_server_globals.primary_server, target);
    prte_pmix_server_globals.primary_server_set = true;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s primary server is now %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_NAME_PRINT(target));
    return PMIX_SUCCESS;
}

pmix_status_t prte_server_send_request(uint8_t cmd, prte_pmix_server_req_t *req)
{
    pmix_data_buffer_t *buf;
    pmix_status_t rc;
    int ret;   // the RML answers in PRRTE codes, the packers in PMIx ones

    PMIX_DATA_BUFFER_CREATE(buf);

    /* construct a request message for the command */
    rc = PMIx_Data_pack(NULL, buf, &cmd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }

    /* pack the local reference ID */
    rc = PMIx_Data_pack(NULL, buf, &req->local_index, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }

    /* pack the requestor */
    rc = PMIx_Data_pack(NULL, buf, &req->tproc, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }

    if (PRTE_PMIX_ALLOC_REQ == cmd) {
        /* pack the allocation directive */
        rc = PMIx_Data_pack(NULL, buf, &req->allocdir, 1, PMIX_ALLOC_DIRECTIVE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            return rc;
        }
    } else if (PRTE_PMIX_SESSION_CTRL == cmd) {
        /* pack the sessionID */
        rc = PMIx_Data_pack(NULL, buf, &req->sessionID, 1, PMIX_UINT32);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            return rc;
        }
    } else if (PRTE_PMIX_RESBLK == cmd) {
        /* the directive, the block's name, and its units */
        rc = PMIx_Data_pack(NULL, buf, &req->rbdir, 1, PMIX_RESBLOCK_DIRECTIVE);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Data_pack(NULL, buf, &req->block, 1, PMIX_STRING);
        }
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Data_pack(NULL, buf, &req->nunits, 1, PMIX_SIZE);
        }
        if (PMIX_SUCCESS == rc && 0 < req->nunits) {
            rc = PMIx_Data_pack(NULL, buf, req->units, req->nunits, PMIX_RESOURCE_UNIT);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            return rc;
        }
    } else if (PRTE_PMIX_PSET == cmd) {
        /* the targets of the request - a deletion has none */
        rc = PMIx_Data_pack(NULL, buf, &req->nprocs, 1, PMIX_SIZE);
        if (PMIX_SUCCESS == rc && 0 < req->nprocs) {
            rc = PMIx_Data_pack(NULL, buf, req->procs, req->nprocs, PMIX_PROC);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            return rc;
        }
    }
    /* PRTE_PMIX_GROUP_CTXID has no field of its own - it asks for a number
     * and nothing about that number depends on the requestor. Keep this in
     * step with the matching unpack in pmix_server_sched(). */

    /* pack the number of info */
    rc = PMIx_Data_pack(NULL, buf, &req->ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }
    if (0 < req->ninfo) {
        /* pack the info */
        rc = PMIx_Data_pack(NULL, buf, req->info, req->ninfo, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            return rc;
        }
    }

    /* send this request to the DVM controller.  The send answers in PRRTE
     * codes while everything else here - and this function's own return
     * type - is a PMIx status, and each caller hands what we return straight
     * to a client's completion callback, so convert it before it leaves */
    PRTE_RML_RELIABLE_SEND(ret, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_SCHED);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return prte_pmix_convert_rc(ret);
    }
    return PMIX_SUCCESS;
}

static void _alloc_request(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);

    /* add this request to our local request tracker array */
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_SCHED);

    if (!PRTE_PROC_IS_MASTER) {
        /* if we are not the DVM master, then we have to send
         * this request to the master for processing */
        rc = prte_server_send_request(PRTE_PMIX_ALLOC_REQ, req);
        if (PRTE_SUCCESS != rc) {
            goto callback;
        }
        return;
    }

    /* pass this to the RAS framework for handling - we are
     * already on the progress thread */
    prte_ras_base_modify(0, 0, req);
    return;

callback:
    /* only executed on error - let the requestor know */
    if (NULL != req->infocbfunc) {
        req->infocbfunc(rc, NULL, 0, req->cbdata, prte_pmix_server_req_release, req);
        return;
    }
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
    PMIX_RELEASE(req);
}

/* this is the upcall from the PMIx server for the allocation
 * request support. Since we are going to touch global structures
 * (e.g., the local request tracker array), we have to threadshift
 * this request into our own internal progress thread. Note that the
 * allocation request could have come to this host from the
 * scheduler, or a tool, or even an application process. */
pmix_status_t pmix_server_alloc_fn(const pmix_proc_t *client,
                                   pmix_alloc_directive_t directive,
                                   const pmix_info_t data[], size_t ndata,
                                   pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_req_t *req;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s allocate upcalled on behalf of proc %s:%u with %" PRIsize_t " infos",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), client->nspace, client->rank, ndata);

    /* create a request tracker for this operation */
    req = PMIX_NEW(prte_pmix_server_req_t);
    pmix_asprintf(&req->operation, "ALLOCATE: %s", PMIx_Alloc_directive_string(directive));
    PMIX_PROC_LOAD(&req->tproc, client->nspace, client->rank);
    req->allocdir = directive;
    req->info = (pmix_info_t *) data;
    req->ninfo = ndata;
    req->infocbfunc = cbfunc;
    req->cbdata = cbdata;
    req->answer_when_queued = true;

    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, _alloc_request, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Resource blocks                                                     */
/* ------------------------------------------------------------------ */

/* A process defines, extends, shrinks or deletes a resource block with
 * PMIx_Resource_block(), and its daemon's PMIx server hands the call to us.
 * A block is the scheduler's to keep: it is what decides, when an allocation
 * names a block, which resources make one up. So a daemon relays the call to
 * the master, and the master passes it to the scheduler, saying who made it
 * and which of our sessions that process belongs to - a block's name is
 * unique only within the session of whoever defined it. A DVM with no
 * scheduler has nothing to keep a block, and refuses the call. */

typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    prte_pmix_server_req_t *req;
    pmix_info_t *sent;      // what the scheduler was sent - ours to free
    size_t nsent;
    pmix_status_t status;
} prte_resblk_caddy_t;

static void rbcon(prte_resblk_caddy_t *p)
{
    p->req = NULL;
    p->sent = NULL;
    p->nsent = 0;
    p->status = PMIX_SUCCESS;
}
static void rbdes(prte_resblk_caddy_t *p)
{
    if (NULL != p->sent) {
        PMIX_INFO_FREE(p->sent, p->nsent);
    }
    if (NULL != p->req) {
        PMIX_RELEASE(p->req);
    }
}
static PMIX_CLASS_INSTANCE(prte_resblk_caddy_t, pmix_object_t, rbcon, rbdes);

/* Answer a resource-block request. One a process attached to us made is
 * answered through PMIx's callback. One a daemon relayed to the master is
 * answered through send_alloc_resp, which replies to that daemon and takes
 * the request's reference with it. */
static void resblk_complete(prte_pmix_server_req_t *req, pmix_status_t status)
{
    if (NULL != req->opcbfunc) {
        req->opcbfunc(status, req->cbdata);
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        PMIX_RELEASE(req);
        return;
    }
    req->infocbfunc(status, NULL, 0, req->cbdata, NULL, NULL);
}

static void resblk_done(int sd, short args, void *cbdata)
{
    prte_resblk_caddy_t *cd = (prte_resblk_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s scheduler answered %s: %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), cd->req->operation,
                        PMIx_Error_string(cd->status));
    resblk_complete(cd->req, cd->status);
    PMIX_RELEASE(cd);
}

static void resblk_cb(pmix_status_t status, void *cbdata)
{
    prte_resblk_caddy_t *cd = (prte_resblk_caddy_t *) cbdata;

    /* GOLDEN RULE: on the PMIx progress thread - capture and post */
    cd->status = status;
    PRTE_PMIX_THREADSHIFT(cd, prte_event_base, resblk_done);
}

prte_session_t *prte_pmix_server_requestor_session(const pmix_proc_t *proc)
{
    prte_job_t *jdata;

    jdata = prte_get_job_data_object(proc->nspace);
    if (NULL == jdata || NULL == jdata->session || prte_default_session == jdata->session) {
        return NULL;
    }
    return jdata->session;
}

void prte_pmix_server_resource_block_forward(prte_pmix_server_req_t *req)
{
    prte_resblk_caddy_t *cd;
    prte_session_t *session;
    pmix_info_t *xfer;
    size_t n, k, m;
    pmix_status_t rc;

    /* Only the scheduler keeps blocks. Without one there is nothing to pass
     * this to - and handing it to PMIx anyway would bring it straight back
     * to this upcall */
    rc = prte_pmix_set_scheduler();
    if (PMIX_SUCCESS != rc) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s no scheduler for %s: %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req->operation,
                            PMIx_Error_string(rc));
        resblk_complete(req, (PMIX_ERR_UNREACH == rc) ? PMIX_ERR_NOT_SUPPORTED : rc);
        return;
    }

    /* the requester's directives, saying whom we pass them on for - plus the
     * requestor itself, and the session it belongs to */
    PMIX_INFO_CREATE(xfer, req->ninfo + 3);
    if (NULL == xfer) {
        resblk_complete(req, PMIX_ERR_NOMEM);
        return;
    }
    n = prte_pmix_server_relay_copy(xfer, req->info, req->ninfo);
    /* the session the definition belongs to is ours to say, from the
     * requestor's job - not one the requester named for itself */
    for (k = 0, m = 0; k < n; k++) {
        if (PMIX_CHECK_KEY(&xfer[k], PMIX_SESSION_ID) || PMIX_CHECK_KEY(&xfer[k], PMIX_ALLOC_ID)) {
            PMIX_INFO_DESTRUCT(&xfer[k]);
            PMIX_INFO_CONSTRUCT(&xfer[k]);
            continue;
        }
        if (m != k) {
            PMIX_INFO_XFER(&xfer[m], &xfer[k]);
            PMIX_INFO_DESTRUCT(&xfer[k]);
            PMIX_INFO_CONSTRUCT(&xfer[k]);
        }
        ++m;
    }
    n = m;
    PMIX_INFO_LOAD(&xfer[n], PMIX_REQUESTOR, &req->tproc, PMIX_PROC);
    ++n;
    session = prte_pmix_server_requestor_session(&req->tproc);
    if (NULL != session) {
        PMIX_INFO_LOAD(&xfer[n], PMIX_SESSION_ID, &session->session_id, PMIX_UINT32);
        ++n;
        if (NULL != session->alloc_refid) {
            PMIX_INFO_LOAD(&xfer[n], PMIX_ALLOC_ID, session->alloc_refid, PMIX_STRING);
            ++n;
        }
    }

    cd = PMIX_NEW(prte_resblk_caddy_t);
    if (NULL == cd) {
        PMIX_INFO_FREE(xfer, n);
        resblk_complete(req, PMIX_ERR_NOMEM);
        return;
    }
    PMIX_RETAIN(req);
    cd->req = req;
    cd->sent = xfer;
    cd->nsent = n;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s passing %s from %s to the scheduler",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req->operation,
                        PRTE_NAME_PRINT(&req->tproc));
    rc = PMIx_Resource_block_nb(req->rbdir, req->block, req->units, req->nunits,
                                cd->sent, cd->nsent, resblk_cb, cd);
    if (PMIX_SUCCESS != rc) {
        /* answered without a callback - nothing else will consume the caddy */
        PMIX_RELEASE(cd);
        resblk_complete(req, rc);
    }
}

/* A daemon's relayed request has been answered by the master. The answer
 * arrives through the relay's reply handler, which hands us the request as
 * the release data; the requester is told through PMIx's own callback. */
static void resblk_relay_answered(pmix_status_t status, pmix_info_t info[], size_t ninfo,
                                  void *cbdata, pmix_release_cbfunc_t release_fn,
                                  void *release_cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) release_cbdata;
    PRTE_HIDE_UNUSED_PARAMS(info, ninfo);

    req->opcbfunc(status, cbdata);
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

static void _resblk_request(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);

    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_SCHED);

    if (!PRTE_PROC_IS_MASTER) {
        /* the scheduler is the master's to reach */
        req->infocbfunc = resblk_relay_answered;
        rc = prte_server_send_request(PRTE_PMIX_RESBLK, req);
        if (PMIX_SUCCESS != rc) {
            resblk_complete(req, rc);
        }
        return;
    }
    prte_pmix_server_resource_block_forward(req);
}

/* The upcall from the PMIx server for PMIx_Resource_block(). The arrays are
 * PMIx's until we answer, so the block and its units are copied - a relayed
 * request outlives this call by a message round trip - and the directives,
 * which are only read before the answer, are not. */
pmix_status_t pmix_server_resource_block_fn(const pmix_proc_t *requestor,
                                            pmix_resource_block_directive_t directive,
                                            const char *block,
                                            const pmix_resource_unit_t *units, size_t nunits,
                                            const pmix_info_t *info, size_t ninfo,
                                            pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_req_t *req;

    if (NULL == block || (0 < nunits && NULL == units)) {
        return PMIX_ERR_BAD_PARAM;
    }

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s resource block %s upcalled on behalf of proc %s:%u",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), block,
                        requestor->nspace, requestor->rank);

    req = PMIX_NEW(prte_pmix_server_req_t);
    if (NULL == req) {
        return PMIX_ERR_NOMEM;
    }
    pmix_asprintf(&req->operation, "RESOURCE BLOCK: %s %s",
                  PMIx_Resource_block_directive_string(directive), block);
    PMIX_PROC_LOAD(&req->tproc, requestor->nspace, requestor->rank);
    req->rbdir = directive;
    req->block = strdup(block);
    if (NULL == req->block) {
        PMIX_RELEASE(req);
        return PMIX_ERR_NOMEM;
    }
    if (0 < nunits) {
        req->units = PMIx_Resource_unit_create(nunits);
        if (NULL == req->units) {
            PMIX_RELEASE(req);
            return PMIX_ERR_NOMEM;
        }
        memcpy(req->units, units, nunits * sizeof(pmix_resource_unit_t));
        req->nunits = nunits;
    }
    req->info = (pmix_info_t *) info;
    req->ninfo = ninfo;
    req->opcbfunc = cbfunc;
    req->cbdata = cbdata;

    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, _resblk_request, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}
