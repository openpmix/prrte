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
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2017-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2024 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 */

#ifndef PRTE_MCA_RMAPS_PRIVATE_H
#define PRTE_MCA_RMAPS_PRIVATE_H

/*
 * includes
 */
#include "prte_config.h"
#include "types.h"

#include "src/hwloc/hwloc-internal.h"
#include "src/runtime/prte_globals.h"

#include "src/mca/schizo/schizo.h"
#include "src/mca/rmaps/rmaps.h"

BEGIN_C_DECLS

/*
 * Base API functions
 */

/* LOCAL FUNCTIONS for use by RMAPS components */

PRTE_EXPORT int prte_rmaps_base_get_target_nodes(pmix_list_t *node_list, int32_t *total_num_slots,
                                                 prte_job_t *jdata, prte_app_context_t *app,
                                                 prte_mapping_policy_t policy, bool initial_map,
                                                 bool silent, bool keepall);

PRTE_EXPORT int prte_rmaps_base_node_proc_limit(const prte_node_t *node);
/* The most slots this node may have in use: its slots_max where something
 * set one, else prte_rmaps_base_max_slots_per_node. 0 is no limit */
PRTE_EXPORT int32_t prte_rmaps_base_node_slots_max(const prte_node_t *node);
PRTE_EXPORT prte_proc_t *prte_rmaps_base_setup_proc(prte_job_t *jdata,
                                                    prte_app_idx_t idx,
                                                    prte_node_t *node,
                                                    hwloc_obj_t obj,
                                                    prte_rmaps_options_t *options);

PRTE_EXPORT void prte_rmaps_base_get_starting_point(pmix_list_t *node_list,
                                                    prte_job_t *jdata);


/* The binding directive that governs the app being mapped: its own where it
 * gave one, else the job's */
#define PRTE_RMAPS_BIND_WORD(j, o) ((0 != (o)->appbind) ? (o)->appbind : (j)->map->binding)

/* May this job place procs on this node? */
PRTE_EXPORT bool prte_rmaps_base_node_usable(prte_job_t *jdata, prte_node_t *node);

/* Mark cpus the user named for a proc as in use on its node, noting which of
 * them were still free if not all were */
PRTE_EXPORT void prte_rmaps_base_take_cpus(prte_proc_t *proc, prte_node_t *node,
                                           hwloc_const_cpuset_t cpus);

/* Can procs mapped this way be ranked this way? */
PRTE_EXPORT bool prte_rmaps_base_rank_ok(prte_mapping_policy_t map, prte_ranking_policy_t rank);

PRTE_EXPORT int prte_rmaps_base_compute_vpids(prte_job_t *jdata,
                                              prte_rmaps_options_t *options,
                                              int app_idx,
                                              uint32_t *next_vpid);

/* Resolve a single app's options from the job-level defaults plus the app's
 * per-app PRTE_APP_* attributes.  Exposed (non-static) so the unit tests can
 * exercise the override/masking/default-derivation logic directly. */
PRTE_EXPORT int prte_rmaps_base_resolve_app_options(prte_job_t *jdata,
                                                    prte_app_context_t *app,
                                                    prte_rmaps_options_t *opts);

/* Derive the default ranking/binding policy from a mapping policy.  Exposed
 * for unit testing; both return a bare PRTE_RANK_BY_* / PRTE_BIND_TO_* value. */
PRTE_EXPORT prte_ranking_policy_t prte_rmaps_base_derive_ranking(prte_mapping_policy_t mapping);
PRTE_EXPORT prte_binding_policy_t prte_rmaps_base_derive_binding(prte_rmaps_options_t *opts);

PRTE_EXPORT int prte_rmaps_base_bind_proc(prte_job_t *jdata,
                                          prte_proc_t *proc,
                                          prte_node_t *node,
                                          hwloc_obj_t obj,
                                          prte_rmaps_options_t *options);

END_C_DECLS

#endif
