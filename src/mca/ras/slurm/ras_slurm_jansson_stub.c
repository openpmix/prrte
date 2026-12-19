/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include "ras_slurm.h"

/**
 * Check if we have the Jansson library available in compilation
 */
bool prte_ras_slurm_have_jansson(void)
{
    return false;
}

/*
 * Extract SLURM job fields; returns PRTE_ERR_NOT_AVAILABLE if built without Jansson.
 */
int prte_ras_slurm_extract_job_fields(pmix_hash_table_t *values_table,
                                      prte_ras_slurm_times_fn_t done, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(values_table, done, cbdata);
    pmix_output(0, "ras:slurm:extract_job_fields: "
                "Jansson support is required but not enabled in this build");
    return PRTE_ERR_NOT_AVAILABLE;
}

/**
 * Add new SLURM job resources; returns PRTE_ERR_NOT_AVAILABLE if built without Jansson.
 */
int prte_ras_slurm_add_modified_resources(const char *slurm_jobid, pmix_list_t *node_list,
                                          prte_ras_slurm_done_fn_t done, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(slurm_jobid, node_list, done, cbdata);

    pmix_output(0, "ras:slurm:add_modified_resources: "
                "Jansson support is required but not enabled in this build");
    return PRTE_ERR_NOT_AVAILABLE;
}

int prte_ras_slurm_detach_nodes(const char *slurm_jobid, prte_session_t *session,
                                prte_ras_slurm_detach_fn_t done, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(slurm_jobid, session, done, cbdata);

    pmix_output(0, "ras:slurm:detach_nodes: "
                "Jansson support is required but not enabled in this build");
    return PRTE_ERR_NOT_AVAILABLE;
}

/**
 * Wait for SLURM job resources; returns PRTE_ERR_NOT_AVAILABLE if built without Jansson.
 */
int prte_ras_slurm_check_resources(const char *slurm_jobid, prte_ras_slurm_times_fn_t done,
                                   void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(slurm_jobid, done, cbdata);
    pmix_output(0, "ras:slurm:wait_resources: "
                "Jansson support is required but not enabled in this build");
    return PRTE_ERR_NOT_AVAILABLE;
}

/**
 * Read a job's start/end times; returns PRTE_ERR_NOT_AVAILABLE if built without Jansson.
 */
int prte_ras_slurm_get_job_times(const char *slurm_jobid, prte_ras_slurm_times_fn_t done,
                                 void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(slurm_jobid, done, cbdata);
    pmix_output(0, "ras:slurm:get_job_times: "
                "Jansson support is required but not enabled in this build");
    return PRTE_ERR_NOT_AVAILABLE;
}
