/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2004-2008 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2015 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2018-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 * The PRTE Resource Allocation Subsystem (RAS)
 *
 * The resource allocation subsystem is responsible for determining
 * what (if any) resources have been allocated to the specified job
 * (via some prior action), and to obtain an allocation (if possible)
 * if resources have NOT been previously allocated. It is anticipated
 * that PRTE users will execute an "mpirun" or other command that
 * invokes PRTE through one of two channels:
 *
 * 1. the user will login to the computing resource they intend
 * to use, request a resource allocation from that system, and then
 * execute the mpirun or other command. Thus, the allocation has
 * already been obtained prior to PRTE's initialization.  In most
 * cases, systems pass allocation information via environmental
 * parameters.  Thus, the RAS components must know the correct
 * environmental parameter to look for within the environment they
 * seek to support (e.g., an LSF component should know that LSF passes
 * allocation parameters as a specific LSF-named entity).
 *
 * 2. the user issues an mpirun command or an application that uses
 * PRTE without obtaining an allocation in advance. Thus, the associated
 * RAS component must know how to request an allocation from the
 * designated resource. If it doesn't, or it cannot obtain the allocation,
 * then it shall indicate this by setting the system to an appropriate
 * state.
 */

#ifndef PRTE_MCA_RAS_H
#define PRTE_MCA_RAS_H

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include "src/class/pmix_list.h"
#include "src/event/event-internal.h"
#include "src/mca/mca.h"
#include "src/pmix/pmix-internal.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/prte_globals.h"

BEGIN_C_DECLS

/* allocation event - the event one activates to schedule resource
 * allocation for pending jobs
 */
PRTE_EXPORT extern prte_event_t prte_allocate_event;

/*
 * ras module functions - these are not accessible to the outside world,
 * but are defined here by convention
 */

/* init the module */
typedef int (*prte_ras_base_module_init_fn_t)(void);

/**
 * Allocate resources to a job using non-blocking PMIx Allocate semantics
 */
typedef int (*prte_ras_base_module_pmix_alloc_fn_t)(
                            pmix_alloc_directive_t directive, 
                            pmix_info_t *info,
                            size_t ninfo,
                            pmix_info_cbfunc_t cbfunc,
                            void *cbdata
                );

/**
 * Allocate resources to a job.
 */
typedef int (*prte_ras_base_module_allocate_fn_t)(prte_job_t *jdata, pmix_list_t *nodes);

/* modify allocation - includes deallocation */
typedef pmix_status_t (*prte_ras_base_module_modify_fn_t)(prte_pmix_server_req_t *req);

/**
 * Notify the resource manager that a shrink campaign has completed.
 *
 * Called once the campaign's targeted daemons have departed and before
 * the final completion notification is emitted to the requester, so the
 * module can release the freed resources back to the scheduler. The
 * campaign object is passed so the module can identify which shrink
 * completed.
 */
typedef void (*prte_ras_base_module_shrink_complete_fn_t)(prte_shrink_campaign_t *campaign);

/**
 * Release an allocation associated with the given session.
 * Called when a prte_session_t is destructed. Returns PRTE_SUCCESS
 * if the module handled the release, PRTE_ERR_TAKE_NEXT_OPTION to
 * pass to the next module, or another error code on failure.
 */
typedef int (*prte_ras_base_module_release_fn_t)(prte_session_t *session);

/**
 * Cleanup module resources.
 */
typedef int (*prte_ras_base_module_finalize_fn_t)(void);

/**
 * ras module
 */
struct prte_ras_base_module_2_0_0_t {
    /** Does an external resource manager own this allocation?
     *
     * True when the nodes came from a scheduler that alone decides what this
     * DVM holds - Slurm, PBS, LSF, Flux, gridengine, or a PMIx scheduler.
     * PRRTE may then SELECT from the allocation but must never add to it: a
     * node the scheduler did not grant cannot be launched on, and pretending
     * otherwise produces a daemon launch that fails and takes the DVM with
     * it.  False for the allocators that are themselves the authority - a
     * hostfile, a bootstrap configuration, the synthetic test components -
     * where growing the pool on the user's say-so is exactly the point.
     */
    bool                                scheduler_owned;
    /** init */
    prte_ras_base_module_init_fn_t      init;
    /** Allocation function pointer */
    prte_ras_base_module_allocate_fn_t  allocate;
    // modify function pointer
    prte_ras_base_module_modify_fn_t    modify;
    /** Notify the RM that a shrink campaign has completed */
    prte_ras_base_module_shrink_complete_fn_t shrink_complete;
    /** Release an allocation when its session is destructed */
    prte_ras_base_module_release_fn_t   release_allocation;
    /** Finalization function pointer */
    prte_ras_base_module_finalize_fn_t  finalize;
};
/** Convenience typedef */
typedef struct prte_ras_base_module_2_0_0_t prte_ras_base_module_2_0_0_t;
/** Convenience typedef */
typedef prte_ras_base_module_2_0_0_t prte_ras_base_module_t;

/*
 * ras component
 */

/** Convenience typedef */
typedef pmix_mca_base_component_t prte_ras_base_component_t;

/* The ras framework interface version. It is stated here and nowhere
 * else: components stamp it into their struct with
 * PRTE_MCA_BASE_VERSION(ras), and the framework's declaration reaches
 * the same three by pasting its name, so the two cannot drift apart.
 * Bump it on any change to the module interface that a component built
 * against the previous one would not survive. */
#define PRTE_MCA_ras_MAJOR_VERSION   2
#define PRTE_MCA_ras_MINOR_VERSION   1
#define PRTE_MCA_ras_RELEASE_VERSION 0

END_C_DECLS

#endif
