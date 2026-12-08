/*
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2018-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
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

#ifndef PRTE_MCA_STATE_BASE_H
#define PRTE_MCA_STATE_BASE_H

/*
 * includes
 */
#include "prte_config.h"
#include "constants.h"

#include <stdio.h>

#include "src/class/pmix_list.h"
#include "src/util/pmix_printf.h"

#include "src/mca/mca.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/mca/state/state.h"

BEGIN_C_DECLS

/**
 * Struct to hold data global to the state framework
 */
typedef struct {
    int parent_fd;
    bool ready_msg;
    bool run_fdcheck;
    bool recoverable;
    int max_restarts;
    bool continuous;
    bool error_non_zero_exit;
    bool show_launch_progress;
    bool notifyerrors;
    bool autorestart;
    /* DVM state logging - see state_base_log.c.  log_path is owned by the
     * MCA variable system; log_file and log_fp are ours. */
    bool log_jobstate;
    bool log_procstate;
    char *log_path;
    char *log_file;
    FILE *log_fp;
} prte_state_base_t;
PRTE_EXPORT extern prte_state_base_t prte_state_base;

/* select a component */
PRTE_EXPORT int prte_state_base_select(void);

/*
 * DVM state logging (state_base_log.c)
 */
PRTE_EXPORT int prte_state_base_log_resolve_dir(const char *path, const char *base, char **dir);
PRTE_EXPORT void prte_state_base_log_open(void);
PRTE_EXPORT void prte_state_base_log_close(void);
PRTE_EXPORT void prte_state_base_log_job(prte_job_t *jdata, prte_job_state_t state);
PRTE_EXPORT void prte_state_base_log_proc(const pmix_proc_t *proc, prte_proc_state_t state);

/* debug tools */
PRTE_EXPORT void prte_state_base_print_job_state_machine(void);

PRTE_EXPORT void prte_state_base_print_proc_state_machine(void);

PRTE_EXPORT void prte_state_base_print_setop_state_machine(void);

PRTE_EXPORT int prte_state_base_set_default_rto(prte_job_t *jdata,
                                                prte_rmaps_options_t *options);

PRTE_EXPORT int prte_state_base_set_runtime_options(prte_job_t *jdata, char *spec);
PRTE_EXPORT bool prte_state_base_report_child_sep(const char *spec);

/*
 * Base functions
 */
PRTE_EXPORT void prte_state_base_activate_job_state(prte_job_t *jdata, prte_job_state_t state);

PRTE_EXPORT int prte_state_base_add_job_state(prte_job_state_t state, prte_state_cbfunc_t cbfunc);

PRTE_EXPORT int prte_state_base_set_job_state_callback(prte_job_state_t state,
                                                       prte_state_cbfunc_t cbfunc);

PRTE_EXPORT int prte_state_base_remove_job_state(prte_job_state_t state);

PRTE_EXPORT void prte_state_base_activate_proc_state(pmix_proc_t *proc, prte_proc_state_t state);

PRTE_EXPORT int prte_state_base_add_proc_state(prte_proc_state_t state, prte_state_cbfunc_t cbfunc);

PRTE_EXPORT int prte_state_base_set_proc_state_callback(prte_proc_state_t state,
                                                        prte_state_cbfunc_t cbfunc);

PRTE_EXPORT int prte_state_base_remove_proc_state(prte_proc_state_t state);

PRTE_EXPORT void prte_util_print_proc_state_machine(void);

PRTE_EXPORT void prte_state_base_activate_setop_state(prte_setop_t *setop, prte_setop_state_t state);

PRTE_EXPORT int prte_state_base_add_setop_state(prte_setop_state_t state, prte_state_cbfunc_t cbfunc);

PRTE_EXPORT int prte_state_base_set_setop_state_callback(prte_setop_state_t state,
                                                        prte_state_cbfunc_t cbfunc);

PRTE_EXPORT int prte_state_base_remove_setop_state(prte_setop_state_t state);

PRTE_EXPORT void prte_util_print_setop_state_machine(void);

/* common state processing functions */
PRTE_EXPORT void prte_state_base_local_launch_complete(int fd, short argc, void *cbdata);
PRTE_EXPORT void prte_state_base_report_progress(int fd, short argc, void *cbdata);
PRTE_EXPORT void prte_state_base_track_procs(int fd, short argc, void *cbdata);
PRTE_EXPORT void prte_state_base_check_fds(prte_job_t *jdata);

/* Record one half of a local proc's termination and, if that completes the
 * pair, declare the proc terminated.
 *
 * A local proc is accounted terminated only when two independent things have
 * both happened: its output has drained and its pipes are closed
 * (PRTE_PROC_FLAG_IOF_COMPLETE), and the child has been reaped
 * (PRTE_PROC_FLAG_WAITPID).  Either can be last, so whichever arrives second
 * has to be the one that activates PRTE_PROC_STATE_TERMINATED - which means
 * the same test has to sit on both arms, and the two must agree.  They did
 * not: the copies had drifted apart, and one route through the error manager
 * had no copy at all, so a proc that took it was never counted and its
 * daemon's batched report to the master was never sent.  This is that test,
 * once.
 *
 * Callers must NOT set the flag themselves and then call here - pass it in.
 * Setting it early opens a window in which the other half, already queued,
 * fires the join before this caller has finished deciding what the proc's
 * state is.
 */
PRTE_EXPORT void prte_state_base_join(prte_proc_t *pdata, pmix_proc_t *proc,
                                      prte_proc_flags_t half);
/* A lifetime ended: drop the published data that was not to outlive it.
 *
 * Each is called by the process that holds the store having to act - a
 * daemon for its own local-range data, the master for everything else - so
 * these are calls rather than messages, and a purge costs nothing when
 * nothing was ever published.  The master additionally relays to an
 * external data server where one is configured, since that store lives in
 * another DVM.
 *
 * Which one a caller reaches for is which lifetime it is in a position to
 * observe.  A daemon knows when its own child exits and when the master
 * tells it a namespace is over; it does NOT know when an application has
 * ended DVM-wide, and its own share of a job finishing is not a lifetime at
 * all - the job may still be running on every other node. */
PRTE_EXPORT void prte_state_base_purge_proc(pmix_proc_t *proc);
PRTE_EXPORT void prte_state_base_purge_app(prte_job_t *jdata, prte_app_idx_t idx);
PRTE_EXPORT void prte_state_base_purge_nspace(pmix_nspace_t nspace);
PRTE_EXPORT void prte_state_base_purge_session(uint32_t session_id);

/* A proc reported a state and we hold no job object to account it against.
 * Both track_procs implementations call this instead of dropping the
 * report on the floor - see the comment on the definition. */
PRTE_EXPORT void prte_state_base_orphaned_proc(pmix_proc_t *proc, prte_proc_state_t state);

// resource recovery
PRTE_EXPORT void prte_state_base_recover_resources(prte_job_t *jdata, prte_proc_t *pptr);

/* How the cpus of a proc of the given app were consumed when it was bound,
 * so they can be given back the same way: the object type one binding took
 * (a core, or a hwthread for procs whose cpus are hwthreads), or - when
 * *takeall is true - every cpu of the binding.  The app's own directives
 * win over the job's, since apps of one job may differ; app may be NULL. */
PRTE_EXPORT void prte_state_base_cpu_release_policy(prte_job_t *jdata, prte_app_context_t *app,
                                                    hwloc_obj_type_t *type, bool *takeall);

END_C_DECLS

#endif
