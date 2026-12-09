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
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2017-2019 Intel, Inc.  All rights reserved.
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

#include "src/event/event-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/mca.h"
#include "src/runtime/prte_globals.h"

#include "src/mca/ras/base/base.h"

/* NOTE: the RAS does not require a proxy as only the
 * HNP can open the framework in prte_init - non-HNP
 * procs are not allowed to allocate resources
 */

/*
 * The following file was created by configure.  It contains extern
 * statements and the definition of an array of pointers to each
 * component's public pmix_mca_base_component_t struct.
 */

#include "src/mca/ras/base/static-components.h"

/*
 * Global variables
 */
prte_ras_base_t prte_ras_base = {
    .selected_modules = PMIX_LIST_STATIC_INIT(prte_ras_base.selected_modules),
    .scheduler_owned = false,
    .deferred_releases = PMIX_LIST_STATIC_INIT(prte_ras_base.deferred_releases),
    .deferred_shrinks = PMIX_LIST_STATIC_INIT(prte_ras_base.deferred_shrinks),
    .total_slots_alloc = 0,
    .multiplier = 0,
    .launch_orted_on_hn = false,
    .allocation_established = false,
    .departures = PMIX_LIST_STATIC_INIT(prte_ras_base.departures),
    .departure_timeout = 5
};

static int ras_register(pmix_mca_base_register_flag_t flags)
{
    PRTE_HIDE_UNUSED_PARAMS(flags);

    prte_ras_base.multiplier = 1;
    pmix_mca_base_var_register("prte", "ras", "base", "multiplier",
                               "Simulate a larger cluster by launching N daemons/node",
                               PMIX_MCA_BASE_VAR_TYPE_INT,
                               &prte_ras_base.multiplier);

    prte_ras_base.launch_orted_on_hn = false;
    pmix_mca_base_var_register("prte", "ras", "base", "launch_orted_on_hn",
                               "Launch an prte daemon on the head node",
                               PMIX_MCA_BASE_VAR_TYPE_BOOL,
                               &prte_ras_base.launch_orted_on_hn);

    /* A daemon a shrink takes out leaves on its own within a couple of
     * seconds of receiving the shrink (prted_comm.c), and we hear of it when
     * its connection fails. Until then it still holds its node - its PMIx
     * rendezvous among other things - so the shrink is not reported done; this
     * is how long to wait for a departure we may not be told of. */
    prte_ras_base.departure_timeout = 5;
    pmix_mca_base_var_register("prte", "ras", "base", "departure_timeout",
                               "Seconds to wait for the daemons a shrink takes out to depart before "
                               "reporting the shrink done anyway (default: 5)",
                               PMIX_MCA_BASE_VAR_TYPE_INT,
                               &prte_ras_base.departure_timeout);
    return PRTE_SUCCESS;
}

static int prte_ras_base_close(void)
{
    prte_ras_base_selected_module_t *mod;

    /* Answer anything still parked behind a grow that is never going to
     * resolve now.  The requester released nothing, so it must be told rather
     * than left waiting on a completion event the DVM can no longer raise. */
    prte_ras_base_flush_deferred_releases(PMIX_ERR_UNREACH);
    prte_ras_base_drop_departures();

    /* Close selected components */
    PMIX_LIST_FOREACH(mod, &prte_ras_base.selected_modules, prte_ras_base_selected_module_t) {
        if (NULL != mod->module->finalize) {
            mod->module->finalize();
        }
    }
    PMIX_LIST_DESTRUCT(&prte_ras_base.selected_modules);
    PMIX_LIST_DESTRUCT(&prte_ras_base.deferred_releases);
    PMIX_LIST_DESTRUCT(&prte_ras_base.deferred_shrinks);
    PMIX_LIST_DESTRUCT(&prte_ras_base.departures);

    return pmix_mca_base_framework_components_close(&prte_ras_base_framework, NULL);
}

/**
 * Function for finding and opening either all MCA components, or the one
 * that was specifically requested via a MCA parameter.
 */
static int prte_ras_base_open(pmix_mca_base_open_flag_t flags)
{
    /* init the globals.  The static initializers above leave each list's
     * sentinel NULL-linked -- safe to read as empty, but NOT safe to append
     * to -- so both have to be constructed here before anything uses them. */
    PMIX_CONSTRUCT(&prte_ras_base.selected_modules, pmix_list_t);
    PMIX_CONSTRUCT(&prte_ras_base.deferred_releases, pmix_list_t);
    PMIX_CONSTRUCT(&prte_ras_base.deferred_shrinks, pmix_list_t);
    PMIX_CONSTRUCT(&prte_ras_base.departures, pmix_list_t);

    /* Open up all available components */
    return pmix_mca_base_framework_components_open(&prte_ras_base_framework, flags);
}

PRTE_MCA_BASE_FRAMEWORK_DECLARE(ras, "PRTE Resource Allocation Subsystem", ras_register,
                                prte_ras_base_open, prte_ras_base_close,
                                prte_ras_base_static_components,
                                PMIX_MCA_BASE_FRAMEWORK_FLAG_DEFAULT);

PMIX_CLASS_INSTANCE(prte_ras_base_selected_module_t,
                    pmix_list_item_t,
                    NULL, NULL);
