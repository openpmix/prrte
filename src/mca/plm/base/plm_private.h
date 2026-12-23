/*
 * Copyright (c) 2004-2006 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2017-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 */

#ifndef MCA_PLM_PRIVATE_H
#define MCA_PLM_PRIVATE_H

/*
 * includes
 */
#include "prte_config.h"
#include "types.h"

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif /* HAVE_SYS_TIME_H */

#include "src/class/pmix_list.h"
#include "src/class/pmix_pointer_array.h"
#include "src/mca/base/pmix_mca_base_framework.h"

#include "src/mca/odls/odls_types.h"
#include "src/mca/plm/plm_types.h"
#include "src/rml/rml_types.h"
#include "src/runtime/prte_globals.h"

BEGIN_C_DECLS

PRTE_EXPORT extern pmix_mca_base_framework_t prte_plm_base_framework;

/* globals for use solely within PLM framework */
typedef struct {
    /* base nspace for this DVM */
    char *base_nspace;
    /* next jobid */
    uint32_t next_jobid;
    /* daemon nodes assigned at launch */
    bool daemon_nodes_assigned_at_launch;
    /* include MCA params found in our environment on the prted cmd line.
     * Set false by a component (e.g., ssh, via plm_ssh_pass_environ_mca_params)
     * when the resulting command line would be too long for the launcher */
    bool pass_environ_mca_params;
    size_t node_regex_threshold;
} prte_plm_globals_t;
/**
 * Global instance of PLM framework data
 */
PRTE_EXPORT extern prte_plm_globals_t prte_plm_globals;

/*
 * Launch support
 */
PRTE_EXPORT void prte_plm_base_daemon_callback(int status, pmix_proc_t *sender,
                                               pmix_data_buffer_t *buffer, prte_rml_tag_t tag,
                                               void *cbdata);
PRTE_EXPORT void prte_plm_base_daemon_failed(int status, pmix_proc_t *sender,
                                             pmix_data_buffer_t *buffer, prte_rml_tag_t tag,
                                             void *cbdata);
PRTE_EXPORT void prte_plm_base_stack_trace_recv(int status, pmix_proc_t *sender,
                                                pmix_data_buffer_t *buffer,
                                                prte_rml_tag_t tag, void *cbdata);

PRTE_EXPORT int prte_plm_base_create_jobid(prte_job_t *jdata);
/* Decide whom a job arriving in a launch request belongs to, from the
 * request's sender and the process that asked for it (proxy). Returns
 * PRTE_ERR_NOT_FOUND - and leaves the job ownerless - when that process's
 * job is not one the master holds: there is then no user to run it as. */
PRTE_EXPORT int prte_plm_base_job_owner(prte_job_t *jdata, const pmix_proc_t *sender,
                                        const pmix_proc_t *proxy);
/* A process set name is unique in the DVM, as a group's ID is. It is in use
 * when it is another accepted job's (one given to jdata itself is not counted;
 * jdata may be NULL) that has not ended, was defined by a job-control request
 * and the job of a member has not ended, or is the namespace of a job. Master
 * only. */
PRTE_EXPORT bool prte_plm_base_pset_in_use(prte_job_t *jdata, const char *name);
/* Check the process set names jdata's apps were given (PMIX_PSET_NAME):
 * PRTE_EXISTS if one is in use, or is given to two of the apps. That name is
 * then returned in name, for the caller to free. PRTE_SUCCESS otherwise. Master
 * only. */
PRTE_EXPORT int prte_plm_base_check_psets(prte_job_t *jdata, char **name);
/* Load nspace with the next "base@N" no job or tool of ours holds */
PRTE_EXPORT int prte_plm_base_next_jobid(pmix_nspace_t nspace);

/* Check the jobs jdata names to be placed with - a debugger daemons' target
 * (PMIX_DEBUG_TARGET) or a colocation target (PMIX_COLOCATE_PROCS).
 * PRTE_ERR_PERM if one has procs in a session jdata's owner may not use:
 * its own session or any it was spawned across. The new job's procs go on
 * the target's nodes, so they are the target sessions' to give, by the
 * rule a job naming a session itself is held to. Access to the target job
 * itself is the debugger's to judge, not ours. PRTE_ERR_NOT_FOUND if we
 * hold no job for a target that places the job - a colocation target, or
 * a debug target daemons are colocated with: it could only be one created
 * later under that name. Either way the first such namespace is copied
 * into ns. PRTE_SUCCESS otherwise. */
PRTE_EXPORT int prte_plm_base_check_targets(prte_job_t *jdata, const pmix_proc_t *requestor,
                                            pmix_nspace_t ns);
/* Whether nspace is one of the DVM's own names: "base@N", N a number.
 * Those are the DVM's to hand out - see prte_pmix_server_tool_may_name */
PRTE_EXPORT bool prte_plm_base_dvm_nspace(const char *nspace);
PRTE_EXPORT int prte_plm_base_set_hnp_name(void);
PRTE_EXPORT int prte_plm_base_setup_prted_cmd(int *argc, char ***argv);
PRTE_EXPORT int prte_plm_base_setup_virtual_machine(prte_job_t *jdata);
PRTE_EXPORT void prte_plm_base_fence_release(void);
PRTE_EXPORT void prte_plm_base_abort_premap_held(void);
PRTE_EXPORT void prte_plm_base_grow_drain(bool success);
PRTE_EXPORT bool prte_plm_base_grow_target_failed(pmix_rank_t rank);
PRTE_EXPORT bool prte_plm_base_daemon_given_up(const prte_proc_t *daemon);
PRTE_EXPORT void prte_plm_base_reset_dvm_node(prte_node_t *node);
PRTE_EXPORT bool prte_plm_base_job_needs_remap(prte_job_t *jdata);
PRTE_EXPORT void prte_plm_base_reset_proc_map(prte_job_t *jdata);
/* Record a requester for the NEXT grow campaign to answer.  A grow normally
 * resolves its requesters from the session that owns the nodes it launches
 * on; an activation creates no session (it names nodes the allocation already
 * held), so its requester is carried here from the moment the request is
 * granted until a campaign exists to answer it.  Only worth calling where a
 * campaign is expected - i.e. in elastic mode - though an entry no campaign
 * adopts is answered rather than stranded. */
PRTE_EXPORT int prte_plm_base_add_grow_requester(const pmix_proc_t *requester,
                                                 const char *alloc_id,
                                                 const char *req_id);

/* Answer, with failure, every requester still waiting for a campaign that
 * will now never be recorded.  Called when the framework closes. */
PRTE_EXPORT void prte_plm_base_flush_grow_requesters(void);

/* emit the spec's phase-two completion event to the size-change requester:
 * PMIX_DVM_IS_READY when success, else PMIX_ERR_DVM_MOD carrying `cause`.
 * Compiles to a no-op when PMIx lacks the DVM modification event codes. */
PRTE_EXPORT void prte_plm_base_dvm_mod_notify(const pmix_proc_t *requester,
                                              const char *alloc_id,
                                              const char *req_id,
                                              bool success,
                                              pmix_status_t cause);

/* Adding processes to a running job (PMIx_Spawn with
 * PMIX_SPAWN_ADD_TO_NSPACE) - see plm_base_job_grow.c.
 *
 * _check: may this request grow the job it names?  Answered as the request
 *     arrives, so a refusal reaches the requester as the spawn's status.
 * _start: the request has reached INIT, which is where it leaves the launch
 *     path and is served; it hands over its reference.
 * _growing: a grow is in flight on this job.
 * _launched: the job has gone RUNNING again; answer the grow, if it was one.
 * _failed: a launch failure the errmgr was given; true if it was the grow's,
 *     which has then been rolled back and answered.
 * _abandoned: the job a grow is in flight on has begun to end.
 * _cancel: the job is ending; answer the grows that will now not happen. */
PRTE_EXPORT int prte_plm_base_job_grow_check(prte_job_t *req, const pmix_proc_t *requester);
PRTE_EXPORT void prte_plm_base_job_grow_start(prte_job_t *req);
PRTE_EXPORT bool prte_plm_base_job_growing(prte_job_t *jdata);
PRTE_EXPORT bool prte_plm_base_job_grow_launched(prte_job_t *jdata);
PRTE_EXPORT bool prte_plm_base_job_grow_failed(prte_job_t *jdata, prte_job_state_t state);
PRTE_EXPORT bool prte_plm_base_job_grow_abandoned(prte_job_t *jdata);
PRTE_EXPORT void prte_plm_base_job_grow_cancel(prte_job_t *jdata);

/**
 * Utilities for plm components that use proxy daemons
 */
PRTE_EXPORT int prte_plm_base_prted_exit(prte_daemon_cmd_flag_t command);
PRTE_EXPORT int prte_plm_base_prted_exit_late(const pmix_proc_t *daemon);
PRTE_EXPORT int prte_plm_base_prted_terminate_job(pmix_nspace_t jobid);
PRTE_EXPORT int prte_plm_base_prted_kill_local_procs(pmix_pointer_array_t *procs);
PRTE_EXPORT int prte_plm_base_prted_signal_local_procs(pmix_nspace_t job, int32_t signal);
/* Signal the procs targets names - a job and rank each, PMIX_RANK_WILDCARD
 * for the whole job - wherever they run, in one PRTE_DAEMON_SIGNAL_LOCAL_PROCS
 * broadcast. No targets signals every proc of every job. */
PRTE_EXPORT int prte_plm_base_prted_signal_targets(const pmix_proc_t *targets, size_t ntargets,
                                                   int32_t signal);

/*
 * communications utilities
 */
PRTE_EXPORT int prte_plm_base_comm_start(void);
PRTE_EXPORT int prte_plm_base_comm_stop(void);
PRTE_EXPORT void prte_plm_base_recv(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                                    prte_rml_tag_t tag, void *cbdata);

/**
 * Construct basic PRTE Daemon command line arguments
 */
PRTE_EXPORT int prte_plm_base_prted_append_basic_args(int *argc, char ***argv, char *ess_module,
                                                      int *proc_vpid_index);

END_C_DECLS

#endif /* MCA_PLS_PRIVATE_H */
