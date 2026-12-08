/*
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/** @file **/

#include "prte_config.h"
#include "constants.h"

#if HAVE_UNISTD_H
#    include <unistd.h>
#endif
#if HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#include <pmix.h>
#include <pmix_server.h>

#include "src/class/pmix_list.h"
#include "src/event/event-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/mca/odls/odls_types.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/iof/base/base.h"
#include "src/mca/plm/plm.h"
#include "src/mca/rmaps/base/base.h"
#include "src/grpcomm/grpcomm.h"
#include "src/rml/rml.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/prte_setop_server.h"
#include "src/runtime/data_server/prte_data_server.h"
#include "src/runtime/prte_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"
#include "src/util/prte_show_help.h"

#include "src/mca/state/base/base.h"

void prte_state_base_activate_job_state(prte_job_t *jdata, prte_job_state_t state)
{
    pmix_list_item_t *itm, *any = NULL, *error = NULL;
    prte_state_t *s;
    prte_state_caddy_t *caddy;

    /* The state log records the moment a transition was ORDERED, which is
     * here - the dispatch below only queues the handler.  It is deliberately
     * ahead of everything else, so that a state nothing is registered for
     * still appears in the record: that a transition was ordered and then
     * dropped is exactly what the log exists to show. */
    if (prte_state_base.log_jobstate) {
        prte_state_base_log_job(jdata, state);
    }

    for (itm = pmix_list_get_first(&prte_job_states); itm != pmix_list_get_end(&prte_job_states);
         itm = pmix_list_get_next(itm)) {
        s = (prte_state_t *) itm;
        if (s->job_state == PRTE_JOB_STATE_ANY) {
            /* save this place */
            any = itm;
        }
        if (s->job_state == PRTE_JOB_STATE_ERROR) {
            error = itm;
        }
        if (s->job_state == state) {
            PRTE_REACHING_JOB_STATE(jdata, state);
            if (NULL == s->cbfunc) {
                PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                                     "%s NULL CBFUNC FOR JOB %s STATE %s",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                     (NULL == jdata) ? "ALL" : PRTE_JOBID_PRINT(jdata->nspace),
                                     prte_job_state_to_str(state)));
                return;
            }
            caddy = PMIX_NEW(prte_state_caddy_t);
            /* the state is always recorded, even when no job accompanies it -
             * handlers reached via the ERROR/ANY fallback read it to decide
             * what happened */
            caddy->job_state = state;
            if (NULL != jdata) {
                caddy->jdata = jdata;
                PMIX_RETAIN(jdata);
            }
            PRTE_PMIX_THREADSHIFT(caddy, prte_event_base, s->cbfunc);
            return;
        }
    }
    /* if we get here, then the state wasn't found, so execute
     * the default handler if it is defined
     */
    if (PRTE_JOB_STATE_ERROR < state && NULL != error) {
        s = (prte_state_t *) error;
    } else if (NULL != any) {
        s = (prte_state_t *) any;
    } else {
        PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                             "ACTIVATE: JOB STATE %s NOT REGISTERED",
                             prte_job_state_to_str(state)));
        return;
    }
    if (NULL == s->cbfunc) {
        PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                             "ACTIVATE: ANY STATE HANDLER NOT DEFINED"));
        return;
    }
    caddy = PMIX_NEW(prte_state_caddy_t);
    /* record the state that actually fired, not the fallback we matched -
     * this is the only way the ERROR/ANY handler can tell what happened */
    caddy->job_state = state;
    if (NULL != jdata) {
        caddy->jdata = jdata;
        PMIX_RETAIN(jdata);
    }
    PRTE_REACHING_JOB_STATE(jdata, state);
    PRTE_PMIX_THREADSHIFT(caddy, prte_event_base, s->cbfunc);
}

int prte_state_base_add_job_state(prte_job_state_t state, prte_state_cbfunc_t cbfunc)
{
    prte_state_t *st;

    /* check for uniqueness */
    PMIX_LIST_FOREACH(st, &prte_job_states, prte_state_t) {
        if (st->job_state == state) {
            PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                                 "DUPLICATE STATE DEFINED: %s", prte_job_state_to_str(state)));
            return PRTE_ERR_BAD_PARAM;
        }
    }

    st = PMIX_NEW(prte_state_t);
    st->job_state = state;
    st->cbfunc = cbfunc;
    pmix_list_append(&prte_job_states, &(st->super));

    return PRTE_SUCCESS;
}

int prte_state_base_set_job_state_callback(prte_job_state_t state, prte_state_cbfunc_t cbfunc)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    for (item = pmix_list_get_first(&prte_job_states); item != pmix_list_get_end(&prte_job_states);
         item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->job_state == state) {
            st->cbfunc = cbfunc;
            return PRTE_SUCCESS;
        }
    }

    /* if not found, assume SYS priority and install it */
    st = PMIX_NEW(prte_state_t);
    st->job_state = state;
    st->cbfunc = cbfunc;
    pmix_list_append(&prte_job_states, &(st->super));

    return PRTE_SUCCESS;
}

int prte_state_base_remove_job_state(prte_job_state_t state)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    for (item = pmix_list_get_first(&prte_job_states); item != pmix_list_get_end(&prte_job_states);
         item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->job_state == state) {
            pmix_list_remove_item(&prte_job_states, item);
            PMIX_RELEASE(item);
            return PRTE_SUCCESS;
        }
    }
    return PRTE_ERR_NOT_FOUND;
}

void prte_state_base_print_job_state_machine(void)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    pmix_output(0, "PRTE_JOB_STATE_MACHINE:");
    for (item = pmix_list_get_first(&prte_job_states); item != pmix_list_get_end(&prte_job_states);
         item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        pmix_output(0, "\tState: %s cbfunc: %s", prte_job_state_to_str(st->job_state),
                    (NULL == st->cbfunc) ? "NULL" : "DEFINED");
    }
}

/****    PROC STATE MACHINE    ****/
void prte_state_base_activate_proc_state(pmix_proc_t *proc, prte_proc_state_t state)
{
    pmix_list_item_t *itm, *any = NULL, *error = NULL;
    prte_state_t *s;
    prte_state_caddy_t *caddy;

    /* as above: log the order, not the dispatch */
    if (prte_state_base.log_procstate) {
        prte_state_base_log_proc(proc, state);
    }

    /* the proc machine is keyed entirely on the name - there is nothing
     * to dispatch without one */
    if (NULL == proc) {
        PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                             "ACTIVATE: NULL PROC FOR STATE %s",
                             prte_proc_state_to_str(state)));
        return;
    }

    for (itm = pmix_list_get_first(&prte_proc_states); itm != pmix_list_get_end(&prte_proc_states);
         itm = pmix_list_get_next(itm)) {
        s = (prte_state_t *) itm;
        if (s->proc_state == PRTE_PROC_STATE_ANY) {
            /* save this place */
            any = itm;
        }
        if (s->proc_state == PRTE_PROC_STATE_ERROR) {
            error = itm;
        }
        if (s->proc_state == state) {
            PRTE_REACHING_PROC_STATE(proc, state);
            if (NULL == s->cbfunc) {
                PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                                     "%s NULL CBFUNC FOR PROC %s STATE %s",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(proc),
                                     prte_proc_state_to_str(state)));
                return;
            }
            caddy = PMIX_NEW(prte_state_caddy_t);
            caddy->name = *proc;
            caddy->proc_state = state;
            PRTE_PMIX_THREADSHIFT(caddy, prte_event_base, s->cbfunc);
            return;
        }
    }
    /* if we get here, then the state wasn't found, so execute
     * the default handler if it is defined
     */
    if (PRTE_PROC_STATE_ERROR < state && NULL != error) {
        s = (prte_state_t *) error;
    } else if (NULL != any) {
        s = (prte_state_t *) any;
    } else {
        PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                             "INCREMENT: ANY STATE NOT FOUND"));
        return;
    }
    if (NULL == s->cbfunc) {
        PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                             "ACTIVATE: ANY STATE HANDLER NOT DEFINED"));
        return;
    }
    caddy = PMIX_NEW(prte_state_caddy_t);
    caddy->name = *proc;
    caddy->proc_state = state;
    PRTE_REACHING_PROC_STATE(proc, state);
    PRTE_PMIX_THREADSHIFT(caddy, prte_event_base, s->cbfunc);
}

int prte_state_base_add_proc_state(prte_proc_state_t state, prte_state_cbfunc_t cbfunc)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    /* check for uniqueness */
    for (item = pmix_list_get_first(&prte_proc_states);
         item != pmix_list_get_end(&prte_proc_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->proc_state == state) {
            PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                                 "DUPLICATE STATE DEFINED: %s", prte_proc_state_to_str(state)));
            return PRTE_ERR_BAD_PARAM;
        }
    }

    st = PMIX_NEW(prte_state_t);
    st->proc_state = state;
    st->cbfunc = cbfunc;
    pmix_list_append(&prte_proc_states, &(st->super));

    return PRTE_SUCCESS;
}

int prte_state_base_set_proc_state_callback(prte_proc_state_t state, prte_state_cbfunc_t cbfunc)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    for (item = pmix_list_get_first(&prte_proc_states);
         item != pmix_list_get_end(&prte_proc_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->proc_state == state) {
            st->cbfunc = cbfunc;
            return PRTE_SUCCESS;
        }
    }
    return PRTE_ERR_NOT_FOUND;
}

int prte_state_base_remove_proc_state(prte_proc_state_t state)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    for (item = pmix_list_get_first(&prte_proc_states);
         item != pmix_list_get_end(&prte_proc_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->proc_state == state) {
            pmix_list_remove_item(&prte_proc_states, item);
            PMIX_RELEASE(item);
            return PRTE_SUCCESS;
        }
    }
    return PRTE_ERR_NOT_FOUND;
}

void prte_state_base_print_proc_state_machine(void)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    pmix_output(0, "PRTE_PROC_STATE_MACHINE:");
    for (item = pmix_list_get_first(&prte_proc_states);
         item != pmix_list_get_end(&prte_proc_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        pmix_output(0, "\tState: %s cbfunc: %s", prte_proc_state_to_str(st->proc_state),
                    (NULL == st->cbfunc) ? "NULL" : "DEFINED");
    }
}

/****    SETOP STATE MACHINE    ****/
void prte_state_base_activate_setop_state(prte_setop_t *setop, prte_setop_state_t state)
{
    pmix_list_item_t *itm, *any = NULL, *error = NULL;
    prte_state_t *s;
    prte_state_caddy_t *caddy;
    for (itm = pmix_list_get_first(&prte_setop_states); itm != pmix_list_get_end(&prte_setop_states);
         itm = pmix_list_get_next(itm)) {
        s = (prte_state_t *) itm;
        if (s->setop_state == PRTE_SETOP_STATE_ANY) {
            /* save this place */
            any = itm;
        }
        if (s->setop_state == PRTE_SETOP_STATE_ERROR) {
            error = itm;
        }
        if (s->setop_state == state) {
            PRTE_REACHING_SETOP_STATE(setop, state);
            if (NULL == s->cbfunc) {
                PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                                     "%s NULL CBFUNC FOR SETOP %s STATE %s",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), setop->alloc_id,
                                     prte_setop_state_to_str(state)));
                return;
            }
            caddy = PMIX_NEW(prte_state_caddy_t);
            caddy->setop = setop;
            caddy->setop_state = state;
            PRTE_PMIX_THREADSHIFT(caddy, prte_event_base, s->cbfunc);
            return;
        }
    }
    /* if we get here, then the state wasn't found, so execute
     * the default handler if it is defined
     */
    if (PRTE_PROC_STATE_ERROR < state && NULL != error) {
        s = (prte_state_t *) error;
    } else if (NULL != any) {
        s = (prte_state_t *) any;
    } else {
        PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                             "INCREMENT: ANY STATE NOT FOUND"));
        return;
    }
    if (NULL == s->cbfunc) {
        PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                             "ACTIVATE: ANY STATE HANDLER NOT DEFINED"));
        return;
    }
    caddy = PMIX_NEW(prte_state_caddy_t);
    caddy->setop = setop;
    caddy->proc_state = state;
    PRTE_REACHING_SETOP_STATE(setop, state);
    PRTE_PMIX_THREADSHIFT(caddy, prte_event_base, s->cbfunc);
}

int prte_state_base_add_setop_state(prte_setop_state_t state, prte_state_cbfunc_t cbfunc)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    /* check for uniqueness */
    for (item = pmix_list_get_first(&prte_setop_states);
         item != pmix_list_get_end(&prte_setop_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->setop_state == state) {
            PMIX_OUTPUT_VERBOSE((1, prte_state_base_framework.framework_output,
                                 "DUPLICATE STATE DEFINED: %s", prte_setop_state_to_str(state)));
            return PRTE_ERR_BAD_PARAM;
        }
    }

    st = PMIX_NEW(prte_state_t);
    st->setop_state = state;
    st->cbfunc = cbfunc;
    pmix_list_append(&prte_setop_states, &(st->super));

    return PRTE_SUCCESS;
}

int prte_state_base_set_setop_state_callback(prte_setop_state_t state, prte_state_cbfunc_t cbfunc)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    for (item = pmix_list_get_first(&prte_setop_states);
         item != pmix_list_get_end(&prte_setop_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->setop_state == state) {
            st->cbfunc = cbfunc;
            return PRTE_SUCCESS;
        }
    }
    return PRTE_ERR_NOT_FOUND;
}

int prte_state_base_remove_setop_state(prte_setop_state_t state)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    for (item = pmix_list_get_first(&prte_setop_states);
         item != pmix_list_get_end(&prte_setop_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        if (st->setop_state == state) {
            pmix_list_remove_item(&prte_setop_states, item);
            PMIX_RELEASE(item);
            return PRTE_SUCCESS;
        }
    }
    return PRTE_ERR_NOT_FOUND;
}

void prte_state_base_print_setop_state_machine(void)
{
    pmix_list_item_t *item;
    prte_state_t *st;

    pmix_output(0, "PRTE_SETOP_STATE_MACHINE:");
    for (item = pmix_list_get_first(&prte_setop_states);
         item != pmix_list_get_end(&prte_setop_states); item = pmix_list_get_next(item)) {
        st = (prte_state_t *) item;
        pmix_output(0, "\tState: %s cbfunc: %s", prte_setop_state_to_str(st->setop_state),
                    (NULL == st->cbfunc) ? "NULL" : "DEFINED");
    }
}

void prte_state_base_local_launch_complete(int fd, short argc, void *cbdata)
{
    prte_state_caddy_t *state = (prte_state_caddy_t *) cbdata;
    prte_job_t *jdata;
    bool found = false;
    PRTE_HIDE_UNUSED_PARAMS(fd, argc);

    PMIX_ACQUIRE_OBJECT(state);
    jdata = state->jdata;
    if (NULL == jdata) {
        PMIX_RELEASE(state);
        return;
    }

    found = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_SHOW_PROGRESS);
    if (found) {
        if (0 == jdata->num_daemons_reported % 100 ||
            jdata->num_daemons_reported == prte_process_info.num_daemons) {
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_REPORT_PROGRESS);
        }
    }
    PMIX_RELEASE(state);
}

void prte_state_base_report_progress(int fd, short argc, void *cbdata)
{
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    prte_job_t *jdata;
    PRTE_HIDE_UNUSED_PARAMS(fd, argc);

    PMIX_ACQUIRE_OBJECT(caddy);
    jdata = caddy->jdata;
    if (NULL == jdata) {
        PMIX_RELEASE(caddy);
        return;
    }

    pmix_output(prte_clean_output,
                "App launch reported: %d (out of %d) daemons - %d (out of %d) procs",
                (int) jdata->num_daemons_reported, (int) prte_process_info.num_daemons,
                (int) jdata->num_launched, (int) jdata->num_procs);
    PMIX_RELEASE(caddy);
}

/* Tell an EXTERNAL data server - one living in another DVM - that a
 * lifetime has ended, so it can drop the published data that was not to
 * outlive it.
 *
 * Our own store needs no message: prte_data_server_purge_local() is a call,
 * and the store that has to act is always one this process already holds.
 * The far end is the exception, because it is reached over a PMIx tool
 * connection that only the master holds.
 *
 * The lifetime that ended is named in the message, and the two horizons
 * that a pmix_proc_t cannot express on its own carry a qualifier beside it:
 * which application, or which session.  Without the horizon the server
 * cannot tell this from an explicit "remove everything I published" and
 * would take data the publisher asked to keep. */
static void send_purge(pmix_rank_t dest, prte_rml_tag_t tag, pmix_proc_t *target,
                       pmix_persistence_t persist, uint32_t qualifier)
{
    pmix_data_buffer_t *buf;
    pmix_info_t directives[2];
    int rc, room = -1;
    uint8_t cmd = PRTE_PMIX_PURGE_PROC_CMD;
    size_t n, ninfo;

    PMIX_DATA_BUFFER_CREATE(buf);

    /* pack the room number */
    rc = PMIx_Data_pack(NULL, buf, &room, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }

    /* load the command */
    rc = PMIx_Data_pack(NULL, buf, &cmd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }

    /* provide the target */
    rc = PMIx_Data_pack(NULL, buf, target, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }

    /* the lifetime that just ended, and what it needs to say beyond a
     * process name */
    ninfo = 1;
    PMIX_INFO_LOAD(&directives[0], PMIX_PERSISTENCE, &persist, PMIX_PERSIST);
    if (PMIX_PERSIST_APP == persist) {
        PMIX_INFO_LOAD(&directives[1], PRTE_PURGE_APP_IDX, &qualifier, PMIX_UINT32);
        ninfo = 2;
    } else if (PMIX_PERSIST_SESSION == persist) {
        PMIX_INFO_LOAD(&directives[1], PMIX_SESSION_ID, &qualifier, PMIX_UINT32);
        ninfo = 2;
    }
    rc = PMIx_Data_pack(NULL, buf, &ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, directives, (int32_t) ninfo, PMIX_INFO);
    }
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&directives[n]);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }

    PRTE_RML_RELIABLE_SEND(rc, dest, buf, tag);
    if (PRTE_SUCCESS != rc) {
        PMIX_DATA_BUFFER_RELEASE(buf);
    }
}

/* A lifetime ended: tell every store that has to act on it.
 *
 * There are two, and between them they already know everything these rules
 * need.  A daemon's store holds only the PMIX_RANGE_LOCAL items its own
 * local clients published, and the daemon reaps those clients itself; the
 * master's store holds everything else, and the master tracks every
 * process, application, namespace and session in the DVM.  So each store is
 * purged by the process that owns it, with a call rather than a message -
 * which is what makes the PROC horizon affordable, since that one fires
 * once per terminating process.
 *
 * The one thing that does need a message is an EXTERNAL data server, which
 * lives in another DVM and is reachable only over the PMIx tool connection
 * the master holds.  A daemon never relays: its own store is local-range
 * data, which never leaves this DVM.
 */
static void purge_data(pmix_proc_t *target, pmix_persistence_t horizon,
                       uint32_t qualifier)
{
    prte_job_t *jdata;

    prte_data_server_purge_local(target, horizon, qualifier);

    /* Not the SESSION horizon.  A session id is this DVM's own counter and
     * names nothing at the far end, whose own sessions are numbered from
     * the same place, and its target is "anybody": the external server
     * refuses it rather than take its own sessions' data.  See docs/todo.rst
     * for what that leaves unreclaimed. */
    if (NULL == prte_data_server_uri || !PRTE_PROC_IS_MASTER ||
        PMIX_PERSIST_SESSION == horizon) {
        return;
    }
    /* Nor for a job that never sent the far end anything - prte_ds_relay()
     * marks the ones that did.  The PROC horizon fires once per terminating
     * process, and relaying it regardless cost every process in the DVM a
     * round trip to another DVM that could only answer "nothing here". */
    jdata = prte_get_job_data_object(target->nspace);
    if (NULL == jdata || !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_EXTERNAL_DATA)) {
        return;
    }
    send_purge(PRTE_PROC_MY_HNP->rank, PRTE_RML_TAG_DATA_SERVER, target,
               horizon, qualifier);
}

void prte_state_base_purge_proc(pmix_proc_t *proc)
{
    purge_data(proc, PMIX_PERSIST_PROC, UINT32_MAX);
}

void prte_state_base_purge_app(prte_job_t *jdata, prte_app_idx_t idx)
{
    pmix_proc_t target;

    /* an application is not a process, and it is not a namespace either:
     * every app of a job shares the job's namespace, so the target names
     * them all and the index says which one ended */
    PMIX_LOAD_PROCID(&target, jdata->nspace, PMIX_RANK_WILDCARD);
    purge_data(&target, PMIX_PERSIST_APP, (uint32_t) idx);
}

void prte_state_base_purge_nspace(pmix_nspace_t nspace)
{
    pmix_proc_t target;

    PMIX_LOAD_PROCID(&target, nspace, PMIX_RANK_WILDCARD);
    purge_data(&target, PMIX_PERSIST_NSPACE, UINT32_MAX);
}

void prte_state_base_purge_session(uint32_t session_id)
{
    pmix_proc_t target;

    /* A session outlives the jobs that ran in it, and their job objects: by
     * the time it ends there may be no namespace left to name.  So the
     * target admits anybody - an empty namespace is a wildcard to
     * PMIX_CHECK_PROCID - and the session id recorded on each item at
     * publish is what selects. */
    PMIX_LOAD_PROCID(&target, NULL, PMIX_RANK_WILDCARD);
    purge_data(&target, PMIX_PERSIST_SESSION, session_id);
}

/* A proc reported a state and we hold no job object to account it against.
 *
 * Both track_procs implementations used to drop such a report with a bare
 * "goto cleanup", and the silence is what turned a lost job object into a
 * hang.  Every conclusion about a job is derived HERE, from the job object:
 * the per-proc counting, the TERMINATED activation it rolls up into, and -
 * on a one-shot DVM - the "is anything still alive?" scan that only ever
 * runs when a job reaches TERMINATED.  With no job object none of that
 * happens, so the DVM waits forever on a job it can no longer see, having
 * said nothing about why.  (Seen when a spawned job's object was released
 * one reference early: prterun never exited, and the only output was an
 * odls "Not found" naming a file and a line.)
 *
 * The job itself cannot be recovered - it is gone.  What is still owed is a
 * report saying so, and a conclusion: a runtime that has lost a job must
 * stop waiting for it rather than hang.  Nothing here concludes while any
 * local child is still running, so a straggler is not torn down under.
 */
void prte_state_base_orphaned_proc(pmix_proc_t *proc, prte_proc_state_t state)
{
    prte_proc_t *proct;
    prte_job_t *jptr;
    int i;

    /* Only a report that the process is really gone matters.  The callers are
     * also reached by the running states (RUNNING, REGISTERED, IOF_COMPLETE,
     * ...), and those have nothing to account for - complaining about each of
     * them would bury the one report that does.  Everything above
     * PRTE_PROC_STATE_ERROR is a way of having died, and with the job gone
     * none of them is recoverable, so they all count. */
    if (PRTE_PROC_STATE_WAITPID_FIRED != state &&
        PRTE_PROC_STATE_TERMINATED != state &&
        PRTE_PROC_STATE_ERROR >= state) {
        return;
    }

    /* A teardown in progress releases job objects as it goes, so procs
     * reported during one are expected to find no job and there is nothing
     * left to conclude - the conclusion has already been reached. */
    if (prte_finalizing || prte_abnormal_term_ordered) {
        return;
    }

    /* the proc's own nspace, not a job object: this path exists precisely
     * because the job object is gone, and the report is still about that
     * job - which is what has to scope its duplicate suppression */
    prte_show_help(proc->nspace, "help-state-base.txt", "orphaned-proc", true,
                   PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(proc));

    /* Retire the proc ourselves.  Clearing PRTE_PROC_FLAG_ALIVE and dropping
     * the PMIx client are done by the accounted TERMINATED path below, which
     * reaches the proc THROUGH the job object - so with no job object the
     * proc stays marked alive forever, and every "is anything still running?"
     * test in the runtime (including the one right below) answers yes.  The
     * proc object itself is still perfectly good; only the job that owned it
     * is gone, and prte_local_children holds the daemon's own reference. */
    for (i = 0; i < prte_local_children->size; i++) {
        proct = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
        if (NULL == proct || !PMIX_CHECK_PROCID(&proct->name, proc)) {
            continue;
        }
        if (PRTE_FLAG_TEST(proct, PRTE_PROC_FLAG_ALIVE)) {
            PRTE_FLAG_UNSET(proct, PRTE_PROC_FLAG_ALIVE);
            PMIx_server_deregister_client(proc, NULL, NULL);
        }
        if (proct->state < PRTE_PROC_STATE_TERMINATED) {
            proct->state = PRTE_PROC_STATE_TERMINATED;
        }
        break;
    }

    /* nothing concludes while a local child is still running - this is the
     * same guard the accounted termination paths apply before exiting */
    for (i = 0; i < prte_local_children->size; i++) {
        proct = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
        if (NULL != proct && PRTE_FLAG_TEST(proct, PRTE_PROC_FLAG_ALIVE)) {
            pmix_output_verbose(5, prte_state_base_framework.framework_output,
                                "%s state:base orphaned proc %s, but %s is still alive",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(proc),
                                PRTE_NAME_PRINT(&proct->name));
            return;
        }
    }

    if (!PRTE_PROC_IS_MASTER) {
        /* a daemon concludes only when it has been told to go and its routes
         * are gone - the identical condition its accounted path checks */
        if (prte_prteds_term_ordered && 0 == prte_rml_base.n_children) {
            pmix_output_verbose(5, prte_state_base_framework.framework_output,
                                "%s state:base orphaned proc, all routes and children gone"
                                " - exiting",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
        }
        return;
    }

    /* On the master: a persistent DVM outlives its jobs and must stay up
     * whatever it has lost - a later job is still perfectly launchable.  A
     * one-shot DVM exists only to run these jobs, so once none of the ones
     * it CAN still see is running, it has to end.  prte_prteds_term_ordered
     * says the teardown is already under way (terminate_orteds sets it), so
     * this stays a one-shot however many orphans arrive. */
    if (prte_persistent || prte_prteds_term_ordered) {
        return;
    }
    for (i = 0; i < prte_job_data->size; i++) {
        jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, i);
        if (NULL == jptr ||
            PMIX_CHECK_NSPACE(jptr->nspace, PRTE_PROC_MY_NAME->nspace)) {
            continue;
        }
        if (jptr->state < PRTE_JOB_STATE_TERMINATED) {
            /* something we can still account for is running */
            return;
        }
    }

    pmix_output_verbose(5, prte_state_base_framework.framework_output,
                        "%s state:base orphaned proc and no job left running - terminating",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
    /* the run did not do what was asked of it - do not report success */
    PRTE_UPDATE_EXIT_STATUS(1);
    prte_plm.terminate_orteds();
}

void prte_state_base_join(prte_proc_t *pdata, pmix_proc_t *proc, prte_proc_flags_t half)
{
    PRTE_FLAG_SET(pdata, half);

    /* the RECORDED test is what makes the activation happen once per proc.
     * Without it a proc that gets a duplicate report of either half - which
     * the master does get, see the long comment in the TERMINATED arm - is
     * counted twice, num_terminated reaches num_procs while a survivor is
     * still running, and the DVM is torn down under it.
     */
    if (PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_IOF_COMPLETE)
        && PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_WAITPID)
        && !PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_RECORDED)) {
        PRTE_ACTIVATE_PROC_STATE(proc, PRTE_PROC_STATE_TERMINATED);
    }
}

void prte_state_base_track_procs(int fd, short argc, void *cbdata)
{
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    pmix_proc_t *proc;
    prte_proc_state_t state;
    prte_job_t *jdata;
    prte_proc_t *pdata;
    prte_app_context_t *app;
    prte_setop_t *setop;
    pmix_proc_t target;
    prte_pmix_lock_t lock;
    pmix_rank_t threshold;
    int i;
    char *tmp;
    PRTE_HIDE_UNUSED_PARAMS(fd, argc);

    PMIX_ACQUIRE_OBJECT(caddy);
    proc = &caddy->name;
    state = caddy->proc_state;

    pmix_output_verbose(5, prte_state_base_framework.framework_output,
                        "%s state:base:track_procs called for proc %s state %s",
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
            if (PRTE_PROC_IS_MASTER) {
                threshold = jdata->num_procs;
            } else {
                threshold = jdata->num_local_procs;
            }
            if (PMIX_RANK_LOCAL_PEERS == proc->rank) {
                jdata->num_ready_for_debug += jdata->num_local_procs;
            } else {
                jdata->num_ready_for_debug++;
            }
            if (jdata->num_ready_for_debug < threshold) {
                goto cleanup;
            }
            PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                 "%s state:base all local %s procs on node %s ready for debug",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 proc->nspace, prte_process_info.nodename));
            /* let the DVM master know we are ready */
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_READY_FOR_DEBUG);
        }
        goto cleanup;
    }

    /* Account for rank dynamicity */
    pdata = (prte_proc_t *) prte_get_proc_object_by_rank(jdata, proc->rank);
    if (NULL == pdata) {
        goto cleanup;
    }

    if (PRTE_PROC_STATE_RUNNING == state) {
        /* update the proc state */
        if (pdata->state < PRTE_PROC_STATE_TERMINATED) {
            pdata->state = state;
        }
        jdata->num_launched++;
        if (1 == jdata->num_launched) {
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_STARTED);
        }
        if (jdata->num_launched == jdata->num_procs) {
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_RUNNING);
        }
    } else if (PRTE_PROC_STATE_REGISTERED == state) {
        /* update the proc state */
        if (pdata->state < PRTE_PROC_STATE_TERMINATED) {
            pdata->state = state;
        }
        if(prte_setop_server_initialized()){
            /* If all processes of a set operation were launched, set state to pending */
            if(prte_get_attribute(&pdata->attributes, PRTE_PROC_ADD_SETOP, (void **) &tmp, PMIX_STRING)){
                prte_remove_attribute(&pdata->attributes, PRTE_PROC_ADD_SETOP);
                setop = prte_get_setop_object(tmp);
                if(NULL == setop){
                    PMIX_OUTPUT_VERBOSE((2, prte_state_base_framework.framework_output,
                                 "%s state:base all local %s procs on node %s ready for debug",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 proc->nspace, prte_process_info.nodename));                
                    PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                }else{
                    ++setop->n_procs_launched;
                    if(setop->n_procs_launched == setop->n_procs_launch){
                        PRTE_ACTIVATE_SETOP_STATE(setop, PRTE_SETOP_STATE_PENDING);
                    }

                }
                free(tmp); 
            }
        }
        jdata->num_reported++;
        if (jdata->num_reported == jdata->num_procs) {
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_REGISTERED);
        }
    } else if (PRTE_PROC_STATE_IOF_COMPLETE == state) {
        /* update the proc state */
        if (pdata->state < PRTE_PROC_STATE_TERMINATED) {
            pdata->state = state;
        }
        /* Release the IOF file descriptors */
        if (NULL != prte_iof.close) {
            prte_iof.close(proc, PRTE_IOF_STDALL);
        }
        prte_state_base_join(pdata, proc, PRTE_PROC_FLAG_IOF_COMPLETE);
    } else if (PRTE_PROC_STATE_WAITPID_FIRED == state) {
        /* update the proc state */
        if (pdata->state < PRTE_PROC_STATE_TERMINATED) {
            pdata->state = state;
        }
        prte_state_base_join(pdata, proc, PRTE_PROC_FLAG_WAITPID);
    } else if (PRTE_PROC_STATE_TERMINATED == state) {
        /* Have we already counted this proc?  Ask the flag, not the state
         * word.  Testing "pdata->state == state" looks equivalent and is not,
         * for exactly the procs this matters most for: every failure state is
         * PRTE_PROC_STATE_ERROR (50) + n, i.e. GREATER than
         * PRTE_PROC_STATE_TERMINATED (20), so the assignment below - guarded
         * by "< TERMINATED" so a terminal diagnosis is never overwritten by
         * the generic one - deliberately leaves such a proc's state above
         * TERMINATED.  The comparison therefore never matches for a proc that
         * failed, and every repeat activation counted it again.
         *
         * A repeat is not hypothetical on the HNP: for a *remote* failed proc
         * errmgr/dvm force-marks WAITPID_FIRED and IOF_COMPLETE ("we won't
         * hear anything more about it"), and its daemon then relays the real
         * pair as well - two completions, two counts, for one proc.
         * num_terminated then reaches num_procs while a survivor is still
         * running, the job is declared NORMALLY TERMINATED, and the DVM is
         * torn down under that survivor: its final output is discarded and it
         * never terminates properly.  Seen as an intermittently missing last
         * line from a random rank whenever a job had a failure in it.
         *
         * state/prted has always used the flag here; this is the same test. */
        /* A survivable job goes on without it, so its collectives have to
         * stop waiting for it - see grpcomm_departed.c. Ahead of the
         * accounting guard below because it is a no-op the second time for
         * one incarnation, and a process the runtime restarts is a second
         * incarnation whose termination has to be reported whether or not
         * the restart reset RECORDED. Only a process we host: news of a
         * remote one reaches us here by a path no fence contribution takes,
         * so it could overtake one the process made before it died - its own
         * daemon reports it up the routing tree instead. */
        if (PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_LOCAL)) {
            prte_grpcomm_proc_terminated(proc);
        }
        if (PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_RECORDED)) {
            pmix_output_verbose(5, prte_state_base_framework.framework_output,
                                "%s state:base:track_procs proc %s already recorded as %s. Skip transition.",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(proc),
                                prte_proc_state_to_str(state));
            goto cleanup;
        }
        PRTE_FLAG_SET(pdata, PRTE_PROC_FLAG_RECORDED);

        /* If this proc was connected to others, they are owed an event: the
         * PMIx definition of "connected" is that a member which departs
         * without first calling PMIx_Disconnect is a reportable event for
         * the rest of the assemblage.  This is the one place that sees every
         * proc in the DVM stop, whether it exited, failed, or was on a node
         * whose daemon died, and the RECORDED flag just set above is what
         * makes it exactly once per proc. */
        prte_pmix_server_connection_terminated(pdata);

        /* update the proc state */
        PRTE_FLAG_UNSET(pdata, PRTE_PROC_FLAG_ALIVE);
        if (pdata->state < PRTE_PROC_STATE_TERMINATED) {
            pdata->state = state;
        }
        if (PRTE_FLAG_TEST(pdata, PRTE_PROC_FLAG_LOCAL)) {
            PMIx_server_deregister_client(proc, NULL, NULL);
        }
        /* if we are trying to terminate and our routes are
         * gone, then terminate ourselves IF no local procs
         * remain (might be some from another job)
         */
        if (prte_prteds_term_ordered && 0 == prte_rml_base.n_children) {
            /* a scratch pointer of its own: everything below this block
             * still needs pdata to be the proc we are tracking, and the
             * only thing that kept that true was both exits from here
             * happening to reach cleanup */
            prte_proc_t *cptr;
            for (i = 0; i < prte_local_children->size; i++) {
                cptr = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i);
                if (NULL != cptr &&
                    PRTE_FLAG_TEST(cptr, PRTE_PROC_FLAG_ALIVE)) {
                    /* at least one is still alive */
                    goto cleanup;
                }
            }
            /* call our appropriate exit procedure */
            pmix_output_verbose(5, prte_state_base_framework.framework_output,
                                 "%s state:base all routes and children gone - exiting",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
            goto cleanup;
        }
        /* This proc's own published data goes now.  A call, not a message:
         * the store is this process's own, and a store nothing was ever
         * published into answers immediately - which is what makes a purge
         * per terminating process affordable. */
        prte_state_base_purge_proc(proc);

        /* ...and if that was the last process of its APPLICATION, so does
         * what the application published.  An app is not a job: an MPMD
         * job's apps share the one namespace assigned to the job and need
         * not end together, so this is the only place the app horizon can
         * be seen at all.  (MPI hides that by requiring its apps to
         * terminate together, which is an MPI rule and not a general one.) */
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps,
                                                                 pdata->app_idx);
        if (NULL != app) {
            app->num_terminated++;
            if (app->num_terminated == app->num_procs &&
                PRTE_APP_STATE_COMPLETED != app->state) {
                app->state = PRTE_APP_STATE_COMPLETED;
                prte_state_base_purge_app(jdata, pdata->app_idx);
            }
        }

        /* Check if this process terminated due to a set operation
         * If all processes of the setop have terminated we need to progress the state machine
         */
        if(prte_setop_server_initialized()){
            if(prte_get_attribute(&pdata->attributes, PRTE_PROC_SUB_SETOP, (void **) &tmp, PMIX_STRING)){
                prte_remove_attribute(&pdata->attributes, PRTE_PROC_SUB_SETOP);
                setop = prte_get_setop_object(tmp);
                if(NULL == setop){
                    PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                }else{
                    ++setop->n_procs_terminated;
                    pmix_output_verbose(5, prte_state_base_framework.framework_output,
                                     "%s [state:base] Proc %s terminated in Setop %s => (%ld/%ld)",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&pdata->name),
                                     setop->alloc_id, setop->n_procs_terminated, setop->n_procs_term);
                    if(setop->n_procs_terminated == setop->n_procs_term){
                        PRTE_ACTIVATE_SETOP_STATE(setop, PRTE_SETOP_STATE_SUB_PROCS);
                    }
                }
                free(tmp);
            }
        }

        /* track job status */
        jdata->num_terminated++;
        pmix_output_verbose(50, prte_state_base_framework.framework_output,
                                 "%s [state:base] Proc in job %s terminated (%d/%d)",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), jdata->nspace, jdata->num_terminated, jdata->num_procs );
        if (jdata->num_terminated == jdata->num_procs) {
            pmix_output_verbose(5, prte_state_base_framework.framework_output,
                                 "%s [state:base] All Procs in job %s terminated (%d/%d)",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), jdata->nspace, jdata->num_terminated, jdata->num_procs );
            /* if requested, check fd status for leaks */
            if (prte_state_base.run_fdcheck) {
                prte_state_base_check_fds(jdata);
            }
            /* tell the data server the namespace is over, so it can drop
             * what this job published that was not to outlive it.  This
             * used to be done only when an external data server was
             * configured, which left the built-in one - the usual case -
             * never told a job had ended, so nothing was ever reclaimed
             * from it short of the DVM shutting down */
            prte_state_base_purge_nspace(jdata->nspace);
            /* and whatever the job's assemblages are still owed about it */
            prte_pmix_server_connection_job_ended(jdata);
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_TERMINATED);
        }
    }

cleanup:
    PMIX_RELEASE(caddy);
}

void prte_state_base_check_fds(prte_job_t *jdata)
{
    int nfds, i, fdflags, flflags;
    char path[1024], info[256], **list = NULL, *status, *result, *r2;
    ssize_t rc;
    struct flock fl;
    bool flk;
    int cnt = 0;

    /* get the number of available file descriptors
     * for this daemon */
    nfds = getdtablesize();
    result = NULL;
    /* loop over them and get their info */
    for (i = 0; i < nfds; i++) {
        fdflags = fcntl(i, F_GETFD);
        if (-1 == fdflags) {
            /* no open fd in that slot */
            continue;
        }
        flflags = fcntl(i, F_GETFL);
        if (-1 == flflags) {
            /* no open fd in that slot */
            continue;
        }
        snprintf(path, sizeof(path), "/proc/self/fd/%d", i);
        memset(info, 0, sizeof(info));
        /* read the info about this fd.  readlink() does not NUL-terminate,
         * so leave room for the terminator the memset above supplied */
        rc = readlink(path, info, sizeof(info) - 1);
        if (-1 == rc) {
            /* this fd is unavailable */
            continue;
        }
        /* get any file locking status */
        fl.l_type = F_WRLCK;
        fl.l_whence = 0;
        fl.l_start = 0;
        fl.l_len = 0;
        if (-1 == fcntl(i, F_GETLK, &fl)) {
            flk = false;
        } else {
            flk = true;
        }
        /* construct the list of capabilities */
        if (fdflags & FD_CLOEXEC) {
            PMIx_Argv_append_nosize(&list, "cloexec");
        }
        if (flflags & O_APPEND) {
            PMIx_Argv_append_nosize(&list, "append");
        }
        if (flflags & O_NONBLOCK) {
            PMIx_Argv_append_nosize(&list, "nonblock");
        }
        /* from the man page:
         *  Unlike the other values that can be specified in flags,
         * the access mode values O_RDONLY, O_WRONLY, and O_RDWR,
         * do not specify individual bits.  Rather, they define
         * the low order two bits of flags, and defined respectively
         * as 0, 1, and 2. */
        if (O_RDONLY == (flflags & 3)) {
            PMIx_Argv_append_nosize(&list, "rdonly");
        } else if (O_WRONLY == (flflags & 3)) {
            PMIx_Argv_append_nosize(&list, "wronly");
        } else {
            PMIx_Argv_append_nosize(&list, "rdwr");
        }
        if (flk && F_UNLCK != fl.l_type) {
            if (F_WRLCK == fl.l_type) {
                PMIx_Argv_append_nosize(&list, "wrlock");
            } else {
                PMIx_Argv_append_nosize(&list, "rdlock");
            }
        }
        if (NULL != list) {
            status = PMIx_Argv_join(list, ' ');
            PMIx_Argv_free(list);
            list = NULL;
            if (NULL == result) {
                pmix_asprintf(&result, "    %d\t(%s)\t%s\n", i, info, status);
            } else {
                pmix_asprintf(&r2, "%s    %d\t(%s)\t%s\n", result, i, info, status);
                free(result);
                result = r2;
            }
            free(status);
        }
        ++cnt;
    }
    /* on a platform with no /proc (e.g. macOS) every readlink above fails and
     * result is still NULL - do not hand that to a "%s" conversion */
    pmix_asprintf(&r2, "%s: %d open file descriptors after job %d completed\n%s",
                  PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), cnt, PRTE_LOCAL_JOBID(jdata->nspace),
                  (NULL == result) ? "" : result);
    pmix_output(0, "%s", r2);
    if (NULL != result) {
        free(result);
    }
    free(r2);
}

void prte_state_base_cpu_release_policy(prte_job_t *jdata, prte_app_context_t *app,
                                        hwloc_obj_type_t *type, bool *takeall)
{
    bool hwt;
    uint16_t mapping, *mptr = &mapping;

    hwt = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_HWT_CPUS);
    *takeall = prte_get_attribute(&jdata->attributes, PRTE_JOB_PES_PER_PROC, NULL, PMIX_UINT16);
    mapping = (NULL == jdata->map) ? 0 : PRTE_GET_MAPPING_POLICY(jdata->map->mapping);

    if (NULL != app) {
        /* an app that counts its cpus differently from the job was bound in
         * its own terms - a hwthread each, or a core each - and has to be
         * released in them, or the release looks for an object that is not
         * inside the binding and gives nothing back */
        if (PRTE_ATTR_IS_TRUE(&app->attributes, PRTE_APP_HWT_CPUS)) {
            hwt = true;
        } else if (PRTE_ATTR_IS_TRUE(&app->attributes, PRTE_APP_CORE_CPUS)) {
            hwt = false;
        }
        if (prte_get_attribute(&app->attributes, PRTE_APP_PES_PER_PROC, NULL, PMIX_UINT16)) {
            *takeall = true;
        }
        if (prte_get_attribute(&app->attributes, PRTE_APP_RESOLVED_MAPBY,
                               (void **) &mptr, PMIX_UINT16)) {
            mapping = PRTE_GET_MAPPING_POLICY(mapping);
        }
    }
    if (PRTE_MAPPING_BYUSER == mapping || PRTE_MAPPING_SEQ == mapping) {
        *takeall = true;
    }
    *type = hwt ? HWLOC_OBJ_PU : HWLOC_OBJ_CORE;
}

void prte_state_base_recover_resources(prte_job_t *jdata, prte_proc_t *pptr)
{
    prte_node_t *node, *nptr;
    prte_job_map_t *map;
    prte_proc_t *p;
    int n, node_idx, proc_idx, rc;
    bool takeall, empty;
    hwloc_obj_t obj;
    hwloc_obj_type_t type;
    hwloc_cpuset_t boundcpus, tgt;

    node = pptr->node;
    map = jdata->map;

    /* Nothing to recover from a proc that holds no node, or for a job whose
     * map has already been torn down.  Neither is corruption - both are
     * ordinary states by the time the errmgr reaches this.
     *
     * prte_node_destruct() clears proc->node on every proc it knows about,
     * because a proc outlives its node (its job holds a reference too), and
     * prte_proc_construct() starts it NULL for a proc that was never
     * placed; errmgr/dvm is aware of it, printing
     * "(NULL == pptr->node) ? \"unknown\"" five lines before it calls here
     * for PRTE_PROC_STATE_KILLED_BY_RELEASE.  state/dvm's check_complete
     * releases the map and sets jdata->map to NULL, and this routine exists
     * to be re-entered for the same proc, so a later terminal state can
     * arrive after that.  Reading either one unconditionally dereferenced a
     * NULL and faulted the HNP while accounting for the proc. */
    if (NULL == node || NULL == map) {
        return;
    }

    /* Find this proc in the node's proc array.  This routine can be entered
     * more than once for the same proc - e.g. a daemon loss marks the proc
     * PRTE_PROC_STATE_TERM_WO_SYNC and a subsequent job abort delivers a
     * second terminal state - so it must be idempotent.  If the proc is no
     * longer in the node array, its resources were already recovered on an
     * earlier pass; recovering again would double-decrement the node counters
     * and, worse, release the proc a second time (see the release below),
     * freeing an object still held in jdata->procs and corrupting the eventual
     * job teardown.  So treat an already-recovered proc as a no-op. */
    proc_idx = INT_MAX;
    for (n=0; n < node->procs->size; n++) {
        p = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, n);
        if (NULL == p) {
            continue;
        }
        if (p == pptr) {
            proc_idx = n;
            break;
        }
    }
    if (INT_MAX == proc_idx) {
        return;
    }

    // recover node resources
    node->slots_inuse--;
    node->num_procs--;

    // find the node in the map
    node_idx = INT_MAX;
    for (n=0; n < jdata->map->nodes->size; n++) {
        nptr = (prte_node_t*)pmix_pointer_array_get_item(jdata->map->nodes, n);
        if (NULL == nptr) {
            continue;
        }
        if (nptr == node) {
            node_idx = n;
            break;
        }
    }

    // determine how cpus were handled - in this proc's app's terms
    prte_state_base_cpu_release_policy(jdata,
                                       (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps,
                                                                                          pptr->app_idx),
                                       &type, &takeall);

    boundcpus = hwloc_bitmap_alloc();
    /* release the resources held by the proc - only the first
     * cpu in the proc's cpuset was used to mark usage */
    if (NULL != pptr->cpuset) {
        if (0 != (rc = hwloc_bitmap_list_sscanf(boundcpus, pptr->cpuset))) {
            pmix_output(0, "hwloc_bitmap_sscanf returned %s for the string %s",
                        prte_strerror(rc), pptr->cpuset);
            goto next;
        }
        if (takeall) {
            tgt = boundcpus;
        } else {
            /* we only want to restore the first CPU of whatever region
             * the proc was bound to, so we have to first narrow the
             * bitmap down to only that region */
            hwloc_bitmap_andnot(prte_rmaps_base.available, boundcpus, node->available);
            /* the set bits in the result are the bound cpus that are still
             * marked as in-use */
            obj = hwloc_get_obj_inside_cpuset_by_type(node->topology->topo,
                                                      prte_rmaps_base.available, type, 0);
            if (NULL == obj) {
                pmix_output(0, "COULD NOT GET BOUND CPU FOR RESOURCE RELEASE");
                goto next;
            }
            tgt = obj->cpuset;
        }
        hwloc_bitmap_or(node->available, node->available, tgt);
    }

next:
    if (proc_idx < INT_MAX) {
        /* set the entry in the node's proc array to NULL */
        pmix_pointer_array_set_item(node->procs, proc_idx, NULL);
    }
    /* release the proc once for the map entry */
    PMIX_RELEASE(pptr);

    // if the node is empty for this job, then remove it from the map
    empty = true;
    for (n=0; n < node->procs->size; n++) {
        p = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, n);
        if (NULL != p && PMIx_Check_nspace(p->name.nspace, jdata->nspace)) {
            empty = false;
            break;
        }
    }
    if (empty) {
        if (node_idx < INT_MAX) {
            /* set the node location to NULL */
            pmix_pointer_array_set_item(map->nodes, node_idx, NULL);
            if (0 < map->num_nodes) {
                --map->num_nodes;
            }
        }
        /* flag that the node is no longer in a map.  This must happen BEFORE
         * the release below: the map holds a reference, and dropping it can
         * be the last one, leaving the flag update to touch freed memory */
        PRTE_FLAG_UNSET(node, PRTE_NODE_FLAG_MAPPED);
        /* maintain accounting */
        PMIX_RELEASE(node);
    }

    // release the scratch bitmap
    hwloc_bitmap_free(boundcpus);

}
