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
 * Copyright (c) 2012-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2015-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/**
 * @file
 *
 * Resource Allocation (SLURM)
 */
#ifndef PRTE_RAS_SLURM_H
#define PRTE_RAS_SLURM_H

#include "prte_config.h"

#include <time.h>

#include "src/mca/ras/base/base.h"
#include "src/mca/ras/ras.h"
#include "src/util/prte_child.h"

#define PRTE_SLURM_ERR_STR_MAX_LEN 256
#define PRTE_SLURM_JOB_ID_MAX_LEN 20
#define PRTE_SLURM_HOSTNAME_MAX_LEN 256

/* Markers to indicate a given Slurm JSON-format number is set or infinite */
#define PRTE_SLURM_UNSET_NUM_MARKER "prte_slurm_unset"
#define PRTE_SLURM_INFINITE_NUM_MARKER "prte_slurm_inf"

BEGIN_C_DECLS

/* To check if Jansson is available in compilation */
bool prte_ras_slurm_have_jansson(void);

/* Whether this build can serve the elastic modify surface at all.  Every
 * entry point of that surface asks first, with quiet=false, so the refusal
 * is reported.  Callers that just need the answer (e.g. deciding whether to
 * set up bookkeeping at init time) pass quiet=true to suppress that. */
bool prte_ras_slurm_have_extensions(bool quiet);

/* Features requiring JSON parser.
 *
 * Each reads a job's record with "scontrol show job --json", and so each is
 * started rather than waited for: PRTE_SUCCESS means scontrol is running
 * and the callback will be told the outcome, once, from the event loop; any
 * other return means it will not be called. Whatever a call is handed to
 * fill in must last until its callback. */
typedef void (*prte_ras_slurm_done_fn_t)(int err, void *cbdata);
/* start_time and end_time as the record states them, or 0 */
typedef void (*prte_ras_slurm_times_fn_t)(int err, time_t start_time, time_t end_time,
                                          void *cbdata);
/* removed_nodes is the callback's only for the call; see detach_nodes */
typedef void (*prte_ras_slurm_detach_fn_t)(int err, pmix_pointer_array_t *removed_nodes,
                                           void *cbdata);

/* The fields of the DVM's own job, for an expander to propagate */
int prte_ras_slurm_extract_job_fields(pmix_hash_table_t *values_table,
                                      prte_ras_slurm_times_fn_t done, void *cbdata);
/* The nodes Slurm granted a job, appended to node_list */
int prte_ras_slurm_add_modified_resources(const char *slurm_jobid, pmix_list_t *node_list,
                                          prte_ras_slurm_done_fn_t done, void *cbdata);
/* Drop from session the nodes Slurm no longer lists for its job */
int prte_ras_slurm_detach_nodes(const char *slurm_jobid, prte_session_t *session,
                                prte_ras_slurm_detach_fn_t done, void *cbdata);
/* Whether a job is running (PRTE_SUCCESS), pending (PRTE_ERR_RESOURCE_BUSY)
 * or cancelled (PRTE_ERR_JOB_CANCELLED) */
int prte_ras_slurm_check_resources(const char *slurm_jobid, prte_ras_slurm_times_fn_t done,
                                   void *cbdata);
int prte_ras_slurm_get_job_times(const char *slurm_jobid, prte_ras_slurm_times_fn_t done,
                                 void *cbdata);

/* Features to serve cancel requests. A pending request is named by the
 * namespace that made it and its PMIX_ALLOC_REQ_ID: a req_id need not be
 * unique, so it names a request only to the job that made it. */
/* owner: the user who made the request, who may cancel it */
int prte_ras_slurm_add_pending_req(const char *nspace, const char *request_id,
                                   const char *slurm_job_id, uid_t owner);
/* PRTE_SUCCESS if uid may cancel the pending request, PRTE_ERR_PERM if not,
 * PRTE_ERR_NOT_FOUND if there is none */
int prte_ras_slurm_pending_req_permitted(const char *nspace, const char *request_id,
                                         uid_t uid);
int prte_ras_slurm_remove_pending_req(const char *nspace, const char *request_id);
int prte_ras_slurm_cancel_pending_req(const char *nspace, const char *request_id);
int prte_ras_slurm_modify_cancel_init(void);
int prte_ras_slurm_modify_cancel_finalize(void);
int prte_ras_slurm_serve_cancel_req(prte_pmix_server_req_t *req);

/* Features to serve extension requests */
int prte_ras_slurm_modify_extend_init(void);
int prte_ras_slurm_modify_extend_finalize(void);
int prte_ras_slurm_serve_extend_req(prte_pmix_server_req_t *req);
void prte_ras_slurm_extend_abort_request(const char *nspace, const char *request_id);

/* Features to serve release requests */
int prte_ras_slurm_modify_release_init(void);
int prte_ras_slurm_modify_release_finalize(void);
int prte_ras_slurm_serve_release_req(prte_pmix_server_req_t *req);
void prte_ras_slurm_shrink_complete(prte_shrink_campaign_t *campaign);
void prte_ras_slurm_drain_session_stack(void);

/* Common modify extend/release features */
int prte_ras_slurm_kill_job(const char *slurm_jobid);

/* Commands run through prte_child, recorded until they end so that
 * finalize can disown what still runs (ras_slurm_modify_common.c) */
extern bool prte_ras_slurm_finalizing;
int prte_ras_slurm_cmd_start(const prte_child_opts_t *opts, prte_child_t **child,
                             bool kill_at_finalize);
void prte_ras_slurm_cmds_finalizing(void);
void prte_ras_slurm_cmds_finalize(void);
void prte_ras_slurm_cmd_opts(prte_child_opts_t *opts, char **argv, prte_child_exit_fn_t exit_fn,
                             void *cbdata);
const char *prte_ras_slurm_cmd_said(prte_child_t *child);
int prte_ras_slurm_token_has_control_chars(const char *s, size_t len, bool *has_control_chars);

/* Common features for the module */
int prte_ras_slurm_validate_jobid(const char *slurm_jobid);
int prte_ras_slurm_validate_hostname(const char *hostname);
int prte_ras_slurm_convert_jobid(const char *slurm_jobid, uint32_t *slurm_jobid_numeric);
int prte_ras_slurm_assign_new_session(const char *slurm_jobid, const char *user_refid,
                                      pmix_list_t *node_list, bool dynamic);
/* An extend Slurm has queued but not granted is a session of its own from
 * the moment salloc names the job: flagged PRTE_SESSION_FLAG_PENDING, holding
 * no nodes, under the Slurm job id that will be its PMIX_ALLOC_ID once
 * granted. That is what lets PMIX_QUERY_ALLOC_IDS list it, and a cancel
 * name it by that id. prte_ras_slurm_assign_new_session() takes it over at
 * the grant; prte_ras_slurm_drop_pending_session() releases it when the
 * request ends without one, and does nothing to one already granted. */
int prte_ras_slurm_register_pending_session(const char *slurm_jobid, const char *user_refid,
                                            const pmix_proc_t *requester);
void prte_ras_slurm_drop_pending_session(const char *slurm_jobid);
int prte_ras_slurm_tag_node_allocation(const char *slurm_jobid, pmix_list_t *node_list);

typedef struct {
    prte_ras_base_component_t super;
    int max_length;
    bool use_all;
    bool propagate_account;
    bool propagate_partition;
    bool propagate_qos;
    bool propagate_cwd;
    bool propagate_mem_per_cpu;
    bool propagate_mem_per_node;
    bool propagate_time;
    bool propagate_threads_per_core;
    bool propagate_gres;
    bool propagate_reservation;
    bool propagate_features;
    bool propagate_exclude;
    char *propagate_extra;
} prte_mca_ras_slurm_component_t;
PRTE_EXPORT extern prte_mca_ras_slurm_component_t prte_mca_ras_slurm_component;

PRTE_EXPORT extern prte_ras_base_module_t prte_ras_slurm_module;

/* String-type fields to parse from Slurm JSON,
   add corresponding entries in ras_slurm_modify_utils.c */

enum slurm_str_field {
    STR_ACCOUNT,
    STR_PARTITION,
    STR_QOS,
    STR_CWD,
    STR_TRES_PER_NODE,
    STR_RESV_NAME,
    STR_FEATURES,
    STR_EXCLUDED_NODES,
    STR_FIELD_COUNT
};

extern const char *const str_fields[STR_FIELD_COUNT];

/* Numberic object type fields to parse from Slurm JSON,
   add corresponding entries in ras_slurm_modify_utils.c */

enum slurm_num_obj_field {
    NUM_OBJ_TIME_LIMIT,
    NUM_OBJ_THREADS_PER_CORE,
    NUM_OBJ_FIELD_COUNT
};

extern const char *const num_obj_fields[NUM_OBJ_FIELD_COUNT];

/* Numberic object type fields to parse from Slurm JSON,
   add corresponding entries in ras_slurm_modify_utils.c */

enum slurm_num_obj_subfield {
    NUM_OBJ_SUBFIELD_SET,
    NUM_OBJ_SUBFIELD_INFINITE,
    NUM_OBJ_SUBFIELD_NUMBER,
    NUM_OBJ_SUBFIELD_COUNT
};

extern const char *const num_obj_subfields[NUM_OBJ_SUBFIELD_COUNT];

/* Job fields used to keep track of new allocations */

enum record_job_data_field {
    PRTE_JOB_DATA_NODES,
    PRTE_JOB_DATA_NODELIST,
    PRTE_JOB_DATA_JOB_ID,
    PRTE_JOB_DATA_COUNT
};

/* A job record member ras_slurm_propagate_extra copies into the expander,
   and the salloc argument format it is passed with, such as "--comment=%s" */

typedef struct {
    char *key;
    char *format;
} prte_ras_slurm_extra_field_t;

extern prte_ras_slurm_extra_field_t *prte_ras_slurm_extra_fields;
extern size_t prte_ras_slurm_num_extra_fields;

/* Stack item type for our session stack */

typedef struct {
    pmix_list_item_t super;
    prte_session_t *session;
    int nodes_in_session;
} prte_session_stack_item_t;
PMIX_CLASS_DECLARATION(prte_session_stack_item_t);

/* Stack to keep track of our Slurm allocations in LIFO order */

extern pmix_list_t *prte_slurm_session_stack;

END_C_DECLS

#endif
