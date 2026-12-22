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
 * Copyright (c) 2011-2016 Los Alamos National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2016-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2017-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 * The PRTE Group Communications
 *
 * grpcomm provides the collective communication services that span the
 * DVM's daemons: scalable broadcast (xcast), allgather/barrier (fence),
 * and PMIx group operations (group).  It is not intended for
 * point-to-point communication (the RML does that), nor as a
 * high-performance channel for large-scale data transfer.
 *
 * This was an MCA framework until it was collapsed into plain code, for
 * the same reason src/rml was: there was only ever one component, and the
 * choice that actually matters - which algorithm a collective uses - is
 * per-operation and per-message-size, which a component cannot express.
 * Do not reintroduce the component/module abstraction unless a genuine
 * second implementation of the *whole* interface turns up; to vary an
 * algorithm, add a movement strategy inside the operation instead.
 */

#ifndef PRTE_GRPCOMM_H
#define PRTE_GRPCOMM_H

/*
 * includes
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include "src/class/pmix_bitmap.h"
#include "src/class/pmix_list.h"
#include "src/pmix/pmix-internal.h"
#include "src/rml/rml_types.h"

BEGIN_C_DECLS

typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    pmix_lock_t lock;
    pmix_group_operation_t op;
    char *grpid;
    const pmix_proc_t *procs;
    size_t nprocs;
    const pmix_info_t *directives;
    size_t ndirs;
    pmix_info_t *info;
    size_t ninfo;
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
    /* PMIX_LOCAL_PARTICIPANTS from the upcall, packed - with this daemon's
     * rank, since PMIX_RANK_LOCAL_PEERS means this node - before the
     * thread-shift; pknown is false when the server sent no list */
    pmix_byte_object_t pbo;
    bool pknown;
} prte_pmix_grp_caddy_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_pmix_grp_caddy_t);

/* define a callback function to be invoked upon
 * collective completion */
typedef void (*prte_grpcomm_cbfunc_t)(int status, pmix_data_buffer_t *buf, void *cbdata);

/* Completion callback for xcast_nb: invoked on the DVM master once the reliable
 * xcast has been confirmed received by every daemon in the DVM (i.e., when the
 * broadcast's ACKs have all flowed back up the tree).  It fires on the progress
 * thread; a handler that needs to do more than trivial work should thread-shift
 * onto a fresh event rather than run inside the xcast call stack. */
typedef void (*prte_grpcomm_xcast_complete_fn_t)(void *cbdata);

/* Register grpcomm's MCA parameters and open its verbosity stream.  Called
 * from prte_register_params(), alongside the other subsystems' registrations,
 * long before prte_grpcomm_init(). */
PRTE_EXPORT void prte_grpcomm_register(void);

/* Stand grpcomm up: construct the operation trackers and register the
 * persistent RML receives.  Called once per daemon, from the ess.  A
 * failure here leaves no trackers and no receives, so every collective
 * from then on would quietly do nothing - the caller must treat it as
 * fatal rather than press on. */
PRTE_EXPORT int prte_grpcomm_init(void);

/* Tear down the trackers and cancel the RML receives. */
PRTE_EXPORT void prte_grpcomm_finalize(void);

/* Respond to a change in the routing tree - a daemon died, revived, or this
 * node was re-parented/promoted - by repairing, restarting or ending the
 * collectives in flight.  Invoked on *every* daemon by src/rml, twice per
 * death (LOCAL scope then GLOBAL scope); which scope a collective keys on
 * depends on what it needs, so read the guide before adding a third. */
PRTE_EXPORT void prte_grpcomm_fault_handler(const prte_rml_recovery_status_t *status);

/* Scalably broadcast a message to every daemon in the DVM, to be delivered
 * at the given tag.  Non-destructive to msg (the caller still owns it).
 * Returns PRTE_SUCCESS once the broadcast has been *accepted*, which is not
 * the same as completed - use xcast_nb if you need to know it landed. */
PRTE_EXPORT int prte_grpcomm_xcast(prte_rml_tag_t tag, pmix_data_buffer_t *msg);

/* As xcast, but when cbfunc is non-NULL it fires on the master once the whole
 * DVM has confirmed receipt.  cbfunc/cbdata are ignored on non-master daemons.
 * xcast is just xcast_nb(tag, msg, NULL, NULL). */
PRTE_EXPORT int prte_grpcomm_xcast_nb(prte_rml_tag_t tag, pmix_data_buffer_t *msg,
                                      prte_grpcomm_xcast_complete_fn_t cbfunc, void *cbdata);

/* What a fence is being run for.  A connect and a disconnect are fences as
 * far as the collective goes, but the DVM master has to act on each exactly
 * once when it converges - recording or dropping the assemblage - so the
 * collective carries which one it is.  UNKNOWN is "no contribution has said
 * yet", not a fourth purpose. */
typedef enum {
    PRTE_GRPCOMM_FENCE_FOR_UNKNOWN = 0,
    PRTE_GRPCOMM_FENCE_FOR_FENCE,
    PRTE_GRPCOMM_FENCE_FOR_CONNECT,
    PRTE_GRPCOMM_FENCE_FOR_DISCONNECT
} prte_grpcomm_fence_purpose_t;

/* A job is over everywhere, which the master says to every daemon while the
 * DVM goes on: drop what is kept here for as long as it runs, and end the
 * operations in flight that were waiting for it. */
PRTE_EXPORT void prte_grpcomm_job_done(const pmix_nspace_t nspace);

/* Non-blocking allgather/barrier across the daemons hosting procs.  A barrier
 * supplies no data.  cbfunc is invoked with the gathered buffer on completion.
 * Returns PRTE_SUCCESS once the request has been queued. */
PRTE_EXPORT int prte_grpcomm_fence(const pmix_proc_t procs[], size_t nprocs,
                                   const pmix_info_t info[], size_t ninfo, char *data,
                                   size_t ndata, prte_grpcomm_fence_purpose_t purpose,
                                   pmix_modex_cbfunc_t cbfunc, void *cbdata);

/* PMIx group construct/destruct/cancel.  Basically a fence, but with enough
 * differences - context-id assignment, membership assembly, bootstrap - to
 * warrant its own path rather than over-complicating the fence code. */
PRTE_EXPORT int prte_grpcomm_group(pmix_group_operation_t op, char *grpid,
                                   const pmix_proc_t procs[], size_t nprocs,
                                   const pmix_info_t directives[], size_t ndirs,
                                   pmix_info_cbfunc_t cbfunc, void *cbdata);

/* Take the next group context id from the DVM's pool.
 *
 * The pool lives here because the group collective is what has always spent
 * from it, but a group formed by PMIx_Group_invite has no collective - its
 * leader asks for an id through job control instead - so the two callers need
 * a common way in rather than a second pool that could hand out the same
 * number.
 *
 * **Only the DVM master may call this.** The pool is per-daemon state and
 * nothing reconciles two of them, so an id minted anywhere else is unique to
 * the daemon that minted it and to nobody else. A non-master caller is
 * refused with PRTE_ERR_NOT_SUPPORTED rather than quietly served; relay the
 * request to the master instead. */
PRTE_EXPORT int prte_grpcomm_assign_context_id(size_t *ctxid);

/* A process this daemon hosts has terminated.
 *
 * For a survivable job (PRTE_JOB_RECOVERABLE or PRTE_JOB_CONTINUOUS) this
 * records the departure, tells our parent in the routing tree, and re-tests
 * every fence in flight: a fence over a whole namespace counts each daemon
 * hosting one of its processes, and once a daemon's processes of the job are
 * all gone its PMIx server will never contribute for them, so the rollup has
 * to stop waiting on that subtree. Any other job ends with its first loss,
 * and nothing is done for it. Call it once per process, from the state
 * machine's termination accounting, and only for a local process - the
 * routing tree is what orders a departure behind a contribution the same
 * process made earlier. */
PRTE_EXPORT void prte_grpcomm_proc_terminated(const pmix_proc_t *proc);

/* A process this daemon hosts has been started again under its old name.
 *
 * Undoes prte_grpcomm_proc_terminated: the process is a participant again,
 * so every daemon that heard it had departed has to hear that it is back -
 * otherwise a fence would stop waiting for a live process and complete
 * without it. Call it before the new incarnation is launched, so the news
 * travels up the routing tree ahead of anything it contributes. */
PRTE_EXPORT void prte_grpcomm_proc_restarted(const pmix_proc_t *proc);

/* The collective recovery epoch this daemon is currently at.
 *
 * Exposed because the epoch has to travel to a daemon that joins an already
 * recovered DVM, and the two places that send it - the WIREUP broadcast and
 * the global DAEMON_DIED notice - are outside grpcomm.  The counter itself
 * stays in grpcomm_internal.h with the rest of the collective state, so this
 * is the only way in. */
PRTE_EXPORT uint32_t prte_grpcomm_current_epoch(void);

/* Reserve the epoch a global failure notice will move the DVM to.
 *
 * **Only the DVM master may call this**, and only when it originates such a
 * notice: the value is what every daemon adopts on receipt, so a second
 * issuer would hand out a number someone else has already spent.  It is a
 * counter of its own rather than "current + 1" because the master's own
 * epoch does not move until its broadcast is relayed back to it, and a
 * second failure detected inside that window would otherwise reissue the
 * number the first one is already carrying - collapsing two restarts into
 * one, which is a hang rather than a wrong answer. */
PRTE_EXPORT uint32_t prte_grpcomm_issue_epoch(void);

END_C_DECLS

#endif
