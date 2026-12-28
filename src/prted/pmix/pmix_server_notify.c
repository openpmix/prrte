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
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#include "prte_config.h"

#include <string.h>

#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_output.h"

#include "src/grpcomm/grpcomm.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/state/state.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_locks.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"

#include "src/prted/pmix/pmix_server_internal.h"

static void _register_events(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* deliberately empty: every notification a daemon originates is xcast to
     * the whole DVM and handed to each daemon's own PMIx server, which
     * filters it against its clients' registrations there - so there is
     * nothing for the host to record. See docs/todo.rst, "event registration
     * is accepted and discarded", for what acting on these would buy */

    if (NULL != cd->cbfunc) {
        cd->cbfunc(PMIX_SUCCESS, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

/* hook for the local PMIX server to pass event registrations
 * up to us - we will assume the responsibility for providing
 * notifications for registered events */
pmix_status_t pmix_server_register_events_fn(pmix_status_t *codes, size_t ncodes,
                                             const pmix_info_t info[], size_t ninfo,
                                             pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;

    /* need to thread-shift this request as we are going
     * to access our global list of registered events */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->codes = codes;
    cd->ncodes = ncodes;
    cd->info = (pmix_info_t *) info;
    cd->ninfo = ninfo;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _register_events, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}

static void _deregister_events(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* deliberately empty - see _register_events above */
    if (NULL != cd->cbfunc) {
        cd->cbfunc(PMIX_SUCCESS, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}
/* hook for the local PMIX server to pass event deregistrations
 * up to us */
pmix_status_t pmix_server_deregister_events_fn(pmix_status_t *codes, size_t ncodes,
                                               pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;

    /* need to thread-shift this request as we are going
     * to access our global list of registered events */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->codes = codes;
    cd->ncodes = ncodes;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _deregister_events, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}

static void _notify_release(int status, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(status);

    PMIX_ACQUIRE_OBJECT(cd);

    if (NULL != cd->info) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
    }
    PMIX_RELEASE(cd);
}

/* someone has sent us an event that we need to distribute
 * to our local clients */
/* A member has voluntarily left a group (PMIx_Group_leave generates a
 * PMIX_GROUP_LEFT event). Update our stored membership for that group so that
 * PMIX_QUERY_GROUP_MEMBERSHIP and any future group operation reflect the
 * departure. The event is broadcast to every daemon, so every daemon runs this
 * against its own copy of prte_pmix_server_globals.groups - keeping the
 * registry consistent across the DVM. This must run on the PRRTE event base
 * (the same context that creates/queries the registry); it is called from the
 * broadcast receiver below. It is not static only so that test_group_left in
 * test/unit/prted can pin the input validation. */
void prte_pmix_server_group_member_left(pmix_status_t code, const pmix_proc_t *source,
                                        pmix_info_t *info, size_t ninfo)
{
    char *grpid = NULL;
    pmix_proc_t *affected = NULL;
    size_t n, m, k;
    prte_pmix_server_pset_t *ps, *grp = NULL;

    if (PMIX_GROUP_LEFT != code) {
        return;
    }
    /* this array is the generating process's own: PMIx hands what a client
     * passed to PMIx_Notify_event straight to the host without inspecting
     * what any entry holds, and we then broadcast it to the whole DVM. So a
     * value's type must be checked before the matching member of its union
     * is read - a PMIX_GROUP_ID carrying, say, a PMIX_SIZE would otherwise
     * hand strcmp() whatever eight bytes the caller chose, on every daemon
     * at once. A PMIX_STRING that carries no string is the same trap in its
     * quieter form: the packer writes a zero length and the unpacker hands
     * back NULL */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID)) {
            if (PMIX_STRING == info[n].value.type) {
                grpid = info[n].value.data.string;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC)) {
            if (PMIX_PROC == info[n].value.type) {
                affected = info[n].value.data.proc;
            }
        }
    }
    /* a process leaves a group only for itself, so the departing proc is
     * the event's source whether or not it is named - the same rule the
     * PMIx server applies before it hands us the event */
    if (NULL == affected) {
        affected = (pmix_proc_t *) source;
    } else if (NULL == source || !PMIX_CHECK_NSPACE_STRICT(affected->nspace, source->nspace) ||
               affected->rank != source->rank) {
        return;
    }
    if (NULL == grpid || NULL == affected) {
        return;
    }
    /* PMIX_CHECK_PROCID counts an empty nspace and a wildcard rank as
     * matching anything, so a departure that does not name a concrete
     * identity would drop whichever member happens to sit first in the
     * array. Procs leave a group one at a time; insist on being told which */
    if (PMIX_NSPACE_INVALID(affected->nspace) || !PMIX_RANK_IS_VALID(affected->rank)) {
        return;
    }
    PMIX_LIST_FOREACH(ps, &prte_pmix_server_globals.groups, prte_pmix_server_pset_t) {
        if (NULL != ps->name && 0 == strcmp(ps->name, grpid)) {
            grp = ps;
            break;
        }
    }
    if (NULL == grp) {
        return;
    }
    /* remove the departed proc from the membership array, preserving order */
    for (m = 0; m < grp->num_members; m++) {
        if (PMIX_CHECK_PROCID(&grp->members[m], affected)) {
            for (k = m + 1; k < grp->num_members; k++) {
                PMIX_XFER_PROCID(&grp->members[k - 1], &grp->members[k]);
            }
            --grp->num_members;
            break;
        }
    }
}

void pmix_server_notify(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                        prte_rml_tag_t tg, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    int cnt;
    pmix_proc_t source;
    pmix_data_range_t range = PMIX_RANGE_SESSION;
    pmix_status_t code, ret;
    size_t ninfo, realninfo;
    pmix_rank_t vpid;
    bool from_me;
    PRTE_HIDE_UNUSED_PARAMS(status, sender, tg, cbdata);

    /* unpack the daemon who broadcast the event */
    cnt = 1;
    ret = PMIx_Data_unpack(NULL, buffer, &vpid, &cnt, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s PRTE Notification received from %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PMIX_RANK_PRINT(vpid));

    /* Note whether this is the copy echoed back to the originating daemon. We
     * still process it far enough to keep our group registry consistent (see
     * group_member_left below) - every daemon, including the originator,
     * receives the broadcast and must update its own copy - but the originator
     * must NOT re-notify its local clients, as its PMIx server already
     * delivered the event to them directly. */
    from_me = (vpid == PRTE_PROC_MY_NAME->rank);

    /* unpack the status code */
    cnt = 1;
    if (PMIX_SUCCESS != (ret = PMIx_Data_unpack(NULL, buffer, &code, &cnt, PMIX_STATUS))) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    /* unpack the source */
    cnt = 1;
    if (PMIX_SUCCESS != (ret = PMIx_Data_unpack(NULL, buffer, &source, &cnt, PMIX_PROC))) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    /* unpack the range */
    cnt = 1;
    if (PMIX_SUCCESS != (ret = PMIx_Data_unpack(NULL, buffer, &range, &cnt, PMIX_DATA_RANGE))) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    // transfer the source
    memcpy(&cd->proc, &source, sizeof(pmix_proc_t));

    /* unpack the #infos that were provided */
    cnt = 1;
    if (PMIX_SUCCESS != (ret = PMIx_Data_unpack(NULL, buffer, &cd->ninfo, &cnt, PMIX_SIZE))) {
        PMIX_ERROR_LOG(ret);
        PMIX_RELEASE(cd);
        return;
    }
    if (!prte_pmix_count_fits_type(buffer, cd->ninfo, PMIX_INFO)) {
        ret = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(ret);
        PMIX_RELEASE(cd);
        return;
    }
    /* reserve a spot for an additional flag */
    realninfo = cd->ninfo;
    ninfo = cd->ninfo + 1;
    /* create the space */
    PMIX_INFO_CREATE(cd->info, ninfo);

    if (0 < cd->ninfo) {
        /* unpack into it */
        cnt = cd->ninfo;
        if (PMIX_SUCCESS != (ret = PMIx_Data_unpack(NULL, buffer, cd->info, &cnt, PMIX_INFO))) {
            PMIX_ERROR_LOG(ret);
            PMIX_INFO_FREE(cd->info, cd->ninfo);
            PMIX_RELEASE(cd);
            return;
        }
    }
    cd->ninfo = ninfo;

    /* keep our group membership registry consistent with any voluntary
     * departure - every daemon does this, including the originator */
    prte_pmix_server_group_member_left(code, &cd->proc, cd->info, realninfo);

    /* if I am the one who broadcast it, my local clients have already been
     * notified - just release and return now that the registry is updated */
    if (from_me) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
        PMIX_RELEASE(cd);
        return;
    }

    /* protect against infinite loops by marking that this notification was
     * passed down to the server by me */
    PMIX_INFO_LOAD(&cd->info[ninfo - 1], "prte.notify.donotloop", NULL, PMIX_BOOL);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s NOTIFYING PMIX SERVER OF STATUS %s SOURCE %s RANGE %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PMIx_Error_string(code), source.nspace,
                        PMIx_Data_range_string(range));

    ret = PMIx_Notify_event(code, &cd->proc, range, cd->info, cd->ninfo, _notify_release, cd);
    if (PMIX_SUCCESS != ret) {
        if (PMIX_OPERATION_SUCCEEDED != ret) {
            PMIX_ERROR_LOG(ret);
        }
        if (NULL != cd->info) {
            PMIX_INFO_FREE(cd->info, cd->ninfo);
        }
        PMIX_RELEASE(cd);
    }
}

/* May the user who raised a debugger release reach every job it can?
 * PMIx has checked the jobs registered with our own server; a release
 * that goes beyond it is ours to judge, because we are the ones who carry
 * it to every daemon. The jobs it reaches: those a custom range names (a
 * wildcard namespace meaning every one), the raiser's own for a namespace
 * range, the raiser alone for a proc-local one, and every job for any
 * wider range. */
static bool one_job_permitted(uid_t uid, const char *nspace)
{
    prte_job_t *jdata;

    jdata = prte_get_job_data_object(nspace);
    if (NULL == jdata) {
        /* no such job here - nothing to release */
        return true;
    }
    return prte_pmix_server_job_permitted(uid, jdata);
}

static bool every_job_permitted(uid_t uid)
{
    prte_job_t *jdata;
    int i;

    for (i = 0; i < prte_job_data->size; i++) {
        jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, i);
        if (NULL == jdata) {
            continue;
        }
        /* the daemons and the tools hold nothing for a debugger */
        if (PMIX_CHECK_NSPACE(jdata->nspace, PRTE_PROC_MY_NAME->nspace) ||
            PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
            continue;
        }
        if (!prte_pmix_server_job_permitted(uid, jdata)) {
            return false;
        }
    }
    return true;
}

static bool release_permitted(prte_pmix_server_op_caddy_t *cd)
{
    pmix_proc_t *procs = NULL;
    size_t n, nprocs = 0;
    uid_t uid;

    if (!prte_pmix_server_requester_uid(cd->info, cd->ninfo, &uid)) {
        /* one we raised ourselves */
        return true;
    }
    if (prte_pmix_server_privileged(uid)) {
        return true;
    }
    switch (cd->range) {
        case PMIX_RANGE_PROC_LOCAL:
            return true;
        case PMIX_RANGE_NAMESPACE:
            return one_job_permitted(uid, cd->proc.nspace);
        case PMIX_RANGE_CUSTOM:
            for (n = 0; n < cd->ninfo; n++) {
                if (!PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_CUSTOM_RANGE)) {
                    continue;
                }
                if (PMIX_PROC == cd->info[n].value.type) {
                    procs = cd->info[n].value.data.proc;
                    nprocs = 1;
                } else if (PMIX_DATA_ARRAY == cd->info[n].value.type &&
                           NULL != cd->info[n].value.data.darray &&
                           PMIX_PROC == cd->info[n].value.data.darray->type) {
                    procs = (pmix_proc_t *) cd->info[n].value.data.darray->array;
                    nprocs = cd->info[n].value.data.darray->size;
                } else {
                    /* a range we cannot read is not one we can check */
                    return false;
                }
                break;
            }
            if (NULL == procs) {
                /* a custom range naming nobody reaches nobody */
                return true;
            }
            for (n = 0; n < nprocs; n++) {
                if (PMIX_NSPACE_INVALID(procs[n].nspace)) {
                    /* a wildcard namespace is every job */
                    return every_job_permitted(uid);
                }
                if (!one_job_permitted(uid, procs[n].nspace)) {
                    return false;
                }
            }
            return true;
        default:
            return every_job_permitted(uid);
    }
}

/* add a target to a custom range being built */
static int add_target(pmix_proc_t **procs, size_t *n, size_t *room, const char *nspace,
                      pmix_rank_t rank)
{
    pmix_proc_t *p;

    if (*n == *room) {
        p = (pmix_proc_t *) realloc(*procs, (*room + 8) * sizeof(pmix_proc_t));
        if (NULL == p) {
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        *procs = p;
        *room += 8;
    }
    PMIX_LOAD_PROCID(&(*procs)[*n], nspace, rank);
    ++(*n);
    return PRTE_SUCCESS;
}

/* every job uid is permitted on, each as a whole - the daemons excepted */
static int add_permitted_jobs(uid_t uid, pmix_proc_t **procs, size_t *n, size_t *room)
{
    prte_job_t *jdata;
    int i, rc;

    for (i = 0; i < prte_job_data->size; i++) {
        jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, i);
        if (NULL == jdata || PMIX_CHECK_NSPACE(jdata->nspace, PRTE_PROC_MY_NAME->nspace) ||
            !prte_pmix_server_job_permitted(uid, jdata)) {
            continue;
        }
        rc = add_target(procs, n, room, jdata->nspace, PMIX_RANK_WILDCARD);
        if (PRTE_SUCCESS != rc) {
            return rc;
        }
    }
    return PRTE_SUCCESS;
}

/* Which of the jobs a client's event reaches may it be carried on to?
 * PMIx has delivered it to the clients of our own server; carrying it to
 * every other daemon is ours to judge, and it is judged as the user the PMIx
 * server named for the raiser. Root, our own user, an event we raised
 * ourselves, and one whose every job the raiser is permitted on keep the
 * range they gave. Anybody else's is carried on to the jobs it is
 * permitted on and no others: a custom range loses the processes of the
 * rest (a wildcard namespace standing for every job it is permitted on),
 * and a wider range becomes a custom range naming those jobs. A range of
 * this node goes no further, since only this node's processes were ever
 * meant. On return *relay says whether it goes on at all, and *info and
 * *ninfo, when set, are the directives to carry in place of the raiser's,
 * with *range the range they name; the caller frees them. */
static int narrow_event(prte_pmix_server_op_caddy_t *cd, bool *relay,
                        pmix_data_range_t *range, pmix_info_t **info, size_t *ninfo)
{
    pmix_proc_t *given = NULL, *keep = NULL;
    size_t n, k, ngiven = 0, nkeep = 0, room = 0;
    pmix_data_array_t *darray;
    prte_job_t *jdata;
    uid_t uid;
    int rc = PRTE_SUCCESS;

    *relay = true;
    *range = cd->range;
    *info = NULL;
    *ninfo = 0;
    if (!prte_pmix_server_requester_uid(cd->info, cd->ninfo, &uid) ||
        prte_pmix_server_privileged(uid)) {
        return PRTE_SUCCESS;
    }
    switch (cd->range) {
        case PMIX_RANGE_PROC_LOCAL:
        case PMIX_RANGE_RM:
            /* the raiser itself, or the host - no other job */
            return PRTE_SUCCESS;
        case PMIX_RANGE_NAMESPACE:
            jdata = prte_get_job_data_object(cd->proc.nspace);
            *relay = (NULL == jdata || prte_pmix_server_job_permitted(uid, jdata));
            return PRTE_SUCCESS;
        case PMIX_RANGE_LOCAL:
            *relay = every_job_permitted(uid);
            return PRTE_SUCCESS;
        case PMIX_RANGE_CUSTOM:
            for (n = 0; n < cd->ninfo; n++) {
                if (!PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_CUSTOM_RANGE)) {
                    continue;
                }
                if (PMIX_PROC == cd->info[n].value.type &&
                    NULL != cd->info[n].value.data.proc) {
                    given = cd->info[n].value.data.proc;
                    ngiven = 1;
                } else if (PMIX_DATA_ARRAY == cd->info[n].value.type &&
                           NULL != cd->info[n].value.data.darray &&
                           PMIX_PROC == cd->info[n].value.data.darray->type) {
                    given = (pmix_proc_t *) cd->info[n].value.data.darray->array;
                    ngiven = cd->info[n].value.data.darray->size;
                } else {
                    /* a range we cannot read is not one we can narrow */
                    *relay = false;
                    return PRTE_SUCCESS;
                }
                break;
            }
            for (n = 0; PRTE_SUCCESS == rc && n < ngiven; n++) {
                if (PMIX_NSPACE_INVALID(given[n].nspace)) {
                    rc = add_permitted_jobs(uid, &keep, &nkeep, &room);
                } else if (one_job_permitted(uid, given[n].nspace)) {
                    rc = add_target(&keep, &nkeep, &room, given[n].nspace, given[n].rank);
                }
            }
            break;
        default:
            if (every_job_permitted(uid)) {
                return PRTE_SUCCESS;
            }
            rc = add_permitted_jobs(uid, &keep, &nkeep, &room);
            break;
    }
    if (PRTE_SUCCESS != rc || 0 == nkeep) {
        free(keep);
        *relay = false;
        return rc;
    }

    /* the raiser's directives, with the narrowed range in place of any it
     * named */
    for (n = 0, k = 0; n < cd->ninfo; n++) {
        if (!PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_CUSTOM_RANGE)) {
            ++k;
        }
    }
    PMIX_INFO_CREATE(*info, k + 1);
    darray = PMIx_Data_array_create(nkeep, PMIX_PROC);
    if (NULL == *info || NULL == darray) {
        if (NULL != *info) {
            PMIX_INFO_FREE(*info, k + 1);
            *info = NULL;
        }
        free(keep);
        *relay = false;
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    memcpy(darray->array, keep, nkeep * sizeof(pmix_proc_t));
    free(keep);
    for (n = 0, k = 0; n < cd->ninfo; n++) {
        if (!PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_CUSTOM_RANGE)) {
            PMIX_INFO_XFER(&(*info)[k], &cd->info[n]);
            ++k;
        }
    }
    PMIX_INFO_LOAD(&(*info)[k], PMIX_EVENT_CUSTOM_RANGE, darray, PMIX_DATA_ARRAY);
    PMIx_Data_array_free(darray);
    *ninfo = k + 1;
    *range = PMIX_RANGE_CUSTOM;
    return PRTE_SUCCESS;
}

/* An event on its way to other daemons, as pmix_server_notify() reads it */
static pmix_status_t pack_event(pmix_data_buffer_t *bkt, pmix_status_t code,
                                const pmix_proc_t *source, pmix_data_range_t range,
                                pmix_info_t *info, size_t ninfo)
{
    pmix_status_t rc;

    /* say that it came from us: a broadcast comes back to its sender */
    rc = PMIx_Data_pack(NULL, bkt, &PRTE_PROC_MY_NAME->rank, 1, PMIX_PROC_RANK);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, bkt, &code, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, bkt, (void *) source, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, bkt, &range, 1, PMIX_DATA_RANGE);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, bkt, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < ninfo) {
        rc = PMIx_Data_pack(NULL, bkt, info, ninfo, PMIX_INFO);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    return rc;
}

/* see pmix_server_internal.h */
void prte_pmix_server_notify_requester(prte_job_t *jdata, pmix_status_t code,
                                       pmix_info_t *info, size_t ninfo)
{
    pmix_data_buffer_t *bkt;
    int rc;

    /* STRICT: an originator that is unset, or is not a daemon, names no
     * daemon to send to */
    if (!PMIX_CHECK_NSPACE_STRICT(jdata->originator.nspace, PRTE_PROC_MY_NAME->nspace) ||
        jdata->originator.rank == PRTE_PROC_MY_NAME->rank) {
        /* Blocking: the write to the requester is queued when this returns,
         * so it goes ahead of anything the caller sends it next. The marker
         * the caller put in info is what lets us wait here - see the golden
         * rule in the top-level AGENTS.md */
        PMIx_Notify_event(code, PRTE_PROC_MY_NAME, PMIX_RANGE_CUSTOM, info, ninfo, NULL, NULL);
        return;
    }

    /* The requester is a client of another daemon's PMIx server, and only
     * that server can reach it. An answer to its spawn sent after this takes
     * the same route to the same daemon, and so arrives after it */
    PMIX_DATA_BUFFER_CREATE(bkt);
    if (PMIX_SUCCESS != pack_event(bkt, code, PRTE_PROC_MY_NAME, PMIX_RANGE_CUSTOM, info, ninfo)) {
        PMIX_DATA_BUFFER_RELEASE(bkt);
        return;
    }
    PRTE_RML_RELIABLE_SEND(rc, jdata->originator.rank, bkt, PRTE_RML_TAG_NOTIFICATION);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(bkt);
    }
}

/* see pmix_server_internal.h */
void prte_pmix_server_notify_any_node(pmix_status_t code, pmix_info_t *info, size_t ninfo)
{
    pmix_data_buffer_t bkt;
    pmix_status_t rc;
    int ret;

    /* our own clients first, and whatever becomes of the broadcast. Blocking,
     * as in prte_pmix_server_notify_requester() */
    rc = PMIx_Notify_event(code, PRTE_PROC_MY_NAME, PMIX_RANGE_CUSTOM, info, ninfo, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        PMIX_ERROR_LOG(rc);
    }

    /* pack_event() names us as the sender, so the copy that comes back to us
     * is not delivered again */
    PMIX_DATA_BUFFER_CONSTRUCT(&bkt);
    if (PMIX_SUCCESS == pack_event(&bkt, code, PRTE_PROC_MY_NAME, PMIX_RANGE_CUSTOM, info,
                                   ninfo)) {
        ret = prte_grpcomm_xcast(PRTE_RML_TAG_NOTIFICATION, &bkt);
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
        }
    }
    PMIX_DATA_BUFFER_DESTRUCT(&bkt);
}

static void _notify_event(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    pmix_data_buffer_t pbkt;
    pmix_status_t ret = PMIX_SUCCESS;
    pmix_data_range_t range;
    pmix_info_t *rinfo = NULL;
    size_t nrinfo = 0;
    bool relay;
    int rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* if this is notification of procs being ready for debug, then
     * we treat this as a state change */
    if (PMIX_READY_FOR_DEBUG == cd->status) {
        PRTE_ACTIVATE_PROC_STATE(&cd->proc, PRTE_PROC_STATE_READY_FOR_DEBUG);
        goto done;
    }

    /* a release lets processes held for a debugger go on - and it goes to
     * every daemon, so it is judged here, where it entered */
    if (PMIX_DEBUGGER_RELEASE == cd->status && !release_permitted(cd)) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s debugger release from %s refused: its user may not "
                            "access every job it reaches",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&cd->proc));
        ret = PMIX_ERR_NO_PERMISSIONS;
        goto done;
    }

    /* a local process has generated an event - we need to xcast it
     * to all the daemons so it can be passed down to their local
     * procs, as far as its raiser may reach */
    rc = narrow_event(cd, &relay, &range, &rinfo, &nrinfo);
    if (PRTE_SUCCESS != rc) {
        ret = prte_pmix_convert_rc(rc);
        goto done;
    }
    if (!relay) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s event %s from %s goes to no other daemon: its user may "
                            "not access the jobs it names",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PMIx_Error_string(cd->status), PRTE_NAME_PRINT(&cd->proc));
        goto done;
    }
    if (NULL == rinfo) {
        rinfo = cd->info;
        nrinfo = cd->ninfo;
    }
    PMIX_DATA_BUFFER_CONSTRUCT(&pbkt);

    ret = pack_event(&pbkt, cd->status, &cd->proc, range, rinfo, nrinfo);
    if (PMIX_SUCCESS != ret) {
        PMIX_DATA_BUFFER_DESTRUCT(&pbkt);
        goto done;
    }

    if (PRTE_SUCCESS != (rc = prte_grpcomm_xcast(PRTE_RML_TAG_NOTIFICATION, &pbkt))) {
        PRTE_ERROR_LOG(rc);
        /* rc is a PRRTE code and cd->cbfunc hands what we put here straight
         * to a client - convert rather than flattening every failure to
         * PMIX_ERROR, which tells the caller nothing it can act on */
        ret = prte_pmix_convert_rc(rc);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&pbkt);

done:
    if (NULL != rinfo && rinfo != cd->info) {
        PMIX_INFO_FREE(rinfo, nrinfo);
    }
    if (NULL != cd->cbfunc) {
        cd->cbfunc(ret, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_notify_event(pmix_status_t code, const pmix_proc_t *source,
                                       pmix_data_range_t range, pmix_info_t info[], size_t ninfo,
                                       pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    size_t n;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s local process %s generated event code %s range %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(source),
                        PMIx_Error_string(code), PMIx_Data_range_string(range));

    /* we can get events prior to completing prte_init as we have
     * to init PMIx early so that PRRTE components can use it */
    PMIX_ACQUIRE_THREAD(&prte_init_lock);
    if (!prte_initialized) {
        PMIX_RELEASE_THREAD(&prte_init_lock);
        return PMIX_OPERATION_SUCCEEDED;
    }
    PMIX_RELEASE_THREAD(&prte_init_lock);

    /* check to see if this is one we sent down */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], "prte.notify.donotloop")) {
            /* yep - do not process */
            return PMIX_OPERATION_SUCCEEDED;
        }
    }

    /* this upcall arrives on the PMIx progress thread - activating
     * a state change or driving the xcast must happen on our own
     * progress thread, so shift it. The info array remains valid
     * until we invoke the callback, which happens at the end of
     * the shifted handler */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->status = code;
    memcpy(&cd->proc, source, sizeof(pmix_proc_t));
    cd->range = range;
    cd->info = info;
    cd->ninfo = ninfo;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _notify_event, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}
