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
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      Huawei Technologies Co., Ltd.  All rights reserved.
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"

#include <sys/types.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif /* HAVE_UNISTD_H */
#include <string.h>

#include "src/class/pmix_pointer_array.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_show_help.h"
#include "types.h"

#include "src/mca/rmaps/base/base.h"
#include "src/mca/rmaps/base/rmaps_private.h"

static void compute_app_rank(prte_job_t *jdata)
{
    int i, j, k;
    prte_app_context_t *app;
    prte_proc_t *proc;

    for (i=0; i < jdata->apps->size; i++) {
        app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, i);
        if (NULL == app) {
            continue;
        }
        k=0;
        /* loop thru all procs in job to find those from this app_context */
        for (j=0; j < jdata->procs->size; j++) {
            proc = (prte_proc_t*)pmix_pointer_array_get_item(jdata->procs, j);
            if (NULL == proc) {
                continue;
            }
            if (proc->app_idx != app->idx) {
                continue;
            }
            proc->app_rank = k++;
        }
    }
}

static void compute_local_rank(prte_job_t *jdata)
{
    int n, j, m;
    prte_node_t *node;
    prte_app_context_t *app;
    prte_proc_t *proc;
    pmix_rank_t lrank;

    for (n=0; n < jdata->map->nodes->size; n++) {
        node = (prte_node_t*)pmix_pointer_array_get_item(jdata->map->nodes, n);
        if (NULL == node) {
            continue;
        }
        lrank = 0;
        for (j=0; j < jdata->apps->size; j++) {
            if (NULL == (app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, j))) {
                continue;
            }
            for (m=0; m < node->procs->size; m++) {
                proc = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, m);
                if (NULL == proc) {
                    continue;
                }
                if (!PMIX_CHECK_NSPACE(jdata->nspace, proc->name.nspace)) {
                    continue;
                }
                if (proc->app_idx != app->idx) {
                    continue;
                }
                proc->local_rank = lrank;
                ++lrank;
            }
        }
    }
}

/* FILL and SPAN rank over the objects the procs were mapped to. Mapped by
 * node or by slot, that object is the node. */
bool prte_rmaps_base_rank_ok(prte_mapping_policy_t map, prte_ranking_policy_t rank)
{
    if (PRTE_RANK_BY_SPAN != rank && PRTE_RANK_BY_FILL != rank) {
        return true;
    }
    return (PRTE_MAPPING_BYNODE <= map && PRTE_MAPPING_BYSLOT >= map) ||
           PRTE_MAPPING_PPR == map;
}

int prte_rmaps_base_compute_vpids(prte_job_t *jdata,
                                  prte_rmaps_options_t *options,
                                  int app_idx,
                                  uint32_t *next_vpid)
{
    int m, n, j, cnt;
    unsigned k, nobjs;
    prte_node_t *node;
    prte_proc_t *proc;
    int rc;
    hwloc_obj_t obj;
    pmix_rank_t rank;
    prte_app_context_t *app;
    bool one_found;
    prte_ranking_policy_t policy = options->rank;

    /* where the object is the node, filling each one in turn is ranking by
     * slot, and going round them is ranking by node */
    if (HWLOC_OBJ_MACHINE == options->maptype) {
        if (PRTE_RANK_BY_FILL == policy) {
            policy = PRTE_RANK_BY_SLOT;
        } else if (PRTE_RANK_BY_SPAN == policy) {
            policy = PRTE_RANK_BY_NODE;
        }
    }

    if (options->userranked) {
        /* ranking has already been done, but we still need to
         * compute the local and app ranks (node rank is computed
         * on-the-fly during mapping) */
        compute_local_rank(jdata);
        compute_app_rank(jdata);
        if (0 <= app_idx && NULL != next_vpid) {
            /* the mapper numbered this app's procs itself, starting from the
             * cursor it was handed in options->start_vpid. Move the cursor
             * past what it used, or the next app is numbered on top of it */
            app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, app_idx);
            if (NULL != app) {
                *next_vpid += app->num_procs;
            }
        }
        return PRTE_SUCCESS;
    }

    /* if ranking is by slot, then we assign ranks
     * sequentially across a node until that node
     * is fully ranked, and then move on to the next
     * node
     *
     *        Node 0                Node 1
     *    Obj 0     Obj 1       Obj 0     Obj 1
     *     0 1       2 3         8  9     10 11
     *     4 5       6 7        12 13     14 15
     */
    if (PRTE_RANK_BY_SLOT == policy) {
        rank = (app_idx >= 0 && NULL != next_vpid) ? (pmix_rank_t)*next_vpid : 0;
        for (j=0; j < jdata->apps->size; j++) {
            if (app_idx >= 0 && j != app_idx) {
                continue;
            }
            if (NULL == (app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, j))) {
                continue;
            }
            for (n=0; n < jdata->map->nodes->size; n++) {
                node = (prte_node_t*)pmix_pointer_array_get_item(jdata->map->nodes, n);
                if (NULL == node) {
                    continue;
                }
                for (m=0; m < node->procs->size; m++) {
                    proc = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, m);
                    if (NULL == proc) {
                        continue;
                    }
                    /* ignore procs from other jobs */
                    if (!PMIX_CHECK_NSPACE(jdata->nspace, proc->name.nspace)) {
                        continue;
                    }
                    /* ignore procs from other apps */
                    if (proc->app_idx != app->idx) {
                        continue;
                    }
                    /* ignore procs that were already assigned */
                    if (PMIX_RANK_INVALID != proc->name.rank) {
                        continue;
                    }
                    proc->name.rank = rank;
                    PMIX_RETAIN(proc);
                    rc = pmix_pointer_array_set_item(jdata->procs, proc->name.rank, proc);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_RELEASE(proc);
                        return rc;
                    }
                    ++rank;
                }
            }
        }
        if (app_idx >= 0 && NULL != next_vpid) {
            *next_vpid = (uint32_t)rank;
        }
        compute_local_rank(jdata);
        compute_app_rank(jdata);
        return PRTE_SUCCESS;
    }

    /* if we are ranking by NODE, then we cycle across
     * the nodes assigning a rank/node until we are
     * complete
     *
     *        Node 0                Node 1
     *    Obj 0     Obj 1       Obj 0     Obj 1
     *     0  2      4  6        1  3       5 7
     *     8 10     12 14        9 11     13 15
     */
    if (PRTE_RANK_BY_NODE == policy) {
        rank = (app_idx >= 0 && NULL != next_vpid) ? (pmix_rank_t)*next_vpid : 0;
        for (j=0; j < jdata->apps->size; j++) {
            if (app_idx >= 0 && j != app_idx) {
                continue;
            }
            if (NULL == (app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, j))) {
                continue;
            }
            cnt = 0;
            one_found = true;
            while (cnt < app->num_procs && one_found) {
                one_found = false;
                for (n=0; n < jdata->map->nodes->size; n++) {
                    node = (prte_node_t*)pmix_pointer_array_get_item(jdata->map->nodes, n);
                    if (NULL == node) {
                        continue;
                    }
                    for (m=0; m < node->procs->size; m++) {
                        proc = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, m);
                        if (NULL == proc) {
                            continue;
                        }
                        /* ignore procs from other jobs */
                        if (!PMIX_CHECK_NSPACE(jdata->nspace, proc->name.nspace)) {
                            continue;
                        }
                        /* ignore procs from other apps */
                        if (proc->app_idx != app->idx) {
                            continue;
                        }
                        /* ignore procs that were already assigned */
                        if (PMIX_RANK_INVALID != proc->name.rank) {
                            continue;
                        }
                        proc->name.rank = rank;
                        PMIX_RETAIN(proc);
                        rc = pmix_pointer_array_set_item(jdata->procs, proc->name.rank, proc);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_RELEASE(proc);
                            return rc;
                        }
                        rank++;
                        cnt++;
                        one_found = true;
                        break; // move on to next node
                    }
                }
            }
        }
        if (app_idx >= 0 && NULL != next_vpid) {
            *next_vpid = (uint32_t)rank;
        }
        compute_local_rank(jdata);
        compute_app_rank(jdata);
        return PRTE_SUCCESS;
    }

    /* if the ranking is fill, then we rank all the procs
     * within a given object before moving on to the next
     *
     *        Node 0                Node 1
     *    Obj 0     Obj 1       Obj 0     Obj 1
     *     0 1       4 5         8 9      12 13
     *     2 3       6 7        10 11     14 15
     */
    if (PRTE_RANK_BY_FILL == policy) {
        rank = (app_idx >= 0 && NULL != next_vpid) ? (pmix_rank_t)*next_vpid : 0;
        for (j=0; j < jdata->apps->size; j++) {
            if (app_idx >= 0 && j != app_idx) {
                continue;
            }
            if (NULL == (app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, j))) {
                continue;
            }
            cnt = 0;
            for (n=0; n < jdata->map->nodes->size; n++) {
                node = (prte_node_t*)pmix_pointer_array_get_item(jdata->map->nodes, n);
                if (NULL == node) {
                    continue;
                }
                nobjs = prte_hwloc_base_get_nbobjs_by_type(node->topology->topo,
                                                 options->maptype);
                if (0 == nobjs) {
                    return PRTE_ERR_NOT_SUPPORTED;
                }
                /* for each object */
                for (k=0; k < nobjs && cnt < app->num_procs; k++) {
                    obj = prte_hwloc_base_get_obj_by_type(node->topology->topo,
                                                options->maptype, k);
                    /* cycle thru the procs on this node */
                    for (m=0; m < node->procs->size && cnt < app->num_procs; m++) {
                        proc = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, m);
                        if (NULL == proc) {
                            continue;
                        }
                        /* ignore procs from other jobs */
                        if (!PMIX_CHECK_NSPACE(jdata->nspace, proc->name.nspace)) {
                            continue;
                        }
                        /* ignore procs from other apps */
                        if (proc->app_idx != app->idx) {
                            continue;
                        }
                        /* ignore procs that were already assigned */
                        if (PMIX_RANK_INVALID != proc->name.rank) {
                            continue;
                        }
                        /* ignore procs not on this object */
                        if (obj != proc->obj) {
                            continue;
                        }
                        /* this proc is on this object, so rank it */
                        proc->name.rank = rank;
                        PMIX_RETAIN(proc);
                        rc = pmix_pointer_array_set_item(jdata->procs, proc->name.rank, proc);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_RELEASE(proc);
                            return rc;
                        }
                        rank++;
                        cnt++;
                    }
                }
            }
        }
        if (app_idx >= 0 && NULL != next_vpid) {
            *next_vpid = (uint32_t)rank;
        }
        compute_local_rank(jdata);
        compute_app_rank(jdata);
        return PRTE_SUCCESS;
    }

    /* if the ranking is spanned, then we perform the
     * ranking as if it was one big node - i.e., we
     * rank one proc on each object, step to the next object
     * moving across all the nodes, then wrap around to the
     * first object on the first node.
     *
     *        Node 0                Node 1
     *    Obj 0     Obj 1       Obj 0     Obj 1
     *     0 4       1 5         2 6       3 7
     *     8 12      9 13       10 14     11 15
     */
    if (PRTE_RANK_BY_SPAN == policy) {
        rank = (app_idx >= 0 && NULL != next_vpid) ? (pmix_rank_t)*next_vpid : 0;
        for (j=0; j < jdata->apps->size; j++) {
            if (app_idx >= 0 && j != app_idx) {
                continue;
            }
            if (NULL == (app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, j))) {
                continue;
            }
            cnt = 0;
            one_found = true;
            /* the "one_found" guard matters as much here as it does in the
             * by-node loop above: if a pass over every node and object ranks
             * nothing - a proc whose locale is not an object of the mapping
             * type, or an app whose num_procs outruns what was actually
             * placed - then cnt never advances and this loop never ends */
            while (cnt < app->num_procs && one_found) {
                one_found = false;
                // scan across the nodes
                for (n=0; n < jdata->map->nodes->size; n++) {
                    node = (prte_node_t*)pmix_pointer_array_get_item(jdata->map->nodes, n);
                    if (NULL == node) {
                        continue;
                    }
                    // get number of this object type on this node
                    nobjs = prte_hwloc_base_get_nbobjs_by_type(node->topology->topo,
                                                               options->maptype);

                    if (0 == nobjs) {
                        return PRTE_ERR_NOT_SUPPORTED;
                    }

                    /* for each object */
                    for (k=0; k < nobjs && cnt < app->num_procs; k++) {
                        /* get this object */
                        obj = prte_hwloc_base_get_obj_by_type(node->topology->topo,
                                                              options->maptype, k);

                        /* cycle thru the procs on this node */
                        for (m=0; m < node->procs->size && cnt < app->num_procs; m++) {
                            proc = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, m);
                            if (NULL == proc) {
                                continue;
                            }
                            /* ignore procs from other jobs */
                            if (!PMIX_CHECK_NSPACE(jdata->nspace, proc->name.nspace)) {
                                continue;
                            }
                            /* ignore procs from other apps */
                            if (proc->app_idx != app->idx) {
                                continue;
                            }
                            /* ignore procs that were already assigned */
                            if (PMIX_RANK_INVALID != proc->name.rank) {
                                continue;
                            }
                            /* ignore procs not on this object */
                            if (obj != proc->obj) {
                                continue;
                            }
                            proc->name.rank = rank;
                            PMIX_RETAIN(proc);
                            rc = pmix_pointer_array_set_item(jdata->procs, proc->name.rank, proc);
                            if (PMIX_SUCCESS != rc) {
                                PMIX_RELEASE(proc);
                                return rc;
                            }
                            ++rank;
                            ++cnt;
                            one_found = true;
                            break;
                        }
                    }
                }
            }
        }
        if (app_idx >= 0 && NULL != next_vpid) {
            *next_vpid = (uint32_t)rank;
        }
        compute_local_rank(jdata);
        compute_app_rank(jdata);
        return PRTE_SUCCESS;
    }

    /* cannot be anything else */
    return PRTE_ERR_NOT_IMPLEMENTED;
}

