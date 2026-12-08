/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2007-2012 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2009      Sun Microsystems, Inc. All rights reserved.
 * Copyright (c) 2010-2011 Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2019 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_NETDB_H
#    include <netdb.h>
#endif
#ifdef HAVE_SYS_PARAM_H
#    include <sys/param.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>

#include "src/event/event-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/pmix/pmix-internal.h"
#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_environ.h"

#include "src/util/name_fns.h"
#include "src/util/nidmap.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/proc_info.h"
#include "src/util/session_dir.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/iof/base/base.h"
#include "src/mca/odls/base/base.h"
#include "src/mca/plm/base/base.h"
#include "src/mca/plm/plm.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/rml/rml.h"
#include "src/mca/state/base/base.h"
#include "src/mca/state/state.h"

#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_quit.h"
#include "src/runtime/prte_wait.h"
#include "src/runtime/runtime.h"

#include "src/prted/prted.h"

/*
 * Globals
 */
static const char *get_prted_comm_cmd_str(int command);

/*
 * Continuations for the three daemon commands that cannot finish until PMIx
 * has finished something for us.
 *
 * These used to be written as "issue the PMIx call, then block on a
 * prte_pmix_lock_t until its completion callback wakes us up".  That works,
 * but prte_daemon_recv runs on the thread that DRIVES prte_event_base - both
 * prted and the HNP sit in a while (prte_event_base_active) prte_event_loop()
 * loop, and an RML receive callback is dispatched from inside it.  Blocking
 * there parks the daemon's entire event loop for the duration: no RML traffic
 * is serviced, no timer fires, no other daemon command runs, and - the reason
 * this is a correctness problem and not just a latency one - anything PMIx
 * needs from us in order to complete the call can never run.  That is a
 * deadlock waiting for a PMIx implementation detail to change underneath us;
 * the "prte.notify.donotloop" marker on the notifications below is precisely
 * a workaround for one instance of it.
 *
 * So none of them block.  The PMIx completion callback obeys the golden rule
 * - capture and post, touch nothing - and everything that used to follow the
 * wait now runs here, on the progress thread, out of the caddy.
 *
 * One consequence to keep in mind when editing these: the info array's
 * lifetime is now ours.  PMIx needs it to stay valid until the callback
 * fires, which happens after prte_daemon_recv has returned, so it must be
 * heap-allocated and carried on the caddy rather than left on the stack.
 */
typedef enum {
    PRTE_DAEMON_CONT_HALT_VM,
    PRTE_DAEMON_CONT_SHRINK,
    PRTE_DAEMON_CONT_CLEANUP_JOB
} prte_daemon_cont_t;

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    prte_daemon_cont_t what;
    pmix_nspace_t job;      /* CLEANUP_JOB only */
    pmix_info_t *info;      /* the notification array, ours to free */
    size_t ninfo;
} prte_daemon_caddy_t;

static void dcdcon(prte_daemon_caddy_t *p)
{
    p->what = PRTE_DAEMON_CONT_HALT_VM;
    PMIX_LOAD_NSPACE(p->job, NULL);
    p->info = NULL;
    p->ninfo = 0;
}
static void dcddes(prte_daemon_caddy_t *p)
{
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
}
static PMIX_CLASS_INSTANCE(prte_daemon_caddy_t, pmix_object_t, dcdcon, dcddes);

/* is there anything local left to wait for before we can exit? */
static bool nothing_left_locally(void)
{
    prte_proc_t *proct;
    int i;

    if (0 != prte_rml_base.n_children) {
        return false;
    }
    for (i = 0; i < prte_local_children->size; i++) {
        proct = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
        if (NULL != proct && PRTE_FLAG_TEST(proct, PRTE_PROC_FLAG_ALIVE)) {
            /* at least one is still alive */
            return false;
        }
    }
    return true;
}

/* A daemon named as a target of a DVM shrink does not exit the instant it
 * receives PRTE_DAEMON_SHRINK_CMD: it must stay alive long enough for its
 * subtree's ACK of the shrink broadcast to reach the master, or the master's
 * collective shrink-completion handler would never fire.  It therefore records
 * that it is leaving and arms this bounded timer; the timer fires well after the
 * broadcast has completed (broadcast ACKs propagate in milliseconds) and drives
 * the actual departure.  A daemon leaves only once, so a file-static event
 * suffices.  This is the "bounded self-exit fallback"; a lifeline-loss fast path
 * (prte_rml_route_lost) departs sooner when the connection actually drops. */
static prte_event_t prte_shrink_depart_ev;
static struct timeval prte_shrink_depart_tv = {2, 0};

static void prte_shrink_depart(int sd, short args, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(sd, args, cbdata);
    /* communications to the rest of the DVM can no longer be relied upon, so
     * force a local termination exactly as the comm-failure path would */
    prte_abnormal_term_ordered = true;
    PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
}

/* runs on the PRRTE progress thread once PMIx has completed the call the
 * command issued - see the note above prte_daemon_caddy_t */
static void _daemon_continue(int sd, short args, void *cbdata)
{
    prte_daemon_caddy_t *cd = (prte_daemon_caddy_t *) cbdata;
    pmix_proc_t pname;
    prte_job_t *jdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    switch (cd->what) {

    case PRTE_DAEMON_CONT_HALT_VM:
        // ensure daemons know we were ordered to terminate
        prte_prteds_term_ordered = true;
        if (PRTE_PROC_IS_MASTER && !nothing_left_locally()) {
            /* something is still alive under us - the state machine will
             * bring us down when it goes away */
            break;
        }
        if (prte_debug_daemons_flag && PRTE_PROC_IS_MASTER) {
            pmix_output(0, "%s prted_cmd: all routes and children gone - exiting",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        }
        PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
        break;

    case PRTE_DAEMON_CONT_SHRINK:
        // mark abnormal exit status
        PRTE_UPDATE_EXIT_STATUS(-1);
        if (prte_elastic_mode) {
            /* Elastic shrink: the master completes the campaign from the
             * broadcast's completion, so we must NOT exit until our
             * subtree's ACK of this broadcast has reached it.  Record that
             * we are leaving - which also lets the lifeline-loss path treat
             * a dropped connection as a cue to depart rather than recover -
             * and arm a bounded departure timer; we exit when it fires or,
             * if sooner, when our lifeline drops (prte_rml_route_lost
             * departs early once prte_dvm_leaving is set).  Because the
             * shrink command reached us through our own lifeline, setting
             * this here can never race ahead of a genuine fault. */
            prte_dvm_leaving = true;
            prte_event_evtimer_set(prte_event_base, &prte_shrink_depart_ev,
                                   prte_shrink_depart, NULL);
            prte_event_evtimer_add(&prte_shrink_depart_ev, &prte_shrink_depart_tv);
        } else {
            /* legacy fire-and-forget shrink (no completion tracking): do a
             * clean immediate exit, exactly as before.  The HNP detects our
             * departure via the normal daemon-loss (comm-failure) path. */
            prte_abnormal_term_ordered = true;
            PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
        }
        break;

    case PRTE_DAEMON_CONT_CLEANUP_JOB:
        /* the nspace is deregistered - now clear any server ops still
         * holding a reference to it */
        PMIX_LOAD_PROCID(&pname, cd->job, PMIX_RANK_WILDCARD);
        prte_pmix_server_clear(&pname);
        /* ...and now, finally, let the job object go.  A daemon holds it
         * from the launch message until here, through its own procs
         * finishing, because until the DVM says the job is over somebody
         * may still ask it where one of those procs was placed and how it
         * was bound - it is the only copy of that.  The master runs its own
         * job lifecycle and is not part of this. */
        if (!PRTE_PROC_IS_MASTER) {
            jdata = prte_get_job_data_object(cd->job);
            if (NULL != jdata) {
                /* from here on the answer to a question about it is "not
                 * found" rather than "wait" - the difference is a hang */
                prte_pmix_server_job_departed(cd->job);
                PMIX_RELEASE(jdata);
            }
        }
        break;
    }

    PMIX_RELEASE(cd);
}

/* PMIx invokes this on ITS progress thread: capture and post, nothing else */
static void _daemon_cont_cbfunc(pmix_status_t status, void *cbdata)
{
    prte_daemon_caddy_t *cd = (prte_daemon_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(status);

    PRTE_PMIX_THREADSHIFT(cd, prte_event_base, _daemon_continue);
}

/* Build the "job end" courtesy notification we send to any tools attached to
 * us before we go away.  Returns a caddy owning the info array; the caller
 * hands that array to PMIx and the caddy outlives the call. */
static prte_daemon_caddy_t *notify_job_end(prte_daemon_cont_t what)
{
    prte_daemon_caddy_t *cd;

    cd = PMIX_NEW(prte_daemon_caddy_t);
    cd->what = what;
    cd->ninfo = 4;
    PMIX_INFO_CREATE(cd->info, cd->ninfo);
    PMIX_INFO_LOAD(&cd->info[0], PMIX_EVENT_NON_DEFAULT, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&cd->info[1], PMIX_EVENT_AFFECTED_PROC,
                   &prte_process_info.myproc, PMIX_PROC);
    /* keep delivery local: do not loop back through our own server upcall */
    PMIX_INFO_LOAD(&cd->info[2], "prte.notify.donotloop", NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&cd->info[3], PMIX_EVENT_DO_NOT_CACHE, NULL, PMIX_BOOL);
    return cd;
}

void prte_daemon_recv(int status, pmix_proc_t *sender,
                      pmix_data_buffer_t *buffer,
                      prte_rml_tag_t tag, void *cbdata)
{
    prte_daemon_cmd_flag_t command;
    int ret;
    int32_t n;
    int32_t signal;
    uint16_t flags;
    pmix_nspace_t job;
    pmix_data_buffer_t data, *answer;
    prte_job_t *jdata;
    pmix_proc_t proc, *pptr;
    prte_pset_t *pset;
    prte_setop_t *setop;
    int32_t i, num_replies;
    pmix_pointer_array_t procarray;
    prte_proc_t *proct;
    char *cmd_str = NULL;
    int32_t num_procs;
    FILE *fp;
    char gscmd[256], *pathptr;
    char string[256], *string_ptr = string;
    pmix_byte_object_t pbo;
    char *tmp;
    pmix_rank_t *ranks;
    prte_daemon_caddy_t *cd;
    PRTE_HIDE_UNUSED_PARAMS(status, sender, tag, cbdata);

    /* unpack the command */
    n = 1;
    ret = PMIx_Data_unpack(NULL, buffer, &command, &n, PMIX_UINT8);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        return;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_debug_output,
                         "%s prted:comm:process_commands() Processing Command: %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         get_prted_comm_cmd_str(command)));

    /* now process the command locally */
    switch (command) {

        /****    NULL    ****/
    case PRTE_DAEMON_NULL_CMD:
        ret = PRTE_SUCCESS;
        break;

        /****    KILL_LOCAL_PROCS   ****/
    case PRTE_DAEMON_KILL_LOCAL_PROCS:
        num_replies = 0;

        /* construct the pointer array */
        PMIX_CONSTRUCT(&procarray, pmix_pointer_array_t);
        pmix_pointer_array_init(&procarray, num_replies, PRTE_GLOBAL_ARRAY_MAX_SIZE, 16);

        /* unpack the proc names into the array - reset the count first
         * rather than inheriting whatever the command unpack left in it */
        n = 1;
        while (PMIX_SUCCESS == (ret = PMIx_Data_unpack(NULL, buffer, &proc, &n, PMIX_PROC))) {
            n = 1;
            proct = PMIX_NEW(prte_proc_t);
            PMIX_LOAD_PROCID(&proct->name, proc.nspace, proc.rank);

            pmix_pointer_array_add(&procarray, proct);
            num_replies++;
        }
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != ret) {
            PMIX_ERROR_LOG(ret);
            goto KILL_PROC_CLEANUP;
        }

        if (0 == num_replies) {
            /* kill everything */
            if (PRTE_SUCCESS != (ret = prte_odls.kill_local_procs(NULL))) {
                PRTE_ERROR_LOG(ret);
            }
        } else {
            /* kill the procs */
            if (PRTE_SUCCESS != (ret = prte_odls.kill_local_procs(&procarray))) {
                PRTE_ERROR_LOG(ret);
            }
        }

        /* cleanup - these are PMIX_NEW'd class objects, so they must be
         * released, not free()d: free() skips the destructor and leaks
         * everything the proc object owns */
    KILL_PROC_CLEANUP:
        for (i = 0; i < procarray.size; i++) {
            if (NULL != (proct = (prte_proc_t *) pmix_pointer_array_get_item(&procarray, i))) {
                PMIX_RELEASE(proct);
            }
        }
        PMIX_DESTRUCT(&procarray);
        break;

        /****    SIGNAL_LOCAL_PROCS   ****/
    case PRTE_DAEMON_SIGNAL_LOCAL_PROCS: {
        /* The procs to signal, each by job and rank - PMIX_RANK_WILDCARD for
         * the whole job - so a request naming several jobs, or one rank of a
         * job, reaches exactly those. None names every local proc. */
        pmix_proc_t *tgts = NULL;
        int32_t ntgts = 0, k;
        bool suspend = false;

        n = 1;
        ret = PMIx_Data_unpack(NULL, buffer, &ntgts, &n, PMIX_INT32);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            goto CLEANUP;
        }
        if (0 > ntgts || !prte_pmix_count_fits(buffer, (size_t) ntgts)) {
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            goto CLEANUP;
        }
        if (0 < ntgts) {
            PMIX_PROC_CREATE(tgts, (size_t) ntgts);
            if (NULL == tgts) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                goto CLEANUP;
            }
            n = ntgts;
            ret = PMIx_Data_unpack(NULL, buffer, tgts, &n, PMIX_PROC);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_PROC_FREE(tgts, (size_t) ntgts);
                goto CLEANUP;
            }
        }

        /* get the signal */
        n = 1;
        ret = PMIx_Data_unpack(NULL, buffer, &signal, &n, PMIX_INT32);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            if (NULL != tgts) {
                PMIX_PROC_FREE(tgts, (size_t) ntgts);
            }
            goto CLEANUP;
        }

        /* Convert SIGTSTP to SIGSTOP so we can suspend a.out. A job is
         * marked suspended, or resumed, only when the whole of it was
         * signalled - not when one of its ranks was */
        if (SIGTSTP == signal) {
            if (prte_debug_daemons_flag) {
                pmix_output(0, "%s prted_cmd: converted SIGTSTP to SIGSTOP before delivering",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            }
            signal = SIGSTOP;
            suspend = true;
        }
        for (k = 0; k < ntgts; k++) {
            if (PMIX_RANK_WILDCARD != tgts[k].rank ||
                NULL == (jdata = prte_get_job_data_object(tgts[k].nspace))) {
                continue;
            }
            if (suspend) {
                jdata->state |= PRTE_JOB_STATE_SUSPENDED;
            } else if (SIGCONT == signal) {
                jdata->state &= ~PRTE_JOB_STATE_SUSPENDED;
            }
        }

        if (prte_debug_daemons_flag) {
            pmix_output(0, "%s prted_cmd: received signal_local_procs for %d targets, delivering signal %d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) ntgts, signal);
        }

        /* Signal them. Handing NULL to the ODLS means "every local child",
         * which is only what an empty list asks for: otherwise each child
         * is signalled by name, if a target names it. */
        if (0 == ntgts) {
            if (PRTE_SUCCESS != (ret = prte_odls.signal_local_procs(NULL, signal))) {
                PRTE_ERROR_LOG(ret);
            }
        } else {
            for (i = 0; i < prte_local_children->size; i++) {
                proct = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
                if (NULL == proct ||
                    !prte_util_proc_targeted(tgts, (size_t) ntgts, &proct->name)) {
                    continue;
                }
                ret = prte_odls.signal_local_procs(&proct->name, signal);
                if (PRTE_SUCCESS != ret) {
                    PRTE_ERROR_LOG(ret);
                }
            }
            PMIX_PROC_FREE(tgts, (size_t) ntgts);
        }
        break;
    }

        /****    ADD_LOCAL_PROCS   ****/
    case PRTE_DAEMON_ADD_LOCAL_PROCS:
    case PRTE_DAEMON_DVM_ADD_PROCS:
        if (prte_debug_daemons_flag) {
            pmix_output(0, "%s prted_cmd: received add_local_procs",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        }
        /* launch the processes */
        if (PRTE_SUCCESS != (ret = prte_odls.launch_local_procs(buffer))) {
            PMIX_OUTPUT_VERBOSE((1, prte_debug_output,
                                 "%s prted:comm:add_procs failed to launch on error %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_ERROR_NAME(ret)));
        }
        break;
    case PRTE_DAEMON_UPDATE_SETOP_CMD:
        /* The master has already updated the setop */
        if(PRTE_PROC_IS_MASTER){
            break;
        }

        if (PRTE_SUCCESS != (ret = prte_setop_unpack(buffer, &setop))){
            PMIX_OUTPUT_VERBOSE((1, prte_debug_output,
                                 "%s prted:comm:update_setop failed on error %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_ERROR_NAME(ret)));
            break;
        }

        PRTE_ACTIVATE_SETOP_STATE(setop, setop->state);

        break;

        /****    DEFINE PSET    ****/
    case PRTE_DAEMON_DEFINE_PSET:
        // get pset name
        n = 1;
        ret = PMIx_Data_unpack(NULL, buffer, &cmd_str, &n, PMIX_STRING);
        if (PMIX_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            goto CLEANUP;
        }
        // get number of target procs
        n = 1;
        ret = PMIx_Data_unpack(NULL, buffer, &num_procs, &n, PMIX_INT32);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            free(cmd_str);
            goto CLEANUP;
        }
        pptr = NULL;
        if(0 < num_procs){
            // create space for them
            pptr = PMIx_Proc_create(num_procs);
            if (NULL == pptr) {
                PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                free(cmd_str);
                goto CLEANUP;
            }
            // unpack the targets - all of them, or the set is not the one sent
            n = num_procs;
            ret = PMIx_Data_unpack(NULL, buffer, pptr, &n, PMIX_PROC);
            if (PMIX_SUCCESS == ret && n != num_procs) {
                ret = PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER;
            }
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                free(cmd_str);
                PMIx_Proc_free(pptr, num_procs);
                goto CLEANUP;
            }
        }
        /* unpack the PSet flags */
        n = 1;
        if(PMIX_SUCCESS != (ret = PMIx_Data_unpack(NULL, buffer, &flags, &n, PMIX_UINT16))){
            PRTE_ERROR_LOG(ret);
            free(cmd_str);
            if (NULL != pptr) {
                PMIx_Proc_free(pptr, num_procs);
            }
            goto CLEANUP;
        }
        /* unpack the PSet range specifier */
        n = 1;
        if(PMIX_SUCCESS != (ret = PMIx_Data_unpack(NULL, buffer, &job, &n, PMIX_PROC_NSPACE))){
            PRTE_ERROR_LOG(ret);
            free(cmd_str);
            if (NULL != pptr) {
                PMIx_Proc_free(pptr, num_procs);
            }
            goto CLEANUP;
        }

        if(NULL == (pset = prte_get_pset_object(cmd_str))){
            pset = PMIX_NEW(prte_pset_t);
            pset->name = strdup(cmd_str);
            pset->num_members = num_procs;
            pset->members = pptr;
            pset->flags = flags;
            strcpy(pset->range_specifier, job);

            ret = prte_set_pset_object(pset);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
            }

            ret = PMIx_server_define_process_set(pptr, num_procs, cmd_str);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
            }
        }else{
            /* We already have this PSet so we don't need the members array */
            PMIx_Proc_free(pptr, num_procs);
        }
        free(cmd_str);
        cmd_str = NULL;
        break;

        /****    EXIT COMMAND    ****/
    case PRTE_DAEMON_EXIT_CMD:
        if (prte_debug_daemons_flag) {
            pmix_output(0, "%s prted_cmd: received exit cmd", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        }
        jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
        if (NULL != jdata &&
            PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DO_NOT_LAUNCH)) {
            PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
            return;
        }
        /* kill the local procs */
        prte_odls.kill_local_procs(NULL);
        // ensure daemons know we were ordered to terminate
        prte_prteds_term_ordered = true;
        /* if all my routes and local children are gone, then terminate ourselves */
        if (0 == (ret = prte_rml_base.n_children)) {
            for (i = 0; i < prte_local_children->size; i++) {
                proct = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
                if (NULL != proct && PRTE_FLAG_TEST(proct, PRTE_PROC_FLAG_ALIVE)) {
                    /* at least one is still alive */
                    if (prte_debug_daemons_flag) {
                        pmix_output(0, "%s prted_cmd: exit cmd, but proc %s is alive",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    PRTE_NAME_PRINT(&proct->name));
                    }
                    return;
                }
            }
            /* call our appropriate exit procedure */
            if (prte_debug_daemons_flag) {
                pmix_output(0, "%s prted_cmd: all routes and children gone - exiting",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            }
            PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
        } else if (prte_debug_daemons_flag) {
            pmix_output(0, "%s prted_cmd: exit cmd, %d routes still exist",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), ret);
        }
        return;

        /****    HALT VM COMMAND    ****/
    case PRTE_DAEMON_HALT_VM_CMD:
        if (prte_debug_daemons_flag) {
            pmix_output(0, "%s prted_cmd: received halt_vm cmd",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        }
        /* this is an abnormal termination */
        prte_abnormal_term_ordered = true;

        jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
        if (NULL != jdata &&
            PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DO_NOT_LAUNCH)) {
            PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
            return;
        }
        /* kill the local procs */
        prte_odls.kill_local_procs(NULL);
        /* any tools attached to us will have done so via PMIx, so
         * let's provide them with a friendly "job end" notification.  We do
         * NOT wait for it here - see the note above prte_daemon_caddy_t; the
         * teardown that used to follow the wait now runs in the continuation */
        cd = notify_job_end(PRTE_DAEMON_CONT_HALT_VM);
        ret = PMIx_Notify_event(PMIX_EVENT_JOB_END, &prte_process_info.myproc,
                                PMIX_RANGE_SESSION, cd->info, cd->ninfo,
                                _daemon_cont_cbfunc, cd);
        if (PMIX_SUCCESS != ret) {
            /* the callback will not fire - we are already on the progress
             * thread, so just run the continuation directly */
            if (PMIX_OPERATION_SUCCEEDED != ret) {
                PMIX_ERROR_LOG(ret);
            }
            _daemon_continue(0, 0, cd);
        }
        return;

        /****    SHRINK DVM    ****/
    case PRTE_DAEMON_SHRINK_CMD:
        // get number of daemon ranks to be terminated
        n = 1;
        ret = PMIx_Data_unpack(NULL, buffer, &num_procs, &n, PMIX_INT32);
        if (PMIX_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            goto CLEANUP;
        }
        if (0 > num_procs || !prte_pmix_count_fits(buffer, (size_t) num_procs)) {
            PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
            goto CLEANUP;
        }
        // create space for them
        ranks = (pmix_rank_t*)malloc(num_procs * sizeof(pmix_rank_t));
        if (NULL == ranks) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
            goto CLEANUP;
        }
        // unpack the targets - all of them, since we search every slot
        n = num_procs;
        ret = PMIx_Data_unpack(NULL, buffer, ranks, &n, PMIX_PROC_RANK);
        if (PMIX_SUCCESS == ret && n != num_procs) {
            ret = PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER;
        }
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            free(ranks);
            goto CLEANUP;
        }
        // see if we are one of them
        for (i=0; i < num_procs; i++) {
            if (ranks[i] == PRTE_PROC_MY_NAME->rank) {
                if (prte_dvm_leaving) {
                    /* we are already on our way out - a repeat of the
                     * broadcast must not re-arm the departure timer */
                    break;
                }
                /* any tools attached to us will have done so via PMIx, so
                 * let's provide them with a friendly "job end" notification.
                 * We do NOT wait for it here - see the note above
                 * prte_daemon_caddy_t; the departure that used to follow the
                 * wait now runs in the continuation */
                cd = notify_job_end(PRTE_DAEMON_CONT_SHRINK);
                ret = PMIx_Notify_event(PMIX_EVENT_JOB_END, &prte_process_info.myproc,
                                        PMIX_RANGE_SESSION, cd->info, cd->ninfo,
                                        _daemon_cont_cbfunc, cd);
                if (PMIX_SUCCESS != ret) {
                    /* the callback will not fire - we are already on the
                     * progress thread, so just run the continuation */
                    if (PMIX_OPERATION_SUCCEEDED != ret) {
                        PMIX_ERROR_LOG(ret);
                    }
                    _daemon_continue(0, 0, cd);
                }
                break;
            }
        }
        free(ranks);
        break;

        /****     DVM CLEANUP JOB COMMAND    ****/
    case PRTE_DAEMON_DVM_CLEANUP_JOB_CMD:
        /* unpack the jobid */
        n = 1;
        ret = PMIx_Data_unpack(NULL, buffer, &job, &n, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            goto CLEANUP;
        }

        /* whatever half of this job's launch we are still holding for the
         * other half to arrive, it is not going to be used now - and that
         * includes a slice for a job whose launch message never came, so
         * this comes before the job lookup */
        if (!PRTE_PROC_IS_MASTER) {
            prte_odls_base_discard_slices(job);
        }

        /* look up job data object */
        if (NULL == (jdata = prte_get_job_data_object(job))) {
            /* we can safely ignore this request as the job
             * was already cleaned up, or it was a tool */
            goto CLEANUP;
        }
        /* It would be rare, but a very fast terminating job could conceivably
         * reach here prior to the spawn requestor being notified of spawn.
         * Only two of us can say anything useful about that: the master, which
         * knows the launch result, and the daemon hosting the requestor, whose
         * notification is local. This command is xcast to every daemon, and the
         * rest of them hold nothing but an unpacked copy of the job - having
         * them each fire a spawn response at the requestor's daemon means it
         * gets one real response and one per bystander, and every one after
         * the first finds its request already retired and logs a spurious
         * "not found". */
        if (PRTE_PROC_IS_MASTER ||
            PMIX_CHECK_PROCID_STRICT(&jdata->originator, PRTE_PROC_MY_NAME)) {
            ret = prte_plm_base_spawn_response(PMIX_SUCCESS, jdata);
            if (PRTE_SUCCESS != ret) {
                PRTE_ERROR_LOG(ret);
            }
        }

        /* The namespace is over everywhere - which only the master can say,
         * and this is it saying so.  Drop what this job published into OUR
         * store: the local-range items its procs left behind, which no
         * other process can reach and which nothing else will reclaim
         * short of this daemon exiting. */
        prte_state_base_purge_nspace(job);

        /* Deregister the nspace and, once that completes, clear any pending
         * server ops that still reference it.  Deliberately not waited on
         * here - see the note above prte_daemon_caddy_t.  This one matters
         * most of the three: a job ending is a routine event on a busy
         * persistent DVM, so parking the daemon's whole event loop on it
         * stalls every other job the daemon is running. */
        cd = PMIX_NEW(prte_daemon_caddy_t);
        cd->what = PRTE_DAEMON_CONT_CLEANUP_JOB;
        PMIX_LOAD_NSPACE(cd->job, job);
        prte_pmix_server_access_job_done(job);
        PMIx_server_deregister_nspace(job, _daemon_cont_cbfunc, cd);

        /* release the resources */
        if (NULL != jdata->map) {
            PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                     "%s comm:prted release job %s?",
                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), job));
            prte_job_map_t * map = jdata->map;
            for (int idx = 0; idx < map->nodes->size; idx++) {
                prte_node_t * node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, idx);
                if (NULL == node) {
                    continue;
                }
                PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                     "%s comm:prted releasing procs from node %s",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
                for (i = 0; i < node->procs->size; i++) {
                   prte_proc_t * ppptr = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, i);
                    if (NULL == ppptr) {
                        continue;
                    }
                    if (!PMIX_CHECK_NSPACE(ppptr->name.nspace, jdata->nspace)) {
                        /* skip procs from another job */
                        continue;
                    }
                    prte_app_context_t *app = (prte_app_context_t*) pmix_pointer_array_get_item(jdata->apps, ppptr->app_idx);
                    if (!PRTE_FLAG_TEST(app, PRTE_APP_FLAG_TOOL) &&
                        !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
                        node->slots_inuse--;
                        node->num_procs--;
                    }
                    PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                         "%s comm:prted releasing proc %s from node %s",
                                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                         PRTE_NAME_PRINT(&ppptr->name), node->name));
                    /* set the entry in the node array to NULL */
                    pmix_pointer_array_set_item(node->procs, i, NULL);
                    /* release the proc once for the map entry */
                    PMIX_RELEASE(ppptr);
                }
                /* set the node location to NULL */
                pmix_pointer_array_set_item(map->nodes, idx, NULL);
                /* maintain accounting */
                PMIX_RELEASE(node);
                /* flag that the node is no longer in a map */
                PRTE_FLAG_UNSET(node, PRTE_NODE_FLAG_MAPPED);
            }
            PMIX_RELEASE(map);
            jdata->map = NULL;
        }
        /* cleanup the job info */
        pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
        PMIX_RELEASE(jdata);

        break;

    case PRTE_DAEMON_GET_STACK_TRACES:
        /* prep the response */
        PMIX_DATA_BUFFER_CREATE(answer);

        /* unpack the jobid */
        n = 1;
        ret = PMIx_Data_unpack(NULL, buffer, &job, &n, PMIX_PROC_NSPACE);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_DATA_BUFFER_RELEASE(answer);
            goto CLEANUP;
        }

        // Try to find the "gstack" executable.  Failure to find the
        // executable will be handled below, because the receiver
        // expects to have the process name, hostname, and PID in the
        // buffer before finding an error message.
        char *gstack_exec;
        gstack_exec = pmix_find_absolute_path("gstack");

        /* we have to at least include the nspace of this job
         * in the reply to ensure the DVM master knows which
         * job we are talking about */
        tmp = (char *) job;
        if (PMIX_SUCCESS != PMIx_Data_pack(NULL, answer, &tmp, 1, PMIX_STRING)) {
            if (NULL != gstack_exec) {
                free(gstack_exec);
            }
            PMIX_DATA_BUFFER_RELEASE(answer);
            break;
        }

        /* hit each local process with a gstack command */
        for (i = 0; i < prte_local_children->size; i++) {
            proct = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
            if (NULL != proct &&
                PRTE_FLAG_TEST(proct, PRTE_PROC_FLAG_ALIVE) &&
                PMIX_CHECK_NSPACE(proct->name.nspace, job)) {
                PMIX_DATA_BUFFER_CONSTRUCT(&data);
                if (PMIX_SUCCESS != PMIx_Data_pack(NULL, &data, &proct->name, 1, PMIX_PROC) ||
                    PMIX_SUCCESS != PMIx_Data_pack(NULL, &data, &proct->node->name, 1, PMIX_STRING) ||
                    PMIX_SUCCESS != PMIx_Data_pack(NULL, &data, &proct->pid, 1, PMIX_PID)) {
                    PMIX_DATA_BUFFER_DESTRUCT(&data);
                    break;
                }

                // If we were able to find the gstack executable,
                // above, then run the command here.
                fp = NULL;
                if (NULL != gstack_exec) {
                    (void) snprintf(gscmd, sizeof(gscmd), "%s %lu", gstack_exec,
                                    (unsigned long) proct->pid);
                    fp = popen(gscmd, "r");
                }

                // If either we weren't able to find or run the gstack
                // exectuable, send back a nice error message here.
                if (NULL == gstack_exec || NULL == fp) {
                    (void) snprintf(string, sizeof(string),
                                    "Failed to %s \"%s\" on %s to obtain stack traces",
                                    (NULL == gstack_exec) ? "find" : "run",
                                    (NULL == gstack_exec) ? "gstack" : gstack_exec,
                                    proct->node->name);
                    if (PMIX_SUCCESS == PMIx_Data_pack(NULL, &data, &string_ptr, 1, PMIX_STRING)) {
                        ret = PMIx_Data_unload(&data, &pbo);
                        if (PMIX_SUCCESS != ret) {
                            PMIX_ERROR_LOG(ret);
                            PMIX_DATA_BUFFER_DESTRUCT(&data);
                            break;
                        }
                        ret = PMIx_Data_pack(NULL, answer, &pbo, 1, PMIX_BYTE_OBJECT);
                        if (PMIX_SUCCESS != ret) {
                            PMIX_ERROR_LOG(ret);
                            PMIX_DATA_BUFFER_DESTRUCT(&data);
                            PMIX_BYTE_OBJECT_DESTRUCT(&pbo);
                            break;
                        }
                        PMIX_BYTE_OBJECT_DESTRUCT(&pbo);
                    }
                    PMIX_DATA_BUFFER_DESTRUCT(&data);
                    break;
                }
                /* Read the output a line at a time, however long, and pack
                 * each for transmission - without its newline, which the
                 * master puts back as it prints them */
                while (NULL != (pathptr = pmix_getline(fp, NULL))) {
                    ret = PMIx_Data_pack(NULL, &data, &pathptr, 1, PMIX_STRING);
                    free(pathptr);
                    if (PMIX_SUCCESS != ret) {
                        PMIX_DATA_BUFFER_DESTRUCT(&data);
                        break;
                    }
                }
                /* close */
                pclose(fp);
                /* Transfer this load.  PMIx_Data_unload hands us ownership
                 * of the payload and PMIx_Data_pack copies it into the
                 * answer, so the byte object is ours to release either way -
                 * the error arm above does exactly that, and this one used
                 * to leak one process's entire stack trace per process per
                 * request. */
                ret = PMIx_Data_unload(&data, &pbo);
                if (PMIX_SUCCESS != ret) {
                    PMIX_ERROR_LOG(ret);
                    PMIX_DATA_BUFFER_DESTRUCT(&data);
                    break;
                }
                ret = PMIx_Data_pack(NULL, answer, &pbo, 1, PMIX_BYTE_OBJECT);
                PMIX_BYTE_OBJECT_DESTRUCT(&pbo);
                PMIX_DATA_BUFFER_DESTRUCT(&data);
                if (PMIX_SUCCESS != ret) {
                    break;
                }
            }
        }
        if (NULL != gstack_exec) {
            free(gstack_exec);
        }
        /* always send our response */
        PRTE_RML_RELIABLE_SEND(ret, PRTE_PROC_MY_HNP->rank, answer, PRTE_RML_TAG_STACK_TRACE);
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            PMIX_DATA_BUFFER_RELEASE(answer);
        }
        break;

    default:
        printf("recvd command %d\n", command);
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
    }

CLEANUP:
    return;
}

static const char *get_prted_comm_cmd_str(int command)
{
    switch (command) {
    case PRTE_DAEMON_CONTACT_QUERY_CMD:
        return "PRTE_DAEMON_CONTACT_QUERY_CMD";

    case PRTE_DAEMON_KILL_LOCAL_PROCS:
        return "PRTE_DAEMON_KILL_LOCAL_PROCS";

    case PRTE_DAEMON_SIGNAL_LOCAL_PROCS:
        return "PRTE_DAEMON_SIGNAL_LOCAL_PROCS";

    case PRTE_DAEMON_ADD_LOCAL_PROCS:
        return "PRTE_DAEMON_ADD_LOCAL_PROCS";

    case PRTE_DAEMON_HEARTBEAT_CMD:
        return "PRTE_DAEMON_HEARTBEAT_CMD";

    case PRTE_DAEMON_EXIT_CMD:
        return "PRTE_DAEMON_EXIT_CMD";

    case PRTE_DAEMON_PROCESS_AND_RELAY_CMD:
        return "PRTE_DAEMON_PROCESS_AND_RELAY_CMD";

    case PRTE_DAEMON_NULL_CMD:
        return "NULL";

    case PRTE_DAEMON_REPORT_JOB_INFO_CMD:
        return "PRTE_DAEMON_REPORT_JOB_INFO_CMD";

    case PRTE_DAEMON_REPORT_NODE_INFO_CMD:
        return "PRTE_DAEMON_REPORT_NODE_INFO_CMD";

    case PRTE_DAEMON_REPORT_PROC_INFO_CMD:
        return "PRTE_DAEMON_REPORT_PROC_INFO_CMD";

    case PRTE_DAEMON_SPAWN_JOB_CMD:
        return "PRTE_DAEMON_SPAWN_JOB_CMD";

    case PRTE_DAEMON_TERMINATE_JOB_CMD:
        return "PRTE_DAEMON_TERMINATE_JOB_CMD";

    case PRTE_DAEMON_HALT_VM_CMD:
        return "PRTE_DAEMON_HALT_VM_CMD";

    case PRTE_DAEMON_HALT_DVM_CMD:
        return "PRTE_DAEMON_HALT_DVM_CMD";

    case PRTE_DAEMON_REPORT_JOB_COMPLETE:
        return "PRTE_DAEMON_REPORT_JOB_COMPLETE";

    case PRTE_DAEMON_DEFINE_PSET:
        return "PRTE_DAEMON_DEFINE_PSET";

    case PRTE_DAEMON_TOP_CMD:
        return "PRTE_DAEMON_TOP_CMD";

    case PRTE_DAEMON_NAME_REQ_CMD:
        return "PRTE_DAEMON_NAME_REQ_CMD";

    case PRTE_DAEMON_CHECKIN_CMD:
        return "PRTE_DAEMON_CHECKIN_CMD";

    case PRTE_TOOL_CHECKIN_CMD:
        return "PRTE_TOOL_CHECKIN_CMD";

    case PRTE_DAEMON_PROCESS_CMD:
        return "PRTE_DAEMON_PROCESS_CMD";

    case PRTE_DAEMON_ABORT_PROCS_CALLED:
        return "PRTE_DAEMON_ABORT_PROCS_CALLED";

    case PRTE_DAEMON_DVM_ADD_PROCS:
        return "PRTE_DAEMON_DVM_ADD_PROCS";

    case PRTE_DAEMON_DVM_SUB_PROCS:
        return strdup("PRTE_DAEMON_DVM_SUB_PORCS");

    case PRTE_DAEMON_GET_STACK_TRACES:
        return "PRTE_DAEMON_GET_STACK_TRACES";

    case PRTE_DAEMON_GET_MEMPROFILE:
        return "PRTE_DAEMON_GET_MEMPROFILE";

    case PRTE_DAEMON_DVM_CLEANUP_JOB_CMD:
        return "PRTE_DAEMON_DVM_CLEANUP_JOB_CMD";

    case PRTE_DAEMON_SHRINK_CMD:
        return "PRTE_DAEMON_SHRINK_CMD";

    case PRTE_DAEMON_UPDATE_SETOP_CMD:
        return "PRTE_DAEMON_UPDATE_SETOP_CMD";

    default:
        return "Unknown Command!";
    }
}
