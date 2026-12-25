/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 * rmaps framework base functionality.
 */

#ifndef PRTE_MCA_RMAPS_BASE_H
#define PRTE_MCA_RMAPS_BASE_H

/*
 * includes
 */
#include "prte_config.h"
#include "types.h"

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_list.h"
#include "src/mca/mca.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/schizo/schizo.h"
#include "src/util/pmix_printf.h"

#include "src/runtime/prte_globals.h"

#include "src/mca/rmaps/rmaps.h"

BEGIN_C_DECLS

/*
 * MCA Framework
 */
PRTE_EXPORT extern pmix_mca_base_framework_t prte_rmaps_base_framework;
/* select a component */
PRTE_EXPORT int prte_rmaps_base_select(void);

/*
 * Global functions for MCA overall collective open and close
 */

/**
 * Struct to hold data global to the rmaps framework
 */
typedef struct {
    /* list of selected modules */
    pmix_list_t selected_modules;
    /* default mapping/ranking directives */
    prte_mapping_policy_t mapping;
    prte_ranking_policy_t ranking;
    // default ppr setting
    char *ppr;
    /* whether or not child jobs should inherit mapping/ranking/binding directives from their parent
     * by default */
    bool inherit;
    /* whether or not we are using hwthreads as independent cpus by default */
    bool hwthread_cpus;
    /* default file for use in sequential and rankfile mapping
     * when the directive comes thru MCA param */
    char *file;
    // default number of pe's per proc
    uint16_t default_pes;
    /* the most procs a node may hold, from every job, a tool's not counted -
     * and the most slots one may have in use where nothing set a maximum
     * (slots_max 0). Zero means no limit beyond what a node rank can name */
    unsigned int max_procs_per_node;
    unsigned int max_slots_per_node;
    // some general storage values
    hwloc_cpuset_t available, baseset;  // scratch for binding calculation
    char *default_mapping_policy;
    char *default_ranking_policy;
    /* whether or not to require hwtcpus due to topology limitations */
    bool require_hwtcpus;
    /* whether the topology reports any core objects at all; when false, a
     * user request to map or bind to "core" must fall back to hwthreads */
    bool have_cores;
    /* nodes this mapping operation re-sized, and what they said before.
     * Only an unmanaged allocation can be re-sized, and only for the job
     * being mapped - a "-host node:N" states how many slots that job may
     * take on the node, not a change to the allocation - so the original
     * counts go back when the map is done. Emptied by
     * prte_rmaps_base_restore_resized() at the end of every map. */
    pmix_list_t resized_nodes;
    /* the same entries keyed by node, so recording one and finding a
     * node's original count are not a walk of the list: a hostfile capping
     * every node recorded each of them, and walking the list for every one
     * made filtering a job's nodes quadratic. Set up on first use. */
    pmix_hash_table_t resized_index;
    bool resized_indexed;
} prte_rmaps_base_t;

/* one entry of prte_rmaps_base.resized_nodes: the node is borrowed, since
 * the pool owns it and outlives any mapping */
typedef struct {
    pmix_list_item_t super;
    prte_node_t *node;
    int32_t slots;
    /* whether the node carried PRTE_NODE_FLAG_SLOTS_GIVEN before we re-sized
     * it. Growing a node to satisfy a "-host node:N" sets that flag, and it
     * decides whether a later job may oversubscribe the node - so it has to
     * go back with the count. */
    bool slots_given;
} prte_rmaps_base_resize_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_rmaps_base_resize_t);

/**
 * Global instance of rmaps-wide framework data
 */
PRTE_EXPORT extern prte_rmaps_base_t prte_rmaps_base;

/**
 * Select an rmaps component / module
 */
typedef struct {
    pmix_list_item_t super;
    int pri;
    prte_rmaps_base_module_t *module;
    pmix_mca_base_component_t *component;
} prte_rmaps_base_selected_module_t;
PMIX_CLASS_DECLARATION(prte_rmaps_base_selected_module_t);

/*
 * Map a job
 */
PRTE_EXPORT void prte_rmaps_base_map_job(int sd, short args, void *cbdata);

/* pretty-print functions */
PRTE_EXPORT char *prte_rmaps_base_print_mapping(prte_mapping_policy_t mapping);
PRTE_EXPORT char *prte_rmaps_base_print_ranking(prte_ranking_policy_t ranking);

/* Record that this mapping re-sized a node, so the count it had before can be
 * put back when the map completes. Recording the same node twice keeps the
 * first (original) value. Call this BEFORE changing the node. */
PRTE_EXPORT void prte_rmaps_base_record_resize(prte_node_t *node, int32_t slots);

/* Put every re-sized node back the way we found it. Called on both outcomes
 * of a map: a job that failed to map has no more claim on the extra slots
 * than one that succeeded. */
PRTE_EXPORT void prte_rmaps_base_restore_resized(void);

/* A hostfile app names is read as the owner of jdata, the job app belongs
 * to - passed rather than taken from app->job, which only some paths set. */
PRTE_EXPORT int prte_rmaps_base_filter_nodes(prte_job_t *jdata, prte_app_context_t *app,
                                             pmix_list_t *nodes, bool remove);

PRTE_EXPORT int prte_rmaps_base_set_default_mapping(prte_job_t *jdata,
                                                    prte_rmaps_options_t *options);
PRTE_EXPORT int prte_rmaps_base_set_mapping_policy(prte_job_t *jdata, char *spec);

/* Resolve an interleave level name to its hwloc object type.  Returns
 * false for a name that is not an accepted level - which includes "node",
 * deliberately: SPAN owns the cross-node dimension. */
PRTE_EXPORT bool prte_rmaps_base_interleave_level(const char *name,
                                                 hwloc_obj_type_t *type);
PRTE_EXPORT int prte_rmaps_base_set_app_mapping_policy(prte_app_context_t *app,
                                                        char *spec);
PRTE_EXPORT int prte_rmaps_base_set_app_ranking_policy(prte_app_context_t *app,
                                                        char *spec);
PRTE_EXPORT int prte_rmaps_base_set_app_binding_policy(prte_app_context_t *app,
                                                        char *spec);

/* move the qualifiers that describe the whole job off the apps that carried
 * them, holding the apps to agreeing about them. The agreed oversubscription
 * directive and the nolocal answer are returned rather than written to the
 * job, for the caller to apply once the job's mapping policy has been
 * resolved - resolving it assigns the whole policy word and would otherwise
 * overwrite them */
PRTE_EXPORT int prte_rmaps_base_hoist_job_directives(prte_job_t *jdata,
                                                     prte_mapping_policy_t *oversubscribe,
                                                     bool *nolocal);

PRTE_EXPORT int prte_rmaps_base_set_default_ranking(prte_job_t *jdata,
                                                    prte_rmaps_options_t *options);
PRTE_EXPORT int prte_rmaps_base_set_ranking_policy(prte_job_t *jdata, char *spec);

PRTE_EXPORT void prte_rmaps_base_display_map(prte_job_t *jdata);
PRTE_EXPORT void prte_rmaps_base_report_bindings(prte_job_t *jdata,
                                                 prte_rmaps_options_t *options);

PRTE_EXPORT int prte_rmaps_base_get_ncpus(prte_node_t *node,
                                          hwloc_obj_t obj,
                                          prte_rmaps_options_t *options);

PRTE_EXPORT bool prte_rmaps_base_check_avail(prte_job_t *jdata,
                                             prte_app_context_t *app,
                                             prte_node_t *node,
                                             pmix_list_t *node_list,
                                             hwloc_obj_t obj,
                                             prte_rmaps_options_t *options);

PRTE_EXPORT int prte_rmaps_base_check_oversubscribed(prte_job_t *jdata,
                                                     prte_app_context_t *app,
                                                     prte_node_t *node,
                                                     prte_rmaps_options_t *options);

PRTE_EXPORT void prte_rmaps_base_get_cpuset(prte_job_t *jdata,
                                            prte_node_t *node,
                                            prte_rmaps_options_t *options);

/* Enumerating the devices a node offers - see rmaps_base_devices.c.
 *
 * "begin" builds the per-node picture and hands back an opaque context;
 * "count" is how many processes that node can take, "locale" the object the
 * j-th of them is placed against, "record" notes on a proc which devices it
 * was given, and "end" releases the context.  A caller that places more than
 * one process per device calls "locale" repeatedly with the same index.
 *
 * "begin" also performs the checks that must happen before any process is
 * placed on the node: that every GPU carries an identity its runtime
 * accepts, that the requested binding is not coarser than the devices are
 * local to, and whether every device shares one locality (a warning, not an
 * error).  Its diagnostics are about "jdata". */
PRTE_EXPORT int prte_rmaps_base_devices_begin(prte_job_t *jdata,
                                              prte_node_t *node,
                                              prte_rmaps_options_t *opts,
                                              void **ctx);
PRTE_EXPORT unsigned prte_rmaps_base_devices_count(prte_node_t *node,
                                                   prte_rmaps_options_t *opts,
                                                   void *ctx);
PRTE_EXPORT hwloc_obj_t prte_rmaps_base_devices_locale(prte_node_t *node,
                                                       prte_rmaps_options_t *opts,
                                                       void *ctx, unsigned j);
PRTE_EXPORT int prte_rmaps_base_devices_record(prte_proc_t *proc,
                                               prte_rmaps_options_t *opts,
                                               void *ctx, unsigned j);
PRTE_EXPORT void prte_rmaps_base_devices_end(void *ctx);
/* Give the devices "record" noted on a proc the uuids they have on the node
 * that proc runs on.  For the daemon hosting the proc: "topo" is that node's
 * own topology and "nodename" its name. */
PRTE_EXPORT void prte_rmaps_base_devices_localize(pmix_data_array_t *devices,
                                                  hwloc_topology_t topo,
                                                  const char *nodename);
/* How many processes the whole node list can take, for the "are there
 * enough?" check a mapper makes before placing any of them.  Counts the
 * devices only - none of begin()'s checks - and fails if a node cannot be
 * enumerated at all. */
PRTE_EXPORT int prte_rmaps_base_devices_total(pmix_list_t *node_list,
                                              prte_rmaps_options_t *opts,
                                              size_t *total);
/* True when a --map-by device= value names one device rather than a class.
 * A named device is shared by every process placed near it. */
PRTE_EXPORT bool prte_rmaps_base_devices_named(const char *spec);

PRTE_EXPORT int prte_rmaps_base_check_support(prte_job_t *jdata,
                                              prte_node_t *node,
                                              prte_rmaps_options_t *options);

END_C_DECLS

#endif
