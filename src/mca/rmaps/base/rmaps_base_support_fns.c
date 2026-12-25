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
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2021 IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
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
#include <limits.h>
#include <string.h>

#include "src/hwloc/hwloc-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/mca.h"
#include "src/threads/pmix_tsd.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/mca/iof/base/base.h"
#include "src/mca/ras/base/base.h"
#include "src/mca/state/state.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/prte_globals.h"
#include "src/util/dash_host/dash_host.h"
#include "src/util/hostfile/hostfile.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "types.h"

#include "src/mca/rmaps/base/base.h"
#include "src/mca/rmaps/base/rmaps_private.h"

int prte_rmaps_base_filter_nodes(prte_job_t *jdata, prte_app_context_t *app, pmix_list_t *nodes,
                                 bool remove)
{
    int rc = PRTE_ERR_TAKE_NEXT_OPTION;
    char *hosts;

    /* did the app_context contain a hostfile? */
    hosts = NULL;
    if (prte_get_attribute(&app->attributes, PRTE_APP_HOSTFILE, (void **) &hosts, PMIX_STRING) &&
        NULL != hosts) {
        /* yes - filter the node list through the file, removing
         * any nodes not found in the file
         */
        pmix_info_t *req;
        size_t nreq;

        /* read for the owner of the job that named it */
        rc = prte_requester_info_job(jdata, &req, &nreq);
        if (PRTE_SUCCESS != rc) {
            free(hosts);
            return rc;
        }
        rc = prte_util_filter_hostfile_nodes(nodes, hosts, remove, req, nreq);
        PMIX_INFO_FREE(req, nreq);
        if (PRTE_ERR_TAKE_NEXT_OPTION == rc) {
            /* the hostfile was empty and filtered nothing - which is no
             * reason to skip a -host given alongside it.  Returning here
             * dropped the -host entirely, and logged a PRTE ERROR for a
             * code that is not one on the way out. */
        } else if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            free(hosts);
            return rc;
        } else if (0 == pmix_list_get_size(nodes)) {
            /** check that anything is here */
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "prte-rmaps-base:no-mapped-node",
                               true, app->app, "-hostfile", hosts);
            free(hosts);
            return PRTE_ERR_SILENT;
        }
        free(hosts);
    }
    /* now filter the list through any -host specification */
    hosts = NULL;
    if (prte_get_attribute(&app->attributes, PRTE_APP_DASH_HOST, (void **) &hosts, PMIX_STRING) &&
        NULL != hosts) {
        pmix_info_t *req;
        size_t nreq;

        /* what is wrong with it is told to whoever asked for the job */
        rc = prte_requester_info_job(jdata, &req, &nreq);
        if (PRTE_SUCCESS != rc) {
            free(hosts);
            return rc;
        }
        rc = prte_util_filter_dash_host_nodes(nodes, hosts, remove, req, nreq);
        PMIX_INFO_FREE(req, nreq);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            free(hosts);
            return rc;
        }
        /** check that anything is left! */
        if (0 == pmix_list_get_size(nodes)) {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "prte-rmaps-base:no-mapped-node",
                               true, app->app, "-host", hosts);
            free(hosts);
            return PRTE_ERR_SILENT;
        }
        free(hosts);
    }

    return rc;
}

/* The session a node belongs to for targeting purposes. A node with no
 * explicit session belongs to the default session (the unreserved pool). */
static inline prte_session_t *node_owning_session(prte_node_t *nd)
{
    return (NULL == nd->session) ? prte_default_session : nd->session;
}

/* True if nd is usable by a job targeting the given set of sessions. */
static bool node_in_targets(prte_node_t *nd,
                            prte_session_t **targets, size_t ntargets)
{
    prte_session_t *owner = node_owning_session(nd);
    size_t i;

    for (i = 0; i < ntargets; i++) {
        if (owner == targets[i]) {
            return true;
        }
    }
    return false;
}

/*
 * Query the registry for all nodes allocated to a specified app_context
 */
/* The entry this map recorded for node, or NULL */
static prte_rmaps_base_resize_t *resized_entry(prte_node_t *node)
{
    void *rsz = NULL;

    if (!prte_rmaps_base.resized_indexed ||
        PMIX_SUCCESS != pmix_hash_table_get_value_uint64(&prte_rmaps_base.resized_index,
                                                         (uint64_t) (uintptr_t) node, &rsz)) {
        return NULL;
    }
    return (prte_rmaps_base_resize_t *) rsz;
}

void prte_rmaps_base_record_resize(prte_node_t *node, int32_t slots)
{
    prte_rmaps_base_resize_t *rsz;

    /* if this map already grew the node, the value it had the first time is
     * the one to put back - a later app must not record the grown count as
     * the original */
    if (NULL != resized_entry(node)) {
        return;
    }
    if (!prte_rmaps_base.resized_indexed) {
        PMIX_CONSTRUCT(&prte_rmaps_base.resized_index, pmix_hash_table_t);
        pmix_hash_table_init(&prte_rmaps_base.resized_index, 1024);
        prte_rmaps_base.resized_indexed = true;
    }
    rsz = PMIX_NEW(prte_rmaps_base_resize_t);
    rsz->node = node;   // borrowed - the pool owns it
    rsz->slots = slots;
    rsz->slots_given = PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
    pmix_list_append(&prte_rmaps_base.resized_nodes, &rsz->super);
    /* the list holds the entry; the index only points at it */
    pmix_hash_table_set_value_uint64(&prte_rmaps_base.resized_index,
                                     (uint64_t) (uintptr_t) node, rsz);
}

void prte_rmaps_base_restore_resized(void)
{
    prte_rmaps_base_resize_t *rsz;

    if (prte_rmaps_base.resized_indexed) {
        pmix_hash_table_remove_all(&prte_rmaps_base.resized_index);
    }

    while (NULL != (rsz = (prte_rmaps_base_resize_t *)
                    pmix_list_remove_first(&prte_rmaps_base.resized_nodes))) {
        PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                             "%s restoring node %s to %d slots",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             rsz->node->name, rsz->slots));
        rsz->node->slots = rsz->slots;
        /* the flag says the slot count was stated rather than detected, and
         * a later job reads it to decide whether it may oversubscribe this
         * node. Growing the node for a "-host node:N" sets it, so a job that
         * merely said how many slots it wanted would otherwise have left the
         * node refusing oversubscription to every job that followed. */
        if (rsz->slots_given) {
            PRTE_FLAG_SET(rsz->node, PRTE_NODE_FLAG_SLOTS_GIVEN);
        } else {
            PRTE_FLAG_UNSET(rsz->node, PRTE_NODE_FLAG_SLOTS_GIVEN);
        }
        PMIX_RELEASE(rsz);
    }
}

/* The slot count a node had before this map re-sized it, or its current
 * count if this map has not touched it. */
static int32_t original_slots(prte_node_t *node)
{
    prte_rmaps_base_resize_t *rsz = resized_entry(node);

    return (NULL == rsz) ? node->slots : rsz->slots;
}

/* Whether this app counts hwthreads, rather than cores, as its cpus: the
 * app's own directive if it gave one, otherwise the job's. */
static bool app_uses_hwthreads(prte_job_t *jdata, prte_app_context_t *app)
{
    if (PRTE_ATTR_IS_TRUE(&app->attributes, PRTE_APP_HWT_CPUS)) {
        return true;
    }
    if (PRTE_ATTR_IS_TRUE(&app->attributes, PRTE_APP_CORE_CPUS)) {
        return false;
    }
    return PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_HWT_CPUS);
}

/*
 * Count a node's slots in the cpus this app asked for.
 *
 * A node whose slot count nobody stated gets one from its topology when it
 * joins the DVM - its cores, by default - and that count is fixed for the
 * life of the DVM. A job that asks for hwthreads as its cpus ("--mapby
 * :hwtcpus", or the deprecated --use-hwthread-cpus) is owed the node's
 * hwthreads, but only for its own map: the next job that asks for nothing
 * gets the cores back. So the node is re-sized through the same record the
 * "-host node:N" growth uses, which prte_rmaps_base_map_job() empties at
 * the end of every map, success or failure.
 *
 * The count is re-derived for every app, not once per job, because apps of
 * one job may disagree: an app that counts cores must not map against the
 * hwthread count an earlier app of the same job set.
 *
 * Only a count that really came from counting cores is re-counted. A count
 * stated by a hostfile, a -host, or a resource manager is what the node
 * offers whatever the job counts, and a DVM told to count packages or NUMA
 * domains made that choice for every job. The equality test guards the
 * flag: anything that later re-describes the node's slots leaves a count
 * that is no longer the core count, and then it is not ours to change.
 */
static void count_slots_for_app(prte_node_t *node, bool hwt)
{
    int32_t base, ncores, want;

    if (!PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_SLOTS_FROM_CORES) ||
        NULL == node->topology || NULL == node->topology->topo) {
        return;
    }
    base = original_slots(node);
    ncores = (int32_t) prte_hwloc_base_get_nbobjs_by_type(node->topology->topo,
                                                          HWLOC_OBJ_CORE);
    if (base != ncores) {
        return;
    }
    if (hwt) {
        want = (int32_t) prte_hwloc_base_get_nbobjs_by_type(node->topology->topo,
                                                            HWLOC_OBJ_PU);
        if (want < base) {
            want = base;
        }
    } else {
        want = base;
    }
    if (want == node->slots) {
        return;
    }
    PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                         "%s node %s counted as %d slots (%s) for this map",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, (int) want,
                         hwt ? "hwthreads" : "cores"));
    prte_rmaps_base_record_resize(node, node->slots);
    node->slots = want;
}

int prte_rmaps_base_get_target_nodes(pmix_list_t *allocated_nodes,
                                     int32_t *total_num_slots,
                                     prte_job_t *jdata, prte_app_context_t *app,
                                     prte_mapping_policy_t policy,
                                     bool initial_map, bool silent, bool keepall)
{
    int32_t smax;
    pmix_list_item_t *item;
    prte_node_t *node, *nd, *next;
    int32_t num_slots;
    int32_t i;
    int rc;
    char *hosts = NULL;
    prte_session_t **targets;
    size_t ntargets;
    prte_session_t *deftarget[1];
    /** set default answer */
    *total_num_slots = 0;

    /* determine the set of sessions whose nodes this job may map onto. The HNP
     * resolves PRTE_JOB_SPAWN_TARGET into jdata->target_sessions; absent that,
     * the job maps onto its own (primary) session - preserving the historical
     * single-session behavior. */
    if (NULL != jdata->target_sessions && 0 < jdata->num_target_sessions) {
        targets = jdata->target_sessions;
        ntargets = jdata->num_target_sessions;
    } else {
        deftarget[0] = jdata->session;
        targets = deftarget;
        ntargets = 1;
    }

    /* Build the job's node set from the resources of the session(s) it may
     * map onto, then narrow that set with whatever the app specified. The
     * session resources are the allocation - a resource manager's, or one
     * built from -host/-hostfile at allocation time - so they are the
     * authoritative list, and -host/-hostfile can only select within it.
     * prte_util_filter_dash_host_nodes rebuilds the list in the order the
     * user named the hosts, so their ordering is preserved.
     *
     * A second path used to run here for an unmanaged allocation, assembling
     * the list from the app specs and looking each name up in the pool. It
     * reached the same set by a longer route - nothing outside the pool could
     * ever survive it either - but it skipped the checks this one applies,
     * notably that an unallocated head node is not usable just because
     * someone named it.
     */
    /* add everything in the node pool that can be used - add them
     * in daemon order, which may be different than the order in the
     * node pool. Since an empty list is passed into us, the list at
     * this point either has the HNP node or nothing, and the HNP
     * node obviously has a daemon on it (us!)
     */
    if (0 == pmix_list_get_size(allocated_nodes)) {
        nd = NULL;
    } else {
        nd = (prte_node_t *) pmix_list_get_last(allocated_nodes);
    }
    for (i = 0; i < prte_node_pool->size; i++) {
        if (NULL != (node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i))) {

            /* ignore nodes that are not in the job's targeted session set */
            if (!node_in_targets(node, targets, ntargets)) {
                continue;
            }
            /* ignore nodes that are non-usable */
            if (PRTE_FLAG_TEST(node, PRTE_NODE_NON_USABLE)) {
                continue;
            }
            /* ignore nodes that are marked as do-not-use for this mapping */
            if (PRTE_NODE_STATE_DO_NOT_USE == node->state) {
                PMIX_OUTPUT_VERBOSE((10, prte_rmaps_base_framework.framework_output,
                                     "NODE %s IS MARKED NO_USE", node->name));
                /* reset the state so it can be used another time */
                node->state = PRTE_NODE_STATE_UP;
                continue;
            }
            if (PRTE_NODE_STATE_DOWN == node->state) {
                PMIX_OUTPUT_VERBOSE((10, prte_rmaps_base_framework.framework_output,
                                     "NODE %s IS MARKED DOWN", node->name));
                continue;
            }
            if (PRTE_NODE_STATE_NOT_INCLUDED == node->state) {
                PMIX_OUTPUT_VERBOSE((10, prte_rmaps_base_framework.framework_output,
                                     "NODE %s IS MARKED NO_INCLUDE", node->name));
                /* not to be used */
                continue;
            }
            /* if this node wasn't included in the vm (e.g., by -host), ignore it,
             * unless we are mapping prior to launching the vm
             */
            if (NULL == node->daemon) {
                PMIX_OUTPUT_VERBOSE((10, prte_rmaps_base_framework.framework_output,
                                     "NODE %s HAS NO DAEMON", node->name));
                continue;
            }
            if(0 == node->index && !prte_hnp_is_allocated){
                PMIX_OUTPUT_VERBOSE((10, prte_rmaps_base_framework.framework_output,
                                     "HNP NODE %s IS NOT ALLOCATED", node->name));
                continue;
            }
            /* retain a copy for our use in case the item gets
             * destructed along the way
             */
            PMIX_RETAIN(node);
            if (initial_map) {
                /* if this is the first app_context we
                 * are getting for an initial map of a job,
                 * then mark all nodes as unmapped
                 */
                PRTE_FLAG_UNSET(node, PRTE_NODE_FLAG_MAPPED);
            }
            if (NULL == nd || NULL == nd->daemon ||
                NULL == node->daemon ||
                nd->daemon->name.rank < node->daemon->name.rank) {
                /* just append to end */
                pmix_list_append(allocated_nodes, &node->super);
                nd = node;
            } else {
                /* starting from end, put this node in daemon-vpid order */
                while (node->daemon->name.rank < nd->daemon->name.rank) {
                    if (pmix_list_get_begin(allocated_nodes) == pmix_list_get_prev(&nd->super)) {
                        /* insert at beginning */
                        pmix_list_prepend(allocated_nodes, &node->super);
                        goto moveon;
                    }
                    nd = (prte_node_t *) pmix_list_get_prev(&nd->super);
                }
                item = pmix_list_get_next(&nd->super);
                if (item == pmix_list_get_end(allocated_nodes)) {
                    /* we are at the end - just append */
                    pmix_list_append(allocated_nodes, &node->super);
                } else {
                    pmix_list_insert_pos(allocated_nodes, item, &node->super);
                }
            moveon:
                /* reset us back to the end for the next node */
                nd = (prte_node_t *) pmix_list_get_last(allocated_nodes);
            }
        }
    }

    PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                         "%s Starting with %d nodes in list", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         (int) pmix_list_get_size(allocated_nodes)));

    /** check that anything is here */
    if (0 == pmix_list_get_size(allocated_nodes)) {
        if (!silent) {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt",
                               "prte-rmaps-base:no-available-resources", true);
        }
        return PRTE_ERR_SILENT;
    }

    /* filter the nodes thru any hostfile and dash-host options */
    PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output, "%s Filtering thru apps",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    if (PRTE_SUCCESS != (rc = prte_rmaps_base_filter_nodes(jdata, app, allocated_nodes, true))
        && PRTE_ERR_TAKE_NEXT_OPTION != rc) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                         "%s Retained %d nodes in list", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         (int) pmix_list_get_size(allocated_nodes)));

    /* if we are mapping debuggers, then they don't count against
     * the allocation */
    if (PRTE_FLAG_TEST(app, PRTE_APP_FLAG_TOOL)) {
        num_slots = INT32_MAX;
        PMIX_LIST_FOREACH_SAFE(node, next, allocated_nodes, prte_node_t)
        {
            if (0 == node->index) {
                if (!prte_hnp_is_allocated ||
                    (PRTE_GET_MAPPING_DIRECTIVE(policy) & PRTE_MAPPING_NO_USE_LOCAL)) {
                    pmix_list_remove_item(allocated_nodes, &node->super);
                    PMIX_RELEASE(node); /* "un-retain" it */
                    continue;
                }
            }
            if (NULL == node->topology || NULL == node->topology->topo) {
                /* cannot use this node - should never happen */
                pmix_list_remove_item(allocated_nodes, &node->super);
                PMIX_RELEASE(node);
                continue;
            }
        }
    } else {
        bool hwt = app_uses_hwthreads(jdata, app);

        num_slots = 0;
        PMIX_LIST_FOREACH_SAFE(node, next, allocated_nodes, prte_node_t)
        {
            if (NULL == node->topology || NULL == node->topology->topo) {
                PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                                     "%s node %s lacks topology",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
                /* cannot use this node - should never happen */
                pmix_list_remove_item(allocated_nodes, &node->super);
                PMIX_RELEASE(node);
                continue;
            }
            /* before anything below judges how full the node is */
            count_slots_for_app(node, hwt);
            /* if the hnp was not allocated, or flagged not to be used,
             * then remove it here */
            if (!prte_hnp_is_allocated ||
                (PRTE_GET_MAPPING_DIRECTIVE(policy) & PRTE_MAPPING_NO_USE_LOCAL)) {
                if (0 == node->index) {
                    PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                                         "%s node %s HNP not allocated or not to be used",
                                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
                    pmix_list_remove_item(allocated_nodes, &node->super);
                    PMIX_RELEASE(node); /* "un-retain" it */
                    continue;
                }
            }
            /** check to see if this node is fully used - remove if so */
            smax = prte_rmaps_base_node_slots_max(node);
            if (!keepall && 0 != smax && node->slots_inuse >= smax) {
                PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                                     "%s Removing node %s: max %d inuse %d",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name,
                                     smax, node->slots_inuse));
                pmix_list_remove_item(allocated_nodes, &node->super);
                PMIX_RELEASE(node); /* "un-retain" it */
                continue;
            }
            if (!keepall && node->slots <= node->slots_inuse &&
                (PRTE_MAPPING_NO_OVERSUBSCRIBE & PRTE_GET_MAPPING_DIRECTIVE(policy))) {
                /* remove the node as fully used */
                PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                                     "%s Removing node %s slots %d inuse %d",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, node->slots,
                                     node->slots_inuse));
                pmix_list_remove_item(allocated_nodes, &node->super);
                PMIX_RELEASE(node); /* "un-retain" it */
                continue;
            }
            if (node->slots > node->slots_inuse) {
                int32_t s;
                /* check for any -host allocations */
                hosts = NULL;
                if (prte_get_attribute(&app->attributes, PRTE_APP_DASH_HOST,
                                       (void **) &hosts, PMIX_STRING) &&
                    NULL != hosts) {
                    s = prte_util_dash_host_compute_slots(node, hosts);
                    free(hosts);
                    /* the spec can name more slots on this node than the node
                     * has left. Who may answer that depends on where the
                     * allocation came from: a resource manager decided how
                     * much of the node is ours and we cannot hand out more,
                     * while an unmanaged allocation is only the description
                     * the user gave us of a machine nobody is scheduling - so
                     * the ":N" simply re-describes it - which is the same
                     * authority prte_ras_base.scheduler_owned records for the
                     * add-host directive. Left unreconciled, the
                     * job was sized against the larger number and then mapped
                     * against the smaller one, which is a "failed to map" with
                     * nothing said about the slots. */
                    if (s > node->slots - node->slots_inuse &&
                        (PRTE_MAPPING_NO_OVERSUBSCRIBE &
                         PRTE_GET_MAPPING_DIRECTIVE(policy))) {
                        if (prte_ras_base.scheduler_owned) {
                            prte_show_help_job(jdata, "help-dash-host.txt",
                                               "dash-host:slots-exceed-allocation", true,
                                               node->name, s,
                                               node->slots - node->slots_inuse);
                            return PRTE_ERR_SILENT;
                        }
                        if (0 != smax &&
                            (long long) node->slots_inuse + s > smax) {
                            prte_show_help_job(jdata, "help-dash-host.txt",
                                               "dash-host:slots-exceed-max", true,
                                               node->name, s,
                                               smax - node->slots_inuse, smax);
                            return PRTE_ERR_SILENT;
                        }
                        /* grow the node to what the user just told us it is,
                         * for the duration of this map. The ":N" says how many
                         * slots THIS job may have on the node - the allocation
                         * itself is unchanged, which is the difference between
                         * -host and -add-host - so the count goes back at
                         * cleanup and prte_ras_base.total_slots_alloc, which
                         * describes the allocation, is left alone. */
                        prte_rmaps_base_record_resize(node, node->slots);
                        /* held at INT_MAX: the count is the user's, and may
                         * be as large as an int can say */
                        node->slots = (INT_MAX - node->slots_inuse < s) ? INT_MAX
                                                                        : node->slots_inuse + s;
                        PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
                    }
                } else {
                    s = node->slots - node->slots_inuse;
                }
                node->slots_available = s;
                /* add the available slots */
                PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                                     "%s node %s has %d slots available",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, s));
                num_slots = (0 < s && INT32_MAX - num_slots < s) ? INT32_MAX : num_slots + s;
                continue;
            }
            if (!(PRTE_MAPPING_NO_OVERSUBSCRIBE & PRTE_GET_MAPPING_DIRECTIVE(policy))) {
                /* nothing needed to do here - we don't add slots to the
                 * count as we don't have any available. Just let the mapper
                 * do what it needs to do to meet the request
                 */
                PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                                     "%s node %s is fully used, but available for oversubscription",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
                /* this node offers the job nothing - say so. The mappers read
                 * slots_available as what they may take here, and this branch
                 * used to leave whatever the last job to map left behind: a
                 * count from a node that had room, against a node that has
                 * none. */
                node->slots_available = 0;
            } else if (!keepall) {
                PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                                     "%s node %s is fully used and not available for oversubscription: SLOTS %d INUSE %d",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name,
                                     (int)node->slots, (int)node->slots_inuse));
                /* if we cannot use it, remove it from list */
                pmix_list_remove_item(allocated_nodes, &node->super);
                PMIX_RELEASE(node); /* "un-retain" it */
                continue;
            }
        }
    }

    /* Sanity check to make sure we have resources available */
    if (0 == pmix_list_get_size(allocated_nodes)) {
        if (silent) {
            /* let the caller know that the resources exist,
             * but are currently busy
             */
            return PRTE_ERR_RESOURCE_BUSY;
        } else {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt",
                               "prte-rmaps-base:all-available-resources-used", true);
            return PRTE_ERR_SILENT;
        }
    }

    /* pass back the total number of available slots */
    *total_num_slots = num_slots;

    /* check for prior bookmark */
    prte_rmaps_base_get_starting_point(allocated_nodes, jdata);

    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_ALLOC) ||
        4 < pmix_output_get_verbosity(prte_rmaps_base_framework.framework_output)) {
        bool parsable;
        char *tmp = NULL, *tmp2, *tmp3;
        prte_node_t *alloc;
        pmix_proc_t source;

        if (!PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_ALLOC_DISPLAYED)) {

            parsable = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT);
            PMIX_LOAD_PROCID(&source, jdata->nspace, PMIX_RANK_WILDCARD);

            if (parsable) {
                pmix_asprintf(&tmp, "<allocation>\n");
            } else {
                pmix_asprintf(&tmp,
                              "\n============   ALLOCATED NODES FOR JOB %s APP %d ============\n",
                              jdata->nspace, app->idx);
            }
            for (item = pmix_list_get_first(allocated_nodes);
                 item != pmix_list_get_end(allocated_nodes); item = pmix_list_get_next(item)) {
                alloc = (prte_node_t *) item;
                if (parsable) {
                    /* need to create the output in XML format: an empty
                     * element that closes itself, holding an escaped name
                     * (see prte_ras_base_display_alloc) */
                    char *xname = prte_xml_escape((NULL == alloc->name) ? "UNKNOWN" : alloc->name);

                    pmix_asprintf(&tmp2,
                                  "\t<host name=\"%s\" slots=\"%d\" max_slots=\"%d\" slots_inuse=\"%d\"/>\n",
                                  (NULL == xname) ? "" : xname, (int) alloc->slots_available,
                                  (int) alloc->slots_max, (int) alloc->slots_inuse);
                    free(xname);
                } else {
                    pmix_asprintf(&tmp2, "    %s: slots=%d max_slots=%d slots_inuse=%d\n",
                                  (NULL == alloc->name) ? "UNKNOWN" : alloc->name, (int) alloc->slots_available,
                                  (int) alloc->slots_max, (int) alloc->slots_inuse);
                }
                if (NULL == tmp) {
                    tmp = tmp2;
                } else {
                    pmix_asprintf(&tmp3, "%s%s", tmp, tmp2);
                    free(tmp);
                    free(tmp2);
                    tmp = tmp3;
                }
            }
            if (parsable) {
                pmix_asprintf(&tmp2, "%s</allocation>\n", tmp);
            } else {
                pmix_asprintf(&tmp2,
                            "%s=================================================================================\n", tmp);
            }
            free(tmp);
            prte_iof_base_output(&source, PMIX_FWD_STDOUT_CHANNEL, tmp2);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_ALLOC_DISPLAYED, PRTE_ATTR_LOCAL, true);
        }
    }

    return PRTE_SUCCESS;
}

/* The most procs this node may hold, a tool's not counted.  An
 * oversubscribed mapping has nothing else to stop it: with slots_max
 * unlimited, which is the default, a mapper places one proc per requested
 * process however many were asked for, and every daemon builds the same proc
 * objects again when it unpacks the job.  So a node holds at most
 * prte_rmaps_base_max_procs_per_node, from every job, and never more than a
 * node rank can name.  What a node holds with its tool procs is bounded in
 * prte_rmaps_base_setup_proc(). */
int prte_rmaps_base_node_proc_limit(const prte_node_t *node)
{
    PRTE_HIDE_UNUSED_PARAMS(node);

    if (0 == prte_rmaps_base.max_procs_per_node ||
        PRTE_NODE_RANK_MAX < prte_rmaps_base.max_procs_per_node) {
        return PRTE_NODE_RANK_MAX;
    }
    return (int) prte_rmaps_base.max_procs_per_node;
}

int32_t prte_rmaps_base_node_slots_max(const prte_node_t *node)
{
    if (0 < node->slots_max) {
        return node->slots_max;
    }
    if (0 == prte_rmaps_base.max_slots_per_node ||
        (unsigned int) INT32_MAX < prte_rmaps_base.max_slots_per_node) {
        return 0;
    }
    return (int32_t) prte_rmaps_base.max_slots_per_node;
}

prte_proc_t *prte_rmaps_base_setup_proc(prte_job_t *jdata,
                                        prte_app_idx_t idx,
                                        prte_node_t *node,
                                        hwloc_obj_t obj,
                                        prte_rmaps_options_t *options)
{
    prte_proc_t *proc;
    int rc, limit;
    bool tool, full;
    prte_app_context_t *app;

    proc = PMIX_NEW(prte_proc_t);
    /* set the jobid */
    PMIX_LOAD_NSPACE(proc->name.nspace, jdata->nspace);
    /* flag the proc as ready for launch */
    proc->state = PRTE_PROC_STATE_INIT;
    proc->app_idx = idx;
    app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, idx);
    if (NULL == app) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        PMIX_RELEASE(proc);
        return NULL;
    }
    /* a full node is refused like any other: every mapper takes a NULL
     * here as "this node can take no more" and moves on or fails the map.
     *
     * The limit a site may set is for the procs of jobs. A tool's procs
     * neither count toward it nor are held to it, or a debugger could not
     * be started on just the node that is full. They take no slot either,
     * so the number a node rank can name bounds all of its procs together,
     * whatever they are. */
    tool = prte_app_is_tool(jdata, app);
    limit = PRTE_NODE_RANK_MAX;
    full = (limit <= (int) node->num_procs + (int) node->num_tool_procs);
    if (!full && !tool) {
        limit = prte_rmaps_base_node_proc_limit(node);
        full = (limit <= (int) node->num_procs);
    }
    if (full) {
        static pmix_nspace_t reported = {0};

        /* once per job - the mapper will try every node */
        if (0 != strncmp(reported, jdata->nspace, PMIX_MAX_NSLEN)) {
            PMIX_LOAD_NSPACE(reported, jdata->nspace);
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt",
                               "node-proc-limit", true, node->name, limit);
        }
        PMIX_RELEASE(proc);
        return NULL;
    }
    /* mark the proc as UPDATED so it will be included in the launch */
    PRTE_FLAG_SET(proc, PRTE_PROC_FLAG_UPDATED);
    if (NULL == node->daemon) {
        proc->parent = PMIX_RANK_INVALID;
    } else {
        proc->parent = node->daemon->name.rank;
    }

    // point the proc at its node - borrowed, not retained
    proc->node = node;

    /* point the proc to its locale */
    proc->obj = obj;

    /* bind the process so we know which cpus have been taken */
    rc = prte_rmaps_base_bind_proc(jdata, proc, node, obj, options);
    if (PRTE_SUCCESS != rc) {
        PMIX_RELEASE(proc); // releases node to maintain accounting
        return NULL;
    }
    if (0 > (rc = pmix_pointer_array_add(node->procs, (void *) proc))) {
        PRTE_ERROR_LOG(rc);
        PMIX_RELEASE(proc); // releases node to maintain accounting
        return NULL;
    }
    /* A node rank has to be unique among the procs alive on this node at any
     * one time, across every job running there - that is the entire
     * difference between it and local_rank, which is numbered within one job.
     * The slot this proc just took in node->procs is exactly that property:
     * pmix_pointer_array_add() hands back the lowest index no live proc
     * holds, and a job's completion NULLs the slot as it releases the proc.
     *
     * node->num_procs cannot supply it, which is what this used to read.  It
     * is a population count, and it goes back *down* when any job's procs
     * leave, so a job mapped after an earlier job ended was handed the node
     * ranks a third, still-running job was already using.  Two live procs on
     * one node then answered PMIX_NODE_RANK with the same number.  On a
     * persistent DVM - and on anything doing repeated PMIx_Spawn - that is
     * the common case, not a corner. */
    if (PRTE_NODE_RANK_INVALID <= rc) {
        /* more live procs on this node than a node rank can name.  Refuse
         * rather than hand back a value that aliases the invalid marker */
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        pmix_pointer_array_set_item(node->procs, rc, NULL);
        PMIX_RELEASE(proc); // releases node to maintain accounting
        return NULL;
    }

    /* a tool's proc takes no slot and is counted apart, toward no limit
     * but that on all of the node's procs - otherwise it takes a slot */
    if (tool) {
        proc->local_rank = 0;
        proc->node_rank = PRTE_NODE_RANK_INVALID;
        node->num_tool_procs++;
    } else {
        proc->node_rank = (prte_node_rank_t) rc;
        node->num_procs++;
        ++node->slots_inuse;
        /* slots_available is what this mapping operation may still take
         * from the node - it is not always slots minus slots_inuse (a
         * -host suffix can cap it below that), so it has to be consumed
         * here rather than recomputed by the mappers */
        if (0 < node->slots_available) {
            --node->slots_available;
        }
    }

    /* retain the proc struct so that we correctly track its release */
    PMIX_RETAIN(proc);

    return proc;
}

/*
 * determine the proper starting point for the next mapping operation
 */
void prte_rmaps_base_get_starting_point(pmix_list_t *node_list, prte_job_t *jdata)
{
    prte_node_t *node, *nd1;
    bool first = true;

    /* if a bookmark exists from some prior mapping, set us to start there */
    node = NULL;
    if (NULL != jdata->bookmark) {
        /* find this node on the list */
        PMIX_LIST_FOREACH(nd1, node_list, prte_node_t) {
            if (nd1->index == jdata->bookmark->index) {
                node = nd1;
                break;
            }
            first = false;
        }
    }
    if (NULL == node || first) {
        return;
    }

    PMIX_OUTPUT_VERBOSE((5, prte_rmaps_base_framework.framework_output,
                         "%s Starting bookmark at node %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         node->name));

    /* put this node at the front of the list */
    pmix_list_remove_item(node_list, &node->super);
    pmix_list_prepend(node_list, &node->super);

    return;
}

int prte_rmaps_base_get_ncpus(prte_node_t *node,
                              hwloc_obj_t obj,
                              prte_rmaps_options_t *options)
{
    int ncpus;

    if (NULL == options->job_cpuset) {
        hwloc_bitmap_copy(prte_rmaps_base.available, node->available);
    } else {
        hwloc_bitmap_and(prte_rmaps_base.available, node->available, options->job_cpuset);
    }
    if (NULL != obj) {
        hwloc_bitmap_and(prte_rmaps_base.available, prte_rmaps_base.available, obj->cpuset);
    }
    if (options->use_hwthreads) {
        ncpus = hwloc_bitmap_weight(prte_rmaps_base.available);
    } else {
        /* if we are treating cores as cpus, then we really
         * want to know how many cores are in this object.
         * hwloc sets a bit for each "pu", so we can't just
         * count bits in this case as there may be more than
         * one hwthread/core. Instead, find the number of cores
         * under the object
         */
        ncpus = hwloc_get_nbobjs_inside_cpuset_by_type(node->topology->topo, prte_rmaps_base.available, HWLOC_OBJ_CORE);
    }

    return ncpus;
}

/* the target cpuset is recomputed for every node we consider, so the one
 * left over from the previous node has to go back before we build a new
 * one - the mappers free only the final target when they are done */
static void free_target(prte_rmaps_options_t *options)
{
    if (NULL != options->target) {
        hwloc_bitmap_free(options->target);
        options->target = NULL;
    }
}

bool prte_rmaps_base_check_avail(prte_job_t *jdata,
                                 prte_app_context_t *app,
                                 prte_node_t *node,
                                 pmix_list_t *node_list,
                                 hwloc_obj_t obj,
                                 prte_rmaps_options_t *options)
{
    int nprocs;
    bool avail = false;

    pmix_output_verbose(10, prte_rmaps_base_framework.framework_output,
                        "%s get_avail_ncpus: node %s has %d procs on it",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, node->num_procs);

    if (PRTE_FLAG_TEST(app, PRTE_APP_FLAG_TOOL)) {
        avail = true;
        goto done;
    }

    if (!options->oversubscribe) {
        if (node->slots <= node->slots_inuse) {
            pmix_output_verbose(2, prte_rmaps_base_framework.framework_output,
                                "mca:rmaps: node %s is full - skipping",
                                node->name);
            goto done;
        }
    }
    if (0 != prte_rmaps_base_node_slots_max(node) &&
        prte_rmaps_base_node_slots_max(node) <= node->slots_inuse) {
        /* cannot use this node - already at max_slots. Drop it from the
         * caller's node list so no later pass considers it again; a caller
         * that has no such list (its list holds something other than the
         * nodes it is walking) passes NULL and simply gets "false" back.
         * Note that a caller which does pass a list must treat a false
         * return as "done with this node" - handing us the same node twice
         * would remove an item that is no longer on the list and release a
         * reference we no longer hold. */
        if (NULL != node_list) {
            pmix_list_remove_item(node_list, &node->super);
            PMIX_RELEASE(node);
        }
        goto done;
    }

    if (PRTE_BIND_TO_NONE == options->bind) {
        free_target(options);
        if (NULL != options->job_cpuset) {
            options->target = hwloc_bitmap_dup(options->job_cpuset);
        }
        avail = true;
        goto done;
    }

    options->ncpus = prte_rmaps_base_get_ncpus(node, obj, options);
    /* the available cpus are in the scratch location */
    free_target(options);
    options->target = hwloc_bitmap_dup(prte_rmaps_base.available);

    // compute how many procs we can support on this object
    nprocs = options->ncpus / options->cpus_per_rank;

    if (0 < options->pprn) {
        // we are ppr mapping, so there must be enough cpus to
        // support at least pprn procs on this object
        if (options->pprn <= nprocs) {
            avail = true;
        }
    } else {
        if (options->nprocs <= nprocs) {
            avail = true;
        } else if (options->overload) {
            /* doesn't matter how many cpus are in use */
            avail = true;
        } else if (0 < nprocs) {
            options->nprocs = nprocs;
            avail = true;
        }
    }

done:
    /* add this node to the map - do it only once */
    if (avail && !PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_MAPPED)) {
        PRTE_FLAG_SET(node, PRTE_NODE_FLAG_MAPPED);
        PMIX_RETAIN(node);
        pmix_pointer_array_add(jdata->map->nodes, node);
        ++(jdata->map->num_nodes);
        options->nnodes++;  // track #nodes for this app
    }

    return avail;
}

void prte_rmaps_base_get_cpuset(prte_job_t *jdata,
                                prte_node_t *node,
                                prte_rmaps_options_t *options)
{
    /* mappers call this once per candidate node, so drop the cpuset computed
     * for the previous node before computing this one's */
    if (NULL != options->job_cpuset) {
        hwloc_bitmap_free(options->job_cpuset);
        options->job_cpuset = NULL;
    }

    if (NULL != options->cpuset) {
        options->job_cpuset = prte_hwloc_base_generate_cpuset(PRTE_JOB_NSPACE(jdata),
                                                              node->topology->topo,
                                                              options->use_hwthreads,
                                                              &options->cpuset);
        if (NULL == options->job_cpuset) {
            /* the cpu-set does not resolve against this node's topology.
             * generate_cpuset() has already said which entry failed; hand
             * back an empty set so this node simply offers nothing, rather
             * than a NULL for the callers below to intersect */
            options->job_cpuset = hwloc_bitmap_alloc();
            hwloc_bitmap_zero(options->job_cpuset);
        }
    } else {
        options->job_cpuset = hwloc_bitmap_dup(node->available);
    }
}

int prte_rmaps_base_check_support(prte_job_t *jdata,
                                  prte_node_t *node,
                                  prte_rmaps_options_t *options)
{
    struct hwloc_topology_support *support;

    if (PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL) ||
        PRTE_BIND_TO_NONE == PRTE_GET_BINDING_POLICY(jdata->map->binding)) {
        return PRTE_SUCCESS;
    }

    support = (struct hwloc_topology_support *) hwloc_topology_get_support(node->topology->topo);
    /* check if topology supports cpubind - have to be careful here
     * as Linux doesn't currently support thread-level binding. This
     * may change in the future, though, and it isn't clear how hwloc
     * interprets the current behavior. So check both flags to be sure.
     */
    if (!support->cpubind->set_thisproc_cpubind &&
        !support->cpubind->set_thisthread_cpubind) {
        if (PRTE_BINDING_REQUIRED(jdata->map->binding) &&
            PRTE_BINDING_POLICY_IS_SET(jdata->map->binding)) {
            /* we are required to bind but cannot */
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "rmaps:cpubind-not-supported",
                               true, node->name);
            return PRTE_ERR_SILENT;
        }
    }
    /* check if topology supports membind - have to be careful here
     * as hwloc treats this differently than I (at least) would have
     * expected. Per hwloc, Linux memory binding is at the thread,
     * and not process, level. Thus, hwloc sets the "thisproc" flag
     * to "false" on all Linux systems, and uses the "thisthread" flag
     * to indicate binding capability - don't warn if the user didn't
     * specifically request binding
     */
    if (!support->membind->set_thisproc_membind &&
        !support->membind->set_thisthread_membind &&
        PRTE_BINDING_POLICY_IS_SET(jdata->map->binding)) {
        if (PRTE_HWLOC_BASE_MBFA_WARN == prte_hwloc_base_mbfa && !options->membind_warned) {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "rmaps:membind-not-supported",
                               true, node->name);
            options->membind_warned = true;
        } else if (PRTE_HWLOC_BASE_MBFA_ERROR == prte_hwloc_base_mbfa) {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt",
                               "rmaps:membind-not-supported-fatal", true, node->name);
            return PRTE_ERR_SILENT;
        }
    }
    return PRTE_SUCCESS;
}

int prte_rmaps_base_check_oversubscribed(prte_job_t *jdata,
                                         prte_app_context_t *app,
                                         prte_node_t *node,
                                         prte_rmaps_options_t *options)
{
    if (PRTE_FLAG_TEST(app, PRTE_APP_FLAG_TOOL)) {
        return PRTE_SUCCESS;
    }
    if (!options->oversubscribe &&
        node->slots == node->num_procs) {
        return PRTE_ERR_TAKE_NEXT_OPTION;  // this node is full
    }

    /* not all nodes are equal, so only set oversubscribed for
     * this node if it is in that state
     */
    if (node->slots < (int) node->num_procs) {
        /* flag the node as oversubscribed so that sched-yield gets
         * properly set
         */
        PRTE_FLAG_SET(node, PRTE_NODE_FLAG_OVERSUBSCRIBED);
        PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_OVERSUBSCRIBED);
        if (options->oversubscribe) {
            return PRTE_SUCCESS;
        }

        /* check for permission */
        if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_SLOTS_GIVEN)) {
            /* if we weren't given a directive either way, then we will error out
             * as the #slots were specifically given, either by the host RM or
             * via hostfile/dash-host */
            if (!(PRTE_MAPPING_SUBSCRIBE_GIVEN &
                  PRTE_GET_MAPPING_DIRECTIVE(jdata->map->mapping))) {
                prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "prte-rmaps-base:alloc-error",
                                   true, app->num_procs, app->app);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERROR_DEFAULT_EXIT_CODE);
                return PRTE_ERR_SILENT;
            } else if (!options->oversubscribe) {
                /* if we were explicitly told not to oversubscribe, then don't */
                prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "prte-rmaps-base:alloc-error",
                                   true, app->num_procs, app->app);
                PRTE_UPDATE_EXIT_STATUS(PRTE_ERROR_DEFAULT_EXIT_CODE);
                return PRTE_ERR_SILENT;
            }
        }
    }
    return PRTE_SUCCESS;
}
