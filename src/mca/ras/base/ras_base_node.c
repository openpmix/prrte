/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2008 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2017 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2018 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"

#include <limits.h>
#include <string.h>

#include "src/util/pmix_argv.h"
#include "src/util/pmix_if.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/rmaps/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_node_index.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_net.h"
#include "src/util/proc_info.h"
#include "src/util/dash_host/dash_host.h"
#include "src/util/prte_show_help.h"

#include "src/mca/ras/base/base.h"

/* a node's slots plus an adjustment that may be negative (add-host's
 * "+N"/"-N"), floored at zero and held at INT_MAX rather than wrapped */
static int adjust_slots(int slots, int delta)
{
    long long r = (long long) slots + delta;

    if (0 > r) {
        return 0;
    }
    if ((long long) INT_MAX < r) {
        return INT_MAX;
    }
    return (int) r;
}

/* Normalize a node name to the short form, storing the FQDN as rawname
 * and as an alias so both forms resolve via prte_quickmatch / prte_nptr_match.
 * No-op when keep_fqdn_hostnames is set or the name is an IP address. */
static void normalize_node(prte_node_t *node)
{
    char *fqdn;

    if (NULL == node->name || NULL == strchr(node->name, '.')) {
        return;
    }
    /* copy the full FQDN, then truncate node->name in place to the short name */
    fqdn = strdup(node->name);
    if (NULL == fqdn) {
        /* leave the name whole rather than truncate it with nowhere to keep
         * the full form - a short name with no rawname and no alias is a node
         * the allocation's own spelling can no longer reach */
        return;
    }
    if (!prte_hostname_strip_domain(node->name)) {
        free(fqdn);
        return;
    }
    if (NULL == node->rawname) {
        node->rawname = fqdn;
    } else {
        PMIx_Argv_append_unique_nosize(&node->aliases, fqdn);
        free(fqdn);
    }
    PMIx_Argv_append_unique_nosize(&node->aliases, node->rawname);
}

/* hnp_counted: the HNP's node was given its slots by an earlier allocation */
static int insert_list(pmix_list_t *nodes, prte_job_t *djob, prte_node_t *hnp_node,
                       bool skiphnp, bool hnp_counted, prte_node_index_t *pidx)
{
    pmix_list_item_t *item;
    int rc, i;
    prte_node_t *node, *nptr;
    bool found;
    prte_attribute_t *kv, *kv2;
    prte_proc_t *daemon;
    pmix_status_t prc;
    bool add_slots;

    /* cycle through the list */
    while (NULL != (item = pmix_list_remove_first(nodes))) {
        node = (prte_node_t *) item;

        /* the HNP had to already enter its node on the array - that entry is in the
         * first position since it is the first one entered. We need to check to see
         * if this node is the same as the HNP's node so we don't double-enter it
         */
        if (!skiphnp && NULL != hnp_node && prte_check_host_is_local(node->name)) {
            PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                                 "%s ras:base:node_insert updating HNP [%s] info to %ld slots",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name,
                                 (long) node->slots));

            /* flag that hnp has been allocated */
            prte_hnp_is_allocated = true;
            /* The slots of this node are set by the first allocation that
             * holds it, as those of any other node are: naming it again, in
             * a session or an add-host, does not replace them. Only a
             * request to adjust the count does that. */
            add_slots = PRTE_ATTR_IS_TRUE(&node->attributes, PRTE_NODE_ADD_SLOTS);
            if (!hnp_counted || add_slots) {
                /* update the total slots in the job */
                prte_ras_base.total_slots_alloc += node->slots;
            }
            /* copy the allocation data to that node's info */
            if (!hnp_counted) {
                hnp_node->slots_max = node->slots_max;
            }
            if (add_slots) {
                hnp_node->slots = adjust_slots(hnp_node->slots, node->slots);
                if (hnp_node->slots > hnp_node->slots_max && hnp_node->slots_max > 0) {
                    hnp_node->slots = hnp_node->slots_max;
                }
            } else if (!hnp_counted) {
                hnp_node->slots = node->slots;
            }
            /* copy across any attributes. Note that prte_set_attribute()
             * expects a raw C value pointer, NOT a pmix_value_t, so the
             * attribute is duplicated and spliced in directly rather than
             * being round-tripped through set_attribute. */
            PMIX_LIST_FOREACH(kv, &node->attributes, prte_attribute_t)
            {
                /* build the replacement before dropping what it replaces:
                 * removing first and then failing to copy leaves the node
                 * with neither, and these carry the per-node launch settings
                 * (username, port), so losing one silently launches the
                 * daemon differently */
                kv2 = PMIX_NEW(prte_attribute_t);
                kv2->key = kv->key;
                kv2->local = kv->local;
                prc = PMIx_Value_xfer(&kv2->data, &kv->data);
                if (PMIX_SUCCESS != prc) {
                    PMIX_ERROR_LOG(prc);
                    PMIX_RELEASE(kv2);
                    continue;
                }
                prte_remove_attribute(&hnp_node->attributes, kv->key);
                pmix_list_append(&hnp_node->attributes, &kv2->super);
            }
            /* the incoming node carries the authority for its own slot count:
             * whoever supplied it says whether the number is a given (an RM
             * allocation, an explicit "slots=" in a hostfile) or a placeholder
             * to be computed from the node's topology later. It goes with
             * the count, so it stays when the count does */
            if (hnp_counted && !add_slots) {
                /* nothing was taken from the incoming node */
            } else if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_SLOTS_GIVEN)) {
                PRTE_FLAG_SET(hnp_node, PRTE_NODE_FLAG_SLOTS_GIVEN);
            } else {
                PRTE_FLAG_UNSET(hnp_node, PRTE_NODE_FLAG_SLOTS_GIVEN);
            }
            /* if the node name is different, store it as an alias */
            if (0 != strcmp(hnp_node->name, node->name)) {
                PMIx_Argv_append_unique_nosize(&hnp_node->aliases, node->name);
                prte_node_index_add_alias(pidx, hnp_node, node->name);
            }
             // transfer across any new aliases
            if (NULL != node->aliases) {
                for (i=0; NULL != node->aliases[i]; i++) {
                    PMIx_Argv_append_unique_nosize(&hnp_node->aliases, node->aliases[i]);
                    prte_node_index_add_alias(pidx, hnp_node, node->aliases[i]);
                }
            }
            if (NULL != node->rawname) {
                if (NULL != hnp_node->rawname) {
                    free(hnp_node->rawname);
                }
                hnp_node->rawname = strdup(node->rawname);
            }
            /* don't keep duplicate copy */
            PMIX_RELEASE(node);
            /* its copies were made when it was first allocated */
            if (hnp_counted) {
                continue;
            }
            /* create copies, if required */
            for (i = 1; i < prte_ras_base.multiplier; i++) {
                rc = prte_node_copy(&node, hnp_node);
                if (PRTE_SUCCESS != rc) {
                    return rc;
                }
                PRTE_FLAG_UNSET(node, PRTE_NODE_FLAG_DAEMON_LAUNCHED);
                node->index = pmix_pointer_array_add(prte_node_pool, node);
                if (0 <= node->index) {
                    prte_node_index_add(pidx, node, node->index);
                }
            }
        } else {
            /* insert the object into the prte_nodes global array */
            PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                                 "%s ras:base:node_insert node %s slots %d",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 (NULL == node->name) ? "NULL" : node->name, node->slots));
            // see if we already have this node
            found = false;
            nptr = prte_node_index_match_node(pidx, node);
            if (NULL != nptr) {
                found = true;
                /* The incoming entry is discarded in favor of the one
                 * already in the pool, so anything the caller marked on
                 * it has to be carried across. A dynamic addition marks
                 * its nodes PRTE_NODE_STATE_ADDED precisely so the DVM
                 * extension will launch a daemon on them; dropping that
                 * for a node the pool already knows about makes the grow
                 * a no-op. That is the normal case when re-growing a node
                 * that was previously shrunk out of the DVM: the shrink
                 * removes its daemon, but the pool entry survives. */
                if (PRTE_NODE_STATE_ADDED == node->state) {
                    nptr->state = PRTE_NODE_STATE_ADDED;
                }
                if (PRTE_ATTR_IS_TRUE(&node->attributes, PRTE_NODE_ADD_SLOTS)) {
                    nptr->slots = adjust_slots(nptr->slots, node->slots);
                    if (nptr->slots > nptr->slots_max && nptr->slots_max > 0) {
                        nptr->slots = nptr->slots_max;
                    }
                }
            }
            if (found) {
                /* the pool entry is authoritative - drop the duplicate the
                 * caller handed us. Its slots must NOT be added to the
                 * running total: that node is already counted, and adding
                 * it again inflates total_slots_alloc on every re-grow of a
                 * node the pool already knows about. The multiplier copies
                 * likewise belong to the original insertion, not to this
                 * rediscovery of it. */
                PMIX_RELEASE(node);
                continue;
            }
            /* PRTE_NODE_FLAG_SLOTS_GIVEN arrives already set by whoever
             * supplied the node and is carried into the pool untouched */
            /* Insert it into the array.
             *
             * A component may pre-assign the pool slot by setting node->index
             * before handing us the node; ras/bootstrap does exactly that, so
             * a node lands at the slot matching its canonical DVM rank (read
             * from the same config file the daemons read to compute their own
             * rank). Appending to the lowest free slot would reproduce that
             * only by accident of the order the config happens to list nodes
             * in - and would silently overwrite the pre-assignment, making the
             * correspondence unenforced. A slot that is already taken means a
             * malformed config; fall back to an append rather than clobber
             * another node. */
            if (0 <= node->index &&
                NULL == pmix_pointer_array_get_item(prte_node_pool, node->index)) {
                rc = pmix_pointer_array_set_item(prte_node_pool, node->index,
                                                 (void *) node);
                if (PRTE_SUCCESS != rc) {
                    PRTE_ERROR_LOG(rc);
                    /* it is off the caller's list and not in the pool, so
                     * this is the only reference left to it */
                    PMIX_RELEASE(node);
                    return rc;
                }
            } else {
                node->index = pmix_pointer_array_add(prte_node_pool, (void *) node);
                if (PRTE_SUCCESS > (rc = node->index)) {
                    PRTE_ERROR_LOG(rc);
                    PMIX_RELEASE(node);
                    return rc;
                }
            }
            prte_node_index_add(pidx, node, node->index);
            if (NULL != djob &&
                PRTE_ATTR_IS_TRUE(&djob->attributes, PRTE_JOB_DO_NOT_LAUNCH) &&
                NULL == node->daemon) {
                /* create a daemon for this node since we won't be launching
                 * and the mapper needs to see a daemon - this is used solely
                 * for testing the mappers */
                daemon = PMIX_NEW(prte_proc_t);
                PMIX_LOAD_PROCID(&daemon->name, PRTE_PROC_MY_NAME->nspace, node->index);
                daemon->state = PRTE_PROC_STATE_RUNNING;
                /* the node backpointer is borrowed, not retained */
                daemon->node = node;
                pmix_pointer_array_set_item(djob->procs, daemon->name.rank, daemon);
                djob->num_procs++;
                PMIX_RETAIN(daemon);
                node->daemon = daemon;
            }
            /* update the total slots in the job */
            prte_ras_base.total_slots_alloc += node->slots;
            /* duplicate the node if requested */
            for (i = 1; i < prte_ras_base.multiplier; i++) {
                rc = prte_node_copy(&nptr, node);
                if (PRTE_SUCCESS != rc) {
                    return rc;
                }
                nptr->index = pmix_pointer_array_add(prte_node_pool, nptr);
                if (0 <= nptr->index) {
                    prte_node_index_add(pidx, nptr, nptr->index);
                }
            }
        }
    }

    return PRTE_SUCCESS;
}

/*
 * Add the specified node definitions to the global data store
 *
 * NOTE: this removes all items from the list - but only when it succeeds.
 * An error return leaves whatever it had not reached still on the list, so
 * the caller must PMIX_LIST_DESTRUCT it rather than PMIX_DESTRUCT it.  The
 * node in hand when the error was hit is released here; nothing else can,
 * since it is already off the list and not yet in the pool.
 */
int prte_ras_base_node_insert(pmix_list_t *nodes, prte_job_t *jdata)
{
    int32_t num_nodes;
    int rc;
    prte_node_t *node, *hnp_node;
    bool skiphnp = false;
    bool hnp_counted;
    prte_job_t *djob;
    prte_node_index_t pidx;

    /* get the number of nodes */
    num_nodes = (int32_t) pmix_list_get_size(nodes);
    if (0 == num_nodes) {
        return PRTE_SUCCESS; /* nothing to do */
    }

    /* An allocation is where a resource manager's names enter the system,
     * so this is where they take the form every comparison expects: without
     * their domain, unless we keep them.  It has to come before anything
     * below compares a name - the HNP's own node is recognized, and every
     * other node looked up in the pool, by name - or a node the allocation
     * qualifies ("n01.cluster.org") is taken for a different node from the
     * one the pool or this host already knows as "n01". */
    /* ...and where they are checked, all of them before any goes in, so a
     * refusal leaves the pool as it was. A list from --host or a hostfile
     * was held to a narrower rule where it was read; this one covers every
     * resource manager's, and whatever component comes next. */
    PMIX_LIST_FOREACH(node, nodes, prte_node_t) {
        if (!prte_util_node_name_ok(node->name) ||
            (NULL != node->rawname && !prte_util_node_name_ok(node->rawname))) {
            prte_show_help_job(jdata, "help-ras-base.txt", "ras-base:bad-node-name", true,
                               (NULL == node->name) ? "" : node->name, PRTE_NODE_NAME_MAX);
            return PRTE_ERR_SILENT;
        }
    }
    PMIX_LIST_FOREACH(node, nodes, prte_node_t) {
        normalize_node(node);
    }

    PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                         "%s ras:base:node_insert inserting %ld nodes",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (long) num_nodes));

    /* mark the job as being a large-cluster sim if that was requested */
    if (1 < prte_ras_base.multiplier && NULL != jdata) {
        prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_MULTI_DAEMON_SIM, PRTE_ATTR_GLOBAL, true);
    }

    /* set the size of the global array - this helps minimize time
     * spent doing realloc's
     */
    rc = pmix_pointer_array_set_size(prte_node_pool,
                                     num_nodes * prte_ras_base.multiplier);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }

    /* if we are not launching, get the daemon job */
    djob = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);

    /* get the hnp node's info */
    hnp_node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, 0);

    /* Did an earlier allocation already give it its slots? Asked before the
     * flag is set below, and of both: the allocation that is being made now
     * may have flagged the node before handing it to us. */
    hnp_counted = prte_ras_base.allocation_established && prte_hnp_is_allocated;

    if (prte_ras_base.launch_orted_on_hn) {
        if (NULL != hnp_node) {
            PMIX_LIST_FOREACH(node, nodes, prte_node_t)
            {
                if (prte_check_host_is_local(node->name)) {
                    prte_hnp_is_allocated = true;
                    break;
                }
            }
            if (prte_hnp_is_allocated &&
                !(PRTE_GET_MAPPING_DIRECTIVE(prte_rmaps_base.mapping) & PRTE_MAPPING_NO_USE_LOCAL)) {
                if (NULL != hnp_node->name) {
                    free(hnp_node->name);
                }
                hnp_node->name = strdup("prte");
                skiphnp = true;
                PRTE_SET_MAPPING_DIRECTIVE(prte_rmaps_base.mapping, PRTE_MAPPING_NO_USE_LOCAL);
                PRTE_FLAG_SET(hnp_node, PRTE_NODE_NON_USABLE); // leave this node out of mapping operations
            }
        }
    }

    /* Each node is looked up in the pool to see whether we already have
     * it, so look it up in an index of the pool rather than walking the
     * pool for each one - that made inserting N nodes quadratic. The index
     * is built after the HNP's entry has been renamed above, so it knows
     * the pool as the walk would see it, and grows as nodes go in. */
    prte_node_index_construct(&pidx);
    rc = prte_node_index_add_pool(&pidx);
    if (PRTE_SUCCESS == rc) {
        rc = insert_list(nodes, djob, hnp_node, skiphnp, hnp_counted, &pidx);
    }
    prte_node_index_destruct(&pidx);
    return rc;
}
