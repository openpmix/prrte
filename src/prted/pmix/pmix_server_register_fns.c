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
 * Copyright (c) 2014      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2017-2020 IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2024      Triad National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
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
#include <fcntl.h>
#include <pmix_server.h>

#include "prte_stdint.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/util/error.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "types.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/rmaps/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/util/name_fns.h"
#include "src/util/session_dir.h"

#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"

/* caddy for carrying a registration through its asynchronous
 * completion chain */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_info_t *pinfo;
    size_t ninfo;
    pmix_op_cbfunc_t cbfunc;
    void *cbdata;
    pmix_status_t status;
    prte_job_t *jdata;
} prte_pmix_reg_caddy_t;
static void regcon(prte_pmix_reg_caddy_t *p)
{
    p->pinfo = NULL;
    p->ninfo = 0;
    p->cbfunc = NULL;
    p->cbdata = NULL;
    p->status = PMIX_SUCCESS;
    p->jdata = NULL;
}
static void regdes(prte_pmix_reg_caddy_t *p)
{
    if (NULL != p->pinfo) {
        PMIX_INFO_FREE(p->pinfo, p->ninfo);
    }
    if (NULL != p->jdata) {
        PMIX_RELEASE(p->jdata);
    }
}
static PMIX_CLASS_INSTANCE(prte_pmix_reg_caddy_t, pmix_object_t, regcon, regdes);

/* the registration has completed and PMIx has handed it back on ITS
 * progress thread; regcbfunc shifted us here.  Invoke the caller's callback
 * on the PRRTE progress thread and clean up. */
static void _nspace_reg_done(int sd, short args, void *cbdata)
{
    prte_pmix_reg_caddy_t *cd = (prte_pmix_reg_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* Mark the job registered only now that PMIx actually holds it.  This
     * is what dmodex_req()'s wildcard arm reads to decide that a job-level
     * key it is being asked for is one we do not have, rather than one we
     * have not published yet - so it has to mean "PMIx has our answer",
     * not "we have finished assembling it". */
    if (PMIX_SUCCESS == cd->status && NULL != cd->jdata) {
        prte_set_bool_attribute(&cd->jdata->attributes, PRTE_JOB_NSPACE_REGISTERED, PRTE_ATTR_LOCAL, true);
    }

    if (NULL != cd->cbfunc) {
        cd->cbfunc(cd->status, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

static void regcbfunc(pmix_status_t status, void *cbdata)
{
    prte_pmix_reg_caddy_t *cd = (prte_pmix_reg_caddy_t *) cbdata;

    /* this executes on the PMIx progress thread - shift to our
     * event base before continuing */
    cd->status = status;
    prte_event_set(prte_event_base, &cd->ev, -1, PRTE_EV_WRITE, _nspace_reg_done, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&cd->ev, PRTE_EV_WRITE, 1);
}

/* Nothing waits to hear that PMIx has let go of a proc that had ended */
static void ended_client_done(pmix_status_t status, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(status, cbdata);
}

/* how many of the job's procs here have yet to end */
static int count_unended(prte_job_t *jdata)
{
    prte_proc_t *pptr;
    int i, count = 0;

    for (i = 0; i < prte_local_children->size; i++) {
        pptr = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
        if (NULL != pptr && PMIX_CHECK_NSPACE(jdata->nspace, pptr->name.nspace) &&
            PRTE_PROC_STATE_UNTERMINATED > pptr->state) {
            ++count;
        }
    }
    return count;
}

/* stuff proc attributes for sending back to a proc. The
 * registration completes asynchronously: a PRTE_SUCCESS return
 * means the provided callback will be invoked (on the PRRTE
 * progress thread) when the registration is done; an error
 * return means the callback will never fire */
int prte_pmix_server_register_nspace(prte_job_t *jdata,
                                     pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    int rc;
    prte_proc_t *pptr;
    int i, k, n;
    void *info, *pmap, *iarray;
    prte_info_item_t *kv;
    prte_node_t *node;
    pmix_rank_t vpid;
    char **list, **procs, **micro, *tmp, *regex;
    prte_job_map_t *map;
    prte_app_context_t *app;
    uid_t uid;
    gid_t gid;
    pmix_list_t *cache;
    hwloc_obj_t machine;
    pmix_proc_t pproc, *parentproc = NULL, *procptr;
    pmix_status_t ret;
    pmix_info_t devinfo[2];
    prte_pmix_reg_caddy_t *cd;
    pmix_list_t local_procs, members;
    prte_namelist_t *nm;
    size_t nmsize;
    prte_pmix_server_pset_t *pset, *psptr;
    pmix_cpuset_t cpuset;
    uint32_t ui32, *ui32_ptr;
    pmix_data_array_t *devarray;
    uint32_t nodesize;
    pmix_device_distance_t *distances;
    size_t ndist;
    pmix_topology_t topo;
    prte_job_t *parent = NULL;
    pmix_data_array_t darray, lparray;
    bool flag, newpset, rejoined;
    prte_attr_state_t astate;
    int nlocal;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s register nspace for %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(jdata->nspace));

    /* Everything below is assembled by walking the job's map, and a job
     * object outlives its map: the map is released when the job completes
     * and the object itself not until cleanup_job, a later event.  A caller
     * that reaches us in between would dereference a NULL map here.  The
     * caller that can hit that window - the wildcard direct-modex arm of
     * dmodex_req() - screens for it itself, because it owes its client an
     * answer rather than merely a survival; this is the backstop for the
     * rest. */
    if (NULL == jdata->map) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        return PRTE_ERR_NOT_FOUND;
    }

    /* A job that has grown and is not an update of what PMIx holds is one it
     * is given whole: we either had finished with the job and are taking it
     * up again, or never held it */
    rejoined = prte_get_attribute(&jdata->attributes, PRTE_JOB_GROW_RANK, NULL, PMIX_UINT32) &&
               !PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_NSPACE_UPDATE);

    /* setup the info list */
    PMIX_INFO_LIST_START(info);
    if (NULL == info) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    /* who this job's clients run as here - its owner when this daemon
     * starts them as the owner, else ourselves. PMIx refuses a client that
     * connects as anyone other than the user it was registered with. A job
     * that may not run here has no clients here, and keeps our own */
    {
        bool change;

        if (PRTE_SUCCESS != prte_pmix_server_job_run_as(jdata, &uid, &gid, &change)) {
            uid = geteuid();
            gid = getegid();
        }
    }
    topo.source = "hwloc";

    /* pass the session ID. PMIx requires it (Standard v4.0 on) and cannot
     * work it out: without it the job's session values are held as the
     * job's alone and cannot be revised. Every job bound to a session
     * carries it - prte_set_job_session() records it */
    ui32_ptr = &ui32;
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_SESSION_ID, (void **) &ui32_ptr,
                           PMIX_UINT32)) {
        PMIX_INFO_LIST_ADD(ret, info, PMIX_SESSION_ID, &ui32, PMIX_UINT32);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_INFO_LIST_RELEASE(info);
            rc = prte_pmix_convert_status(ret);
            return rc;
        }
    }

    /* jobid */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_JOBID, jdata->nspace, PMIX_STRING);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_INFO_LIST_RELEASE(info);
        rc = prte_pmix_convert_status(ret);
        return rc;
    }

    /* the job's owner, when the HNP knows it - PMIx decides who may access
     * the job's data by it. Without one, PMIx falls back to the user the
     * job's local clients are registered with, and on a node with none of
     * them to our own user */
    {
        uint32_t ownid, *ownptr = &ownid;

        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, (void **) &ownptr,
                               PMIX_UINT32)) {
            PMIX_INFO_LIST_ADD(ret, info, PMIX_USERID, &ownid, PMIX_UINT32);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_INFO_LIST_RELEASE(info);
                return prte_pmix_convert_status(ret);
            }
#ifdef PMIX_USER_GRPIDS
            /* and the groups the owner belongs to. PMIx never looks them
             * up: these are what it judges the owner by, so they are looked
             * up afresh for each job */
            {
                pmix_data_array_t *ugids = NULL;

                ret = prte_pmix_server_owner_groups((uid_t) ownid, &ugids);
                if (PMIX_SUCCESS == ret && NULL != ugids) {
                    PMIX_INFO_LIST_ADD(ret, info, PMIX_USER_GRPIDS, ugids, PMIX_DATA_ARRAY);
                    PMIX_DATA_ARRAY_FREE(ugids);
                }
                if (PMIX_SUCCESS != ret) {
                    PMIX_ERROR_LOG(ret);
                    PMIX_INFO_LIST_RELEASE(info);
                    return prte_pmix_convert_status(ret);
                }
            }
#endif
        }
        if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, (void **) &ownptr,
                               PMIX_UINT32)) {
            PMIX_INFO_LIST_ADD(ret, info, PMIX_GRPID, &ownid, PMIX_UINT32);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_INFO_LIST_RELEASE(info);
                return prte_pmix_convert_status(ret);
            }
        }
    }

    /* offset */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_NPROC_OFFSET, &jdata->offset, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_INFO_LIST_RELEASE(info);
        rc = prte_pmix_convert_status(ret);
        return rc;
    }

    /* check for cached values to add to the job info */
    cache = NULL;
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE, (void **) &cache, PMIX_POINTER)
        && NULL != cache) {
        while (NULL != (kv = (prte_info_item_t *) pmix_list_remove_first(cache))) {
            /* the xfer copies the value, so we are done with the item
             * regardless of whether it succeeded */
            PMIX_INFO_LIST_XFER(ret, info, &kv->info);
            PMIX_RELEASE(kv);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_INFO_LIST_RELEASE(info);
                prte_remove_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE);
                PMIX_RELEASE(cache);
                rc = prte_pmix_convert_status(ret);
                return rc;
            }
        }
        prte_remove_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE);
        PMIX_RELEASE(cache);
    }

    /* assemble the node and proc map info */
    list = NULL;
    procs = NULL;
    map = jdata->map;
    PMIX_LOAD_NSPACE(pproc.nspace, jdata->nspace);
    PMIX_CONSTRUCT(&local_procs, pmix_list_t);
    for (i = 0; i < map->nodes->size; i++) {
        if (NULL != (node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, i))) {
            micro = NULL;
            tmp = NULL;
            vpid = PMIX_RANK_VALID;
            ui32 = 0;
            PMIx_Argv_append_nosize(&list, node->name);
            /* assemble all the ranks for this job that are on this node */
            for (k = 0; k < node->procs->size; k++) {
                if (NULL != (pptr = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, k))) {
                    if (PMIX_CHECK_NSPACE(jdata->nspace, pptr->name.nspace)) {
                        PMIx_Argv_append_nosize(&micro, PRTE_VPID_PRINT(pptr->name.rank));
                        if (pptr->name.rank < vpid) {
                            vpid = pptr->name.rank;
                        }
                        ++ui32;
                    }
                    if (PRTE_PROC_MY_NAME->rank == node->daemon->name.rank) {
                        /* track all procs on our node */
                        nm = PMIX_NEW(prte_namelist_t);
                        PMIX_LOAD_PROCID(&nm->name, pptr->name.nspace, pptr->name.rank);
                        pmix_list_append(&local_procs, &nm->super);
                        if (PMIX_CHECK_NSPACE(jdata->nspace, pptr->name.nspace) &&
                            PRTE_PROC_STATE_UNTERMINATED > pptr->state) {
                            /* Go ahead and register this client.  Not one
                             * that has already ended: that happens only when
                             * a running job is registered again because it
                             * grew, and PMIx has already been told this rank
                             * is gone - registering it again would bring it
                             * back as a participant in the job's
                             * collectives, which would then wait for it.
                             *
                             * Handing it no callback asks for the blocking form: PMIx runs the
                             * registration on its own progress thread and returns
                             * here when it is done, so the status below is the
                             * registration's own and the rank is on record before
                             * the register_nspace at the bottom tells PMIx how
                             * many to expect. */
                            ret = PMIx_server_register_client(&pptr->name, uid, gid,
                                                              (void*)pptr, NULL, NULL);
                            /* A rank we already hold is not a failure - it is
                             * the state we wanted.  A daemon registers a given
                             * namespace once (dmodex_req()'s wildcard arm is
                             * what keeps that true), but "once" is not "once
                             * successfully": the failure exit below abandons
                             * this loop with the ranks ahead of it already
                             * registered and the job never marked registered,
                             * so a later wildcard get re-runs the whole
                             * registration and meets every one of them again.
                             * PMIx must refuse a second add of a rank - a
                             * duplicate entry in its rank list puts that list
                             * permanently past nlocalprocs, so all_registered
                             * is never set and every collective involving the
                             * namespace hangs - and reports it as a hard
                             * error, so treating it as fatal here would fail a
                             * registration that is in fact fine.  A PMIx that
                             * updates a rank registered again says so with
                             * PMIX_UPDATED instead. */
                            if (PMIX_ERR_DUPLICATE_KEY == ret) {
                                ret = PMIX_SUCCESS;
                            }
#ifdef PMIX_UPDATED
                            if (PMIX_UPDATED == ret) {
                                ret = PMIX_SUCCESS;
                            }
#endif
                            if (PMIX_SUCCESS != ret && PMIX_OPERATION_SUCCEEDED != ret) {
                                /* Anything else means our own PMIx server will
                                 * refuse this proc's PMIx_Init, so forking it
                                 * would only move the failure to where nobody
                                 * can read it: the application sees an obscure
                                 * error some way downstream of a launch that
                                 * appeared to succeed.  Fail the registration
                                 * instead.  The launch path (job_reg_join, in
                                 * odls) turns that into NEVER_LAUNCHED, which is
                                 * what it is. */
                                PMIX_ERROR_LOG(ret);
                                PMIx_Argv_free(micro);
                                micro = NULL;
                                PMIX_INFO_LIST_RELEASE(info);
                                rc = prte_pmix_convert_status(ret);
                                goto errout;
                            }
                        } else if (rejoined &&
                                   PMIX_CHECK_NSPACE(jdata->nspace, pptr->name.nspace)) {
                            /* One that has ended, in a namespace PMIx forgot
                             * when the last proc here ended and is now being
                             * given again. It would take a request for this
                             * proc's data for one that came ahead of the
                             * proc, and hold it. So let it know the proc and
                             * then that it has gone, which is what it is told
                             * of any other. The two and the registration
                             * below are taken in the order they are made. */
                            ret = PMIx_server_register_client(&pptr->name, uid, gid,
                                                              (void*)pptr, NULL, NULL);
                            if (PMIX_SUCCESS != ret && PMIX_OPERATION_SUCCEEDED != ret) {
                                PMIX_ERROR_LOG(ret);
                            } else {
                                PMIx_server_deregister_client(&pptr->name, ended_client_done,
                                                              NULL);
                            }
                        }
                    }
                }
            }
            /* assemble the rank/node map */
            if (NULL != micro) {
                tmp = PMIx_Argv_join(micro, ',');
                PMIx_Argv_free(micro);
                PMIx_Argv_append_nosize(&procs, tmp);
            }
            /* construct the node info array */
            PMIX_INFO_LIST_START(iarray);
            if (NULL == iarray) {
                PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                if (NULL != tmp) {
                    free(tmp);
                }
                PMIX_INFO_LIST_RELEASE(info);
                rc = PRTE_ERR_OUT_OF_RESOURCE;
                goto errout;
            }
            /* start with the hostname */
            PMIX_INFO_LIST_ADD(ret, iarray, PMIX_HOSTNAME, node->name, PMIX_STRING);
            /* add any aliases */
            if (NULL != node->aliases) {
                regex = PMIx_Argv_join(node->aliases, ',');
                PMIX_INFO_LIST_ADD(ret, iarray, PMIX_HOSTNAME_ALIASES, regex, PMIX_STRING);
                free(regex);
            }
            /* pass the node ID */
            PMIX_INFO_LIST_ADD(ret, iarray, PMIX_NODEID, &node->index, PMIX_UINT32);
            /* Add node size. Widen it first: node->num_procs is a
             * prte_node_rank_t (uint16_t), so handing its address over as
             * PMIX_UINT32 makes PMIx read four bytes out of a two-byte
             * field. The extra two are the padding before node->procs -
             * PMIX_NEW does not zero its allocation - so the value the
             * client is told is num_procs with heap garbage in its upper
             * half.  Every proc on the node, a tool's too, as it has
             * always been told. */
            nodesize = (uint32_t) node->num_procs + (uint32_t) node->num_tool_procs;
            PMIX_INFO_LIST_ADD(ret, iarray, PMIX_NODE_SIZE, &nodesize, PMIX_UINT32);
            /* add local size for this job */
            PMIX_INFO_LIST_ADD(ret, iarray, PMIX_LOCAL_SIZE, &ui32, PMIX_UINT32);
            /* pass the local ldr */
            PMIX_INFO_LIST_ADD(ret, iarray, PMIX_LOCALLDR, &vpid, PMIX_PROC_RANK);
            /* add the local peers */
            if (NULL != tmp) {
                PMIX_INFO_LIST_ADD(ret, iarray, PMIX_LOCAL_PEERS, tmp, PMIX_STRING);
                free(tmp);
            }
            /* if oversubscribed, mark it */
            if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_OVERSUBSCRIBED)) {
                PMIX_INFO_LIST_ADD(ret, iarray, PMIX_NODE_OVERSUBSCRIBED, NULL, PMIX_BOOL);
            }
            /* Add to the overall payload.  The conversion is the one place
             * the adds above are answerable: an info list carries the first
             * failure any add onto it hit, and reports it here.  Without this
             * test the whole array goes in empty - not one key missing but
             * every key of every node - under a registration that reports
             * success. */
            PMIX_INFO_LIST_CONVERT(ret, iarray, &darray);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                PMIX_INFO_LIST_RELEASE(iarray);
                PMIX_INFO_LIST_RELEASE(info);
                rc = prte_pmix_convert_status(ret);
                goto errout;
            }
            PMIX_INFO_LIST_ADD(ret, info, PMIX_NODE_INFO_ARRAY, &darray, PMIX_DATA_ARRAY);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            PMIX_INFO_LIST_RELEASE(iarray);
        }
    }
    /* let the PMIx server generate the nodemap regex */
    if (NULL != list) {
        tmp = PMIx_Argv_join(list, ',');
        PMIx_Argv_free(list);
        list = NULL;
#if PRTE_PMIX_HAVE_REGEX2
        pmix_regex2_t nregex = PMIX_REGEX2_STATIC_INIT;
        if (PMIX_SUCCESS != (ret = PMIx_generate_regex2(tmp, NULL, 0, &nregex))) {
            PMIX_ERROR_LOG(ret);
            free(tmp);
            PMIX_INFO_LIST_RELEASE(info);
            rc = prte_pmix_convert_status(ret);
            goto errout;
        }
        free(tmp);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_NODE_MAP, &nregex, PMIX_REGEX2);
        PMIx_Regex2_destruct(&nregex);
#else
        if (PMIX_SUCCESS != (ret = PMIx_generate_regex(tmp, &regex))) {
            PMIX_ERROR_LOG(ret);
            free(tmp);
            PMIX_INFO_LIST_RELEASE(info);
            rc = prte_pmix_convert_status(ret);
            goto errout;
        }
        free(tmp);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_NODE_MAP, regex, PMIX_REGEX);
        free(regex);
#endif
    }

    /* let the PMIx server generate the procmap regex */
    if (NULL != procs) {
        tmp = PMIx_Argv_join(procs, ';');
        PMIx_Argv_free(procs);
        procs = NULL;
#if PRTE_PMIX_HAVE_REGEX2
        pmix_regex2_t pregex = PMIX_REGEX2_STATIC_INIT;
        if (PMIX_SUCCESS != (ret = PMIx_generate_regex2(tmp, NULL, 0, &pregex))) {
            PMIX_ERROR_LOG(ret);
            free(tmp);
            PMIX_INFO_LIST_RELEASE(info);
            rc = prte_pmix_convert_status(ret);
            goto errout;
        }
        free(tmp);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_PROC_MAP, &pregex, PMIX_REGEX2);
        PMIx_Regex2_destruct(&pregex);
#else
        if (PMIX_SUCCESS != (ret = PMIx_generate_ppn(tmp, &regex))) {
            PMIX_ERROR_LOG(ret);
            free(tmp);
            PMIX_INFO_LIST_RELEASE(info);
            rc = prte_pmix_convert_status(ret);
            goto errout;
        }
        free(tmp);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_PROC_MAP, regex, PMIX_REGEX);
        free(regex);
#endif
    }

    /* pass the number of nodes in the job */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_NUM_NODES, &map->num_nodes, PMIX_UINT32);

    /* univ size */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_UNIV_SIZE, &jdata->total_slots_alloc, PMIX_UINT32);

    /* job size */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_JOB_SIZE, &jdata->num_procs, PMIX_UINT32);

    /* number of apps in this job */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_JOB_NUM_APPS, &jdata->num_apps, PMIX_UINT32);

    /* max procs */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_MAX_PROCS, &jdata->total_slots_alloc, PMIX_UINT32);

    /* total available physical memory */
    machine = hwloc_get_next_obj_by_type(prte_hwloc_topology, HWLOC_OBJ_MACHINE, NULL);
    if (NULL != machine) {
        PMIX_INFO_LIST_ADD(ret, info, PMIX_AVAIL_PHYS_MEMORY, &machine->total_memory, PMIX_UINT64);
    }

    /* pass the mapping policy used for this job */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_MAPBY, prte_rmaps_base_print_mapping(jdata->map->mapping), PMIX_STRING);

    /* pass the ranking policy used for this job */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_RANKBY, prte_rmaps_base_print_ranking(jdata->map->ranking), PMIX_STRING);

    /* pass the binding policy used for this job */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_BINDTO, prte_hwloc_base_print_binding(jdata->map->binding), PMIX_STRING);

    /* tell the user what we did with FQDN */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_HOSTNAME_KEEP_FQDN, &prte_keep_fqdn_hostnames, PMIX_BOOL);

    /* pass the top-level session directory */
    PMIX_INFO_LIST_ADD(ret, info, PMIX_TMPDIR, prte_process_info.top_session_dir, PMIX_STRING);

    /* create and pass a job-level session directory */
    pproc.rank = PMIX_RANK_INVALID;
    rc = prte_session_dir(&pproc);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_INFO_LIST_RELEASE(info);
        rc = prte_pmix_convert_status(rc);
        goto errout;
    }
    // job session dir will have been stored in the jdata object
    PMIX_INFO_LIST_ADD(ret, info, PMIX_NSDIR, jdata->session_dir, PMIX_STRING);

    /* check for output directives.  Each of these is published with the
     * value it was given and omitted when nobody has set it - "off" and
     * "nobody said" are different answers, and only the first is ours to
     * state on the job's behalf. */
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_TAG_OUTPUT);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_TAG_OUTPUT, &flag, PMIX_BOOL);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_TAG_OUTPUT_DETAILED);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_TAG_DETAILED_OUTPUT, &flag, PMIX_BOOL);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_TAG_OUTPUT_FULLNAME);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_TAG_FULLNAME_OUTPUT, &flag, PMIX_BOOL);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_RANK_OUTPUT);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_RANK_OUTPUT, &flag, PMIX_BOOL);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_TIMESTAMP_OUTPUT);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_TIMESTAMP_OUTPUT, &flag, PMIX_BOOL);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_XML_OUTPUT);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_XML_OUTPUT, &flag, PMIX_BOOL);
    }
#ifdef PMIX_IOF_INHERIT
    /* Whether this job is to inherit the output forwarding of the job that
     * spawned it. PMIx asks this on the server the child's output ARRIVES
     * at, which need not be the one that processed the spawn, so the answer
     * has to travel with the job rather than with the spawn request - and
     * this is what carries it there. The mapper resolved it, subject to the
     * same inherit rule that governs mapping, ranking and binding.
     *
     * Sent only to say NO: absence means inherit, on both sides of the
     * interface, so a job with no opinion adds nothing to the wire. */
    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_NO_IOF_INHERIT)) {
        bool noinherit = false;
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_INHERIT, &noinherit, PMIX_BOOL);
    }
#endif
    tmp = NULL;
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_TO_FILE, (void **) &tmp, PMIX_STRING)
        && NULL != tmp) {
        PMIX_INFO_LIST_ADD(ret, info, PMIX_OUTPUT_TO_FILE, tmp, PMIX_STRING);
        free(tmp);
    }
    tmp = NULL;
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_TO_DIRECTORY, (void **) &tmp, PMIX_STRING)
        && NULL != tmp) {
        PMIX_INFO_LIST_ADD(ret, info, PMIX_OUTPUT_TO_DIRECTORY, tmp, PMIX_STRING);
        free(tmp);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_NOCOPY);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_OUTPUT_NOCOPY, &flag, PMIX_BOOL);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_FILE_PATTERN);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        /* PMIx expands the pattern when it opens the sink, so the flag has to
         * reach the nspace it will read the filename from */
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_FILE_PATTERN, &flag, PMIX_BOOL);
    }
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_MERGE_STDERR_STDOUT);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_MERGE_STDERR_STDOUT, &flag, PMIX_BOOL);
    }

    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_RAW_OUTPUT);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_IOF_OUTPUT_RAW, &flag, PMIX_BOOL);
    }

    // check for GPU directives
    astate = prte_get_bool_attribute(&jdata->attributes, PRTE_JOB_GPU_SUPPORT);
    if (PRTE_ATTR_NOT_SET != astate) {
        flag = (PRTE_ATTR_TRUE == astate);
        PMIX_INFO_LIST_ADD(ret, info, PMIX_GPU_SUPPORT, &flag, PMIX_BOOL);
    }

    /* for each app in the job, create an app-array */
    for (n = 0; n < jdata->apps->size; n++) {
        if (NULL == (app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n))) {
            continue;
        }
        PMIX_INFO_LIST_START(iarray);
        if (NULL == iarray) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
            PMIX_INFO_LIST_RELEASE(info);
            rc = PRTE_ERR_OUT_OF_RESOURCE;
            goto errout;
        }
        /* start with the app number */
        PMIX_INFO_LIST_ADD(ret, iarray, PMIX_APPNUM, &app->idx, PMIX_UINT32);
        /* add the app size */
        PMIX_INFO_LIST_ADD(ret, iarray, PMIX_APP_SIZE, &app->num_procs, PMIX_UINT32);
        /* add the app leader */
        PMIX_INFO_LIST_ADD(ret, iarray, PMIX_APPLDR, &app->first_rank, PMIX_PROC_RANK);
        /* add the wdir */
        PMIX_INFO_LIST_ADD(ret, iarray, PMIX_WDIR, app->cwd, PMIX_STRING);
        /* add the argv */
        tmp = PMIx_Argv_join(app->argv, ' ');
        PMIX_INFO_LIST_ADD(ret, iarray, PMIX_APP_ARGV, tmp, PMIX_STRING);
        free(tmp);
        /* add the pset name */
        tmp = NULL;
        if (prte_get_attribute(&app->attributes, PRTE_APP_PSET_NAME, (void **) &tmp, PMIX_STRING)
            && NULL != tmp) {
            PMIX_INFO_LIST_ADD(ret, iarray, PMIX_PSET_NAME, tmp, PMIX_STRING);
            /* Have we already recorded this one?  This function is not
             * called once per job: the wildcard arm of dmodex_req() calls it
             * again for a job-level key the local server does not hold, on
             * any daemon - including one hosting the job's procs - though
             * only until that arm marks the job registered.  The info arrays
             * below have to be rebuilt each time it does call us, but the
             * registry entry is a per-job fact, and appending it again both
             * duplicated the pset in every query answer and took a reference
             * on the job object that nothing would ever give back. */
            pset = NULL;
            PMIX_LIST_FOREACH(psptr, &prte_pmix_server_globals.psets,
                              prte_pmix_server_pset_t) {
                if (psptr->jdata == jdata && NULL != psptr->name &&
                    0 == strcmp(psptr->name, tmp)) {
                    pset = psptr;
                    break;
                }
            }
            if (NULL == pset) {
                pset = PMIX_NEW(prte_pmix_server_pset_t);
                pset->name = strdup(tmp);
                PMIX_RETAIN(jdata);
                pset->jdata = jdata;
                pmix_list_append(&prte_pmix_server_globals.psets, &pset->super);
                newpset = true;
            } else {
                newpset = false;
            }
            /* and its membership: the procs of every app of the job that
             * names this pset, as several apps may name the same one */
            PMIX_CONSTRUCT(&members, pmix_list_t);
            for (k = 0; k < jdata->procs->size; k++) {
                prte_app_context_t *papp;
                char *pname = NULL;
                bool member;

                pptr = (prte_proc_t*)pmix_pointer_array_get_item(jdata->procs, k);
                if (NULL == pptr) {
                    continue;
                }
                member = (app->idx == pptr->app_idx);
                if (!member &&
                    NULL != (papp = (prte_app_context_t *)
                             pmix_pointer_array_get_item(jdata->apps, pptr->app_idx)) &&
                    prte_get_attribute(&papp->attributes, PRTE_APP_PSET_NAME,
                                       (void **) &pname, PMIX_STRING) &&
                    NULL != pname) {
                    member = (0 == strcmp(pname, tmp));
                }
                free(pname);
                if (member) {
                    nm = PMIX_NEW(prte_namelist_t);
                    PMIX_LOAD_PROCID(&nm->name, pptr->name.nspace, pptr->name.rank);
                    pmix_list_append(&members, &nm->super);
                }
            }
            nmsize = pmix_list_get_size(&members);
            if (0 < nmsize) {
                PMIX_DATA_ARRAY_CONSTRUCT(&darray, nmsize, PMIX_PROC);
                procptr = (pmix_proc_t*)darray.array;
                k = 0;
                PMIX_LIST_FOREACH(nm, &members, prte_namelist_t) {
                    PMIX_LOAD_PROCID(&procptr[k], nm->name.nspace, nm->name.rank);
                    ++k;
                }
                PMIX_INFO_LIST_ADD(ret, iarray, PMIX_PSET_MEMBERS, &darray, PMIX_DATA_ARRAY);
                if (newpset) {
                    pset->num_members = nmsize;
                    pset->members = (pmix_proc_t *) malloc(nmsize * sizeof(pmix_proc_t));
                    memcpy(pset->members, procptr, nmsize * sizeof(pmix_proc_t));
                    // let the PMIx server know
                    ret = PMIx_server_define_process_set(pset->members, pset->num_members,
                                                         pset->name);
                    if (PMIX_SUCCESS != ret) {
                        PMIX_ERROR_LOG(ret);
                    }
                }
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
            }
            PMIX_LIST_DESTRUCT(&members);
            free(tmp);
        }
        /* add to the main payload - see the node array above for why the
         * conversion is checked */
        PMIX_INFO_LIST_CONVERT(ret, iarray, &darray);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            PMIX_INFO_LIST_RELEASE(iarray);
            PMIX_INFO_LIST_RELEASE(info);
            rc = prte_pmix_convert_status(ret);
            goto errout;
        }
        PMIX_INFO_LIST_ADD(ret, info, PMIX_APP_INFO_ARRAY, &darray, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        PMIX_INFO_LIST_RELEASE(iarray);
    }

    /* Get the parent job that spawned this one, if a *process* did.
     *
     * The proxy is not automatically that: a prterun-style launch records the
     * daemon itself, and a plain "prun ./app" records prun's own tool procID.
     * Neither is a parent process - a tool is not a member of a job and has no
     * procs to be spawned by - so PMIX_PARENT_ID must not be published for
     * either. An app reads that key to ask "was I spawned by another
     * application process?", and publishing prun's id answers yes to every
     * ordinary launch, which is how a program that branches on it (a spawned
     * child doing one thing, its parent another) ends up running the wrong
     * half of itself. The identical screen, and the reasoning, is in
     * prte_pmix_server_connection_spawned() (pmix_server_connect.c).
     *
     * PMIX_CHECK_NSPACE_STRICT, not PMIX_CHECK_NSPACE: the latter treats an
     * empty nspace on either side as a wildcard match, and this test must
     * answer only for the namespace it was actually given.
     */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY, (void **) &parentproc, PMIX_PROC)) {
        if (!PMIX_CHECK_NSPACE_STRICT(PRTE_PROC_MY_NAME->nspace, parentproc->nspace)) {
            parent = prte_get_job_data_object(parentproc->nspace);
        }
        if (NULL != parent && PRTE_FLAG_TEST(parent, PRTE_JOB_FLAG_TOOL)) {
            parent = NULL;
        }
        /* a tool holding an application process's name is still a tool -
         * see PRTE_JOB_NO_PARENT_PROC */
        if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_NO_PARENT_PROC)) {
            parent = NULL;
        }
        if (NULL == parent) {
            /* release it here: the tail of this function only releases it
             * when a parent was found, so every rejecting path must clean up
             * its own copy or the proc object leaks once per job launched
             */
            PMIX_PROC_RELEASE(parentproc);
            parentproc = NULL;
        }
    }

    /* for each proc in this job, create an object that
     * includes the info describing the proc so the recipient has a complete
     * picture. This allows procs to connect to each other without
     * any further info exchange, assuming the underlying transports
     * support it. We also pass all the proc-specific data here so
     * that each proc can lookup info about every other proc in the job */
    if (0 != prte_pmix_server_globals.generate_dist) {
        PMIX_INFO_LOAD(&devinfo[0], PMIX_DEVICE_TYPE, &prte_pmix_server_globals.generate_dist, PMIX_DEVTYPE);
        PMIX_INFO_LOAD(&devinfo[1], PMIX_HOSTNAME, NULL, PMIX_STRING);
    }

    for (n = 0; n < map->nodes->size; n++) {
        if (NULL == (node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, n))) {
            continue;
        }
        /* cycle across each proc on this node, passing all data that
         * varies by proc */
        for (i = 0; i < node->procs->size; i++) {
            if (NULL == (pptr = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, i))) {
                continue;
            }
            /* only consider procs from this job */
            if (!PMIX_CHECK_NSPACE(pptr->name.nspace, jdata->nspace)) {
                continue;
            }
            /* setup the proc map object */
            PMIX_INFO_LIST_START(pmap);
            if (NULL == pmap) {
                PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                PMIX_INFO_LIST_RELEASE(info);
                rc = PRTE_ERR_OUT_OF_RESOURCE;
                goto errout;
            }

            /* must start with rank */
            PMIX_INFO_LIST_ADD(ret, pmap, PMIX_RANK, &pptr->name.rank, PMIX_PROC_RANK);

            /* location, for local procs */
            if (NULL != pptr->cpuset) {
                /* provide the cpuset string for this proc */
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_CPUSET, pptr->cpuset, PMIX_STRING);
                /* let PMIx generate the locality string */
                PMIX_CPUSET_CONSTRUCT(&cpuset);
                cpuset.source = "hwloc";
                cpuset.bitmap = hwloc_bitmap_alloc();
                hwloc_bitmap_list_sscanf(cpuset.bitmap, pptr->cpuset);
                ret = PMIx_server_generate_locality_string(&cpuset, &tmp);
                if (PMIX_SUCCESS != ret) {
                    PMIX_ERROR_LOG(ret);
                    hwloc_bitmap_free(cpuset.bitmap);
                    PMIX_INFO_LIST_RELEASE(info);
                    PMIX_INFO_LIST_RELEASE(pmap);
                    rc = prte_pmix_convert_status(ret);
                    goto errout;
                }
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_LOCALITY_STRING, tmp, PMIX_STRING);
                free(tmp);
                /* Device distances, but only for a proc we host.
                 *
                 * These are computed against the topology of the node the
                 * proc runs on, and a daemon does not have one for any node
                 * but its own: PRRTE collects topologies at the HNP, and
                 * prte_util_decode_nidmap() hands every node in a daemon's
                 * pool a retained reference to that daemon's OWN topology,
                 * "always default to homogeneous as that is the most common
                 * scenario".  So computing this for a proc we do not host
                 * measures our hardware and labels it as that proc's -
                 * correct by accident on a homogeneous cluster and silently
                 * wrong on any other.  (The HNP is the exception, holding
                 * the real topology of every node, but answering there and
                 * nowhere else is a worse contract than not answering.)
                 *
                 * A get for someone else's is refused with NOT_SUPPORTED by
                 * dmodex_req(), rather than being left to fail as though the
                 * data were merely missing. */
                if (0 != prte_pmix_server_globals.generate_dist &&
                    PRTE_PROC_MY_NAME->rank == node->daemon->name.rank) {
                    /* compute the device distances for this proc */
                    topo.topology = node->topology->topo;
                    devinfo[1].value.data.string = node->name;
                    ret = PMIx_Compute_distances(&topo, &cpuset,
                                                 devinfo, 2, &distances, &ndist);
                    devinfo[1].value.data.string = NULL;
                    if (PMIX_SUCCESS == ret) {
                        if (4 < pmix_output_get_verbosity(prte_pmix_server_globals.output)) {
                            size_t f;
                            for (f=0; f < ndist; f++) {
                                pmix_output(0, "UUID: %s OSNAME: %s TYPE: %s MIND: %u MAXD: %u",
                                            distances[f].uuid, distances[f].osname,
                                            PMIx_Device_type_string(distances[f].type),
                                            distances[f].mindist, distances[f].maxdist);
                            }
                        }
                        darray.type = PMIX_DEVICE_DIST;
                        darray.array = distances;
                        darray.size = ndist;
                        PMIX_INFO_LIST_ADD(ret, pmap, PMIX_DEVICE_DISTANCES, &darray, PMIX_DATA_ARRAY);
                        PMIX_DEVICE_DIST_FREE(distances, ndist);
                    }
                }
                hwloc_bitmap_free(cpuset.bitmap);
            } else if (PRTE_PROC_MY_NAME->rank == node->daemon->name.rank) {
                /* the proc is not bound, and we are the daemon that will
                 * fork it, so we know that rather than merely not having
                 * been told */
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_LOCALITY_STRING, NULL, PMIX_STRING);
            }
            /* Nothing published for a remote proc with no cpuset: the launch
             * message scatters the bindings, so what we hold for a proc some
             * other daemon forks is nothing at all - and a NULL locality here
             * is a positive claim that it is unbound, which the receiver
             * cannot tell from silence.  A get for it falls through to
             * dmodex_req, which declines it for the same reason and asks the
             * daemon that does know. */
            if (PRTE_PROC_MY_NAME->rank == node->daemon->name.rank) {
                /* create and pass a proc-level session directory */
                rc = prte_session_dir(&pptr->name);
                if (PRTE_SUCCESS != rc) {
                    PRTE_ERROR_LOG(rc);
                    PMIX_INFO_LIST_RELEASE(info);
                    PMIX_INFO_LIST_RELEASE(pmap);
                    rc = prte_pmix_convert_status(rc);
                    goto errout;
                }
                pmix_asprintf(&tmp, "%s/%s", jdata->session_dir,
                                          PMIX_RANK_PRINT(pptr->name.rank));
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_PROCDIR, tmp, PMIX_STRING);
                free(tmp);
            }

            /* global/univ rank */
            vpid = pptr->name.rank + jdata->offset;
            PMIX_INFO_LIST_ADD(ret, pmap, PMIX_GLOBAL_RANK, &vpid, PMIX_PROC_RANK);

            /* parent ID, if we were spawned by a non-tool */
            if (NULL != parent) {
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_PARENT_ID, parentproc, PMIX_PROC);
            }

            /* appnum */
            PMIX_INFO_LIST_ADD(ret, pmap, PMIX_APPNUM, &pptr->app_idx, PMIX_UINT32);

            /* app rank */
            PMIX_INFO_LIST_ADD(ret, pmap, PMIX_APP_RANK, &pptr->app_rank, PMIX_PROC_RANK);

            /* local rank */
            if (PRTE_LOCAL_RANK_INVALID != pptr->local_rank) {
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_LOCAL_RANK, &pptr->local_rank, PMIX_UINT16);
            }

            /* node rank */
            if (PRTE_NODE_RANK_INVALID != pptr->node_rank) {
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_NODE_RANK, &pptr->node_rank, PMIX_UINT16);
            }

            /* node ID */
            PMIX_INFO_LIST_ADD(ret, pmap, PMIX_NODEID, &pptr->node->index, PMIX_UINT32);

            /* reincarnation number */
            ui32 = 0; // we are starting this proc for the first time
            PMIX_INFO_LIST_ADD(ret, pmap, PMIX_REINCARNATION, &ui32, PMIX_UINT32);

            if (map->num_nodes < prte_hostname_cutoff) {
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_HOSTNAME, pptr->node->name, PMIX_STRING);
            }

            /* the device this proc was mapped against, when it was mapped by
             * one. PRRTE cannot bind a process to a device the way it binds
             * to cpus - no such mechanism exists - so the assignment is only
             * worth making if the process can be told about it. The value is
             * the device's UUID rather than an index: a runtime's own device
             * numbering need not be the topology's (CUDA orders by speed
             * before bus by default), so an ordinal would name a different
             * device than the one we chose. The same UUID appears in the
             * PMIX_DEVICE_DISTANCES this process can query, which is what
             * lets it correlate the two. */
            devarray = NULL;
            if (prte_get_attribute(&pptr->attributes, PRTE_PROC_DEVICE_ID,
                                   (void **) &devarray, PMIX_DATA_ARRAY)) {
                /* the mapper read the UUIDs from a topology that may be
                 * another node's - for a proc we host, ours has the right
                 * ones */
                if (PRTE_PROC_MY_NAME->rank == node->daemon->name.rank) {
                    prte_rmaps_base_devices_localize(devarray, prte_hwloc_topology, node->name);
                }
                PMIX_INFO_LIST_ADD(ret, pmap, PMIX_DEVICE_ID, devarray, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_FREE(devarray);
            }
            /* see the node array above for why the conversion is checked */
            PMIX_INFO_LIST_CONVERT(ret, pmap, &darray);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                PMIX_INFO_LIST_RELEASE(pmap);
                PMIX_INFO_LIST_RELEASE(info);
                rc = prte_pmix_convert_status(ret);
                goto errout;
            }
            PMIX_INFO_LIST_ADD(ret, info, PMIX_PROC_INFO_ARRAY, &darray, PMIX_DATA_ARRAY);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            PMIX_INFO_LIST_RELEASE(pmap);
        }
    }
    if (NULL != parent) {
        PMIX_PROC_RELEASE(parentproc);
        parentproc = NULL;
    }
    if (0 != prte_pmix_server_globals.generate_dist) {
        PMIX_INFO_DESTRUCT(&devinfo[0]);
        PMIX_INFO_DESTRUCT(&devinfo[1]);
    }

    /* add the local procs, if they are defined */
    if (0 < (nmsize = pmix_list_get_size(&local_procs))) {
        pmix_proc_t *procs_tmp;
        PMIX_DATA_ARRAY_CONSTRUCT(&lparray, nmsize, PMIX_PROC);
        procs_tmp = (pmix_proc_t *) lparray.array;
        n = 0;
        PMIX_LIST_FOREACH(nm, &local_procs, prte_namelist_t)
        {
            PMIX_LOAD_PROCID(&procs_tmp[n], nm->name.nspace, nm->name.rank);
            ++n;
        }
        PMIX_INFO_LIST_ADD(ret, info, PMIX_LOCAL_PROCS, &lparray, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_DESTRUCT(&lparray);
    }
    PMIX_LIST_DESTRUCT(&local_procs);

    /* register it.  A failure here has to be caught: PMIx_Info_list_convert()
     * initializes the caller's array before anything can fail, so what an
     * unchecked failure hands PMIx is a registration carrying no info at all
     * - a job whose every job-level key is silently missing, reported to
     * nobody. */
    /* A job that has grown is registered again with everything it now is,
     * and PMIx is told that this is an update of the namespace it holds.
     * Its count of the job's procs here is then the ones still running plus
     * the ones it is about to be given - a proc that has ended has already
     * left that count, and would otherwise be waited for. The same goes for
     * a job we had finished with, though PMIx is given that one anew. */
    nlocal = rejoined ? count_unended(jdata) : (int) jdata->num_local_procs;
    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_NSPACE_UPDATE)) {
#if PRTE_PMIX_NSPACE_UPDATE
        flag = true;
        PMIX_INFO_LIST_ADD(ret, info, PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_INFO_LIST_RELEASE(info);
            return prte_pmix_convert_status(ret);
        }
        nlocal = count_unended(jdata);
#endif
        prte_remove_attribute(&jdata->attributes, PRTE_JOB_NSPACE_UPDATE);
    }

    PMIX_INFO_LIST_CONVERT(ret, info, &darray);
    PMIX_INFO_LIST_RELEASE(info);
    if (PMIX_SUCCESS != ret) {
        /* returns rather than joining the error tail below: by this point
         * both argv lists are freed, the local-proc list is destructed and
         * the proxy copy is released, so the tail would do each of them a
         * second time */
        PMIX_ERROR_LOG(ret);
        return prte_pmix_convert_status(ret);
    }

    /* our own copy of the job's owner and access list, from exactly what
     * PMIx is about to be told - see pmix_server_access.c */
    ret = prte_pmix_server_access_record(jdata, (pmix_info_t *) darray.array, darray.size);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        return prte_pmix_convert_status(ret);
    }

    /* do not block waiting for the registration - the callback
     * chain will thread-shift and then invoke the caller's callback
     * on our progress thread */
    cd = PMIX_NEW(prte_pmix_reg_caddy_t);
    cd->pinfo = (pmix_info_t *) darray.array;
    cd->ninfo = darray.size;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    /* held so the completion can mark it registered - the callers that do
     * not wait for us have no reason to keep the job alive for our sake */
    PMIX_RETAIN(jdata);
    cd->jdata = jdata;
    ret = PMIx_server_register_nspace(pproc.nspace, nlocal,
                                      cd->pinfo, cd->ninfo, regcbfunc, cd);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        rc = prte_pmix_convert_status(ret);
        /* the callback will never fire - releasing the caddy
         * also releases the info array */
        PMIX_RELEASE(cd);
        return rc;
    }
    return PRTE_SUCCESS;

errout:
    /* Every exit above is taken with the node and rank argv lists still
     * built, with the local-proc list holding one object per proc on this
     * node, and possibly with our own copy of the launch proxy in hand.
     * None of that is visible to the caller, so a failed registration
     * leaks all of it unless it is released here - once per job launched,
     * on a path that is rare but not unreachable. */
    if (NULL != list) {
        PMIx_Argv_free(list);
    }
    if (NULL != procs) {
        PMIx_Argv_free(procs);
    }
    if (NULL != parentproc) {
        PMIX_PROC_RELEASE(parentproc);
    }
    PMIX_LIST_DESTRUCT(&local_procs);
    return rc;
}

/* May a connecting tool take this rank of this namespace?  jdata is the
 * namespace's job, or NULL for a namespace not yet known.  Both the master's
 * own tool registration and its relay for a tool attached to another daemon
 * ask this, so both refuse the same attaches.
 *
 * A tool may take a rank a job already has - one started from a job script
 * inherits it - but may add one only to a tool's namespace: a tool's
 * departure retires its rank only there, so a rank added to an application
 * job would keep the job from ever completing.
 * PRTE_EXISTS reaches the tool as PMIX_ERR_EXISTS, and its PMIx_tool_init
 * fails - unless the refused name came from its environment, when PMIx
 * connects it again under a namespace of its own.
 *
 * The rank is a subscript into jdata->procs, whose index is an int. A rank
 * above INT_MAX - the sentinels among them - cannot be filed there at all,
 * and pmix_pointer_array_set_item() refused it without anyone checking, so
 * the proc was never found and the tool's job never retired. In a tool's
 * own namespace the rank is also the size the array grows to, so it is
 * held below prte_pmix_tool_rank_limit; in an application job it has to
 * be a rank the job already has, which bounds it already.
 *
 * A namespace we hold is also the job's owner's: whatever later asks who a
 * request came from by its namespace - the job a spawn belongs to, the
 * process a data-server request names - takes the joining tool for that
 * job, and what it does is done as that job's owner. So uid, the user the
 * tool's PMIx server established for its connection, must be one that may
 * act as the job's owner (prte_pmix_server_job_owner_permitted) - being on
 * the job's access list is not enough. A tool refused for that is told the
 * name exists, as for a rank it may not add, so one that took the name
 * from its environment is connected again under a namespace of its own.
 *
 * The scheduler's namespace is held by the scheduler alone, which holds no
 * job object here, so no tool may join it under any rank: a request in that
 * namespace is taken for the scheduler's (prte_pmix_server_is_scheduler). */
int prte_pmix_server_tool_may_join(const char *nspace, prte_job_t *jdata, pmix_rank_t rank,
                                   uid_t uid)
{
    if (PMIX_RANK_VALID <= rank || (pmix_rank_t) INT_MAX < rank) {
        return PRTE_ERR_BAD_PARAM;
    }
    if (prte_pmix_server_scheduler_nspace(nspace)) {
        return PRTE_EXISTS;
    }
    if (NULL != jdata && !prte_pmix_server_job_owner_permitted(uid, jdata)) {
        return PRTE_EXISTS;
    }
    if (NULL == jdata || PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        if (prte_pmix_server_globals.tool_rank_limit <= rank) {
            return PRTE_ERR_BAD_PARAM;
        }
        return PRTE_SUCCESS;
    }
    if (NULL == pmix_pointer_array_get_item(jdata->procs, rank)) {
        return PRTE_EXISTS;
    }
    return PRTE_SUCCESS;
}

/* May a connecting tool that named itself take this namespace?  jdata is
 * the namespace's job, or NULL for one not yet known.  The DVM's own names
 * - "base@N" - are the DVM's to hand out: a job is given one when its
 * request arrives but is entered in prte_job_data only when it reaches
 * INIT, and a tool that took the name meanwhile left the job unable to
 * register.  So a tool may name itself into that family only to join a job
 * that is already there; one asking for a name the DVM has not yet handed
 * out is told it exists, which sends a tool that took the name from its
 * environment back under a namespace of its own.  A name the DVM assigns
 * a tool is not asked about. */
int prte_pmix_server_tool_may_name(const char *nspace, const prte_job_t *jdata)
{
    if (NULL == jdata && prte_plm_base_dvm_nspace(nspace)) {
        return PRTE_EXISTS;
    }
    return PRTE_SUCCESS;
}

/* Record a tool that joins a job we already hold. A tool's namespace may
 * be shared by several tools of different ranks, connected through any of
 * the DVM's daemons, and lasts until the last of them departs - so each has
 * to be counted, or the first to go takes the job with it. One that left
 * and is back is counted as present again. An application job's processes
 * are its own: a tool takes the place of one (prte_pmix_server_tool_may_join)
 * and changes nothing here. The node is where the tool connected, or NULL
 * if that is not known. */
int prte_pmix_server_tool_joined(prte_job_t *jdata, const pmix_proc_t *tool, pid_t pid,
                                 prte_node_t *node)
{
    prte_app_context_t *app;
    prte_proc_t *proc;

    if (!PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        return PRTE_SUCCESS;
    }
    if (0 < jdata->num_terminated && jdata->num_terminated == jdata->num_procs) {
        /* the last of its tools has gone and the job is on its way out:
         * leave the counts its completion is judged by alone */
        return PRTE_SUCCESS;
    }
    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, tool->rank);
    if (NULL == proc) {
        proc = PMIX_NEW(prte_proc_t);
        if (NULL == proc) {
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        PMIX_XFER_PROCID(&proc->name, tool);
        if (PMIX_SUCCESS != pmix_pointer_array_set_item(jdata->procs, tool->rank, proc)) {
            PMIX_RELEASE(proc);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        jdata->num_procs++;
        if (NULL != app) {
            app->num_procs++;
            if (tool->rank < app->first_rank) {
                app->first_rank = tool->rank;
            }
        }
    } else if (PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_RECORDED)) {
        /* its departure was counted (prte_state_base_track_procs) */
        PRTE_FLAG_UNSET(proc, PRTE_PROC_FLAG_RECORDED);
        jdata->num_terminated--;
        if (NULL != app) {
            app->num_terminated--;
        }
    } else {
        /* already here */
        return PRTE_SUCCESS;
    }
    proc->pid = pid;
    proc->state = PRTE_PROC_STATE_RUNNING;
    /* the node backpointer is borrowed, not retained */
    proc->node = node;
    return PRTE_SUCCESS;
}

/* Record a tool's job: the job object PRRTE tracks the tool by, and
 * retires when it departs.
 *
 * Nothing is registered with PMIx for it. PRRTE knows nothing of a tool's
 * job beyond what the tool says, and the tool library sets the well-known
 * values for itself - job size, local rank, hostname and the rest. PMIx
 * also counts a namespace the host registers while it decides on a tool
 * that named itself as a job of the host's, and refuses the tool, so a
 * tool cannot take over a job of that name that the host starts
 * meanwhile. */
int prte_pmix_server_register_tool(prte_pmix_server_req_t *cd)
{
    int rc;
    prte_job_t *jdata, *dmns;
    prte_app_context_t *app;
    prte_proc_t *proc, *dproc;
    prte_node_t *node;

    // see if we already did this
    jdata = prte_get_job_data_object(cd->target.nspace);
    rc = prte_pmix_server_tool_may_join(cd->target.nspace, jdata, cd->target.rank, cd->uid);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }

    // find the node it is on - the tool is on our node, and our node is
    // whichever one carries our own daemon proc. Our vpid is not a subscript
    // into the node pool: the pool is indexed by node identity, and in a DVM
    // that has shrunk the two diverge (a departed daemon's vpid is retired,
    // its node's pool slot is not).
    node = NULL;
    dmns = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    if (NULL != dmns) {
        dproc = (prte_proc_t *) pmix_pointer_array_get_item(dmns->procs,
                                                            PRTE_PROC_MY_NAME->rank);
        if (NULL != dproc) {
            node = dproc->node;
        }
    }

    if (NULL != jdata) {
        // we did - but perhaps not for this rank
        return prte_pmix_server_tool_joined(jdata, &cd->target, cd->pid, node);
    }

    /* The tool's rank is its own to choose, and it is not always zero - PMIx
     * lets a tool self-assign both halves of its identity, and _toolconn()
     * only defaults the rank when none was given.  The proc object built
     * below has to carry that rank and sit at that subscript, because
     * everything that later looks the tool up indexes jdata->procs by rank:
     * in particular prte_state_base_track_procs(), which is what retires the
     * tool's job when it departs.  Filed at zero, a tool with any other rank
     * was never found there, so its namespace never terminated - and with
     * it, the inheritance disposition of any allocation it had reserved.
     * prte_pmix_server_tool_may_join() above has already screened it. */

    // create a job tracker for it
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, cd->target.nspace);
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
    /* remember who ran this tool - a tool's namespace lasts only as long as
     * the command, so the user is the durable half of its identity and is
     * what lets a later command of theirs reach an allocation this one made */
    jdata->uid = cd->uid;
    jdata->gid = cd->gid;
    /* If this fails the job never entered the array, so nothing else will
     * ever release it and the nspace we would go on to register is one no
     * lookup can reach.  It fails for an nspace PRRTE will not accept -
     * an empty one, which is what a tool that sent PMIX_NSPACE carrying no
     * string leaves in cd->target - so this is reachable from the wire. */
    rc = prte_set_job_data_object(jdata);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_RELEASE(jdata);
        return rc;
    }
    app = PMIX_NEW(prte_app_context_t);
    /* The command line is optional and it comes from the connecting process:
     * PMIx sends PMIX_CMD_LINE only when it could read its own argv (it
     * cannot on a system where /proc is absent or the sysctl is refused),
     * and a tool speaking the protocol directly need not send it at all.
     * PMIx_Argv_split() of a NULL - or of a string that is all separators -
     * yields a NULL argv, so argv[0] was a dereference any tool could
     * provoke on the daemon it attached to, and through the TCONN relay on
     * the master.  Every consumer of app->app already tolerates NULL, so
     * saying nothing is the honest answer when we were told nothing. */
    if (NULL != cd->cmdline) {
        app->argv = PMIx_Argv_split(cd->cmdline, ' ');
    }
    if (NULL != app->argv) {
        app->app = strdup(app->argv[0]);
    }
    app->idx = 0;
    app->num_procs = 1;
    /* the app's leader is its lowest global rank, which for a one-proc tool
     * job is the tool's own rank - not necessarily zero */
    app->first_rank = cd->target.rank;
    pmix_pointer_array_set_item(jdata->apps, 0, app);
    jdata->num_apps++;
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, cd->target.nspace, cd->target.rank);
    proc->pid = cd->pid;
    proc->state = PRTE_PROC_STATE_RUNNING;
    /* the sole proc of the sole app, alone on this node - say so, or a
     * query reads the constructor's "undefined" back out of a proc we do
     * know these about */
    proc->app_rank = 0;
    proc->local_rank = 0;
    proc->node_rank = 0;
    if (PMIX_SUCCESS != pmix_pointer_array_set_item(jdata->procs, cd->target.rank, proc)) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        PMIX_RELEASE(proc);
        PMIX_RELEASE(jdata);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    if (NULL == node) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        PMIX_RELEASE(jdata);
        return PRTE_ERR_NOT_FOUND;
    }
    /* the node backpointer is borrowed, not retained */
    proc->node = node;
    jdata->num_procs = 1;

    return PRTE_SUCCESS;
}
