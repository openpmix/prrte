/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2010-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2014      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef _PMIX_SERVER_INTERNAL_H_
#define _PMIX_SERVER_INTERNAL_H_

#include "prte_config.h"
#include "types.h"

#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#ifdef HAVE_SYS_UN_H
#    include <sys/un.h>
#endif
#include <pmix_server.h>

#include "src/class/pmix_bitmap.h"
#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_hotel.h"
#include "src/event/event-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/pmix/pmix-internal.h"
#include "src/include/pmix_atomic.h"
#include "src/util/pmix_printf.h"
#include "src/util/proc_info.h"
#include "types.h"

#include "src/rml/rml_types.h"
#include "src/runtime/prte_globals.h"
#include "src/threads/pmix_threads.h"

BEGIN_C_DECLS

/* object for tracking requests so we can
 * correctly route the eventual reply */
/* What a tracked request is waiting for.  Every kind of request shares one
 * table, prte_pmix_server_globals.local_reqs, and its room number is what an
 * answer echoes back to find it.  The room arrives on the wire, and a room is
 * reused the moment its previous occupant retires, so an answer that crossed
 * a retirement - or one that is simply wrong - can name a live request of
 * another kind.  So a request is filed under its kind
 * (prte_pmix_server_req_track) and an answer finds it only under the kind it
 * answers (prte_pmix_server_req_find).  LOCAL marks a request this process
 * answers itself, which no message may complete; UNKNOWN, the constructor's
 * value, matches nothing. */
typedef enum {
    PRTE_PMIX_SERVER_REQ_UNKNOWN = 0,
    PRTE_PMIX_SERVER_REQ_LOCAL,
    PRTE_PMIX_SERVER_REQ_DMODEX,
    PRTE_PMIX_SERVER_REQ_SPAWN,
    PRTE_PMIX_SERVER_REQ_TOOL,
    PRTE_PMIX_SERVER_REQ_LOG,
    PRTE_PMIX_SERVER_REQ_MONITOR,
    PRTE_PMIX_SERVER_REQ_DATA,
    PRTE_PMIX_SERVER_REQ_SCHED,
    PRTE_PMIX_SERVER_REQ_QUERY
} prte_pmix_server_req_kind_t;

typedef struct {
    /* a list item only so that a direct-modex request waiting for its job
     * can sit on dmdx_wait_list; every other request lives in a table */
    pmix_list_item_t super;
    prte_event_t ev;
    prte_pmix_server_req_kind_t kind;
    bool event_active;
    prte_event_t cycle;
    bool cycle_active;
    /* how many times a direct-modex request has waited, on the cycle
     * timer and on dmdx_wait_list, for a job this daemon has not heard of */
    int job_waits;
    bool inprogress;
    bool timed_out;
    char *operation;
    char *cmdline;
    char *key;
    int status;
    pmix_status_t pstatus;
    int timeout;
    int local_index;
    int remote_index;
    bool flag;
    bool launcher;
    bool scheduler;
    bool copy;  // info array has been copied and must be released
    /* this request cleared prte_dvm_ready and parked the requesting job, so
     * whoever fails it owes both back - see prte_ras_base_modify() */
    bool dvm_held;
    bool moncopy;  // monitor was allocated and must be released
    bool dircopy;   // directives array has been copied and must be released
    /* the request itself named the group its allocation is for
     * (PMIX_ALLOC_GID), rather than having the requester's own filled in
     * (prte_ras_base_alloc_owner) - which decides whether that group's
     * members may use the reservation (PRTE_SESSION_FLAG_GROUP_ACCESS) */
    bool alloc_gid_named;
    /* the request came from a PMIx client's PMIx_Allocation_request, which
     * may be told the allocation's id as soon as its scheduler has queued
     * the request, with the outcome to follow as the phase-two event (see
     * ras/slurm's extend). A request the DVM makes for itself - the
     * allocation a spawn carries - is answered only once it is granted,
     * since its caller reads phase one as the grant. */
    bool answer_when_queued;
    /* this removes everything a process published */
    bool purge;
    /* the request is the allocation a spawn carries (PMIX_SPAWN_ALLOC): it
     * is made in the name of whoever asked for the spawn, but for the job
     * being spawned (jdata), which owns a reservation made for it and so
     * keeps it for as long as it runs - see prte_ras_base_spawn_alloc() */
    bool spawn_alloc;
    /* when the master received the allocation request, zero until then:
     * served as PMIX_ALLOC_SUBMIT_TIME (see prte_ras_base_modify) */
    struct timeval submitted;
    uid_t uid;
    gid_t gid;
    pid_t pid;
    pmix_alloc_directive_t allocdir;
    uint32_t sessionID;
    /* a resource-block definition being passed on to the scheduler - the
     * request's own copies, released with it */
    pmix_resource_block_directive_t rbdir;
    char *block;
    pmix_resource_unit_t *units;
    size_t nunits;
    pmix_info_t *info;
    size_t ninfo;
    pmix_info_t *monitor;
    pmix_info_t *directives;
    size_t ndirs;
    char *data;
    size_t sz;
    uint32_t ndaemons;
    uint32_t nreported;
    uint32_t nsuccess;
    /* Which daemons a fan-out-and-count operation is waiting on, and which
     * of them have been accounted for.  Both are indexed by daemon vpid and
     * are used only by the monitor collective; every other request leaves
     * them as the constructor makes them, which costs nothing - a bitmap is
     * usable empty and set_bit grows it from nothing.
     *
     * Two sets rather than a counter because a daemon failure has to be
     * accounted exactly once, and a bare count cannot say whether the daemon
     * that just died had already reported (in which case there is nothing to
     * adjust) or had not (in which case it never will).  Recording the
     * identity also makes the accounting idempotent, which it has to be: the
     * routing tree's fault handler fires twice for every death, once at
     * LOCAL scope and again at GLOBAL. */
    pmix_bitmap_t expected_dmns;
    pmix_bitmap_t reported_dmns;
    /* the fan-out goes to every daemon rather than to those expected_dmns
     * names, and why something the request named cannot be asked about - used
     * only by the monitor collective */
    bool everyone;
    pmix_status_t lacking;
    pmix_data_range_t range;
    pmix_proc_t proxy;
    pmix_proc_t target;
    pmix_proc_t tproc;
    /* a copy of an operation's participant list, owned by this request */
    pmix_proc_t *procs;
    size_t nprocs;
    prte_job_t *jdata;
    pmix_data_buffer_t msg;
    pmix_op_cbfunc_t opcbfunc;
    pmix_modex_cbfunc_t mdxcbfunc;
    pmix_spawn_cbfunc_t spcbfunc;
    pmix_lookup_cbfunc_t lkcbfunc;
    pmix_release_cbfunc_t rlcbfunc;
    pmix_tool_connection_cbfunc_t toolcbfunc;
    pmix_info_cbfunc_t infocbfunc;
    void *cbdata;
    void *rlcbdata;
    /* A PMIx query relayed to the DVM master because this daemon does not
     * hold the state it asks for - see pmix_server_queries.c.  On the asking
     * daemon these carry the client's caddy, the results already gathered
     * locally (a PMIx info list the master's reply is merged into), and the
     * number of keys the client asked for, which is what partial success is
     * measured against.  On the master, qcaddy holds the caddy whose unpacked
     * query array must be freed once the answer has been sent. */
    void *qcaddy;
    void *qresults;
    size_t nkeys;
} prte_pmix_server_req_t;
PMIX_CLASS_DECLARATION(prte_pmix_server_req_t);

/* A repeating resource-usage monitor that one of our clients or tools has
 * running on other daemons.  PMIx ends a monitor only on the node it is told
 * to, so this is what says where a cancel has to go - and where the monitor
 * has to be ended for a requester that left without canceling it. */
typedef struct {
    pmix_list_item_t super;
    pmix_proc_t requestor;
    char *id;               // PMIX_MONITOR_ID, NULL if none was given
    bool everyone;          // it was broadcast
    pmix_bitmap_t dmns;     // who has it otherwise
    pmix_info_t *ident;     // the requester's uid and gid, as PMIx gave them
    size_t nident;
    prte_pmix_server_req_t *req;  // the request starting it, until answered
} prte_pmix_server_monitor_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_pmix_server_monitor_t);

/* Work out which daemons a monitor request concerns: sets req->expected_dmns
 * and req->everyone.  Our own daemon is among them only if PMIx did not
 * already sample this node before passing the request up.  Returns
 * PMIX_SUCCESS, or why some of what it names cannot be asked about. */
PRTE_EXPORT pmix_status_t prte_pmix_server_monitor_targets(prte_pmix_server_req_t *req);

/* Remember a repeating monitor, and find what a cancel is to reach: sets
 * req->expected_dmns and req->everyone from the monitors it ends, and
 * forgets them. */
PRTE_EXPORT void prte_pmix_server_monitor_record(prte_pmix_server_req_t *req);
PRTE_EXPORT void prte_pmix_server_monitor_forget(prte_pmix_server_req_t *req);

/* Master only: which of these daemons' nodes may this requester be told the
 * usage of?  One reserved for another user (prte_pmix_server_session_usable)
 * is left out if everyone was asked, and otherwise refuses the request with
 * PMIX_ERR_NO_PERMISSIONS, as it was named.  Clears everyone if any is left
 * out. */
PRTE_EXPORT pmix_status_t prte_pmix_server_monitor_screen(pmix_bitmap_t *dmns, bool *everyone,
                                                          const pmix_proc_t *requestor,
                                                          const pmix_info_t *info, size_t ninfo);

/* A client or tool of ours has left: end what it has running elsewhere */
PRTE_EXPORT void prte_pmix_server_monitor_departed(const pmix_proc_t *proc);

/* File a request in local_reqs under its kind; sets and returns its room
 * number, -1 if it could not be filed. */
PRTE_EXPORT int prte_pmix_server_req_track(prte_pmix_server_req_t *req,
                                           prte_pmix_server_req_kind_t kind);
/* The request in a room, if one of this kind is there; NULL otherwise.  The
 * room is not cleared. */
PRTE_EXPORT prte_pmix_server_req_t *prte_pmix_server_req_find(int room,
                                                              prte_pmix_server_req_kind_t kind);

/* Answering for a proc out of the job object rather than out of the local
 * PMIx server's store.  prte_pmix_server_derivable_key() is the closed set
 * of keys this DVM is itself the authority for - the placement and binding
 * it computed when it mapped the job - and
 * prte_pmix_server_derive_proc_data() builds the blob a direct modex would
 * have returned for them.  Both live in pmix_server_fence.c; the dmodex
 * receiver in pmix_server.c uses them too, so that a request that does
 * reach the hosting daemon is answered from what PRRTE knows rather than
 * from what the process has published.  See src/prted/pmix/AGENTS.md. */
PRTE_EXPORT bool prte_pmix_server_derivable_key(const char *key);
PRTE_EXPORT pmix_status_t prte_pmix_server_derive_proc_data(prte_job_t *jdata,
                                                            prte_proc_t *proct,
                                                            pmix_data_buffer_t *buf);

/* object for thread-shifting server operations */
typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    pmix_status_t status;
    pmix_status_t *codes;
    size_t ncodes;
    pmix_proc_t proc;
    const char *msg;
    void *server_object;
    pmix_proc_t proct;
    pmix_proc_t *procs;
    size_t nprocs;
    pmix_proc_t *eprocs;
    size_t neprocs;
    pmix_info_t *info;
    size_t ninfo;
    pmix_info_t *directives;
    size_t ndirs;
    pmix_app_t *apps;
    size_t napps;
    pmix_query_t *queries;
    size_t nqueries;
    pmix_iof_channel_t channels;
    pmix_data_range_t range;
    bool flag;
    pmix_op_cbfunc_t cbfunc;
    pmix_info_cbfunc_t infocbfunc;
    pmix_tool_connection_cbfunc_t toolcbfunc;
    pmix_spawn_cbfunc_t spcbfunc;
    pmix_event_notification_cbfunc_fn_t evcbfunc;
    void *cbdata;
} prte_pmix_server_op_caddy_t;
PMIX_CLASS_DECLARATION(prte_pmix_server_op_caddy_t);

#define PRTE_DMX_REQ(p, i, ni, cf, ocf, ocd)                                         \
    do {                                                                             \
        prte_pmix_server_req_t *_req;                                                \
        _req = PMIX_NEW(prte_pmix_server_req_t);                                     \
        pmix_asprintf(&_req->operation, "DMDX: %s:%d", __FILE__, __LINE__);          \
        memcpy(&_req->tproc, (p), sizeof(pmix_proc_t));                              \
        _req->info = (pmix_info_t *) (i);                                            \
        _req->ninfo = (ni);                                                          \
        _req->mdxcbfunc = (ocf);                                                     \
        _req->cbdata = (ocd);                                                        \
        prte_event_set(prte_event_base, &(_req->ev), -1, PRTE_EV_WRITE, (cf), _req); \
        PMIX_POST_OBJECT(_req);                                                      \
        prte_event_active(&(_req->ev), PRTE_EV_WRITE, 1);                            \
    } while (0);

#define PRTE_SPN_REQ(j, cf, ocf, ocd)                                                \
    do {                                                                             \
        prte_pmix_server_req_t *_req;                                                \
        _req = PMIX_NEW(prte_pmix_server_req_t);                                     \
        pmix_asprintf(&_req->operation, "SPAWN: %s:%d", __FILE__, __LINE__);         \
        _req->jdata = (j);                                                           \
        _req->spcbfunc = (ocf);                                                      \
        _req->cbdata = (ocd);                                                        \
        prte_event_set(prte_event_base, &(_req->ev), -1, PRTE_EV_WRITE, (cf), _req); \
        PMIX_POST_OBJECT(_req);                                                      \
        prte_event_active(&(_req->ev), PRTE_EV_WRITE, 1);                            \
    } while (0);

#define PRTE_PMIX_OPERATION(p, np, i, ni, fn, cf, cb)                              \
    do {                                                                           \
        prte_pmix_server_op_caddy_t *_cd;                                          \
        _cd = PMIX_NEW(prte_pmix_server_op_caddy_t);                               \
        _cd->procs = (pmix_proc_t *) (p);                                          \
        _cd->nprocs = (np);                                                        \
        _cd->info = (pmix_info_t *) (i);                                           \
        _cd->ninfo = (ni);                                                         \
        _cd->cbfunc = (cf);                                                        \
        _cd->cbdata = (cb);                                                        \
        prte_event_set(prte_event_base, &(_cd->ev), -1, PRTE_EV_WRITE, (fn), _cd); \
        PMIX_POST_OBJECT(_cd);                                                     \
        prte_event_active(&(_cd->ev), PRTE_EV_WRITE, 1);                           \
    } while (0);

#define PRTE_SERVER_PMIX_THREADSHIFT(p, s, st, m, pl, pn, fn, cf, cb)              \
    do {                                                                           \
        prte_pmix_server_op_caddy_t *_cd;                                          \
        _cd = PMIX_NEW(prte_pmix_server_op_caddy_t);                               \
        PMIX_LOAD_PROCID(&_cd->proc, (p)->nspace, (p)->rank);                      \
        _cd->server_object = (s);                                                  \
        _cd->status = (st);                                                        \
        _cd->msg = (m);                                                            \
        _cd->procs = (pl);                                                         \
        _cd->nprocs = (pn);                                                        \
        _cd->cbfunc = (cf);                                                        \
        _cd->cbdata = (cb);                                                        \
        prte_event_set(prte_event_base, &(_cd->ev), -1, PRTE_EV_WRITE, (fn), _cd); \
        PMIX_POST_OBJECT(_cd);                                                     \
        prte_event_active(&(_cd->ev), PRTE_EV_WRITE, 1);                           \
    } while (0);

/* Release callback to hand to the PMIx server when relaying the
 * results of a request tracked in the local request array. The PMIx
 * library invokes it on the PMIx progress thread once it is done
 * with the results, so it thread-shifts before clearing the request
 * from prte_pmix_server_globals.local_reqs and releasing it */
PRTE_EXPORT void prte_pmix_server_req_release(void *cbdata);

/* define the server module functions */
PRTE_EXPORT extern pmix_status_t pmix_server_client_connected2_fn(const pmix_proc_t *proc,
                                                                  void *server_object,
                                                                  pmix_info_t *info, size_t ninfo,
                                                                  pmix_op_cbfunc_t cbfunc,
                                                                  void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_client_finalized_fn(const pmix_proc_t *proc,
                                                                 void *server_object,
                                                                 pmix_op_cbfunc_t cbfunc,
                                                                 void *cbdata);
/* Retire a tool that has left us - locally if we are the DVM master, else by
 * telling the master, which is the only place a tool's job object lives. */
PRTE_EXPORT void prte_pmix_server_tool_departed(pmix_proc_t *tool);

PRTE_EXPORT extern pmix_status_t pmix_server_abort_fn(const pmix_proc_t *proc, void *server_object,
                                                      int status, const char msg[],
                                                      pmix_proc_t procs[], size_t nprocs,
                                                      pmix_op_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_fencenb_fn(const pmix_proc_t procs[], size_t nprocs,
                                                        const pmix_info_t info[], size_t ninfo,
                                                        char *data, size_t ndata,
                                                        pmix_modex_cbfunc_t cbfunc, void *cbdata);
/* has this proc of ours finalized or terminated? */
bool prte_pmix_server_proc_has_left(prte_proc_t *proc);
PRTE_EXPORT extern pmix_status_t pmix_server_dmodex_req_fn(const pmix_proc_t *proc,
                                                           const pmix_info_t info[], size_t ninfo,
                                                           pmix_modex_cbfunc_t cbfunc,
                                                           void *cbdata);
/* Attach to the data server named by prte_data_server_uri, if that has not
 * already happened.  Idempotent.  The master needs this even when it has no
 * publishing client of its own: it is the only daemon holding the tool
 * connection every other daemon's request is relayed over. */
PRTE_EXPORT int prte_pmix_server_init_pubsub(void);
/* a tool or server we were connected to has gone - call on the progress thread */
PRTE_EXPORT void prte_pmix_server_pubsub_lost(const pmix_proc_t *proc);

PRTE_EXPORT extern pmix_status_t pmix_server_publish_fn(const pmix_proc_t *proc,
                                                        const pmix_info_t info[], size_t ninfo,
                                                        pmix_op_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_lookup_fn(const pmix_proc_t *proc, char **keys,
                                                       const pmix_info_t info[], size_t ninfo,
                                                       pmix_lookup_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_unpublish_fn(const pmix_proc_t *proc, char **keys,
                                                          const pmix_info_t info[], size_t ninfo,
                                                          pmix_op_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_spawn_fn(const pmix_proc_t *proc,
                                                      const pmix_info_t job_info[], size_t ninfo,
                                                      const pmix_app_t apps[], size_t napps,
                                                      pmix_spawn_cbfunc_t cbfunc, void *cbdata);
/* Is a connect's PMIX_PROC_INFO_ARRAY / PMIX_JOB_INFO_ARRAY entry the right
 * shape, naming one participant of procs[] and only that one? Fills exactly
 * one of proc/nspace, pointing into the entry. */
PRTE_EXPORT bool prte_pmix_server_connect_endpt_check(const pmix_info_t *entry,
                                                      const pmix_proc_t *procs, size_t nprocs,
                                                      const pmix_proc_t **proc,
                                                      const char **nspace);
PRTE_EXPORT extern pmix_status_t pmix_server_connect_fn(const pmix_proc_t procs[], size_t nprocs,
                                                        const pmix_info_t info[], size_t ninfo,
                                                        pmix_op_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_disconnect_fn(const pmix_proc_t procs[], size_t nprocs,
                                                           const pmix_info_t info[], size_t ninfo,
                                                           pmix_op_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t
pmix_server_register_events_fn(pmix_status_t *codes, size_t ncodes, const pmix_info_t info[],
                               size_t ninfo, pmix_op_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_deregister_events_fn(pmix_status_t *codes,
                                                                  size_t ncodes,
                                                                  pmix_op_cbfunc_t cbfunc,
                                                                  void *cbdata);
PRTE_EXPORT extern pmix_status_t
pmix_server_notify_event(pmix_status_t code, const pmix_proc_t *source, pmix_data_range_t range,
                         pmix_info_t info[], size_t ninfo, pmix_op_cbfunc_t cbfunc, void *cbdata);
PRTE_EXPORT extern pmix_status_t pmix_server_query_fn(pmix_proc_t *proct, pmix_query_t *queries,
                                                      size_t nqueries, pmix_info_cbfunc_t cbfunc,
                                                      void *cbdata);
PRTE_EXPORT extern void pmix_tool_connected_fn(pmix_info_t *info, size_t ninfo,
                                               pmix_tool_connection_cbfunc_t cbfunc, void *cbdata);

#if PRTE_PMIX_SERVER2_UPCALLS
PRTE_EXPORT extern pmix_status_t pmix_tool_connected2_fn(pmix_info_t *info, size_t ninfo,
                                                         pmix_tool_connection_cbfunc_t cbfunc, void *cbdata);
#endif

PRTE_EXPORT extern void pmix_server_log_fn(const pmix_proc_t *client, const pmix_info_t data[],
                                           size_t ndata, const pmix_info_t directives[],
                                           size_t ndirs, pmix_op_cbfunc_t cbfunc, void *cbdata);

#if PRTE_PMIX_SERVER2_UPCALLS
PRTE_EXPORT extern pmix_status_t pmix_server_log2_fn(const pmix_proc_t *client, const pmix_info_t data[],
                                                     size_t ndata, const pmix_info_t directives[],
                                                     size_t ndirs, pmix_op_cbfunc_t cbfunc, void *cbdata);
#endif

PRTE_EXPORT extern void pmix_server_dmdx_resp(int status, pmix_proc_t *sender,
                                              pmix_data_buffer_t *buffer,
                                              prte_rml_tag_t tg, void *cbdata);

PRTE_EXPORT extern void pmix_server_logging_resp(int status, pmix_proc_t *sender,
                                                 pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                 void *cbdata);

PRTE_EXPORT extern pmix_status_t pmix_server_alloc_fn(const pmix_proc_t *client,
                                                      pmix_alloc_directive_t directive,
                                                      const pmix_info_t data[], size_t ndata,
                                                      pmix_info_cbfunc_t cbfunc, void *cbdata);

PRTE_EXPORT extern pmix_status_t
pmix_server_resource_block_fn(const pmix_proc_t *requestor,
                              pmix_resource_block_directive_t directive,
                              const char *block,
                              const pmix_resource_unit_t *units, size_t nunits,
                              const pmix_info_t *info, size_t ninfo,
                              pmix_op_cbfunc_t cbfunc, void *cbdata);

/* Pass a resource-block definition on to the scheduler, from the master -
 * either one a process attached to the master made, or one a daemon relayed
 * (PRTE_PMIX_RESBLK). Answers the request when the scheduler has. */
PRTE_EXPORT extern void prte_pmix_server_resource_block_forward(prte_pmix_server_req_t *req);

PRTE_EXPORT extern pmix_status_t
pmix_server_job_ctrl_fn(const pmix_proc_t *requestor, const pmix_proc_t targets[], size_t ntargets,
                        const pmix_info_t directives[], size_t ndirs, pmix_info_cbfunc_t cbfunc,
                        void *cbdata);

PRTE_EXPORT extern pmix_status_t
pmix_server_monitor_fn(const pmix_proc_t *requestor,
                       const pmix_info_t *monitor, pmix_status_t error,
                       const pmix_info_t directives[], size_t ndirs,
                       pmix_info_cbfunc_t cbfunc, void *cbdata);

PRTE_EXPORT extern pmix_status_t pmix_server_iof_pull_fn(const pmix_proc_t procs[], size_t nprocs,
                                                         const pmix_info_t directives[],
                                                         size_t ndirs, pmix_iof_channel_t channels,
                                                         pmix_op_cbfunc_t cbfunc, void *cbdata);

PRTE_EXPORT extern pmix_status_t pmix_server_stdin_fn(const pmix_proc_t *source,
                                                      const pmix_proc_t targets[], size_t ntargets,
                                                      const pmix_info_t directives[], size_t ndirs,
                                                      const pmix_byte_object_t *bo,
                                                      pmix_op_cbfunc_t cbfunc, void *cbdata);

/* Account a daemon departure against every outstanding monitor collective.
 * Called from the routing tree's fault handler, on the PRRTE progress thread,
 * once at LOCAL scope and again at GLOBAL for the same death. */
PRTE_EXPORT void prte_pmix_server_fault_handler(const prte_rml_recovery_status_t *status);

/* Answer the direct modex requests that were waiting on daemons now gone */
PRTE_EXPORT void prte_pmix_server_dmdx_daemons_lost(const pmix_rank_t *failed, size_t nfailed);

PRTE_EXPORT extern pmix_status_t pmix_server_group_fn(pmix_group_operation_t op, char *gpid,
                                                      const pmix_proc_t procs[], size_t nprocs,
                                                      const pmix_info_t directives[], size_t ndirs,
                                                      pmix_info_cbfunc_t cbfunc, void *cbdata);

PRTE_EXPORT extern pmix_status_t pmix_server_monitor_fn(const pmix_proc_t *requestor,
                                                        const pmix_info_t *monitor, pmix_status_t error,
                                                        const pmix_info_t directives[], size_t ndirs,
                                                        pmix_info_cbfunc_t cbfunc, void *cbdata);

/* Hand a caller-constructed job object to the PLM for launch, exactly as a
 * PMIx_Spawn would once its directives have been translated. Must be called
 * on the PRRTE progress thread; cbfunc reports the launched namespace. */
PRTE_EXPORT extern void prte_pmix_server_launch_job(prte_job_t *jdata,
                                                    pmix_spawn_cbfunc_t cbfunc,
                                                    void *cbdata);

/* Report to the scheduler that a session it instantiated has completed - all
 * of its jobs have terminated and its resources have been recovered. Called
 * from the DVM state machine as each job retires. A no-op for a session the
 * scheduler did not instantiate. */
PRTE_EXPORT extern void prte_pmix_server_session_complete(prte_session_t *session);

/* Report to the scheduler that some of a session it instantiated has come
 * back - the named nodes, once shrunk out of the DVM - while the session
 * goes on (PMIX_SESSION_RETURNED). A no-op for a session the scheduler did
 * not instantiate, or where PMIx cannot say it. */
PRTE_EXPORT extern void prte_pmix_server_session_returned(prte_session_t *session,
                                                          char **nodes);

/* Notice from the DVM state machine that a job in the given session has
 * terminated. Records the job's termination status for the completion report
 * and, when the session was defined to run that job (or is being torn down)
 * and nothing is left running in it, reclaims the session. Must be called
 * AFTER the job has been removed from session->jobs, and only on the DVM
 * master. */
PRTE_EXPORT extern void prte_pmix_server_session_job_terminated(prte_session_t *session,
                                                                prte_job_t *jdata);

/* declare the RML recv functions for responses */
PRTE_EXPORT extern void pmix_server_launch_resp(int status, pmix_proc_t *sender,
                                                pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                void *cbdata);

PRTE_EXPORT extern void pmix_server_keyval_client(int status, pmix_proc_t *sender,
                                                  pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                  void *cbdata);

PRTE_EXPORT extern void pmix_server_notify(int status, pmix_proc_t *sender,
                                           pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                           void *cbdata);

/* Raise an event for the process that asked for this job. info has to give
 * that process as the event's PMIX_EVENT_CUSTOM_RANGE, and carry
 * "prte.notify.donotloop". The requester may be attached to any daemon, and is
 * reached through the one that passed us its request (jdata->originator). The
 * event reaches it before an answer to its spawn that is sent after this. */
PRTE_EXPORT extern void prte_pmix_server_notify_requester(prte_job_t *jdata, pmix_status_t code,
                                                          pmix_info_t *info, size_t ninfo);

/* Raise an event for a process we know only by name, such as one that asked
 * for an allocation: there is no job to say which daemon it is attached to,
 * so every daemon is sent the event, and the one that has the process delivers
 * it. info is as for prte_pmix_server_notify_requester(). */
PRTE_EXPORT extern void prte_pmix_server_notify_any_node(pmix_status_t code, pmix_info_t *info,
                                                         size_t ninfo);

PRTE_EXPORT extern void pmix_server_tconn_return(int status, pmix_proc_t *sender,
                                                 pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                 void *cbdata);

/* A query a daemon cannot answer, relayed to the DVM master, and the answer
 * coming back - see the block comment in pmix_server_queries.c */
PRTE_EXPORT extern void pmix_server_query_request(int status, pmix_proc_t *sender,
                                                  pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                  void *cbdata);

PRTE_EXPORT extern void pmix_server_query_resp(int status, pmix_proc_t *sender,
                                               pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                               void *cbdata);

PRTE_EXPORT extern int prte_pmix_server_tool_may_join(const char *nspace, prte_job_t *jdata,
                                                      pmix_rank_t rank, uid_t uid,
                                                      pmix_rank_t daemon);
PRTE_EXPORT extern int prte_pmix_server_register_tool(prte_pmix_server_req_t *cd);
/* Count a tool that joins a job we already hold - see the definition */
PRTE_EXPORT extern int prte_pmix_server_tool_joined(prte_job_t *jdata, const pmix_proc_t *tool,
                                                    pid_t pid, prte_node_t *node);
PRTE_EXPORT extern int prte_pmix_server_tool_may_name(const char *nspace,
                                                      const prte_job_t *jdata);

PRTE_EXPORT extern int pmix_server_cache_job_info(prte_job_t *jdata, pmix_info_t *info);

PRTE_EXPORT extern int prte_pmix_xfer_job_info(prte_job_t *jdata,
                                               pmix_info_t *iptr,
                                               size_t ninfo);

PRTE_EXPORT extern int prte_pmix_xfer_app(prte_job_t *jdata, pmix_app_t *app);

PRTE_EXPORT extern void pmix_server_alloc_request_resp(int status, pmix_proc_t *sender,
                                                pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                void *cbdata);

/* A scheduler request another daemon relayed to the master */
PRTE_EXPORT extern void pmix_server_sched(int status, pmix_proc_t *sender,
                                          pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                          void *cbdata);

PRTE_EXPORT extern pmix_status_t prte_pmix_set_scheduler(void);

/* Record the directives to hand PMIx_tool_attach_to_server when we go looking
 * for the scheduler.  Takes ownership of the array, which must have been
 * built with PMIX_INFO_CREATE; replaces anything recorded before.
 *
 * This exists because the knowledge and the call live on opposite sides of a
 * boundary that only crosses one way.  The parameters that say where the
 * scheduler is belong to the ras/pmix component, which may be a run-time
 * loadable plugin - so nothing in libprrte may name its symbols - while the
 * attach belongs here, is made once for the whole daemon, and is triggered by
 * whichever of allocation, session control or tool connection needs a
 * scheduler first.  The component pushes what it knows at selection time
 * instead. */
/* answer the queries for the allocation held until the DVM first started */
PRTE_EXPORT void prte_pmix_server_release_early_queries(void);
/* answer them with an error, as the DVM goes without having started */
PRTE_EXPORT void prte_pmix_server_drop_early_queries(void);

PRTE_EXPORT void prte_pmix_set_scheduler_directives(pmix_info_t *directives,
                                                    size_t ndirs);

/* Designate an attached server as the primary one, so that the client-side
 * PMIx calls that follow go to it.  Only one server can be primary at a
 * time, so any operation that uses one of our tool connections must call
 * this first rather than assume the primary is still whatever the last
 * operation left in place.  Cheap when it is: a no-op if the named server
 * is already primary.  Blocks briefly - PMIx_tool_set_server completes on
 * the PMIx progress thread - so it must not be called from that thread. */
PRTE_EXPORT extern pmix_status_t prte_pmix_set_primary_server(const pmix_proc_t *target);

PRTE_EXPORT extern pmix_status_t prte_server_send_request(uint8_t cmd, prte_pmix_server_req_t *req);

PRTE_EXPORT extern void prte_server_lost_connection(size_t evhdlr_registration_id,
                                                    pmix_status_t status,
                                                    const pmix_proc_t *source,
                                                    pmix_info_t info[], size_t ninfo,
                                                    pmix_info_t *results, size_t nresults,
                                                    pmix_event_notification_cbfunc_fn_t cbfunc,
                                                    void *cbdata);


PRTE_EXPORT extern void pmix_server_monitor_request(int status, pmix_proc_t *sender,
                                                    pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                    void *cbdata);

PRTE_EXPORT extern void pmix_server_monitor_check(int status, pmix_proc_t *sender,
                                                  pmix_data_buffer_t *buffer,
                                                  prte_rml_tag_t tg, void *cbdata);

PRTE_EXPORT extern void pmix_server_monitor_check_resp(int status, pmix_proc_t *sender,
                                                       pmix_data_buffer_t *buffer,
                                                       prte_rml_tag_t tg, void *cbdata);

PRTE_EXPORT extern void pmix_server_monitor_resp(int status, pmix_proc_t *sender,
                                                 pmix_data_buffer_t *buffer, prte_rml_tag_t tg,
                                                 void *cbdata);

#define PRTE_PMIX_ALLOC_REQ      0
#define PRTE_PMIX_SESSION_CTRL   1
/* Ask the DVM master for a group context id. Unlike its two siblings this
 * command carries nothing of its own - the id does not depend on anything the
 * requestor knows - so the relay packs only the common header. */
#define PRTE_PMIX_GROUP_CTXID    2
/* Pass a resource-block definition on to the scheduler. Carries the
 * directive, the block's name and its units after the common header. */
#define PRTE_PMIX_RESBLK         3
/* Define or delete a process set. Which one, and its name, are in the
 * directives; the targets of the request follow the common header. */
#define PRTE_PMIX_PSET           4

PRTE_EXPORT extern pmix_status_t
pmix_server_session_ctrl_fn(const pmix_proc_t *requestor,
                            uint32_t sessionID,
                            const pmix_info_t directives[], size_t ndirs,
                            pmix_info_cbfunc_t cbfunc, void *cbdata);

/* Apply a PMIX_GROUP_LEFT notification to this daemon's copy of the group
 * registry, dropping the departing proc from the membership we hold. The
 * info array is the generating client's own and is validated here. Runs on
 * the PRRTE progress thread; exported so the unit test can reach it. */
PRTE_EXPORT extern void prte_pmix_server_group_member_left(pmix_status_t code,
                                                           const pmix_proc_t *source,
                                                           pmix_info_t *info, size_t ninfo);

/* Interpret a PMIX_ALLOC_TIME session time limit -
 * "[[[[months:]days:]hours:]minutes:]seconds", scanned from the right - and
 * return it in seconds, or -1 if the string is not a well-formed time. */
PRTE_EXPORT extern long prte_pmix_server_parse_session_time(const char *str);

/* Set a session's time limit to `seconds` from now - 0 removes it - and
 * record whether whoever set it holds the authority to (`held`): the
 * scheduler, by session control, or a user who may change the DVM. A limit so
 * set may be changed only by them; one a session's owner set on its own
 * allocation request may be changed by the owner too. When the limit expires
 * the session is terminated as PMIX_SESSION_TERMINATE would. MUST be called on
 * the PRRTE progress thread. */
PRTE_EXPORT void prte_pmix_server_session_set_limit(prte_session_t *session, long seconds,
                                                    bool held);

/* Extend a session's time limit by `seconds`: the extension is added to
 * whatever time the limit has left, as an extension of an allocation in
 * time (PMIX_ALLOC_TIME on PMIX_ALLOC_EXTEND or PMIX_SESSION_EXTEND) asks.
 * A session with no limit has nothing to extend, and keeps none. `held` is
 * as for prte_pmix_server_session_set_limit. MUST be called on the PRRTE
 * progress thread. */
PRTE_EXPORT void prte_pmix_server_session_extend_limit(prte_session_t *session, long seconds,
                                                       bool held);

/* How a request or directive changes a session's time limit: add to what it
 * has left, take some off, or set it to a given length from now */
typedef enum {
    PRTE_SESSION_LIMIT_ADD,
    PRTE_SESSION_LIMIT_TAKE,
    PRTE_SESSION_LIMIT_SET
} prte_session_limit_op_t;

/* Change a session's time limit by `seconds`, as `op` says. Adding to or
 * taking from a session with no limit changes nothing; setting gives it one.
 * A limit taken or set to nothing ends the session now - on a fresh event,
 * as its expiry would. `held` is as for prte_pmix_server_session_set_limit.
 * MUST be called on the PRRTE progress thread. */
PRTE_EXPORT void prte_pmix_server_session_change_limit(prte_session_t *session,
                                                       prte_session_limit_op_t op,
                                                       long seconds, bool held);

/* Execute a session control directive against this DVM's own sessions, and
 * answer the request. Used when the directive came from the scheduler (a
 * directive TO us) or when there is no scheduler to defer to, in which case
 * the DVM master is the authority over its own sessions. Takes over the
 * request: the caller must neither answer nor release it afterwards. Must be
 * called on the PRRTE progress thread, on the DVM master. */
PRTE_EXPORT extern void
prte_pmix_server_session_ctrl_local(prte_pmix_server_req_t *req);

/* Pass a session control request on to the scheduler for the process that made
 * it, req->tproc. The request's info is replaced by the copy that is sent
 * (prte_pmix_server_relay_copy), with that process as its PMIX_REQUESTOR. On
 * success cbfunc is called with the request once the scheduler has answered;
 * on an error it is not, and the request is still the caller's to answer. */
PRTE_EXPORT extern pmix_status_t
prte_pmix_server_session_to_scheduler(prte_pmix_server_req_t *req,
                                      pmix_info_cbfunc_t cbfunc);


/* exposed shared variables */
typedef struct {
    pmix_list_item_t super;
    char *name;
    prte_job_t *jdata;
    pmix_proc_t *members;
    size_t num_members;
} prte_pmix_server_pset_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_pmix_server_pset_t);

/* The process sets. One named at launch holds the job it is part of (jdata);
 * one defined while the DVM runs, by a job-control request, has no job of its
 * own, and lasts until it is deleted or the jobs of all its members have ended.
 * The master decides what may be defined and deleted, does it here at once, and
 * then tells the other daemons. */

/* the set of this name, NULL if there is none */
PRTE_EXPORT prte_pmix_server_pset_t *prte_pmix_server_pset_find(const char *name);

/* Is the job of any member of this set still here? */
PRTE_EXPORT bool prte_pmix_server_pset_live(const prte_pmix_server_pset_t *set);

/* Drop our record of the set of this name, and nothing else */
PRTE_EXPORT void prte_pmix_server_pset_forget(const char *name);

/* Record a set defined while the DVM runs, in place of any of the same name,
 * and tell our PMIx server of it. The members are copied. */
PRTE_EXPORT void prte_pmix_server_pset_define(const char *name, const pmix_proc_t *members,
                                              size_t nmembers);

/* Forget the set of this name, however it was defined, and tell our PMIx
 * server that it is gone. A job that named it at launch no longer does. */
PRTE_EXPORT void prte_pmix_server_pset_delete(char *name);

/* A set on the wire: its name, a count, and its members. The caller of unpack
 * frees the name, and the members with PMIx_Proc_free. */
PRTE_EXPORT pmix_status_t prte_pmix_server_pset_pack(pmix_data_buffer_t *buf, const char *name,
                                                     const pmix_proc_t *members, size_t nmembers);
PRTE_EXPORT pmix_status_t prte_pmix_server_pset_unpack(pmix_data_buffer_t *buf, char **name,
                                                       pmix_proc_t **members, int32_t *nmembers);

/* Serve a job-control request to define or delete a process set. Master only.
 * On PMIX_SUCCESS the request is answered, through its infocbfunc, once every
 * daemon has been told; on an error it is still the caller's to answer. */
PRTE_EXPORT pmix_status_t prte_pmix_server_pset_request(prte_pmix_server_req_t *req);

/* A set of processes recorded as "connected" by PMIx_Connect.
 *
 * "Connected" means only that the host is to treat the members as one
 * assemblage for fault and event-notification purposes: any member that
 * terminates without first calling PMIx_Disconnect owes the others a
 * PMIX_ERR_PROC_TERM_WO_SYNC event.  Holding the membership is what makes
 * that promise keepable, and it is held on the DVM master alone, because
 * that is the one process that sees every proc in the DVM terminate -
 * including the procs of a node whose daemon died, which no one else is
 * left to report.
 *
 * The members are the participant array exactly as the connect named it, so
 * an entry may be a wildcard rank standing for a whole namespace.  Matching
 * a connect or a disconnect reads them.  A departure reads collapsed: the
 * same members with every wholly listed job named by its wildcard. */
typedef struct {
    pmix_list_item_t super;
    pmix_proc_t *members;
    size_t nmembers;
    pmix_proc_t *collapsed;
    size_t ncollapsed;
    /* how many connects over exactly this membership are live - each
     * disconnect covering it ends one */
    unsigned refs;
    /* this assemblage is already being torn down after a member's failure,
     * so a second failure inside it must not drive the teardown again */
    bool terminating;
} prte_pmix_server_connection_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_pmix_server_connection_t);

/* Departures from one job, owed to one audience, waiting to be announced as
 * a single event - see prte_pmix_server_connection_terminated(). */
typedef struct {
    pmix_list_item_t super;
    pmix_nspace_t nspace;
    /* the union of the memberships owed the news */
    pmix_proc_t *targets;
    size_t ntargets;
    /* the procs that departed */
    pmix_proc_t *procs;
    size_t nprocs;
    size_t cap;
    /* the exit code they share, if exit_uniform */
    int exit_code;
    bool exit_uniform;
    /* held for the end of a job the master ordered down, rather than sent
     * when the current pass of the event loop is done */
    bool held;
} prte_pmix_server_departure_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_pmix_server_departure_t);

/* Construct and destruct the registry.  Called from the server's own
 * init/finalize, and by the unit test. */
PRTE_EXPORT void prte_pmix_server_connection_init(void);
PRTE_EXPORT void prte_pmix_server_connection_finalize(void);

/* The broadcast every assemblage event goes out on - prte_grpcomm_xcast,
 * exported as a pointer so the unit test can read the events. */
PRTE_EXPORT extern int (*prte_pmix_server_connection_xcast)(prte_rml_tag_t tag,
                                                            pmix_data_buffer_t *msg);

/* Record/forget an assemblage.  Both are driven by the connect and disconnect
 * collectives as they converge on the DVM master - once per operation - and
 * both are no-ops anywhere else.  Recording an assemblage that is already
 * recorded counts a second connection over it, which a disconnect then ends
 * one at a time; dropping one that is not recorded is not an error. */
PRTE_EXPORT void prte_pmix_server_connection_record(const pmix_proc_t *members, size_t nmembers);
PRTE_EXPORT void prte_pmix_server_connection_drop(const pmix_proc_t *members, size_t nmembers);

/* Is this proc a member of any recorded assemblage?  A member entry naming a
 * wildcard rank covers every proc of that namespace, which is how a connect
 * between two jobs is almost always expressed. */
PRTE_EXPORT bool prte_pmix_server_is_connected(const pmix_proc_t *proc);

/* A proc has terminated.  Tell every assemblage it belonged to, since it
 * plainly did not disconnect first.  Called once per proc from the DVM
 * master's proc-termination path.
 *
 * The news is not sent from here.  Departures from one job owed to one
 * audience gather into a set announced as one event: when the current pass of
 * the event loop is done, or - for a job the master has ordered down - when
 * the job has ended. */
PRTE_EXPORT void prte_pmix_server_connection_terminated(prte_proc_t *proc);

/* The master has ordered this whole job down, so the rest of its procs are
 * known to be going: hold their departures for the job's end, when a single
 * event naming <nspace>/WILDCARD tells the assemblage they have all gone. */
PRTE_EXPORT void prte_pmix_server_connection_teardown(const pmix_nspace_t nspace);

/* The last proc of this job has terminated: announce what is held for it. */
PRTE_EXPORT void prte_pmix_server_connection_job_ended(prte_job_t *jdata);

/* A job has launched successfully: connect it to the process that spawned
 * it, if it was spawned by a process at all.  The PMIx definition makes that
 * the default for PMIx_Spawn; PMIX_SPAWN_CHILD_SEP opts out. */
PRTE_EXPORT void prte_pmix_server_connection_spawned(prte_job_t *jdata);

/* The job of the process that spawned this one, or NULL when there is no
 * parent process - a launch by a daemon or a tool, a tool that asked for the
 * job for itself, or a spawn that asked for PMIX_SPAWN_CHILD_SEP.  proxy is
 * the process that asked for the job (PRTE_JOB_LAUNCH_PROXY, or the spawn's
 * originator before that is recorded). */
PRTE_EXPORT prte_job_t *prte_pmix_server_spawn_parent(prte_job_t *jdata, const pmix_proc_t *proxy);

/* A failure has cost this job its life.  The proc that failed is announced
 * at once and the rest of the job is held as for a teardown.  "Connected"
 * means the host treats the assemblage as a single application, so every
 * other job connected to it goes too - each one announced with
 * PMIX_ERR_JOB_TERM_WO_SYNC, and none of their procs announced as they go.
 * Called from the DVM master's error manager as it terminates the job that
 * failed. */
PRTE_EXPORT void prte_pmix_server_connection_job_failed(const pmix_nspace_t nspace);

/* A job's data object is going away: forget any assemblage that has nothing
 * left in it to notify. */
PRTE_EXPORT void prte_pmix_server_connection_purge(const pmix_nspace_t nspace);


typedef struct {
    bool initialized;
    int verbosity;
    int output;
    pmix_pointer_array_t remote_reqs;
    pmix_pointer_array_t local_reqs;
    int timeout;
    bool wait_for_server;
    pmix_proc_t server;
    pmix_list_t notifications;
    bool pubsub_init;
    bool session_server;
    /* the ID naming the DVM's session-level rendezvous file - the
     * controller's computation, handed to each daemon on its command line;
     * UINT_MAX until then. Not the session's ID */
    unsigned int session_rndz_id;
    bool system_server;
    bool no_foreign_tools;
    /* a tool's rank is a subscript into its job's procs array, so a rank
     * of its own choosing must be below this */
    unsigned int tool_rank_limit;
    /* how long, in seconds, a direct-modex request for a namespace this
     * daemon does not know waits for the job to appear; how many may wait
     * at once for any one namespace; how many wait now, by namespace (a
     * count, as the value's pointer, for each namespace with one - so its
     * size is the namespaces waited for, held to PRTE_PMIX_DMDX_MAX_NSPACES);
     * and the requests waiting, apart from local_reqs since nothing will
     * answer them through it */
    unsigned int dmdx_job_wait;
    unsigned int dmdx_wait_max;
    pmix_hash_table_t dmdx_waiting;
    pmix_list_t dmdx_wait_list;
    /* the users, besides root and our own, a tool may run as to be accepted
     * as the scheduler: the MCA list, and what it resolved to */
    char *scheduler_uids;
    uint32_t *sched_uids;
    size_t nsched_uids;
    /* where a batch job's output goes when its request did not say: a file
     * stem, relative to the job's working directory unless absolute. Empty
     * for no default (prte_pmix_batch_output) */
    char *batch_output;
    /* who may act on the DVM itself - a pmix_access_t, made from the
     * --rtos users=/groups= the DVM was started with */
    void *dvm_access;
    bool system_controller;
    bool scheduler_connected;
    /* we have already looked for a scheduler to attach to and found none - do
     * not look again. See prte_pmix_set_scheduler(). */
    bool scheduler_lookup_done;
    /* Where to look for the scheduler, as told to us by whichever component
     * knows - ras/pmix, out of its own MCA parameters.  Empty when nobody has
     * said anything, which is the ordinary case and leaves the attach exactly
     * the bare rendezvous scan it has always been.  See
     * prte_pmix_set_scheduler_directives(). */
    pmix_info_t *scheduler_directives;
    size_t nscheddirs;
    bool tool_support;
    pmix_proc_t scheduler;
    /* PMIx directs a tool's client-side operations at whichever attached
     * server is currently PRIMARY, and only one server may be primary at a
     * time.  A daemon can be attached to more than one - a scheduler and an
     * external data server - so the primary in force is tracked here and
     * every operation that goes out over one of those connections names its
     * own server first.  See prte_pmix_set_primary_server(). */
    pmix_proc_t primary_server;
    bool primary_server_set;
    char *report_uri;
    char *singleton;
    pmix_device_type_t generate_dist;
    /* Publish per-proc data to the local PMIx server only for the procs this
     * daemon actually hosts, and derive the rest on demand when PMIx asks for
     * them through the direct-modex upcall.  Registering every proc in the job
     * on every daemon costs a table that grows with the total process count on
     * a node that will run a fixed slice of it. */
    pmix_list_t psets;
    pmix_list_t groups;
    /* assemblages formed by PMIx_Connect - see prte_pmix_server_connection_t.
     * Populated on the DVM master only. */
    pmix_list_t connections;
    /* repeating monitors running on other daemons for our clients and
     * tools - prte_pmix_server_monitor_t */
    pmix_list_t monitors;
    /* departures waiting to be announced - prte_pmix_server_departure_t */
    pmix_list_t departures;
    /* the jobs the master has ordered down whose departures are held */
    char **teardowns;
    /* whether a failure that terminates one job of an assemblage terminates
     * the rest of it, which is what the PMIx definition of "connected" asks
     * of a host that terminates an application when one of its processes
     * fails.  An MCA parameter because it changes what happens to a job the
     * user did not ask about. */
    bool terminate_connected;
    /* jobs whose local procs have all departed, so that a direct modex for
     * one of them can be told "not found" instead of waiting for a job
     * object that is never coming back - see prte_pmix_server_job_departed() */
    pmix_list_t departed_jobs;
    /* the users we have had to judge - pmix_user_t, see
     * pmix_server_access.c */
    pmix_list_t users;
} prte_pmix_server_globals_t;

PRTE_EXPORT extern prte_pmix_server_globals_t prte_pmix_server_globals;

/* Access to a job, or a session, by user and group - see
 * pmix_server_access.c and PMIx's docs/security-plan.rst. All of these run
 * on the PRRTE progress thread.
 *
 * prte_pmix_server_requester_uid: the uid to attribute an up-call to - the
 * PMIX_USERID PMIx gave us. That is the process connected to us, as its
 * connection established it, or the one a peer running as root or as our
 * own user relays the request for, as the server that process connected
 * to established it. false when the info names no requester at all. */
PRTE_EXPORT bool prte_pmix_server_requester_uid(const pmix_info_t *info, size_t ninfo, uid_t *uid);

/* prte_pmix_server_requester_gid: the group of the process
 * prte_pmix_server_requester_uid attributes the up-call to - PMIX_GRPID.
 * PRTE_INVALID_GID when that process's group is not given. */
PRTE_EXPORT gid_t prte_pmix_server_requester_gid(const pmix_info_t *info, size_t ninfo);

/* May a process running as relay act for one of origin's - name a process
 * of origin's as its requestor? When they are the same user - that claims
 * nothing more than the relay has - and when the relay is root or the user
 * this DVM runs as. */
PRTE_EXPORT bool prte_pmix_server_relay_permitted(uid_t relay, uid_t origin);

/* The session a process belongs to, if it is one of ours other than the
 * general pool - a process of the general pool, or a tool, has none. It is
 * what we tell the scheduler a requester runs in (PMIX_SESSION_ID) */
PRTE_EXPORT prte_session_t *prte_pmix_server_requestor_session(const pmix_proc_t *proc);

/* The most namespaces this daemon has not heard of that direct-modex
 * requests may wait for at once.  A request for one more is answered as not
 * found at once.  Far above the jobs a DVM runs at a time; there to give the
 * waits a bound, not to be reached */
#define PRTE_PMIX_DMDX_MAX_NSPACES 10000

/* True for the keys that say who made a request - the ones PMIx stamps on
 * an up-call */
PRTE_EXPORT bool prte_pmix_server_is_identity_key(const char *key);

/* True for PMIX_REQUESTOR_IS_TOOL and PMIX_REQUESTOR_IS_CLIENT. PMIx stamps
 * them on a spawn only; on any other request they are what the sender
 * put there */
PRTE_EXPORT bool prte_pmix_server_is_requester_type_key(const char *key);

/* root, or the user this DVM runs as */
PRTE_EXPORT bool prte_pmix_server_privileged(uid_t uid);

/* Does uid belong to group gid - its primary group or one the system lists
 * it in, looked up afresh? Always true for root, which may act as any
 * group. */
PRTE_EXPORT bool prte_pmix_server_in_group(uid_t uid, gid_t gid);

/* the user jdata belongs to - our own user when none is known */
PRTE_EXPORT uid_t prte_pmix_server_job_owner(prte_job_t *jdata);

/* that user's group: the one recorded with it, else its primary group -
 * PRTE_INVALID_GID when neither can be found */
PRTE_EXPORT gid_t prte_pmix_server_job_owner_gid(prte_job_t *jdata);

/* May uid change what the DVM consists of: root, our own user, or the users
 * and groups the DVM was started with (--rtos users=/groups=). The rule
 * prte_pmix_server_dvm_permitted applies once it knows who is asking. */
PRTE_EXPORT bool prte_pmix_server_dvm_permitted_uid(uid_t uid);

/* May a requester have the DVM bring hosts in, or start daemons on hosts
 * it holds, naming them itself? Naming hosts - directly, or in a file of
 * them, which is read as the requester (prte_pmix_server_open_as) - is for
 * whoever may change the DVM (prte_pmix_server_dvm_permitted_uid), the
 * scheduler, and a request we made of ourselves. A host may not name an
 * account to reach it as ("user@host"): every parser refuses that, from
 * anyone, since the DVM runs no daemon as another user. */
PRTE_EXPORT bool prte_pmix_server_grow_permitted(const pmix_proc_t *requestor,
                                                 const pmix_info_t *info, size_t ninfo);
PRTE_EXPORT bool prte_pmix_server_grow_permitted_uid(uid_t uid);

/* Who a job owned by `owner` may be started as by a process running as
 * `me`. PRTE_SUCCESS with *change false: as `me`, because it is ours or
 * root's. PRTE_SUCCESS with *change true: as the owner, because `me` is
 * root and must not lend it root's privileges. PRTE_ERR_PERM: not at all -
 * we cannot become the owner, and must not run the job as ourselves. */
PRTE_EXPORT int prte_pmix_server_run_as(uid_t me, uid_t owner, bool *change);

/* The user and group jdata's processes run as on this daemon, and whether
 * that means becoming another user when they are started. Our own user
 * when it does not - and then the group may still be another than ours, the
 * one our user's job is to run under. PRTE_ERR_PERM when the job may not be
 * started here at all, PRTE_ERR_NOT_FOUND when its owner's group is not
 * known. Every PMIx registration of the job's clients names the same user,
 * since PMIx refuses a client that connects as anyone else. */
PRTE_EXPORT int prte_pmix_server_job_run_as(prte_job_t *jdata, uid_t *uid, gid_t *gid,
                                            bool *change);

/* Make the group jdata's requester asked for (PRTE_JOB_REQUESTED_GID) the
 * job's, once the job's owner is recorded (prte_plm_base_job_owner).
 * PRTE_ERR_PERM when the user it will run as does not belong to it. Nothing
 * to do when none was asked for. On the master. */
PRTE_EXPORT int prte_pmix_server_job_take_group(prte_job_t *jdata);

/* Open whatever fn(arg) opens as uid and group gid, so that the kernel -
 * not a check of ours racing the filesystem - decides what that user may
 * reach. For the files a job or a request names that the master reads or
 * writes on its behalf: a hostfile, a rankfile, the proctable.
 *
 * Who may be acted as is prte_pmix_server_run_as's rule. fn always runs
 * in a child (pmix_util_run_as_child): one that has become that user, with
 * its groups, when we are root acting for another, and one that is simply
 * us when that rule comes out as ourselves. Either way the master waits
 * for it no longer than pmix_util_runas_timeout (PMIx's pmix_runas_timeout),
 * since a path someone named may be on a filesystem that does not answer -
 * and that is as true of a file opened as ourselves as of one opened as
 * the user. The child passes back the descriptor fn opened.
 *
 * Returns that descriptor, or -1 with errno set: EPERM when we may not act
 * as uid at all, or do not know its group, and ETIMEDOUT when the child did
 * not answer in time. fn is held to pmix_util_run_as's rules - no lock, no
 * stdio, no output. Progress thread only: the groups come from our records
 * of each user. */
PRTE_EXPORT int prte_pmix_server_open_as(uid_t uid, gid_t gid, int (*fn)(void *arg), void *arg);

/* The same, for work that is not an open: fn(arg) returns 0 if it
 * succeeded, -1 if not, and so does this. What the work produces has to
 * reach us through something the child inherited - a descriptor it writes
 * to, as prte_textfile_open() does - since the child's memory is its own.
 * Nothing it does after the open is then left for the master to wait on:
 * a descriptor handed back is read here, with no bound. */
PRTE_EXPORT int prte_pmix_server_work_as(uid_t uid, gid_t gid, int (*fn)(void *arg), void *arg);

/* Who a file jdata names is opened as: its owner and the owner's group
 * (PRTE_INVALID_GID when that is not known). Ourselves for a NULL jdata. */
PRTE_EXPORT void prte_pmix_server_job_user(prte_job_t *jdata, uid_t *uid, gid_t *gid);

/* Who a file an up-call's info names is opened as: the requester it names
 * (prte_pmix_server_requester_uid), or ourselves for a request we made. */
PRTE_EXPORT void prte_pmix_server_request_user(const pmix_info_t *info, size_t ninfo, uid_t *uid,
                                               gid_t *gid);

/* May uid act on jdata? PMIx's rule (pmix_server_access_check) over our
 * copy of the job's owner and access list and our record of the user. A
 * NULL jdata admits only root and our own user. */
PRTE_EXPORT bool prte_pmix_server_job_permitted(uid_t uid, prte_job_t *jdata);

/* The same for the requester an up-call's info names. PMIx names the
 * requester of every client and tool request, so a request naming none is
 * one we made of it ourselves: that is allowed when requestor - the
 * up-call's requesting process, NULL where it has none - is our own name,
 * and anything else naming none is refused. */
PRTE_EXPORT bool prte_pmix_server_request_permitted(const pmix_proc_t *requestor,
                                                    const pmix_info_t *info, size_t ninfo,
                                                    prte_job_t *jdata);

/* May the requester a direct modex's info names have the data of jdata's
 * processes from us? PMIX_SUCCESS or PMIX_ERR_NO_PERMISSIONS - or
 * PMIX_ERR_NOT_AVAILABLE when all we know of the job yet is its owner,
 * who is not the one asking: its access list comes with its registration,
 * and the daemon hosting the process has it. A NULL jdata is a job we know
 * nothing of, so that too is PMIX_ERR_NOT_AVAILABLE. These are PMIx's rules
 * for the same request (pmix_server_access_check_remote): one naming no
 * requester is the host's own, and a job's processes may read their job. */
PRTE_EXPORT pmix_status_t prte_pmix_server_data_permitted(const pmix_info_t *info, size_t ninfo,
                                                          prte_job_t *jdata);

/* Do two direct modex requests come from the same requester - the same
 * user, group and namespace? Only then does one answer serve both. */
PRTE_EXPORT bool prte_pmix_server_same_requester(const pmix_info_t *a, size_t na,
                                                 const pmix_info_t *b, size_t nb);

/* Is this the very same target? A wildcard rank is a target of its own - the
 * job's data - and matches no other rank */
PRTE_EXPORT bool prte_pmix_server_same_target(const pmix_proc_t *a, const pmix_proc_t *b);

/* Can this be read as a time - "[[[days:]hours:]minutes:]seconds"? What cannot
 * be converts to zero, which is no limit at all */
PRTE_EXPORT bool prte_pmix_server_time_readable(const char *str);

/* May the requester an up-call's info names declare parent as the parent
 * of the job it asks to start? A job's parent decides the session it runs
 * in, whose allocation it may draw on, and whose job it is connected to,
 * so naming one is acting for the parent's job: a process of the
 * requester's own job may always be named, and any other only by ourselves
 * or by a user that may act as the parent job's owner
 * (prte_pmix_server_job_owner_permitted). A parent whose job is not known
 * here admits only root, our own user and ourselves. */
PRTE_EXPORT bool prte_pmix_server_parent_permitted(const pmix_proc_t *requestor,
                                                   const pmix_info_t *info, size_t ninfo,
                                                   const pmix_proc_t *parent);

/* May uid act as the job's owner: the owner, root or our own user - not a
 * user the job's access list admits */
PRTE_EXPORT bool prte_pmix_server_job_owner_permitted(uid_t uid, prte_job_t *jdata);

/* Whether a name is the DVM's scheduler's (strictly), and whether a
 * namespace is its. Nothing else may hold that namespace - see
 * pmix_server_access.c */
PRTE_EXPORT bool prte_pmix_server_is_scheduler(const pmix_proc_t *proc);
PRTE_EXPORT bool prte_pmix_server_scheduler_nspace(const char *nspace);

/* May the requester an up-call's info names change what the DVM consists
 * of - create a session, say? The scheduler, ourselves, root, our own user,
 * and the users and groups the DVM was started with (--rtos users=,
 * groups=). */
PRTE_EXPORT bool prte_pmix_server_dvm_permitted(const pmix_proc_t *requestor,
                                                const pmix_info_t *info, size_t ninfo);

/* Make the rule prte_pmix_server_dvm_permitted applies - our own user as
 * the owner, plus the access list --rtos users=/groups= cached on the DVM's
 * job - and release it. The master calls this once the DVM's runtime
 * options are applied. It is kept apart from the DVM job's own rule: it
 * says who may change the DVM, not who may act on its daemons. */
PRTE_EXPORT int prte_pmix_server_access_record_dvm(prte_job_t *daemons);
PRTE_EXPORT void prte_pmix_server_access_release_dvm(void);

/* Look up the users prte_pmix_scheduler_uids names, once; a name nobody
 * has is reported and refused. */
PRTE_EXPORT int prte_pmix_server_scheduler_uids_resolve(void);

/* May a tool running as uid be the scheduler? Root, our own user, and the
 * users prte_pmix_scheduler_uids names. */
PRTE_EXPORT bool prte_pmix_server_scheduler_permitted(uid_t uid);

/* The same users, as the comma-separated uids PMIX_SERVER_UID takes - so a
 * scheduler the DVM connects to is held to the rule one attaching to it is.
 * NULL if it cannot be made; the caller frees it. */
PRTE_EXPORT char *prte_pmix_server_scheduler_uid_list(void);

/* May the requester an up-call's info names manage session - grow, shrink,
 * release, cancel, terminate, pause or signal it? The scheduler, root, our
 * own user, or the session's owner. The owner's group does not: it may use
 * the session (prte_pmix_server_session_usable), but what the session holds
 * is the owner's to give back or change. Who is asking is all that
 * matters: which jobs use the session's resources does not. */
PRTE_EXPORT bool prte_pmix_server_session_permitted(prte_session_t *session,
                                                    const pmix_proc_t *requestor,
                                                    const pmix_info_t *info, size_t ninfo);
/* The same once the requester's uid is known: root, our own user, or the
 * session's owner */
PRTE_EXPORT bool prte_pmix_server_session_permitted_uid(prte_session_t *session, uid_t uid);
/* May the requester use session - run jobs on it, see it and its nodes in a
 * query? Everyone who may manage it, and the members of the owner's group
 * when the group was named for it (PRTE_SESSION_FLAG_GROUP_ACCESS) */
PRTE_EXPORT bool prte_pmix_server_session_usable(prte_session_t *session,
                                                 const pmix_proc_t *requestor,
                                                 const pmix_info_t *info, size_t ninfo);
/* The same once the requester's uid is known */
PRTE_EXPORT bool prte_pmix_server_session_usable_uid(prte_session_t *session, uid_t uid);

/* May uid act on something owned by owner (and, where one is known, owned
 * by the group group)? Root, our own user, the owner, or a member of the
 * owner's group - pmix_server_access_check's rule. An unknown uid may
 * not. */
PRTE_EXPORT bool prte_pmix_server_user_permitted(uid_t uid, uid_t owner, gid_t group);

/* Add to a job's info the further users (or, with group, groups) the
 * --rtos users= / groups= directives name - a ':'-separated list of names
 * and numbers, resolved here - as a PMIX_ACCESS_PERMISSIONS, which travels
 * with the job to every daemon. PRTE_ERR_NOT_FOUND for a name nobody
 * has. */
PRTE_EXPORT int prte_pmix_server_access_parse(prte_job_t *jdata, bool group, const char *list);

/* Keep our copy of a job's owner and access list, from the info we
 * register it with, and release it */
PRTE_EXPORT pmix_status_t prte_pmix_server_access_record(prte_job_t *jdata,
                                                         const pmix_info_t *info, size_t ninfo);
PRTE_EXPORT void prte_pmix_server_access_release_job(prte_job_t *jdata);

/* Copy an up-call's info into dst, to pass the request on through a PMIx
 * API (to the scheduler, to another DVM), saying whom we pass it on for.
 * The identity PMIx gave us for the up-call - PMIX_USERID, PMIX_GRPID,
 * PMIX_REQUESTOR_PID - is copied as it is: it is the requesting process's,
 * and no server along the way changes it. The server it goes to keeps it
 * if we run as root or as its own user, and stamps ours otherwise. A
 * PMIX_REQUESTOR is not copied: the caller adds the requestor it acts for
 * after the copy, and the up-call's own is only its sender's claim. Nor
 * are PMIX_REQUESTOR_IS_TOOL/_IS_CLIENT: every request passed on here is
 * one PMIx stamps no type on (only a spawn gets one), so they would be the
 * sender's own words. Everything else, a PMIX_REQUESTED_GRPID among it, is
 * copied as is. dst must have room for nsrc entries; returns how many were
 * written. */
PRTE_EXPORT size_t prte_pmix_server_relay_copy(pmix_info_t *dst, const pmix_info_t *src,
                                               size_t nsrc);

/* A user we now know - a job's owner, a tool's user: make our record of it,
 * its groups looked up, and register it with PMIx. Root and our own user
 * are skipped */
PRTE_EXPORT void prte_pmix_server_access_user(uid_t uid);

/* The groups uid belongs to, looked up afresh into our record of it, as a
 * PMIX_UINT32 data array for PMIX_USER_GRPIDS - *out is NULL for root, our
 * own user, or a user found in none. The caller frees it */
PRTE_EXPORT pmix_status_t prte_pmix_server_owner_groups(uid_t uid, pmix_data_array_t **out);

/* The job named nspace is ending here. If nothing else of its owner's is
 * left, drop our record of the user and deregister it from PMIx */
PRTE_EXPORT void prte_pmix_server_access_job_done(const pmix_nspace_t nspace);

END_C_DECLS

#endif /* PMIX_SERVER_INTERNAL_H_ */
