/*
 * Copyright (c) 2011-2017 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020-2021 IBM Corporation.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"

#include <sys/types.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif /* HAVE_UNISTD_H */
#include <string.h>

#include "src/pmix/pmix-internal.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/iof/base/base.h"
#include "src/mca/odls/base/base.h"
#include "src/mca/plm/base/base.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/grpcomm/grpcomm.h"
#include "src/rml/rml.h"
#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/data_server/prte_data_server.h"
#include "src/runtime/prte_quit.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_output.h"
#include "src/util/proc_info.h"
#include "src/util/session_dir.h"

#include "src/mca/state/base/base.h"
#include "state_prted.h"

/*
 * Module functions: Global
 */
static int init(void);
static int finalize(void);

/******************
 * PRTED module
 ******************/
prte_state_base_module_t prte_state_prted_module = {
    .init = init,
    .finalize = finalize,
    .activate_job_state = prte_state_base_activate_job_state,
    .add_job_state = prte_state_base_add_job_state,
    .set_job_state_callback = prte_state_base_set_job_state_callback,
    .remove_job_state = prte_state_base_remove_job_state,
    .activate_proc_state = prte_state_base_activate_proc_state,
    .add_proc_state = prte_state_base_add_proc_state,
    .set_proc_state_callback = prte_state_base_set_proc_state_callback,
    .remove_proc_state = prte_state_base_remove_proc_state,
    .activate_setop_state = prte_state_base_activate_setop_state,
    .add_setop_state = prte_state_base_add_setop_state,
    .set_setop_state_callback = prte_state_base_set_setop_state_callback,
    .remove_setop_state = prte_state_base_remove_setop_state
};

/* Local functions */
static void track_jobs(int fd, short argc, void *cbdata);
static void track_procs(int fd, short argc, void *cbdata);
static void track_setops(int fd, short argc, void *cbdata);

/* defined default state machines */
static prte_job_state_t job_states[] = {
    PRTE_JOB_STATE_LOCAL_LAUNCH_COMPLETE,
    PRTE_JOB_STATE_READY_FOR_DEBUG
};
static prte_state_cbfunc_t job_callbacks[] = {
    track_jobs,
    track_jobs
};

static prte_proc_state_t proc_states[] = {
    PRTE_PROC_STATE_RUNNING,
    PRTE_PROC_STATE_READY_FOR_DEBUG,
    PRTE_PROC_STATE_REGISTERED,
    PRTE_PROC_STATE_IOF_COMPLETE,
    PRTE_PROC_STATE_WAITPID_FIRED,
    PRTE_PROC_STATE_TERMINATED
};
static prte_state_cbfunc_t proc_callbacks[] = {
    track_procs,
    track_procs,
    track_procs,
    track_procs,
    track_procs,
    track_procs
};

static prte_setop_state_t setop_states[] = {
    PRTE_SETOP_STATE_INIT,
    PRTE_SETOP_STATE_ADD_PROCS,
    PRTE_SETOP_STATE_PENDING,
    PRTE_SETOP_STATE_IN_FINALIZATION,
    PRTE_SETOP_STATE_SUB_PROCS,
    PRTE_SETOP_STATE_FINALIZED
};

static prte_state_cbfunc_t setops_callbacks[] = {
    track_setops,
    track_setops,
    track_setops,
    track_setops,
    track_setops,
    track_setops
};

/************************
 * API Definitions
 ************************/
static int init(void)
{
    int num_states, i, rc;

    /* setup the state machine */
    PMIX_CONSTRUCT(&prte_job_states, pmix_list_t);
    PMIX_CONSTRUCT(&prte_proc_states, pmix_list_t);
    PMIX_CONSTRUCT(&prte_setop_states, pmix_list_t);

    num_states = sizeof(job_states) / sizeof(prte_job_state_t);
    for (i = 0; i < num_states; i++) {
        rc = prte_state.add_job_state(job_states[i], job_callbacks[i]);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
        }
    }
    /* add a default error response */
    rc = prte_state.add_job_state(PRTE_JOB_STATE_FORCED_EXIT, prte_quit);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
    }
    /* add a state for when we are ordered to terminate */
    rc = prte_state.add_job_state(PRTE_JOB_STATE_DAEMONS_TERMINATED, prte_quit);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
    }
    if (5 < pmix_output_get_verbosity(prte_state_base_framework.framework_output)) {
        prte_state_base_print_job_state_machine();
    }

    /* populate the proc state machine to allow us to
     * track proc lifecycle changes
     */
    num_states = sizeof(proc_states) / sizeof(prte_proc_state_t);
    for (i = 0; i < num_states; i++) {
        rc = prte_state.add_proc_state(proc_states[i], proc_callbacks[i]);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
        }
    }
    if (5 < pmix_output_get_verbosity(prte_state_base_framework.framework_output)) {
        prte_state_base_print_proc_state_machine();
    }

    /* setup the setop state machine */
    num_states = sizeof(setop_states) / sizeof(prte_setop_state_t);
    for (i = 0; i < num_states; i++) {
        if (PRTE_SUCCESS
            != (rc = prte_state.add_setop_state(setop_states[i], setops_callbacks[i]))) {
            PRTE_ERROR_LOG(rc);
        }
    }
    /* add a default error response */
    rc = prte_state.add_setop_state(PRTE_SETOP_STATE_ERROR, track_setops);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
    }
    if (5 < pmix_output_get_verbosity(prte_state_base_framework.framework_output)) {
        prte_state_base_print_setop_state_machine();
    }
    return PRTE_SUCCESS;
}

static int finalize(void)
{
    /* cleanup the state machines */
    PMIX_LIST_DESTRUCT(&prte_proc_states);
    PMIX_LIST_DESTRUCT(&prte_job_states);
    PMIX_LIST_DESTRUCT(&prte_setop_states);

    return PRTE_SUCCESS;
}

static void track_jobs(int fd, short argc, void *cbdata)
{
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    pmix_data_buffer_t *alert = NULL;
    prte_plm_cmd_flag_t cmd;
    int rc, i;
    prte_proc_state_t running = PRTE_PROC_STATE_RUNNING;
    prte_proc_t *child;
    PRTE_HIDE_UNUSED_PARAMS(fd, argc);

    PMIX_ACQUIRE_OBJECT(caddy);

    switch (caddy->job_state) {
    case PRTE_JOB_STATE_LOCAL_LAUNCH_COMPLETE:
        PMIX_OUTPUT_VERBOSE((5, prte_state_base_framework.framework_output,
                             "%s state:prted:track_jobs sending local launch complete for job %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_JOBID_PRINT(caddy->jdata->nspace)));
        /* update the HNP with all proc states for this job */
        PMIX_DATA_BUFFER_CREATE(alert);
        /* pack update state command */
        cmd = PRTE_PLM_LOCAL_LAUNCH_COMP_CMD;
        rc = PMIx_Data_pack(NULL, alert, &cmd, 1, PMIX_UINT8);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(alert);
            goto cleanup;
        }
        /* pack the jobid */
        rc = PMIx_Data_pack(NULL, alert, &caddy->jdata->nspace, 1, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(alert);
            goto cleanup;
        }
        for (i = 0; i < prte_local_children->size; i++) {
            child = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
            if (NULL == child) {
                continue;
            }
            /* if this child is part of the job... */
            if (PMIX_CHECK_NSPACE(child->name.nspace, caddy->jdata->nspace)) {
                /* pack the child's vpid */
                rc = PMIx_Data_pack(NULL, alert, &child->name.rank, 1, PMIX_PROC_RANK);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(alert);
                    goto cleanup;
                }
                /* pack the child's pid */
                rc = PMIx_Data_pack(NULL, alert, &child->pid, 1, PMIX_PID);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(alert);
                    goto cleanup;
                }
                /* If this proc failed to start, then send that info.
                 * However if it normally terminated then do not send the info.
                 * Instead report it as running here, and the child waitpid
                 * function will send back the normal terminated state when the
                 * the job is complete.
                 *
                 * That substitution is only safe while the termination is
                 * still to come. Once the proc is flagged RECORDED its
                 * WAITPID/IOF join has already fired and been counted, so
                 * nothing further will correct a RUNNING we report now - and
                 * a short-lived proc reaches that point before the launch it
                 * is being reported for has finished. Tell the truth about
                 * one that has already gone. */
                if (PRTE_PROC_STATE_TERMINATED < child->state ||
                    PRTE_FLAG_TEST(child, PRTE_PROC_FLAG_RECORDED)) {
                    rc = PMIx_Data_pack(NULL, alert, &child->state, 1, PMIX_UINT32);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DATA_BUFFER_RELEASE(alert);
                        goto cleanup;
                    }
                    /* pack its exit code */
                    rc = PMIx_Data_pack(NULL, alert, &child->exit_code, 1, PMIX_INT32);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DATA_BUFFER_RELEASE(alert);
                        goto cleanup;
                    }
                } else {
                    /* pack the RUNNING state to avoid any race conditions */
                    rc = PMIx_Data_pack(NULL, alert, &running, 1, PMIX_UINT32);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DATA_BUFFER_RELEASE(alert);
                        goto cleanup;
                    }
                }
            }
        }
        break;

    case PRTE_JOB_STATE_READY_FOR_DEBUG:
        PMIX_OUTPUT_VERBOSE((5, prte_state_base_framework.framework_output,
                             "%s state:prted:track_jobs sending ready for debug for job %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_JOBID_PRINT(caddy->jdata->nspace)));
        /* update the HNP with all proc states for this job */
        PMIX_DATA_BUFFER_CREATE(alert);
        running = PRTE_PROC_STATE_READY_FOR_DEBUG;
        /* pack update state command */
        cmd = PRTE_PLM_READY_FOR_DEBUG_CMD;
        rc = PMIx_Data_pack(NULL, alert, &cmd, 1, PMIX_UINT8);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(alert);
            goto cleanup;
        }
        /* pack the jobid */
        rc = PMIx_Data_pack(NULL, alert, &caddy->jdata->nspace, 1, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(alert);
            goto cleanup;
        }
        for (i = 0; i < prte_local_children->size; i++) {
            child = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
            if (NULL == child) {
                continue;
            }
            /* if this child is part of the job... */
            if (PMIX_CHECK_NSPACE(child->name.nspace, caddy->jdata->nspace)) {
                /* pack the child's vpid */
                rc = PMIx_Data_pack(NULL, alert, &child->name.rank, 1, PMIX_PROC_RANK);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(alert);
                    goto cleanup;
                }
                /* pack the child's PID */
                rc = PMIx_Data_pack(NULL, alert, &child->pid, 1, PMIX_PID);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(alert);
                    goto cleanup;
                }
            }
        }
        break;

    default:
        break;
    }

    if (NULL != alert) {
        /* send it */
        PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, alert, PRTE_RML_TAG_PLM);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(alert);
        }
    }

cleanup:
    PMIX_RELEASE(caddy);
}

static void job_teardown(int fd, short argc, void *cbdata);

/* Completion of the nspace deregistration.
 *
 * This runs on the PMIx progress thread, so it does nothing but hand the
 * caddy back to ours - the teardown it resumes touches prte_job_t,
 * prte_node_t and the RML, none of which may be reached from here.
 *
 * It used to block instead: PMIx was handed a callback that woke a
 * prte_pmix_lock_t directly and track_procs sat in PRTE_PMIX_WAIT_THREAD
 * until it fired.  prte_event_base has no progress thread of its own
 * (event.c: "PRTE tools block in their own loop over the event base"), so
 * that parked the ONE thread driving it and the daemon went deaf - no RML,
 * no IOF, no other state transition - for however long PMIx took to tear
 * the nspace down, which includes its per-peer filesystem epilog.  It also
 * only worked at all because the wakeup was direct: the thread-shifted
 * wakeup the golden rule asks for could never have run on a parked thread. */
static void dereg_complete(pmix_status_t status, void *cbdata)
{
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(status);

    PRTE_PMIX_THREADSHIFT(caddy, prte_event_base, job_teardown);
}

#if PRTE_PMIX_DEREG_DEPARTS
/* Nothing waits on a client's deregistration - see track_procs */
static void dereg_client_done(pmix_status_t status, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(status, cbdata);
}
#endif

static void track_procs(int fd, short argc, void *cbdata)
{
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    pmix_proc_t *proc;
    prte_proc_state_t state;
    prte_job_t *jdata;
    prte_proc_t *pdata, *pptr, *proct;
    pmix_data_buffer_t *alert;
    int rc, i;
    prte_plm_cmd_flag_t cmd;
    PRTE_HIDE_UNUSED_PARAMS(fd, argc);

    PMIX_ACQUIRE_OBJECT(caddy);
    proc = &caddy->name;
    state = caddy->proc_state;

    pmix_output_verbose(5, prte_state_base_framework.framework_output,
                         "%s state:prted:track_procs called for proc %s state %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(proc),
                         prte_proc_state_to_str(state));

    /* get the job object for this proc */
    if (NULL == (jdata = prte_get_job_data_object(proc->nspace))) {
        prte_state_base_orphaned_proc(proc, state);
        goto cleanup;
    }
    if (PRTE_PROC_STATE_READY_FOR_DEBUG == state) {
        if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_STOP_ON_EXEC) ||
            PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_STOP_IN_INIT) ||
            PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_STOP_IN_APP)) {
            if (PMIX_RANK_LOCAL_PEERS == proc->rank) {
                jdata->num_ready_for_debug += jdata->num_local_procs;
            } else {
                jdata->num_ready_for_debug++;
            }
            if (jdata->num_ready_for_debug < jdata->num_local_procs) {
                goto cleanup;
            }
            PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                 "%s state:prted all local %s procs on node %s ready for debug",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 proc->nspace, prte_process_info.nodename));
            /* let the DVM master know we are ready */
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_READY_FOR_DEBUG);
        }
        goto cleanup;
    }

    pdata = prte_get_proc_object_by_rank(jdata, proc->rank);
    if (NULL == pdata) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        goto cleanup;
    }

    if (PRTE_PROC_STATE_RUNNING == state) {
        /* A proc can be reported RUNNING after it has already been recorded
         * as terminated, and the state must NOT go backwards when it is.
         * prte_odls_base_spawn_proc() activates RUNNING at the tail of the
         * launch, on a worker thread, while the WAITPID/IOF join that
         * records the termination runs on the progress thread - so a proc
         * short-lived enough to die and be reaped before the launch path
         * finishes gets its terminated state overwritten here, microseconds
         * after it was set. What the daemon then packs for it in the launch
         * and termination updates is RUNNING, and since the join has already
         * fired there is nothing left to correct it: the HNP believes that
         * proc is alive for the rest of the DVM's life, the job never
         * completes, terminate_orteds is never called, and prterun hangs
         * with every daemon still up.
         *
         * The WAITPID_FIRED arm below guards the opposite order for the same
         * reason ("do NOT update the proc state..."); this is that guard's
         * missing half. The launch accounting still has to advance - it is
         * what gates LOCAL_LAUNCH_COMPLETE - so count the proc either way
         * and only leave its state alone. */
        if (!PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_RECORDED)) {
            /* update the proc state */
            pdata->state = state;
        }
        jdata->num_launched++;
        if (jdata->num_launched == jdata->num_local_procs) {
            /* tell the state machine that all local procs for this job
             * were launched so that it can do whatever it needs to do,
             * like send a state update message for all procs to the HNP
             */
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_LOCAL_LAUNCH_COMPLETE);
        }
        /* don't update until we are told that all are done */
    } else if (PRTE_PROC_STATE_REGISTERED == state) {
        /* update the proc state */
        pdata->state = state;
        jdata->num_reported++;
        if (jdata->num_reported == jdata->num_local_procs) {
            /* once everyone registers, notify the HNP */

            PMIX_OUTPUT_VERBOSE((5, prte_state_base_framework.framework_output,
                                 "%s state:prted: notifying HNP all local registered",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

            /* FIXME: mark that we nned to sent notification */
            prte_remove_attribute(&jdata->attributes, PRTE_JOB_TERM_NOTIFIED);

            PMIX_DATA_BUFFER_CREATE(alert);
            /* pack registered command */
            cmd = PRTE_PLM_REGISTERED_CMD;
            rc = PMIx_Data_pack(NULL, alert, &cmd, 1, PMIX_UINT8);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(alert);
                goto cleanup;
            }
            /* pack the jobid */
            rc = PMIx_Data_pack(NULL, alert, &proc->nspace, 1, PMIX_PROC_NSPACE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(alert);
                goto cleanup;
            }

            /* pack all the local child vpids */
            for (i = 0; i < prte_local_children->size; i++) {
                pptr = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
                if (NULL == pptr) {
                    continue;
                }
                if (PMIX_CHECK_NSPACE(pptr->name.nspace, proc->nspace)) {
                    rc = PMIx_Data_pack(NULL, alert, &pptr->name.rank, 1, PMIX_PROC_RANK);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DATA_BUFFER_RELEASE(alert);
                        goto cleanup;
                    }
                }
            }
            /* send it */
            PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, alert, PRTE_RML_TAG_PLM);
            if (PRTE_SUCCESS != rc) {
                PRTE_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(alert);
            } else {
                rc = PRTE_SUCCESS;
            }
        }
    } else if (PRTE_PROC_STATE_IOF_COMPLETE == state) {
        /* do NOT update the proc state as this can hit
         * while we are still trying to notify the HNP of
         * successful launch for short-lived procs
         */
        /* Release the stdin IOF file descriptor for this child, if one
         * was defined. File descriptors for the other IOF channels - stdout,
         * stderr, and stddiag - were released when their associated pipes
         * were cleared and closed due to termination of the process
         * Do this before we handle termination in case the IOF needs
         * to check to see if all procs from the job are actually terminated
         */
        if (NULL != prte_iof.close) {
            prte_iof.close(proc, PRTE_IOF_STDALL);
        }
        prte_state_base_join(pdata, proc, PRTE_PROC_FLAG_IOF_COMPLETE);
    } else if (PRTE_PROC_STATE_WAITPID_FIRED == state) {
        /* do NOT update the proc state as this can hit
         * while we are still trying to notify the HNP of
         * successful launch for short-lived procs
         */
        prte_state_base_join(pdata, proc, PRTE_PROC_FLAG_WAITPID);
    } else if (PRTE_PROC_STATE_TERMINATED == state) {
        /* if this proc has not already recorded as terminated, then
         * update the accounting here */
        if (!PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_RECORDED)) {
            jdata->num_terminated++;
        }
        /* The two below are outside the accounting guard on purpose. Each is
         * a no-op the second time for the same incarnation, and a process the
         * runtime restarts is a second incarnation: its next termination has
         * to be reported whether or not the restart reset RECORDED. */
#if PRTE_PMIX_DEREG_DEPARTS
        /* Tell the PMIx server the client is gone for good. Without this it
         * learns only of a client whose socket closed without a finalize; one
         * that finalized and then exited stays an expected participant in its
         * job's collectives until the whole job is deregistered, and a
         * whole-job fence its peers make meanwhile waits for it. Without
         * blocking: the server's deregistration runs on its own progress
         * thread, and may complete a collective whose up-call lands back on
         * this one. The proc is copied, so the caddy may go. */
        PMIx_server_deregister_client(proc, dereg_client_done, NULL);
#endif
        /* a survivable job goes on without it, so its collectives have to
         * stop waiting for it - see grpcomm_departed.c */
        prte_grpcomm_proc_terminated(proc);
        /* update the proc state */
        PRTE_FLAG_SET(pdata, PRTE_PROC_FLAG_RECORDED);
        PRTE_FLAG_UNSET(pdata, PRTE_PROC_FLAG_ALIVE);
        pdata->state = state;

        /* Whatever this proc published PMIX_RANGE_LOCAL lives in OUR store,
         * because that range never leaves the daemon that relayed it - so
         * this is the only place its PMIX_PERSIST_PROC data can be
         * reclaimed.  A call rather than a message, and free when nothing
         * was ever published. */
        prte_state_base_purge_proc(proc);
        /* if we are trying to terminate and our routes are
         * gone, then terminate ourselves IF no local procs
         * remain (might be some from another job)
         */
        if (prte_prteds_term_ordered && 0 == prte_rml_base.n_children) {
            /* NOTE: this scan gets its own variable.  "pdata" is the proc
             * whose state we are handling, and every other statement in this
             * arm reads it; using it as the loop variable here happens to be
             * harmless only because both ways out of the loop leave the arm
             * immediately.  The identical shortcut in errmgr/prted did not
             * have that luxury and reported the wrong proc to the HNP. */
            for (i = 0; i < prte_local_children->size; i++) {
                proct = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
                if (NULL != proct && PRTE_FLAG_TEST(proct, PRTE_PROC_FLAG_ALIVE)) {
                    /* at least one is still alive */
                    PMIX_OUTPUT_VERBOSE((5, prte_state_base_framework.framework_output,
                                         "%s state:prted all routes gone but proc %s still alive",
                                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                         PRTE_NAME_PRINT(&proct->name)));
                    goto cleanup;
                }
            }
            /* call our appropriate exit procedure */
            PMIX_OUTPUT_VERBOSE((5, prte_state_base_framework.framework_output,
                                 "%s state:prted all routes and children gone - exiting",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
            PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
            goto cleanup;
        }
        PMIX_OUTPUT_VERBOSE((10, prte_state_base_framework.framework_output,
                             "%s state:prted proc %d/%d local procs terminated in job %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             jdata->num_terminated, jdata->num_local_procs, jdata->nspace));
        /* track job status */
        /* FIXME: This assumes node granularity of resource changes*/
        if (jdata->num_terminated == jdata->num_local_procs
            && !PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_TERM_NOTIFIED)) {
            /* pack update state command */
            cmd = PRTE_PLM_UPDATE_PROC_STATE;
            PMIX_DATA_BUFFER_CREATE(alert);
            rc = PMIx_Data_pack(NULL, alert, &cmd, 1, PMIX_UINT8);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(alert);
                goto cleanup;
            }
            /* pack the job info */
            if (PRTE_SUCCESS != (rc = prte_plm_base_pack_state_update(alert, jdata, true))) {
                PRTE_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(alert);
                goto cleanup;
            }
            /* send it */
            PMIX_OUTPUT_VERBOSE((5, prte_state_base_framework.framework_output,
                                 "%s state:prted: SENDING JOB LOCAL TERMINATION UPDATE FOR JOB %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 PRTE_JOBID_PRINT(jdata->nspace)));
            PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, alert, PRTE_RML_TAG_PLM);
            if (PRTE_SUCCESS != rc) {
                PRTE_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(alert);
            }

            /* mark that we sent it so we ensure we don't do it again */
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_TERM_NOTIFIED, PRTE_ATTR_LOCAL, true);
            /* cleanup the procs as these are gone */
            for (i = 0; i < prte_local_children->size; i++) {
                pptr = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
                if (NULL == pptr) {
                    continue;
                }
                /* if this child is part of the job... */
                if (PMIX_CHECK_NSPACE(pptr->name.nspace, jdata->nspace)) {
                    /* clear the entry in the local children */
                    pmix_pointer_array_set_item(prte_local_children, i, NULL);
                    PMIX_RELEASE(pptr); // maintain accounting
                }
            }  
            /* tell the IOF that the job is complete */
            if (NULL != prte_iof.complete) {
                prte_iof.complete(jdata);
            }

            /* Tell the PMIx subsystem the job is complete, and resume the
             * teardown when it says so.  The caddy carries the job across
             * the hop; a proc-state activation leaves caddy->jdata NULL, so
             * take a reference of our own for it here. */
            caddy->jdata = jdata;
            PMIX_RETAIN(jdata);
            prte_pmix_server_access_job_done(jdata->nspace);
            PMIx_server_deregister_nspace(jdata->nspace, dereg_complete, caddy);
            /* the continuation owns the caddy now */
            return;
        }
    }

cleanup:
    PMIX_RELEASE(caddy);
}

/* The tail of track_procs' TERMINATED handling, resumed once PMIx has
 * finished deregistering the nspace.  Runs on the PRRTE progress thread. */
static void job_teardown(int fd, short argc, void *cbdata)
{
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    prte_job_t *jdata;
    prte_proc_t *pptr;
    prte_job_map_t *map;
    prte_node_t *node;
    prte_app_context_t *app;
    int32_t index;
    int i;
    PRTE_HIDE_UNUSED_PARAMS(fd, argc);

    PMIX_ACQUIRE_OBJECT(caddy);
    jdata = caddy->jdata;

    /* release the resources.  DPP: not in a persistent DVM - there a job
     * whose local procs have all gone (e.g. after a SUB psetop) keeps
     * running elsewhere and may get procs on this node again */
    if (!prte_persistent && NULL != jdata->map) {
        map = jdata->map;
        for (index = 0; index < map->nodes->size; index++) {
            node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, index);
            if (NULL == node) {
                continue;
            }
            PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                 "%s state:prted releasing procs from node %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
            for (i = 0; i < node->procs->size; i++) {
                pptr = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, i);
                if (NULL == pptr) {
                    continue;
                }
                if (!PMIX_CHECK_NSPACE(pptr->name.nspace, jdata->nspace)) {
                    /* skip procs from another job */
                    continue;
                }
                app = (prte_app_context_t*) pmix_pointer_array_get_item(jdata->apps, pptr->app_idx);
                if (!PRTE_FLAG_TEST(app, PRTE_APP_FLAG_TOOL) &&
                    !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
                    node->slots_inuse--;
                    node->num_procs--;
                }
                PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                     "%s state:prted releasing proc %s from node %s",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                     PRTE_NAME_PRINT(&pptr->name), node->name));
                /* set the entry in the node array to NULL */
                pmix_pointer_array_set_item(node->procs, i, NULL);
                /* release the proc once for the map entry */
                PMIX_RELEASE(pptr);
            }
            /* set the node location to NULL */
            pmix_pointer_array_set_item(map->nodes, index, NULL);
            /* flag that the node is no longer in a map.  This has to
             * precede the release: the map holds a reference, and
             * dropping it may be the last one */
            PRTE_FLAG_UNSET(node, PRTE_NODE_FLAG_MAPPED);
            /* maintain accounting */
            PMIX_RELEASE(node);
        }
        PMIX_RELEASE(map);
        jdata->map = NULL;
    }

    /* if requested, check fd status for leaks */
    if (prte_state_base.run_fdcheck) {
        prte_state_base_check_fds(jdata);
    }

    /* Nothing to tell the data server here.  This runs when THIS daemon's
     * local procs of the job have terminated (num_terminated ==
     * num_local_procs), which is not a lifetime ending: the job may still
     * be running on every other node.  Each of those procs was purged at
     * the PROC horizon as it died, and the namespace horizon is the
     * master's to declare - it arrives as PRTE_DAEMON_DVM_CLEANUP_JOB_CMD
     * when the job is over everywhere.
     *
     * The DVM-wide purge used to be sent from here, so on a multi-node job
     * the first node to finish its share purged the whole namespace's data
     * out of the MASTER's store while other nodes were still publishing
     * into it. */

    /* The resources are back, but the JOB OBJECT STAYS until the DVM says
     * the job is over everywhere - prted_comm.c's DVM_CLEANUP_JOB.
     *
     * What we hold about a proc we hosted is the only copy of it: its
     * placement and, since the launch message started scattering them, its
     * binding.  This daemon finishing its own share says nothing about the
     * rest of the job, and a peer still running on another node can ask us
     * about one of these procs at any time until it does.  Releasing here
     * answered those questions with silence - measured on peerinfo, 50 of
     * 56 peer bindings when two daemons happened to finish early.
     *
     * Only the caddy's reference is dropped here; the one the job array
     * holds is what keeps the object alive. */
    PMIX_RELEASE(caddy);
}


static pmix_status_t remove_procs(prte_setop_t * setop){
    prte_job_t *jdata;
    prte_node_t *node;
    prte_proc_t *job_proc, *local_proc;
    pmix_proc_t *proc;
    prte_pset_t *pset;
    prte_app_context_t *app;
    size_t n;
    int k, i, count;

    if(PMIX_PSETOP_SUB == setop->op && 0 == strcmp("", setop->output_names[0])){
        pset = prte_get_pset_object(setop->input_names[0]);
    }else if (PMIX_PSETOP_SUB == setop->op || PMIX_PSETOP_SHRINK == setop->op || PMIX_PSETOP_REPLACE == setop->op){
        pset = prte_get_pset_object(setop->output_names[0]);
    }else if (PMIX_PSETOP_FT == setop->op){
        pset = prte_get_pset_object(setop->output_names[1]);
    }
    else{
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }
    /* It is not an error if we do not find the job data object
     * It might have been already released as all local procs have terminated
     */
    jdata = prte_get_job_data_object(setop->nspace);
    if(NULL == jdata){
        return PMIX_SUCCESS;        
    }
    for(n = 0; n < pset->num_members; n++){
        proc = &pset->members[n];
        /* update top level job data */
        for(i = 0; i < jdata->procs->size; i++){
            if(NULL == (job_proc = pmix_pointer_array_get_item(jdata->procs, i))){
                continue;
            }
            if(PMIX_CHECK_PROCID(proc, &job_proc->name)){
                PMIX_OUTPUT_VERBOSE((50, prte_state_base_framework.framework_output,
                                     "%s: Remove proc %s from job %s",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(proc), jdata->nspace));
                /* as we remove the process we need to update both, num_procs and num terminated */
                --jdata->num_procs;
                if(PMIX_CHECK_RANK(PRTE_PROC_MY_NAME->rank, job_proc->parent)){
                    --jdata->num_terminated;
                    --jdata->num_local_procs;
                    --jdata->num_reported;
                }
                pmix_pointer_array_set_item(jdata->procs, i, NULL);

                PMIX_OUTPUT_VERBOSE((50, prte_state_base_framework.framework_output,
                                     "%s: num_proc %d, num term %d, num_local %d",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), jdata->num_procs, jdata->num_terminated, jdata->num_local_procs));
                
                /* Also update the number of procs in the app contexts */
                for(k = 0; k < jdata->apps->size; k++){
                    if(NULL == (app = pmix_pointer_array_get_item(jdata->apps, k))){
                        continue;
                    }
                    if(app->idx == job_proc->app_idx){
                        app->num_procs--;
                    }
                }
                /* remove it from our child list - before releasing it:
                 * PMIX_RELEASE clears job_proc */
                for(k = 0; k < prte_local_children->size; k++){
                    if(NULL == (local_proc = pmix_pointer_array_get_item(prte_local_children, k))){
                        continue;
                    }
                    if(PMIX_CHECK_PROCID(&local_proc->name, &job_proc->name)){
                        pmix_pointer_array_set_item(prte_local_children, k, NULL);
                        PMIX_RELEASE(local_proc);
                    }

                }
                PMIX_RELEASE(job_proc);

                break;
            }
        }
        /* Update the job map */
        if(NULL != jdata->map && NULL != jdata->map->nodes){

            for(i = 0; i < jdata->map->nodes->size; i++){
                if(NULL == (node = pmix_pointer_array_get_item(jdata->map->nodes, i))){
                    continue;
                }
            
                /* Daemon is gone, so remove node */
                if(0 == strcmp(jdata->nspace, PRTE_PROC_MY_NAME->nspace)){
                    node->daemon = NULL;
                    pmix_pointer_array_set_item(jdata->map->nodes, i, NULL);
                    --jdata->map->num_nodes;
                    for(k = 0; k < prte_node_pool->size; k++){
                        if(node == pmix_pointer_array_get_item(prte_node_pool, k)){
                            pmix_pointer_array_set_item(prte_node_pool, k, NULL);
                        }
                    }
                    PMIX_RELEASE(node);
                }else{
                    /* update node */
                    for(k = 0; k < node->procs->size; k++){
                        if(NULL == (job_proc = pmix_pointer_array_get_item(node->procs, k))){
                            continue;
                        }
                        if(PMIX_CHECK_PROCID(proc, &job_proc->name)){
                            pmix_pointer_array_set_item(node->procs, k, NULL);
                            --node->num_procs;
                            --node->slots_inuse;
                            ++node->slots_available;
                            PMIX_RELEASE(job_proc);
                        }
                    }
                    /* If there are no procs of this job on the node anymore remove it  */
                    count = 0;
                    for(k = 0; k < node->procs->size; k++){
                        if(NULL == (job_proc = pmix_pointer_array_get_item(node->procs, k))){
                            continue;
                        }
                        if(PMIX_CHECK_NSPACE(job_proc->name.nspace, pset->members[0].nspace)){
                            ++count;
                            break;
                        }
                    }
                    if(0 == count){
                        pmix_pointer_array_set_item(jdata->map->nodes, i, NULL);
                        PMIX_RELEASE(node);                
                        --jdata->map->num_nodes;
                    }
                }
            }
        }
    }
    return PMIX_SUCCESS;
}

static void track_setops(int sd, short args, void *cbdata){
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    prte_setop_t *setop = caddy->setop;
    prte_setop_t *stored_setop;
    prte_job_t *jdata;
    prte_pset_t *pset;
    pmix_info_t *info;
    pmix_status_t rc;
    size_t i;
    char *tmp;
    bool non_default = true, quit = false;

    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    if(caddy->setop_state == PRTE_SETOP_STATE_INIT){
        if(PMIX_SUCCESS != (rc = prte_set_setop_object(setop))){
            PRTE_ERROR_LOG(rc);
        }
        PMIX_RELEASE(caddy);
        return;
    }

    if(NULL == (stored_setop = prte_get_setop_object(setop->alloc_id))){
        PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                     "%s state:prted received state update for setop %s and state %d but setop was not defined",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setop->alloc_id, caddy->setop_state));           
        PMIX_RELEASE(setop);
        PMIX_RELEASE(caddy);
        return;
    }

    /* If they passed us a copy we can release it here */
    if(setop != stored_setop){
        PMIX_RELEASE(setop);
    }

    /* If they want us to terminate, do it now */
    if (caddy->setop_state == PRTE_SETOP_STATE_PENDING && 0 == strcmp(stored_setop->nspace, PRTE_PROC_MY_NAME->nspace)){
        pset = prte_get_pset_object(stored_setop->output_names[0]);
        for(i = 0; i < pset->num_members; i++){
            if(pset->members[i].rank == PRTE_PROC_MY_NAME->rank){
                quit = true;
                break;
            }
        }
        
        if(quit){
            PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                     "%s state:prted setop QUIT",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));           
            prte_quit(0, 0, NULL);
        }
    }

    else if (caddy->setop_state == PRTE_SETOP_STATE_SUB_PROCS){
        stored_setop->state = caddy->setop_state;
        
        if(NULL != (jdata = prte_get_job_data_object(stored_setop->nspace))){
            /* Remove processes from jdata*/
            if(PRTE_SUCCESS != (rc = remove_procs(stored_setop))){
                PRTE_ERROR_LOG(rc);
                stored_setop->error_code = rc;
                PRTE_ACTIVATE_SETOP_STATE(stored_setop, PRTE_SETOP_STATE_ERROR);
                PMIX_RELEASE(caddy);
                return;
            }
            
            /* register the updated jdata - unless all local procs of the job
             * are gone, in which case the job was torn down here (map
             * released, nspace deregistered) and there is nothing to register */
            if(0 != strcmp(jdata->nspace, PRTE_PROC_MY_NAME->nspace) && NULL != jdata->map){
                if(PRTE_SUCCESS != (rc = prte_pmix_server_register_nspace(jdata, NULL, NULL))){
                    PRTE_ERROR_LOG(rc);
                    stored_setop->error_code = rc;
                    PRTE_ACTIVATE_SETOP_STATE(stored_setop, PRTE_SETOP_STATE_ERROR);
                    PMIX_RELEASE(caddy);
                    return;
                }
            }   
        }
        
        PMIX_RELEASE(caddy);
        return;
    }
    else if(caddy->setop_state == PRTE_SETOP_STATE_IN_FINALIZATION){
        if(stored_setop->state == PRTE_SETOP_STATE_PENDING){
            stored_setop->state = caddy->setop_state;
        }
        PMIX_RELEASE(caddy);
        return;
    }else if(caddy->setop_state == PRTE_SETOP_STATE_FINALIZED){

        stored_setop->state = caddy->setop_state;
        (void) prte_remove_setop_object( stored_setop->alloc_id);

        if(0 != strcmp(stored_setop->nspace, PRTE_PROC_MY_NAME->nspace)){
            /* Notify local clients about the finalization */
            PMIX_INFO_CREATE(info, 5);
            PMIX_INFO_LOAD(&info[0], PMIX_EVENT_NON_DEFAULT, &non_default, PMIX_BOOL);
            PMIX_INFO_LOAD(&info[1], PMIX_PSET_NAME, stored_setop->input_names[0], PMIX_STRING);
            PMIX_INFO_LOAD(&info[2], PMIX_ALLOC_ID, stored_setop->alloc_id, PMIX_STRING);
            PMIX_INFO_LOAD(&info[3], "prte.notify.donotloop2", NULL, PMIX_BOOL);
            tmp = pmix_argv_join(stored_setop->output_names, ',');
            PMIX_INFO_LOAD(&info[4], PMIX_PSETOP_OUTPUT, tmp, PMIX_STRING);
            free(tmp);
            if(PMIX_SUCCESS != (rc = PMIx_Notify_event(PMIX_PSETOP_FINALIZED, PRTE_PROC_MY_NAME, PMIX_RANGE_LOCAL, info, 5, NULL, NULL))){
                PMIX_ERROR_LOG(rc);
            }
            PMIX_INFO_FREE(info, 5);
        }


        PMIX_RELEASE(stored_setop);
        PMIX_RELEASE(caddy);

        return;
    }else{
        stored_setop->state = caddy->setop_state;
        PMIX_RELEASE(caddy);
        return;        
    }
}
