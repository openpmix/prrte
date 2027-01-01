/* -*- C -*-
 *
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
 * Copyright (c) 2011      Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 */

/*
 * includes
 */
#include "prte_config.h"

#include <string.h>
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "src/mca/mca.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_environ.h"

#include "constants.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/mca/ras/base/base.h"
#include "src/rml/rml.h"
#include "src/mca/schizo/base/base.h"
#include "src/mca/state/state.h"
#include "src/pmix/pmix-internal.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_quit.h"
#include "src/util/error.h"
#include "src/util/error_strings.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "types.h"

#include "src/mca/plm/base/base.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/plm/plm.h"
#include "src/mca/plm/plm_types.h"

#include "src/prted/pmix/pmix_server_internal.h"

static bool recv_issued = false;

/* The writers for the PRTE_PLM_UPDATE_PROC_STATE body.  They sit here, in
 * the same file as prte_plm_base_recv() which is their only reader, because
 * the wire has no format version: the pair has to change together, and one
 * writer next to the reader is what makes that a mechanical rather than an
 * archaeological exercise.  See base.h for the format. */
int prte_plm_base_pack_state_for_proc(pmix_data_buffer_t *alert, prte_proc_t *child)
{
    int rc;

    /* pack the child's vpid */
    rc = PMIx_Data_pack(NULL, alert, &child->name.rank, 1, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* pack the pid */
    rc = PMIx_Data_pack(NULL, alert, &child->pid, 1, PMIX_PID);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* pack its state */
    rc = PMIx_Data_pack(NULL, alert, &child->state, 1, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* pack its exit code */
    rc = PMIx_Data_pack(NULL, alert, &child->exit_code, 1, PMIX_INT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* pack what it connected as */
    rc = PMIx_Data_pack(NULL, alert, &child->conn_type, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    return PRTE_SUCCESS;
}

int prte_plm_base_pack_state_update(pmix_data_buffer_t *alert, prte_job_t *jobdat,
                                    bool skip_reported)
{
    int rc, i;
    prte_proc_t *child;
    bool failed;
    pmix_rank_t null = PMIX_RANK_INVALID;

    /* pack the jobid */
    rc = PMIx_Data_pack(NULL, alert, &jobdat->nspace, 1, PMIX_PROC_NSPACE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    if (NULL != prte_local_children) {
        for (i = 0; i < prte_local_children->size; i++) {
            child = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
            if (NULL == child) {
                continue;
            }
            /* if this child is part of the job... */
            if (!PMIX_CHECK_NSPACE(child->name.nspace, jobdat->nspace)) {
                continue;
            }
            /* A failure is final: the HNP counts the proc as gone on
             * hearing of it, whichever failure it was.  But we can come here
             * for one more than once - the odls and errmgr/prted each activate
             * the job's failure to launch, and a proc whose exec failed also
             * exits, which is a second failure state for the same proc.  A
             * second report can reach the HNP just as it releases the job the
             * first one completed, to be taken for the death of a proc whose
             * job was lost. */
            failed = (PRTE_PROC_STATE_ERROR < child->state);
            /* ...and, if the caller is reporting a normal termination or
             * the proc failed, has not already been reported */
            if ((skip_reported || failed) &&
                PRTE_FLAG_TEST(child, PRTE_PROC_FLAG_TERM_REPORTED)) {
                continue;
            }
            rc = prte_plm_base_pack_state_for_proc(alert, child);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }
            if (skip_reported || failed) {
                PRTE_FLAG_SET(child, PRTE_PROC_FLAG_TERM_REPORTED);
            }
        }
    }
    /* flag that this job is complete so the receiver can know */
    rc = PMIx_Data_pack(NULL, alert, &null, 1, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    return PRTE_SUCCESS;
}

/* Note what a daemon's report says of a proc's launch. The launch report is
 * not the only one to say it: a proc that ends at once can be reported as over
 * before its daemon's launch report arrives, and one that has a pid and did
 * not fail to start was started. A report without a pid says nothing. */
static void note_launch(prte_proc_t *proc, prte_proc_state_t state, pid_t pid)
{
    if (PRTE_PROC_STATE_FAILED_TO_START == state ||
        PRTE_PROC_STATE_FAILED_TO_LAUNCH == state) {
        proc->launch = PRTE_PROC_LAUNCH_FAILED;
    } else if (0 < pid) {
        proc->launch = PRTE_PROC_LAUNCH_STARTED;
    }
}

/* May a job owned by uid, asked for by requester, be placed on session's
 * nodes? The default session is for everyone and the scheduler may use any;
 * otherwise it is for whoever may use the session - root, our own user, its
 * owner and, where the group was named for it, the members of the owner's
 * group (prte_pmix_server_session_usable_uid). The job's owner is the user
 * recorded for the requester's job, so this is a question about who asked,
 * never about which namespace did. */
static bool session_usable(prte_session_t *session, const pmix_proc_t *requestor, uid_t uid)
{
    if (NULL == session || prte_default_session == session) {
        return true;
    }
    if (NULL != requestor && prte_pmix_server_scheduler_nspace(requestor->nspace)) {
        return true;
    }
    return prte_pmix_server_session_usable_uid(session, uid);
}

/* May a job of owner's be placed with the procs of tjob: every session tjob
 * spans - its own, and each it was spawned across - is one owner may use? */
static bool target_usable(prte_job_t *tjob, const pmix_proc_t *requestor, uid_t owner)
{
    size_t n;

    if (!session_usable(tjob->session, requestor, owner)) {
        return false;
    }
    for (n = 0; n < tjob->num_target_sessions; n++) {
        if (!session_usable(tjob->target_sessions[n], requestor, owner)) {
            return false;
        }
    }
    return true;
}

/* Was one of the first napps apps of this job given this process set name? */
static bool names_pset(prte_job_t *jdata, int napps, const char *name)
{
    prte_app_context_t *app;
    char *other;
    bool same;
    int n;

    for (n = 0; n < napps && n < jdata->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
        other = NULL;
        if (NULL == app ||
            !prte_get_attribute(&app->attributes, PRTE_APP_PSET_NAME, (void **) &other,
                                PMIX_STRING) ||
            NULL == other) {
            continue;
        }
        same = (0 == strcmp(name, other));
        free(other);
        if (same) {
            return true;
        }
    }
    return false;
}

/* See plm_private.h. A job is in its session's list from the moment it is
 * accepted, before it is in the job pool, until it completes. The pool is read
 * as well for a job whose session has been taken down while it runs. */
bool prte_plm_base_pset_in_use(prte_job_t *jdata, const char *name)
{
    prte_pmix_server_pset_t *set;
    prte_session_t *session;
    prte_job_t *jptr;
    pmix_nspace_t nspace;
    int n, k;

    for (n = 0; NULL != prte_sessions && n < prte_sessions->size; n++) {
        session = (prte_session_t *) pmix_pointer_array_get_item(prte_sessions, n);
        if (NULL == session || NULL == session->jobs) {
            continue;
        }
        for (k = 0; k < session->jobs->size; k++) {
            jptr = (prte_job_t *) pmix_pointer_array_get_item(session->jobs, k);
            if (NULL != jptr && jptr != jdata && names_pset(jptr, jptr->apps->size, name)) {
                return true;
            }
        }
    }
    for (n = 0; NULL != prte_job_data && n < prte_job_data->size; n++) {
        jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, n);
        if (NULL != jptr && jptr != jdata && PRTE_JOB_STATE_UNTERMINATED > jptr->state &&
            names_pset(jptr, jptr->apps->size, name)) {
            return true;
        }
    }
    /* a set defined while the DVM runs is no job's */
    set = prte_pmix_server_pset_find(name);
    if (NULL != set && NULL == set->jdata && prte_pmix_server_pset_live(set)) {
        return true;
    }
    /* a namespace is at most PMIX_MAX_NSLEN characters, and the lookup
     * compares only that many: a longer name is no job's. An empty one
     * would match any job */
    if ('\0' != name[0] && PMIX_MAX_NSLEN >= strlen(name)) {
        PMIX_LOAD_NSPACE(nspace, name);
        if (NULL != prte_get_job_data_object(nspace)) {
            return true;
        }
    }
    return false;
}

/* see plm_private.h */
int prte_plm_base_check_psets(prte_job_t *jdata, char **name)
{
    prte_app_context_t *app;
    char *pset;
    int n;

    *name = NULL;
    for (n = 0; n < jdata->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
        pset = NULL;
        if (NULL == app ||
            !prte_get_attribute(&app->attributes, PRTE_APP_PSET_NAME, (void **) &pset,
                                PMIX_STRING) ||
            NULL == pset) {
            continue;
        }
        if (names_pset(jdata, n, pset) || prte_plm_base_pset_in_use(jdata, pset)) {
            *name = pset;
            return PRTE_EXISTS;
        }
        free(pset);
    }
    return PRTE_SUCCESS;
}

/* see plm_private.h */
int prte_plm_base_check_targets(prte_job_t *jdata, const pmix_proc_t *requestor,
                                pmix_nspace_t ns)
{
    pmix_data_array_t *darray = NULL;
    pmix_proc_t *target = NULL, *procs;
    prte_job_t *tjob;
    uid_t owner = prte_pmix_server_job_owner(jdata);
    bool places;
    int rc = PRTE_SUCCESS;
    size_t n;

    /* a debug target places the job only when daemons are colocated with
     * it; otherwise it names the job being debugged, and only its session
     * is judged */
    places = prte_get_attribute(&jdata->attributes, PRTE_JOB_DEBUG_DAEMONS_PER_PROC, NULL,
                                PMIX_UINT16) ||
             prte_get_attribute(&jdata->attributes, PRTE_JOB_DEBUG_DAEMONS_PER_NODE, NULL,
                                PMIX_UINT16);
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_DEBUG_TARGET, (void **) &target,
                           PMIX_PROC) &&
        NULL != target) {
        tjob = prte_get_job_data_object(target->nspace);
        if (NULL == tjob) {
            if (places) {
                PMIX_LOAD_NSPACE(ns, target->nspace);
                rc = PRTE_ERR_NOT_FOUND;
            }
        } else if (!target_usable(tjob, requestor, owner)) {
            PMIX_LOAD_NSPACE(ns, target->nspace);
            rc = PRTE_ERR_PERM;
        }
        PMIX_PROC_RELEASE(target);
    }
    if (PRTE_SUCCESS == rc &&
        prte_get_attribute(&jdata->attributes, PRTE_JOB_COLOCATE_PROCS, (void **) &darray,
                           PMIX_DATA_ARRAY) &&
        NULL != darray) {
        if (PMIX_PROC == darray->type) {
            procs = (pmix_proc_t *) darray->array;
            for (n = 0; n < darray->size && PRTE_SUCCESS == rc; n++) {
                tjob = prte_get_job_data_object(procs[n].nspace);
                if (NULL == tjob) {
                    PMIX_LOAD_NSPACE(ns, procs[n].nspace);
                    rc = PRTE_ERR_NOT_FOUND;
                } else if (!target_usable(tjob, requestor, owner)) {
                    PMIX_LOAD_NSPACE(ns, procs[n].nspace);
                    rc = PRTE_ERR_PERM;
                }
            }
        }
        PMIX_DATA_ARRAY_FREE(darray);
    }
    return rc;
}

/* Resolve the PRTE_JOB_SPAWN_TARGET list (a comma-delimited list of
 * PMIX_ALLOC_ID strings, with an empty token denoting the default session)
 * into the job's validated target_sessions set. The job's owner must be
 * permitted on every named reservation (session_usable). On success
 * jdata->session is set to the primary (first) targeted session. Returns a
 * PRTE error code on failure. */
static int resolve_spawn_targets(prte_job_t *jdata, pmix_proc_t *requestor,
                                 char *target_str)
{
    char *p, *start, saved;
    prte_session_t *s, **tlist = NULL, *primary = NULL;
    size_t ntl = 0, ntk;
    bool done = false;

    start = target_str;
    for (p = target_str; !done; p++) {
        if (',' != *p && '\0' != *p) {
            continue;
        }
        saved = *p;
        *p = '\0';
        if ('\0' == saved) {
            done = true;
        }
        /* an empty token denotes the default session */
        if ('\0' == *start) {
            s = prte_default_session;
        } else {
            s = prte_get_session_object_from_id(start);
            if (NULL == s) {
                free(tlist);
                return PRTE_ERR_NOT_FOUND;
            }
        }
        /* the requester may target only the default session and reservations
         * its user may use (the scheduler excepted) */
        if (!session_usable(s, requestor, prte_pmix_server_job_owner(jdata))) {
            free(tlist);
            return PRTE_ERR_PERM;
        }
        /* add to the target set, de-duplicating */
        {
            size_t k;
            bool present = false;
            for (k = 0; k < ntl; k++) {
                if (tlist[k] == s) {
                    present = true;
                    break;
                }
            }
            if (!present) {
                prte_session_t **t2 = (prte_session_t **)
                    realloc(tlist, (ntl + 1) * sizeof(prte_session_t *));
                if (NULL == t2) {
                    free(tlist);
                    return PRTE_ERR_OUT_OF_RESOURCE;
                }
                tlist = t2;
                tlist[ntl++] = s;
                if (NULL == primary) {
                    primary = s;
                }
            }
        }
        /* Nothing is recorded for the job on the reservation itself: who may
         * spawn onto it - this job's own spawns included - is decided by
         * user (session_usable), not by a list of namespaces. */
        start = p + 1;
    }

    /* Take the job's counted reference on each target only now that the set is
     * final: every failure exit above frees a list nothing has retained yet,
     * so there is nothing for those paths to give back. */
    for (ntk = 0; ntk < ntl; ntk++) {
        PMIX_RETAIN(tlist[ntk]);
    }
    jdata->target_sessions = tlist;
    jdata->num_target_sessions = ntl;
    /* primary session: first targeted, or default if only invalid was named */
    prte_set_job_session(jdata, (NULL != primary) ? primary : prte_default_session);
    return PRTE_SUCCESS;
}

/*
 * The cache is where a job waits for a DVM that is not ready - because nodes
 * are being added to it, or because the allocation the job asked for is still
 * being obtained.  Both of those end in the same place: the DVM becomes ready
 * and everything parked behind it is launched, in the order it arrived.
 */
void prte_plm_base_release_cached_jobs(void)
{
    prte_job_t *jptr;
    int i;

    for (i = 0; i < prte_cache->size; i++) {
        jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_cache, i);
        if (NULL == jptr) {
            continue;
        }
        pmix_pointer_array_set_item(prte_cache, i, NULL);
        prte_plm.spawn(jptr);
    }
}

void prte_plm_base_spawn_alloc_granted(prte_job_t *jdata, const char *alloc_id)
{
    pmix_proc_t *proxy = NULL;
    char *idstr;
    int rc;

    PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                         "%s plm:base:spawn_alloc granted%s%s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         (NULL == alloc_id) ? "" : " as ",
                         (NULL == alloc_id) ? "" : alloc_id));

    if (NULL != alloc_id) {
        /* Remember what we obtained BEFORE anything else can go wrong with
         * it: this is what a later failure hands back, and a failure while
         * pointing the job at the allocation is exactly a failure that has to
         * hand it back.  Removed again once the job is running - from that
         * point the allocation ends with the job, which owns it, by the
         * ordinary disposition for a reservation. */
        prte_set_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC_ID,
                           PRTE_ATTR_LOCAL, (void *) alloc_id, PMIX_STRING);

        /* Point the job at what it was just given.  A reservation is withheld
         * from general use, so a job that did not target it would be mapped
         * onto everything EXCEPT the resources it asked for.  This is the
         * same resolution a caller gets by passing PMIX_SPAWN_TARGET, which
         * is what a caller doing this by hand has to do afterwards - and it
         * carries the same ownership check, which our own requester passes by
         * construction.
         *
         * Not every grant names a session: a resource manager may put what it
         * granted into the general pool (ras/slurm's extend does), and there
         * the job needs no target and gets none. */
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY,
                               (void **) &proxy, PMIX_PROC) &&
            NULL != proxy) {
            if (NULL != prte_get_session_object_from_id(alloc_id)) {
                idstr = strdup(alloc_id);
                rc = resolve_spawn_targets(jdata, proxy, idstr);
                free(idstr);
                if (PRTE_SUCCESS != rc) {
                    PRTE_ERROR_LOG(rc);
                    PMIX_PROC_RELEASE(proxy);
                    prte_plm_base_spawn_alloc_failed(jdata, prte_pmix_convert_rc(rc));
                    return;
                }
                /* deliberately NOT also recorded as PRTE_JOB_SPAWN_TARGET:
                 * the mapper reads jdata->target_sessions, which is what
                 * resolve_spawn_targets just set, and a second statement of
                 * the same thing is a second thing to keep true */
            }
            PMIX_PROC_RELEASE(proxy);
        }
    }

    /* Now decide what the job is still waiting for.  It was held by the
     * allocation request until this moment - deliberately NOT parked in the
     * cache, which is drained by whatever DVM-ready event comes next and
     * would have launched it while its own allocation was still being
     * obtained. */
    if (prte_ras_base_dvm_is_growing()) {
        /* The allocation brought in nodes and their daemons are being
         * launched.  Park until VM_READY, and mark the DVM not-ready while
         * that happens so nothing else is mapped onto a DVM in flux - the
         * same statement prte_ras_base_add_hosts makes for the same reason. */
        prte_dvm_ready = false;
        pmix_pointer_array_add(prte_cache, jdata);
        return;
    }
    if (!prte_dvm_ready) {
        /* someone else's grow is in flight; wait with everything else that is
         * waiting on it */
        pmix_pointer_array_add(prte_cache, jdata);
        return;
    }

    /* Nothing to wait for: the allocation needed no new daemon (it reserved
     * nodes the DVM already spans, or the request only changed a time limit),
     * so launch now. */
    prte_plm.spawn(jdata);
}

void prte_plm_base_unlink_job(prte_job_t *jdata)
{
    prte_job_t *parent, *child;
    int n;

    parent = prte_get_spawn_parent(jdata);
    if (NULL != parent) {
        PMIX_LIST_FOREACH(child, &parent->children, prte_job_t) {
            if (child == jdata) {
                pmix_list_remove_item(&parent->children, &jdata->super);
                /* the list's reference */
                PMIX_RELEASE(jdata);
                break;
            }
        }
    }

    if (NULL == jdata->session || NULL == jdata->session->jobs) {
        return;
    }
    /* by identity, not by namespace - see check_complete_resume() in state/dvm */
    for (n = 0; n < jdata->session->jobs->size; n++) {
        if (jdata == (prte_job_t *) pmix_pointer_array_get_item(jdata->session->jobs, n)) {
            pmix_pointer_array_set_item(jdata->session->jobs, n, NULL);
        }
    }
}

void prte_plm_base_spawn_alloc_failed(prte_job_t *jdata, pmix_status_t status)
{
    PMIX_OUTPUT_VERBOSE((2, prte_plm_base_framework.framework_output,
                         "%s plm:base:spawn_alloc refused: %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         PMIx_Error_string(status)));

    /* The job was held by the request rather than parked in the cache, so
     * there is nothing to take it out of - and nothing else was waiting on
     * this allocation, so the DVM's readiness is untouched. */

    /* PMIX_ERR_JOB_ALLOC_FAILED, and not the allocator's own status: the
     * caller needs to know that this spawn failed for want of resources
     * rather than for anything about the job, and a status that could equally
     * have come from the launch would not tell it that.  The underlying
     * status is reported by the allocator itself, through show_help and its
     * own events. */
    PRTE_HIDE_UNUSED_PARAMS(status);
    prte_plm_base_unlink_job(jdata);
    prte_plm_base_spawn_response(PMIX_ERR_JOB_ALLOC_FAILED, jdata);
}

void prte_plm_base_spawn_alloc_released(prte_job_t *jdata)
{
    int32_t status = PMIX_ERR_JOB_FAILED_TO_LAUNCH;
    int32_t *sptr = &status;

    /* Deliver the answer the response stopped to release the allocation for.
     * The job is still alive because the release request is holding it, and
     * the status it was carrying was parked on it - see
     * prte_plm_base_spawn_response. */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC_STATUS,
                           (void **) &sptr, PMIX_INT32)) {
        prte_remove_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC_STATUS);
    }
    prte_plm_base_spawn_response(status, jdata);
}

int prte_plm_base_comm_start(void)
{
    if (recv_issued) {
        return PRTE_SUCCESS;
    }

    PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                         "%s plm:base:receive start comm", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_PLM,
                  PRTE_RML_PERSISTENT, prte_plm_base_recv, NULL);
    if (PRTE_PROC_IS_MASTER) {
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_PRTED_CALLBACK,
                      PRTE_RML_PERSISTENT, prte_plm_base_daemon_callback, NULL);
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_REPORT_REMOTE_LAUNCH,
                      PRTE_RML_PERSISTENT, prte_plm_base_daemon_failed, NULL);
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_STACK_TRACE,
                      PRTE_RML_PERSISTENT, prte_plm_base_stack_trace_recv, NULL);
    }
    recv_issued = true;

    return PRTE_SUCCESS;
}

int prte_plm_base_comm_stop(void)
{
    if (!recv_issued) {
        return PRTE_SUCCESS;
    }

    PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                         "%s plm:base:receive stop comm", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_PLM);
    if (PRTE_PROC_IS_MASTER) {
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_PRTED_CALLBACK);
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_REPORT_REMOTE_LAUNCH);
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_STACK_TRACE);
    }
    recv_issued = false;

    return PRTE_SUCCESS;
}

/* process incoming messages in order of receipt
 *
 * NOTE: THIS OCCURS INSIDE OF AN EVENT AND IS
 * THEREFORE THREAD-SAFE
 */
/* The first directive of jdata's that has the master act on files as
 * itself - NULL if it has none - which for anybody but root and our own
 * user is refused (prte_plm_base_recv). Running the job as its owner does
 * not cover them: they are not the job's processes.
 *
 * What is left here is preloading: the master reads the files and the
 * binary, and the copies are written on every node by its daemons. The
 * files the master only reads or writes for a job - a hostfile, a hostfile
 * to add, a rankfile or sequence file, the proctable - are opened as the
 * job's owner (prte_pmix_server_open_as) and are not refused. */
static const char *foreign_directive(prte_job_t *jdata)
{
    prte_app_context_t *app;
    int n;

    for (n = 0; n < jdata->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
        if (NULL == app) {
            continue;
        }
        if (NULL != prte_fetch_attribute(&app->attributes, NULL, PRTE_APP_PRELOAD_FILES)) {
            return "files to preload";
        }
        /* the master reads the binary to copy it out */
        if (PRTE_ATTR_IS_TRUE(&app->attributes, PRTE_APP_PRELOAD_BIN)) {
            return "a binary to preload";
        }
    }
    return NULL;
}

/* The first of jdata's directives that names hosts to bring into the DVM, or
 * to start daemons on, which its owner may not ask for - NULL if none. That
 * is for whoever may change the DVM (prte_pmix_server_grow_permitted_uid) -
 * the same rule an allocation request naming hosts is held to. */
static const char *grow_directive(prte_job_t *jdata, uid_t owner)
{
    static const struct {
        prte_attribute_key_t key;
        const char *name;
    } keys[] = {
        {PRTE_APP_ADD_HOST, "hosts to add"},
        {PRTE_APP_ADD_HOSTFILE, "a hostfile to add"},
        {PRTE_APP_ACTIVATE_HOSTS, "hosts to activate"},
    };
    prte_app_context_t *app;
    size_t k;
    int n;

    for (n = 0; n < jdata->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
        if (NULL == app) {
            continue;
        }
        for (k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
            if (!prte_get_attribute(&app->attributes, keys[k].key, NULL, PMIX_STRING)) {
                continue;
            }
            if (!prte_pmix_server_grow_permitted_uid(owner)) {
                return keys[k].name;
            }
        }
    }
    return NULL;
}

/* Decide whom a job arriving in a launch request belongs to.
 *
 * The job belongs to whoever asked for it (proxy, the PRTE_JOB_LAUNCH_PROXY).
 * Identity descends the job tree from the tool that started it, so a job an
 * application spawns is recorded against the user who launched that
 * application - not left anonymous because the job itself never presented
 * credentials.
 *
 * The one job that arrives already naming its owner is one built here in
 * the master: the apps of a session the scheduler created for a user, which
 * are that user's. An owner on a job from any other sender is not ours to
 * take, and is dropped. A job the DVM asks for itself - prterun's own - is
 * our user's, and our daemon job records no identity to inherit.
 *
 * Anything else whose requester's job we do not hold is refused. The owner
 * would otherwise be left unset, and an unset owner is read as our own user
 * (prte_pmix_server_job_owner) - so the job would run as our own user
 * rather than as its requester's. That can only happen when the requester's
 * job has gone before its request was served, and answering the request
 * with an error is all that is left to do. */
int prte_plm_base_job_owner(prte_job_t *jdata, const pmix_proc_t *sender,
                            const pmix_proc_t *proxy)
{
    uint32_t oid, *oidptr = &oid;
    prte_job_t *parent;

    if (PMIX_CHECK_PROCID_STRICT(sender, PRTE_PROC_MY_NAME) &&
        prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID,
                           (void **) &oidptr, PMIX_UINT32)) {
        jdata->uid = (uid_t) oid;
        jdata->gid = PRTE_INVALID_GID;
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID,
                               (void **) &oidptr, PMIX_UINT32)) {
            jdata->gid = (gid_t) oid;
        }
        return PRTE_SUCCESS;
    }
    prte_remove_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID);
    prte_remove_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID);

    if (NULL == proxy) {
        return PRTE_ERR_NOT_FOUND;
    }
    /* strictly: an empty namespace matches anything otherwise */
    if (PMIX_CHECK_NSPACE_STRICT(proxy->nspace, PRTE_PROC_MY_NAME->nspace)) {
        jdata->uid = prte_process_info.euid;
        jdata->gid = prte_process_info.egid;
        return PRTE_SUCCESS;
    }
    parent = prte_get_job_data_object(proxy->nspace);
    if (NULL == parent) {
        return PRTE_ERR_NOT_FOUND;
    }
    if (PRTE_INVALID_UID == parent->uid) {
        /* a singleton's job records none, and is our own user's. Say so:
         * the other daemons would otherwise not be told, and each would run
         * the job under the group it has itself */
        jdata->uid = prte_process_info.euid;
        jdata->gid = prte_process_info.egid;
        return PRTE_SUCCESS;
    }
    jdata->uid = parent->uid;
    jdata->gid = parent->gid;
    /* and the group the parent asked for, unless this job asks for one. Root's
     * job on our user's DVM runs under our group but for that, so its gid
     * alone does not say */
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, NULL, PMIX_UINT32) &&
        prte_get_attribute(&parent->attributes, PRTE_JOB_REQUESTED_GID, (void **) &oidptr,
                           PMIX_UINT32)) {
        prte_set_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, PRTE_ATTR_GLOBAL, &oid,
                           PMIX_UINT32);
    }
    return PRTE_SUCCESS;
}

/* Whether `sender` is the daemon that may report on `proc`: the one the
 * proc was placed on, which alone knows how it is doing.  A daemon reports
 * on itself the same way, being its own node's daemon. */
static bool from_host_daemon(const pmix_proc_t *sender, const prte_proc_t *proc)
{
    return PMIX_CHECK_NSPACE_STRICT(sender->nspace, PRTE_PROC_MY_NAME->nspace) &&
           NULL != proc->node && NULL != proc->node->daemon &&
           sender->rank == proc->node->daemon->name.rank;
}

/* A pid a daemon may report for a proc: none (0), or a real one.  A pid of
 * 1, or a negative one, names a whole set of processes to kill(), not a
 * child. */
static bool pid_reportable(pid_t pid)
{
    return 0 == pid || 1 < pid;
}

/* say why a report on `proc` was not taken */
static void report_refused(const pmix_proc_t *sender, const pmix_proc_t *proc, const char *what)
{
    pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                        "%s %s for %s from %s refused: %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), what, PRTE_NAME_PRINT(proc),
                        PRTE_NAME_PRINT(sender),
                        "not from its daemon, or a pid, state or type no proc can have");
}

/* A report for a proc this DVM does not hold is dropped: nothing in the
 * message that follows depends on it, so the rest is still read */
static void report_unknown(const pmix_proc_t *sender, const pmix_proc_t *proc, const char *what)
{
    pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                        "%s %s for %s from %s dropped: no such proc",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), what, PRTE_NAME_PRINT(proc),
                        PRTE_NAME_PRINT(sender));
}

/* Take a daemon's word for what a proc connected as. Each daemon holds the
 * procs on its own node to one type, and refuses the one that breaks it; two
 * nodes can each have accepted a different one before we heard of either, and
 * then the job is ended, once, as neither can be turned away any more. */
static void note_conn(prte_job_t *jdata, prte_proc_t *proc, prte_conn_type_t type)
{
    if (PRTE_CONN_NONE == type || PRTE_CONN_MIXED == jdata->conn_type ||
        PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL) || prte_job_note_conn(jdata, proc, type)) {
        return;
    }
    prte_show_help_job(jdata, "help-plm-base.txt", "job-mixes-types", true, jdata->nspace,
                       PRTE_CONN_TOOL == type ? "tool" : "client", proc->name.rank,
                       NULL == proc->node ? "unknown" : proc->node->name,
                       PRTE_CONN_TOOL == type ? "client" : "tool");
    jdata->conn_type = PRTE_CONN_MIXED;
    if (PRTE_JOB_STATE_UNTERMINATED > jdata->state) {
        if (0 == jdata->exit_code) {
            jdata->exit_code = PRTE_ERROR_DEFAULT_EXIT_CODE;
        }
        PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ABORTED);
    }
}

void prte_plm_base_recv(int status, pmix_proc_t *sender,
                        pmix_data_buffer_t *buffer,
                        prte_rml_tag_t tag, void *cbdata)
{
    uint32_t reqgid = 0, *reqptr = &reqgid;
    prte_plm_cmd_flag_t command;
    int32_t count;
    pmix_nspace_t job;
    prte_session_t *session;
    /* jdata MUST start NULL: the ANSWER_LAUNCH error path reads it, and we
     * can reach that path before (or without) it ever being assigned - e.g.,
     * when the job object fails to unpack */
    prte_job_t *jdata = NULL, *parent, *daemons;
    /* true while the freshly unpacked job object belongs to nobody but us -
     * cleared once it has been handed to a session/parent/the job pool */
    bool own_jdata = false;
    /* true once an allocation request carried by the spawn has been posted,
     * which is what then holds the job */
    bool posted;
    pmix_data_buffer_t *answer;
    pmix_rank_t vpid;
    prte_proc_t *proc, *dproc;
    prte_proc_state_t state;
    prte_exit_code_t exit_code;
    prte_conn_type_t conn;
    int32_t rc = PRTE_SUCCESS, ret;
    uint32_t ui32, *ui32_ptr;
    prte_app_context_t *app, *child_app;
    pmix_proc_t name, *nptr = NULL;
    pid_t pid;
    uid_t tooluid = PRTE_INVALID_UID;
    gid_t toolgid = PRTE_INVALID_GID;
    bool debugging, found;
    int i, room;
    char *tmp;
    pmix_value_t pidval = PMIX_VALUE_STATIC_INIT;
    PRTE_HIDE_UNUSED_PARAMS(status, tag, cbdata);

    PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                         "%s plm:base:receive processing msg",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    /* Every command on this tag is a daemon of this DVM reporting to us, or
     * relaying for a tool attached to it - tools reach us through PMIx, not
     * here */
    if (!PMIX_CHECK_NSPACE_STRICT(sender->nspace, PRTE_PROC_MY_NAME->nspace) ||
        NULL == prte_get_proc_object(sender)) {
        pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                            "%s plm command from %s, not a daemon of this DVM - ignored",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender));
        return;
    }

    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &command, &count, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto CLEANUP;
    }

    switch (command) {
    case PRTE_PLM_TOOL_ATTACHED_CMD:
        /* set default return value */
        ret = PMIX_SUCCESS;

        /* unpack the room number of the request so we can return it to them */
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &room, &count, PMIX_INT);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        // see if they need a new jobid assigned
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &found, &count, PMIX_BOOL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        // if found, then the tool already has a jobid and they will
        // be passing us the full procID of the tool
        if (found) {
            // get the full procID of the tool
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &name, &count, PMIX_PROC);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto CLEANUP;
            }

        } else {
            // if not found, then they will pass us the rank and we will
            // assign a new jobID for the tool
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &name.rank, &count, PMIX_PROC_RANK);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto CLEANUP;
            }
            /* the next "@N" of our base nspace that nothing holds - a
             * tool that named itself may have taken the next in line */
            rc = prte_plm_base_next_jobid(name.nspace);
        }
        /* what the reporting daemon says of the tool: its command line,
         * pid, and the user and group its PMIx server established for its
         * connection - which decide whether it may join a job we hold */
        tmp = NULL;
        count = 1;
        if (PMIX_SUCCESS != PMIx_Data_unpack(NULL, buffer, &tmp, &count, PMIX_STRING) ||
            (count = 1, PMIX_SUCCESS != PMIx_Data_unpack(NULL, buffer, &pid, &count, PMIX_PID)) ||
            (count = 1, PMIX_SUCCESS != PMIx_Data_unpack(NULL, buffer, &ui32, &count, PMIX_UINT32))) {
            PMIX_ERROR_LOG(PMIX_ERR_UNPACK_FAILURE);
            free(tmp);
            goto CLEANUP;
        }
        tooluid = (uid_t) ui32;
        count = 1;
        if (PMIX_SUCCESS != PMIx_Data_unpack(NULL, buffer, &ui32, &count, PMIX_UINT32)) {
            PMIX_ERROR_LOG(PMIX_ERR_UNPACK_FAILURE);
            free(tmp);
            goto CLEANUP;
        }
        toolgid = (gid_t) ui32;
        /* Find the node the tool is on: it connected through the daemon
         * that is reporting it, so ask that DAEMON where it is.
         *
         * This used to index prte_node_pool by the reporting daemon's
         * rank, which is only right while daemon vpids and node-pool
         * indices happen to run in step. They need not: the pool holds
         * every node the allocation named, including ones no daemon was
         * ever launched on (filtered out by a -host/hostfile spec, marked
         * DO_NOT_USE, or shrunk away), while vpids are handed out only to
         * nodes that get a daemon. One such node ahead of the reporter is
         * enough to name the wrong node - or, past the end of the pool,
         * none at all.
         *
         * Not knowing where a tool sits is also not a reason to make the
         * DVM exit, which is what the old NOT_FOUND did: it fell through
         * to the master's CLEANUP, which activates FORCED_EXIT. Record
         * what we know and carry on. */
        daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
        dproc = (NULL == daemons) ? NULL
              : (prte_proc_t *) pmix_pointer_array_get_item(daemons->procs, sender->rank);
        // see if we already have this job - a name we could not find
        // the tool is refused below, as one it may not join is
        jdata = NULL;
        if (PRTE_SUCCESS == rc) {
            jdata = prte_get_job_data_object(name.nspace);
            rc = prte_pmix_server_tool_may_join(name.nspace, jdata, name.rank, tooluid,
                                                sender->rank);
        }
        /* a tool that named itself - not one we just named - takes a name
         * of the DVM's own family only to join a job there */
        if (PRTE_SUCCESS == rc && found) {
            rc = prte_pmix_server_tool_may_name(name.nspace, jdata);
        }
        if (PRTE_SUCCESS != rc) {
            free(tmp);
            PMIX_OUTPUT_VERBOSE((2, prte_plm_base_framework.framework_output,
                                 "%s refusing tool %s: %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&name),
                                 prte_strerror(rc)));
            ret = prte_pmix_convert_rc(rc);

        } else if (NULL != jdata) {
            free(tmp);
            // we do - see that it counts this tool
            rc = prte_pmix_server_tool_joined(jdata, &name, pid,
                                              (NULL == dproc) ? NULL : dproc->node);
            ret = prte_pmix_convert_rc(rc);

        } else {
            // need to add the tool job
            jdata = PMIX_NEW(prte_job_t);
            PMIX_LOAD_NSPACE(jdata->nspace, name.nspace);
            PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
            /* record who is running the tool - every job it starts is that
             * user's (see the job owner set at PRTE_PLM_LAUNCH_JOB_CMD) */
            jdata->uid = tooluid;
            jdata->gid = toolgid;
            rc = prte_set_job_data_object(jdata);
            if (PRTE_SUCCESS != rc) {
                PRTE_ERROR_LOG(rc);
                PMIX_RELEASE(jdata);
                jdata = NULL;
                free(tmp);
                goto CLEANUP;
            }
            app = PMIX_NEW(prte_app_context_t);
            if (NULL != tmp) {
                /* a command line of nothing but separators splits into no
                 * words at all, which is a command line not given */
                app->argv = PMIx_Argv_split(tmp, ' ');
                free(tmp);
            }
            if (NULL != app->argv && NULL != app->argv[0]) {
                app->app = strdup(app->argv[0]);
            } else {
                PMIx_Argv_free(app->argv);
                app->argv = NULL;
                app->app = strdup("unknown");
                PMIx_Argv_append_nosize(&app->argv, "unknown");
            }
            app->num_procs = 1;
            app->first_rank = name.rank;
            pmix_pointer_array_set_item(jdata->apps, 0, app);
            jdata->num_apps++;
            proc = PMIX_NEW(prte_proc_t);
            memcpy(&proc->name, &name, sizeof(pmix_proc_t));
            proc->pid = pid;
            proc->state = PRTE_PROC_STATE_RUNNING;
            /* the rank was screened by prte_pmix_server_tool_may_join(), but
             * a proc the array will not take is one no lookup finds, and the
             * tool's job would never retire */
            if (PMIX_SUCCESS != pmix_pointer_array_set_item(jdata->procs, name.rank, proc)) {
                PMIX_RELEASE(proc);
                PMIX_RELEASE(jdata);
                jdata = NULL;
                ret = PMIX_ERR_OUT_OF_RESOURCE;
                goto TCONN_ANSWER;
            }
            if (NULL != dproc && NULL != dproc->node) {
                /* the node backpointer is borrowed, not retained */
                proc->node = dproc->node;
            } else {
                pmix_output_verbose(5, prte_plm_base_framework.framework_output,
                                    "%s plm:base:receive tool %s attached via unknown daemon %s",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&name),
                                    PRTE_NAME_PRINT(sender));
            }
            jdata->num_procs = 1;
        }
    TCONN_ANSWER:
        /* setup the response */
        PMIX_DATA_BUFFER_CREATE(answer);

        /* pack the status to be returned */
        rc = PMIx_Data_pack(NULL, answer, &ret, 1, PMIX_INT32);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }

        /* pack the room number of the request */
        rc = PMIx_Data_pack(NULL, answer, &room, 1, PMIX_INT);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }

        if (PRTE_SUCCESS == ret) {
            // pack the namespace of the tool - we may have provided the namespace,
            // or it may be just the one they sent us
            rc = PMIx_Data_pack(NULL, answer, name.nspace, 1, PMIX_PROC_NSPACE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
        }

        /* send the response back to the sender */
        PRTE_RML_RELIABLE_SEND(ret, sender->rank, answer, PRTE_RML_TAG_TCONN_RESP);
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            PMIX_DATA_BUFFER_RELEASE(answer);
        }
        break;

    case PRTE_PLM_LAUNCH_JOB_CMD:
        PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                             "%s plm:base:receive job launch command from %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender)));

        /* unpack the requester's room number - it comes ahead of the job
         * object so that the request can be answered even if the job object
         * cannot be unpacked */
        found = false;
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &room, &count, PMIX_INT);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            rc = prte_pmix_convert_status(rc);
            goto ANSWER_LAUNCH;
        }
        found = true;

        /* unpack the job object */
        count = 1;
        rc = prte_job_unpack(buffer, &jdata, NULL);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            goto ANSWER_LAUNCH;
        }

        /* we own it until it is handed to a container below */
        own_jdata = true;

        /* Name it, before anything else looks at it.
         *
         * This is the door every job comes through - a PMIx_Spawn from an
         * application or a tool, a session instantiation carrying its own
         * app definitions - and the requester cannot name what it sends: the
         * jobid counter is the HNP's, so the job is packed unnamed and
         * arrives carrying the EMPTY namespace.  PMIx reads an empty
         * namespace as a WILDCARD (PMIx_Check_nspace answers true against
         * anything), so until it is named, every identity test this job
         * passes through succeeds against every other namespace in the DVM.
         * It is not a hypothetical: an unnamed job has been mistaken for the
         * daemon job by errmgr/dvm, which then terminated the DVM, has
         * opened a reservation to every namespace by being recorded as its
         * owner, and has cleared another job's slot in session->jobs.
         *
         * So the HNP names it at the first instant it can - here, where the
         * object first exists on this side - rather than at INIT, several
         * events and every one of the checks below later.  Entering it in
         * prte_job_data still waits for INIT; see prte_plm_base_create_jobid
         * and prte_plm_base_setup_job for why those are separate steps. */
        rc = prte_plm_base_create_jobid(jdata);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            goto ANSWER_LAUNCH;
        }

        /* record the sender so we know who to respond to */
        PMIX_LOAD_PROCID(&jdata->originator, sender->nspace, sender->rank);

        /* assign a schizo module */
        if (NULL == jdata->personality) {
            PMIx_Argv_append_nosize(&jdata->personality, "prte");
        }
        tmp = PMIx_Argv_join(jdata->personality, ',');
        jdata->schizo = (struct prte_schizo_base_module_t*)prte_schizo_base_detect_proxy(tmp);
        if (NULL == jdata->schizo) {
            prte_show_help_job(jdata, "help-schizo-base.txt", "no-proxy", true, prte_tool_basename,
                               tmp);
            free(tmp);
            rc = PRTE_ERR_NOT_FOUND;
            goto ANSWER_LAUNCH;
        }
        free(tmp);

        /* get the name of the actual spawn parent - i.e., the proc that actually
         * requested the spawn */
        if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY, (void **) &nptr, PMIX_PROC)) {
            PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
            rc = PRTE_ERR_NOT_FOUND;
            goto ANSWER_LAUNCH;
        }

        /* The job belongs to whoever asked for it - see
         * prte_plm_base_job_owner. A job whose requester's job we do not
         * hold has no owner to run as, and must not run as us instead. */
        rc = prte_plm_base_job_owner(jdata, sender, nptr);
        if (PRTE_SUCCESS != rc) {
            prte_show_help_job(jdata, "help-plm-base.txt", "requester-unknown",
                               true, PRTE_JOB_NSPACE(jdata), PRTE_NAME_PRINT(nptr));
            goto ANSWER_LAUNCH;
        }
        /* under the group that user asked for, if it did */
        rc = prte_pmix_server_job_take_group(jdata);
        if (PRTE_SUCCESS != rc) {
            (void) prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID,
                                      (void **) &reqptr, PMIX_UINT32);
            prte_show_help_job(jdata, "help-plm-base.txt", "group-refused", true,
                               PRTE_JOB_NSPACE(jdata),
                               (unsigned long) prte_pmix_server_job_owner(jdata),
                               (unsigned long) reqgid);
            goto ANSWER_LAUNCH;
        }
        /* and every daemon tells its PMIx server who owns the job when it
         * registers it - PMIx decides who may access a job's data by that */
        if (PRTE_INVALID_UID != jdata->uid) {
            uint32_t ownuid = (uint32_t) jdata->uid;
            prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL,
                               &ownuid, PMIX_UINT32);
            if (PRTE_INVALID_GID != jdata->gid) {
                uint32_t owngid = (uint32_t) jdata->gid;
                prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL,
                                   &owngid, PMIX_UINT32);
            }
        }

        /* A job runs as the user it belongs to (prte_pmix_server_job_run_as).
         * One this DVM cannot start as its owner it must not start as
         * itself either, so it is refused here, before anything is mapped
         * or sent, and the requester told why. */
        {
            uid_t ruid;
            gid_t rgid;
            bool change;
            const char *what;
            pmix_nspace_t tns;

            rc = prte_pmix_server_job_run_as(jdata, &ruid, &rgid, &change);
            if (PRTE_ERR_PERM == rc) {
                prte_show_help_job(jdata, "help-prte-odls-base.txt",
                                   "run-as-refused", true, prte_process_info.nodename,
                                   PRTE_JOB_NSPACE(jdata),
                                   (unsigned long) prte_pmix_server_job_owner(jdata),
                                   (unsigned long) prte_process_info.euid);
                goto ANSWER_LAUNCH;
            }
            if (PRTE_SUCCESS != rc) {
                prte_show_help_job(jdata, "help-prte-odls-base.txt",
                                   "run-as-no-group", true, prte_process_info.nodename,
                                   PRTE_JOB_NSPACE(jdata),
                                   (unsigned long) prte_pmix_server_job_owner(jdata));
                rc = PRTE_ERR_PERM;
                goto ANSWER_LAUNCH;
            }
            /* and what the master would do for it as itself */
            if (!prte_pmix_server_privileged(prte_pmix_server_job_owner(jdata)) &&
                NULL != (what = foreign_directive(jdata))) {
                prte_show_help_job(jdata, "help-plm-base.txt", "foreign-directive",
                                   true, PRTE_JOB_NSPACE(jdata),
                                   (unsigned long) prte_pmix_server_job_owner(jdata), what);
                rc = PRTE_ERR_PERM;
                goto ANSWER_LAUNCH;
            }
            /* and the hosts it would have the DVM bring in */
            if (NULL != (what = grow_directive(jdata, prte_pmix_server_job_owner(jdata)))) {
                prte_show_help_job(jdata, "help-ras-base.txt",
                                   "ras-base:grow-not-permitted", true, "spawn", what);
                rc = PRTE_ERR_PERM;
                goto ANSWER_LAUNCH;
            }
            /* and the nodes of a job it would be placed with */
            rc = prte_plm_base_check_targets(jdata, nptr, tns);
            if (PRTE_ERR_NOT_FOUND == rc) {
                prte_show_help_job(jdata, "help-plm-base.txt", "target-unknown", true,
                                   PRTE_JOB_NSPACE(jdata), tns);
                rc = PRTE_ERR_BAD_PARAM;
                goto ANSWER_LAUNCH;
            } else if (PRTE_SUCCESS != rc) {
                prte_show_help_job(jdata, "help-plm-base.txt", "target-session-refused",
                                   true, PRTE_JOB_NSPACE(jdata),
                                   (unsigned long) prte_pmix_server_job_owner(jdata), tns);
                rc = PRTE_ERR_PERM;
                goto ANSWER_LAUNCH;
            }
        }

        /* A process set name is unique in the DVM */
        tmp = NULL;
        rc = prte_plm_base_check_psets(jdata, &tmp);
        if (PRTE_SUCCESS != rc) {
            prte_show_help_job(jdata, "help-plm-base.txt", "pset-exists", true,
                               PRTE_JOB_NSPACE(jdata), tmp);
            free(tmp);
            goto ANSWER_LAUNCH;
        }

        /* A spawn-target list takes precedence and may name multiple sessions
         * (the union of allocations the job may map onto). Resolve it, validate
         * ownership of each, cache the set on the job, and continue. */
        tmp = NULL;
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_SPAWN_TARGET, (void **) &tmp, PMIX_STRING) &&
            NULL != tmp) {
            rc = resolve_spawn_targets(jdata, nptr, tmp);
            free(tmp);
            if (PRTE_SUCCESS != rc) {
                goto ANSWER_LAUNCH;
            }
            session = jdata->session;
            goto moveon;
        }

        /* If an alloc id was given specifying the session within which
         * the job is to be spawned, then use it - otherwise default to parent session */
        session = NULL;
        ui32_ptr = &ui32;
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_SESSION_ID, (void **) &ui32_ptr, PMIX_UINT32)) {
            session = prte_get_session_object(ui32);
            if (NULL == session) {
                /* if the caller specified a session and we don't know about it, then
                 * that is an unrecoverable error */
                rc = PRTE_ERR_NOT_FOUND;
                goto ANSWER_LAUNCH;
            }
            goto moveon;
        }

        tmp = NULL;
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_ALLOC_ID, (void **) &tmp, PMIX_STRING) &&
            NULL != tmp) {
            session = prte_get_session_object_from_id(tmp);
            free(tmp);
            if (NULL == session) {
                /* if the caller specified a session and we don't know about it, then
                 * that is an unrecoverable error */
                rc = PRTE_ERR_NOT_FOUND;
                goto ANSWER_LAUNCH;
            }
            goto moveon;
        }

        /* A PMIX_ALLOC_REQ_ID names the allocation the requesting job made
         * under it - only to that job, since a req_id need not be unique,
         * and only if it made one: more than one is refused, as they can be
         * told apart only by their PMIX_ALLOC_ID. From here on the job is
         * placed by the session that holds the allocation. */
        tmp = NULL;
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_REF_ID, (void **) &tmp, PMIX_STRING) &&
            NULL != tmp) {
            rc = prte_get_session_object_from_refid(nptr->nspace, tmp, &session);
            if (PRTE_ERR_BAD_PARAM == rc) {
                prte_show_help_job(jdata, "help-ras-base.txt",
                                   "ras-base:req-id-ambiguous", true, tmp);
            }
            free(tmp);
            if (PRTE_SUCCESS != rc) {
                /* naming an allocation that cannot be found, or cannot be
                 * told apart from another, is an unrecoverable error */
                goto ANSWER_LAUNCH;
            }
            goto moveon;
        }

        /* try defaulting to parent session */
        parent = prte_get_job_data_object(nptr->nspace);
        if (NULL != parent) {
            /* if the proc requesting the spawn is a tool, it does not have a
             * session - so assign it the default session */
            if (PRTE_FLAG_TEST(parent, PRTE_JOB_FLAG_TOOL)) {
                session = prte_default_session;
            } else {
                session = parent->session;
                if (NULL == session) {
                    rc = PRTE_ERR_NOT_FOUND;
                    goto ANSWER_LAUNCH;
                }
            }

        // (RHC) This next clause merits some thought - not sure I fully
        // understand the conditionals
        } else if (!prte_pmix_server_globals.scheduler_connected ||
                   prte_pmix_server_is_scheduler(nptr)) {
            /* The proc requesting the spawn is a tool, hence does not have a session.
             * If we don't have a scheduler connected (or the tool itself is the scheduler) we allow
             * it to spawn into the default session, i.e. the global node pool
             */
            session = prte_default_session;
        } else {
            PRTE_ERROR_LOG(PRTE_ERR_PERM);
            rc = PRTE_ERR_PERM;
            goto ANSWER_LAUNCH;
        }

moveon:
        /* A job reaching a reservation through the legacy single-session
         * attributes (no spawn-target list) must still pass the ownership
         * check.  Vet it BEFORE the job is handed to the session below: a
         * rejected request that has already been added to session->jobs
         * stays there for the life of the session (that array borrows its
         * entries, so nothing ever removes or releases it), leaving a
         * phantom job the session teardown will walk. */
        if (NULL == jdata->target_sessions && NULL != session &&
            session != prte_default_session &&
            (PRTE_SESSION_FLAG_RESERVED & session->flags)) {
            if (!session_usable(session, nptr, prte_pmix_server_job_owner(jdata))) {
                rc = PRTE_ERR_PERM;
                goto ANSWER_LAUNCH;
            }
        }

        /* from here on the job is referenced by the session (and shortly by
         * the parent's child list and the global job pool), so the error
         * paths below must NOT free it out from under them */
        own_jdata = false;
        prte_set_job_session(jdata, session);
        pmix_pointer_array_add(jdata->session->jobs, jdata);

        /* get the parent's job object - which a job a tool asked for for
         * itself does not have, whatever name the tool holds: linked in, a
         * prun's step would join its job script's spawn tree and the prun
         * would wait for its own script to end. cleanup_job() unlinks by the
         * same answer. */
        if (NULL != (parent = prte_get_spawn_parent(jdata))) {
            /* link the spawned job to the spawner */
            PMIX_RETAIN(jdata);
            pmix_list_append(&parent->children, &jdata->super);
            /* connect the launcher as well */
            if (PMIX_NSPACE_INVALID(parent->launcher)) {
                /* we are an original spawn */
                PMIX_LOAD_NSPACE(jdata->launcher, nptr->nspace);
            } else {
                PMIX_LOAD_NSPACE(jdata->launcher, parent->launcher);
            }
            /* if the prefix was set in the parent's job, we need to transfer
             * that prefix to the child's app_context so any further launch of
             * procs can find the correct library. There always has to be at
             * least one app_context in both parent and child, so we don't
             * need to check that here. However, be sure not to overwrite
             * the prefix if the user already provided it!
             */
            app = (prte_app_context_t *) pmix_pointer_array_get_item(parent->apps, 0);
            child_app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
            if (NULL != app && NULL != app->env && NULL != child_app) {
                for (i=0; NULL != app->env[i]; i++) {
                    if (0 == strncmp(app->env[i], "PMIX_PREFIX", strlen("PMIX_PREFIX"))) {
                        PMIx_Argv_append_unique_nosize(&child_app->env, app->env[i]);
                        break;
                    }
                }
            }
        }
        PMIX_PROC_RELEASE(nptr);
        nptr = NULL;

        PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                             "%s plm:base:receive adding hosts",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

        /* process any add-hostfile and add-host options that were provided */
        if (PRTE_SUCCESS != (rc = prte_ras_base_add_hosts(jdata))) {
            PRTE_ERROR_LOG(rc);
            goto ANSWER_LAUNCH;
        }

        /* then any --activate option, which brings allocated-but-idle nodes
         * into the DVM. This must follow add-hosts: where a request carries
         * both, the grow add-hosts posts is the one that launches, and it
         * sweeps up whatever activate marked. */
        if (PRTE_SUCCESS != (rc = prte_ras_base_activate_hosts(jdata))) {
            if (PRTE_ERR_SILENT != rc) {
                PRTE_ERROR_LOG(rc);
            }
            goto ANSWER_LAUNCH;
        }

        if (NULL != parent && !PRTE_FLAG_TEST(parent, PRTE_JOB_FLAG_TOOL) &&
            !PMIX_CHECK_NSPACE(parent->nspace, PRTE_PROC_MY_NAME->nspace)) {
            if (NULL == parent->bookmark) {
                /* find the sender's node in the job map */
                proc = (prte_proc_t *) pmix_pointer_array_get_item(parent->procs, sender->rank);
                if (NULL != proc) {
                    /* set the bookmark so the child starts from that place - this means
                     * that the first child process could be co-located with the proc
                     * that called comm_spawn, assuming slots remain on that node. Otherwise,
                     * the procs will start on the next available node
                     */
                    jdata->bookmark = proc->node;
                }
            } else {
                jdata->bookmark = parent->bookmark;
            }
        }

        /* An entire allocation request may ride on the spawn
         * (PMIX_SPAWN_ALLOC), and then it is served BEFORE the job is
         * launched: the request holds the job while the allocation is
         * obtained, and the outcome arrives asynchronously at
         * prte_plm_base_spawn_alloc_granted() - which decides where the job
         * waits from there - or at _failed(), which answers the requester.
         * The job is deliberately not put in the cache to wait: the cache is
         * drained by the next DVM-ready event whatever raised it.
         *
         * Only a malformed request is decided here, and it is a bad
         * parameter rather than an allocation failure - nothing was asked of
         * any allocator. */
        posted = false;
        if (PRTE_SUCCESS != (rc = prte_ras_base_spawn_alloc(jdata, &posted))) {
            if (PRTE_ERR_SILENT != rc) {
                PRTE_ERROR_LOG(rc);
            }
            rc = PRTE_ERR_BAD_PARAM;
            goto ANSWER_LAUNCH;
        }
        if (posted) {
            return;
        }

        if (!prte_dvm_ready) {
            pmix_pointer_array_add(prte_cache, jdata);
            return;
        }

        /* launch it */
        PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                             "%s plm:base:receive calling spawn",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        if (PRTE_SUCCESS != (rc = prte_plm.spawn(jdata))) {
            PRTE_ERROR_LOG(rc);
            goto ANSWER_LAUNCH;
        }
        break;


    ANSWER_LAUNCH:
        PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                             "%s plm:base:receive - error on launch: %d",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), rc));

        /* The requester's room number, unpacked ahead of the job object
         * (`found`), is its only handle on this request. Without it,
         * pmix_server_launch_resp() cannot match the response to anything and
         * drops it, leaving the requester (e.g., prun) waiting for a
         * completion that will never come - so it travels outside the job
         * object, and a job object that fails to unpack is still answered. */

        /* release the launch proxy procID if we retrieved one */
        if (NULL != nptr) {
            PMIX_PROC_RELEASE(nptr);
            nptr = NULL;
        }

        /* if we unpacked a job object and never handed it to anyone - a
         * malformed request, an unknown session, a rejected ownership check -
         * then we are the only holder and it would otherwise leak */
        if (own_jdata && NULL != jdata) {
            PMIX_RELEASE(jdata);
            jdata = NULL;
            own_jdata = false;
        } else if (NULL != jdata) {
            /* refused after its session and its parent took it */
            prte_plm_base_unlink_job(jdata);
        }

        /* setup the response */
        PMIX_DATA_BUFFER_CREATE(answer);

        /* Pack the error code to be returned. The requester hands this
         * straight to PMIx (see pmix_server_notify_spawn), and every other
         * producer of a spawn response passes a PMIx status, so convert out
         * of PRRTE's numbering scheme here - the two overlap, so an
         * unconverted code arrives at the tool as some other, real error. */
        ret = prte_pmix_convert_rc(rc);
        rc = PMIx_Data_pack(NULL, answer, &ret, 1, PMIX_INT32);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }

        /* pack an invalid jobid */
        PMIX_LOAD_NSPACE(job, NULL);
        rc = PMIx_Data_pack(NULL, answer, &job, 1, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }

        /* pack the room number of the request, if we were able to recover it */
        if (found) {
            rc = PMIx_Data_pack(NULL, answer, &room, 1, PMIX_INT);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
        }

        /* send the response back to the sender */
        PRTE_RML_RELIABLE_SEND(ret, sender->rank, answer, PRTE_RML_TAG_LAUNCH_RESP);
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            PMIX_DATA_BUFFER_RELEASE(answer);
        }
        break;


    case PRTE_PLM_UPDATE_PROC_STATE:
        pmix_output_verbose(5, prte_plm_base_framework.framework_output,
                            "%s plm:base:receive update proc state command from %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender));
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &job, &count, PMIX_PROC_NSPACE);
        while (PMIX_SUCCESS == rc) {
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                                "%s plm:base:receive got update_proc_state for job %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(job)));

            PMIX_LOAD_NSPACE(name.nspace, job);
            /* get the job object */
            jdata = prte_get_job_data_object(job);
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &vpid, &count, PMIX_PROC_RANK);
            while (PMIX_SUCCESS == rc) {
                if (PMIX_RANK_INVALID == vpid) {
                    /* flag indicates that this job is complete - move on */
                    break;
                }
                name.rank = vpid;
                /* unpack the pid */
                count = 1;
                rc = PMIx_Data_unpack(NULL, buffer, &pid, &count, PMIX_PID);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto CLEANUP;
                }
                /* unpack the state */
                count = 1;
                rc = PMIx_Data_unpack(NULL, buffer, &state, &count, PMIX_UINT32);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto CLEANUP;
                }
                /* unpack the exit code */
                count = 1;
                rc = PMIx_Data_unpack(NULL, buffer, &exit_code, &count, PMIX_INT32);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto CLEANUP;
                }
                /* unpack what it connected as */
                count = 1;
                rc = PMIx_Data_unpack(NULL, buffer, &conn, &count, PMIX_UINT8);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto CLEANUP;
                }

                PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                                     "%s plm:base:receive got update_proc_state for vpid %u pid %d state %s exit_code %d",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), vpid, (int)pid, prte_proc_state_to_str(state),
                                     (int) exit_code));

                if (NULL != jdata) {
                    /* get the proc data object */
                    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, vpid);
                    if (NULL == proc) {
                        report_unknown(sender, &name, "state update");
                    } else if (!from_host_daemon(sender, proc) || !pid_reportable(pid) ||
                        !prte_proc_state_reportable(state) || PRTE_CONN_TOOL < conn) {
                        report_refused(sender, &name, "state update");
                    } else {
                        /* NEVER update the proc state before activating the state
                         * machine - let the state cbfunc update it as it may need
                         * to compare this state against the prior proc state */
                        proc->pid = pid;
                        proc->exit_code = exit_code;
                        note_launch(proc, state, pid);
                        note_conn(jdata, proc, conn);
                        PRTE_ACTIVATE_PROC_STATE(&name, state);
                    }
                }
                /* get entry from next rank */
                rc = PMIx_Data_unpack(NULL, buffer, &vpid, &count, PMIX_PROC_RANK);
            }
            /* prepare for next job */
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &job, &count, PMIX_PROC_NSPACE);
        }
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
            PMIX_ERROR_LOG(rc);
            rc = prte_pmix_convert_status(rc);
        } else {
            rc = PRTE_SUCCESS;
        }
        break;

    case PRTE_PLM_READY_FOR_DEBUG_CMD:
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                            "%s plm:base:receive ready for debug command from %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender)));
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &job, &count, PMIX_PROC_NSPACE);
        while (PMIX_SUCCESS == rc) {
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                                "%s plm:base:receive got ready for debug for job %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(job)));

            PMIX_LOAD_NSPACE(name.nspace, job);
            /* get the job object - the job may already have completed, so
             * this is not necessarily an error, but we cannot process the
             * report without it */
            jdata = prte_get_job_data_object(job);
            debugging = false;
            if (NULL != jdata &&
                (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_STOP_ON_EXEC) ||
                 PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_STOP_IN_INIT) ||
                 PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_STOP_IN_APP))) {
                debugging = true;
            }
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &vpid, &count, PMIX_PROC_RANK);
            while (PMIX_SUCCESS == rc) {
                if (PMIX_RANK_INVALID == vpid) {
                    /* flag indicates that this job is complete - move on */
                    break;
                }
                name.rank = vpid;
                /* unpack the pid */
                count = 1;
                rc = PMIx_Data_unpack(NULL, buffer, &pid, &count, PMIX_PID);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto CLEANUP;
                }

                PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                     "%s plm:base:receive got ready for debug for vpid %u",
                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), vpid));

                /* get the proc data object - if the job itself is gone (it
                 * may have completed before this report arrived), there is
                 * nothing to record, but we must keep unpacking so the rest
                 * of the buffer stays parseable */
                if (NULL != jdata) {
                    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, vpid);
                    if (NULL == proc) {
                        report_unknown(sender, &name, "ready-for-debug");
                    } else if (!from_host_daemon(sender, proc) || !pid_reportable(pid)) {
                        report_refused(sender, &name, "ready-for-debug");
                    } else {
                        /* NEVER update the proc state before activating the state
                         * machine - let the state cbfunc update it as it may need
                         * to compare this state against the prior proc state */
                        proc->pid = pid;
                        if (debugging) {
                            jdata->num_ready_for_debug++;
                        }
                    }
                }
                /* get entry from next rank */
                rc = PMIx_Data_unpack(NULL, buffer, &vpid, &count, PMIX_PROC_RANK);
            }
            if (debugging && jdata->num_ready_for_debug == jdata->num_procs) {
                PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_READY_FOR_DEBUG);
            }
            /* prepare for next job */
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &job, &count, PMIX_PROC_NSPACE);
        }
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
            PMIX_ERROR_LOG(rc);
            rc = prte_pmix_convert_status(rc);
        } else {
            rc = PRTE_SUCCESS;
        }
        break;

    case PRTE_PLM_REGISTERED_CMD:
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                            "%s plm:base:receive registered command from %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender)));
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &job, &count, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        PMIX_LOAD_NSPACE(name.nspace, job);
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                            "%s plm:base:receive got registered for job %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(job)));
        /* get the job object */
        if (NULL == (jdata = prte_get_job_data_object(job))) {
            /* the job may be gone before its report arrives; nothing to record */
            name.rank = PMIX_RANK_WILDCARD;
            report_unknown(sender, &name, "report");
            goto CLEANUP;
        }
        count = 1;
        while (PRTE_SUCCESS == PMIx_Data_unpack(NULL, buffer, &vpid, &count, PMIX_PROC_RANK)) {
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                                 "%s plm:base:receive got registered for vpid %u",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), vpid));
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &conn, &count, PMIX_UINT8);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto CLEANUP;
            }
            proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, vpid);
            if (NULL == proc) {
                name.rank = vpid;
                report_unknown(sender, &name, "registration");
            } else if (!from_host_daemon(sender, proc) || PRTE_CONN_TOOL < conn) {
                report_refused(sender, &proc->name, "registration");
            } else {
                note_conn(jdata, proc, conn);
                proc->state = PRTE_PROC_STATE_REGISTERED;
                jdata->num_reported++;
            }
            count = 1;
        }
        /* a job being ended for mixing types does not move on */
        if (jdata->num_reported == jdata->num_procs && PRTE_CONN_MIXED != jdata->conn_type) {
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_REGISTERED);
        }
        break;

    case PRTE_PLM_TOOL_DEPARTED_CMD:
        /* The partner of TOOL_ATTACHED above. A daemon other than the master
         * holds no job object for a tool that connected to it, so it cannot
         * retire one - it tells us instead, and we drive the tool's proc into
         * TERMINATED here. Vet the namespace before doing so: the daemon is
         * reporting a peer it could not identify beyond "not a client of
         * mine", and acting on one that turns out to be an application job
         * would terminate that job. Nothing is wrong with a namespace we no
         * longer know - the DVM may already have discarded it - so that is
         * not an error either. */
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &name, &count, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                             "%s plm:base:receive tool %s departed (reported by %s)",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&name),
                             PRTE_NAME_PRINT(sender)));
        jdata = prte_get_job_data_object(name.nspace);
        if (NULL != jdata && PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
            PRTE_ACTIVATE_PROC_STATE(&name, PRTE_PROC_STATE_TERMINATED);
        }
        break;

    case PRTE_PLM_ABORT_PROC_CMD:
        /* A client of the sender asked for this proc, which is on some other
         * node, to be aborted, and the sender has checked that it may. It is
         * a request and not a report on the proc, so it need not come from
         * the proc's own daemon. */
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &name, &count, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &exit_code, &count, PMIX_INT32);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                             "%s plm:base:receive abort of %s with status %d requested through %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&name),
                             (int) exit_code, PRTE_NAME_PRINT(sender)));
        proc = prte_get_proc_object(&name);
        if (NULL == proc) {
            /* its job may have ended while this was on its way */
            report_unknown(sender, &name, "abort request");
            break;
        }
        proc->exit_code = exit_code;
        PRTE_ACTIVATE_PROC_STATE(&proc->name, PRTE_PROC_STATE_CALLED_ABORT);
        break;

    case PRTE_PLM_JOB_CANCELLED_CMD:
        /* A client of the sender asked for this job to be ended, and the
         * sender has checked that it may and is seeing to it. What the job is
         * reported to have ended with is decided here */
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &job, &count, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        jdata = prte_get_job_data_object(job);
        if (NULL != jdata) {
            /* else it ended while this was on its way */
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_CANCELLED,
                                    PRTE_ATTR_LOCAL, true);
        }
        break;

    case PRTE_PLM_LOCAL_LAUNCH_COMP_CMD:
        PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                            "%s plm:base:receive local launch complete command from %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender)));
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &job, &count, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto CLEANUP;
        }
        PMIX_LOAD_NSPACE(name.nspace, job);
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                            "%s plm:base:receive got local launch complete for job %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(job)));
        /* get the job object */
        if (NULL == (jdata = prte_get_job_data_object(job))) {
            /* the job may be gone before its report arrives; nothing to record */
            name.rank = PMIX_RANK_WILDCARD;
            report_unknown(sender, &name, "report");
            goto CLEANUP;
        }
        count = 1;
        while (PRTE_SUCCESS == PMIx_Data_unpack(NULL, buffer, &vpid, &count, PMIX_PROC_RANK)) {
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                                 "%s plm:base:receive got local launch complete for vpid %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_VPID_PRINT(vpid)));
            proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, vpid);
            /* unpack the pid */
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &pid, &count, PMIX_PID);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto CLEANUP;
            }
            /* unpack the state */
            count = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &state, &count, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto CLEANUP;
            }
            PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                                 "%s plm:base:receive got local launch complete for vpid %u state %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), vpid,
                                 prte_proc_state_to_str(state)));
            /* if the child failed to start, unpack its exit code */
            exit_code = 0;
            if (PRTE_PROC_STATE_RUNNING != state) {
                count = 1;
                rc = PMIx_Data_unpack(NULL, buffer, &exit_code, &count, PMIX_INT32);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto CLEANUP;
                }
            }
            count = 1;
            if (NULL == proc) {
                name.rank = vpid;
                report_unknown(sender, &name, "launch report");
                continue;
            }
            if (!from_host_daemon(sender, proc) || !pid_reportable(pid) ||
                !prte_proc_state_reportable(state)) {
                report_refused(sender, &proc->name, "launch report");
                continue;
            }
            proc->pid = pid;
            pidval.type = PMIX_PID;
            pidval.data.pid = pid;
            /* store the PID for later retrieval */
            rc = PMIx_Store_internal(&proc->name, PMIX_PROC_PID, &pidval);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
            if (PRTE_PROC_STATE_RUNNING != state) {
                proc->exit_code = exit_code;
            }
            proc->state = state;
            note_launch(proc, state, pid);
            jdata->num_launched++;
        }
        /* record that we heard back from a daemon during app launch */
        jdata->num_daemons_reported++;
        found = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_SHOW_PROGRESS);
        if (found) {
            if (0 == jdata->num_daemons_reported % 100 ||
                jdata->num_daemons_reported == prte_process_info.num_daemons) {
                PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_REPORT_PROGRESS);
            }
        }
        if (1 == jdata->num_launched) {
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_STARTED);
        }
        if (jdata->num_launched == jdata->num_procs) {
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_RUNNING);
        }
        break;

    default:
        /* a command this daemon has no handler for is dropped: it says
         * nothing about any state the DVM holds */
        pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                            "%s plm:base:receive unknown command %u from %s dropped",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (unsigned) command,
                            PRTE_NAME_PRINT(sender));
        rc = PRTE_SUCCESS;
        break;
    }

CLEANUP:
    /* see if an error occurred - if so, wakeup the HNP so we can exit */
    if (PRTE_PROC_IS_MASTER && PRTE_SUCCESS != rc) {
        jdata = NULL;
        PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_FORCED_EXIT);
    }

    PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                         "%s plm:base:receive done processing commands",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
}

