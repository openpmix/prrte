/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2017 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#include "prte_config.h"
#include "types.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#include <fcntl.h>
#include <limits.h>
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#    include <arpa/inet.h>
#endif
#ifdef HAVE_NETDB_H
#    include <netdb.h>
#endif
#include <ctype.h>

#include "prte_stdint.h"
#include "src/class/pmix_hotel.h"
#include "src/class/pmix_list.h"
#include "src/mca/base/pmix_mca_base_var.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/util/error.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/odls/base/base.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/ras/base/base.h"
#include "src/mca/state/state.h"
#include "src/rml/rml_contact.h"
#include "src/rml/rml.h"
#include "src/rml/oob/oob.h"
#include "src/runtime/data_server/prte_data_server.h"
#include "src/runtime/prte_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"
#include "src/util/session_dir.h"
#include "src/util/pmix_show_help.h"
#include "src/util/dash_host/dash_host.h"

#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"

/*
 * Local utility functions
 */
static void pmix_server_dmdx_recv(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                                  prte_rml_tag_t tg, void *cbdata);
static void pmix_server_log(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                            prte_rml_tag_t tg, void *cbdata);

#define PRTE_PMIX_SERVER_MIN_ROOMS 4096

prte_pmix_server_globals_t prte_pmix_server_globals = {0};
static pmix_topology_t mytopology = {0};

static pmix_server_module_t pmix_server = {
    .client_finalized = pmix_server_client_finalized_fn,
    .abort = pmix_server_abort_fn,
    .fence_nb = pmix_server_fencenb_fn,
    .direct_modex = pmix_server_dmodex_req_fn,
    .publish = pmix_server_publish_fn,
    .lookup = pmix_server_lookup_fn,
    .unpublish = pmix_server_unpublish_fn,
    .spawn = pmix_server_spawn_fn,
    .connect = pmix_server_connect_fn,
    .disconnect = pmix_server_disconnect_fn,
    .register_events = pmix_server_register_events_fn,
    .deregister_events = pmix_server_deregister_events_fn,
    .notify_event = pmix_server_notify_event,
    .query = pmix_server_query_fn,
    .tool_connected = pmix_tool_connected_fn,
#if PRTE_PMIX_SERVER2_UPCALLS
    .tool_connected2 = pmix_tool_connected2_fn,
#endif
    .log = pmix_server_log_fn,
#if PRTE_PMIX_SERVER2_UPCALLS
    .log2 = pmix_server_log2_fn,
#endif
    .job_control = pmix_server_job_ctrl_fn,
    .monitor = pmix_server_monitor_fn,
    .iof_pull = pmix_server_iof_pull_fn,
    .push_stdin = pmix_server_stdin_fn,
    .group = pmix_server_group_fn,
    .allocate = pmix_server_alloc_fn,
    .client_connected2 = pmix_server_client_connected2_fn,
    .session_control = pmix_server_session_ctrl_fn,
    .resource_block = pmix_server_resource_block_fn
};

typedef struct {
    char *function;
    char **attrs;
} prte_regattr_input_t;

/* The attributes PRRTE - acting as the PMIx *host* environment - genuinely
 * reads.  PMIx keeps them on its "host" level, so a caller asking
 * PMIX_QUERY_ATTRIBUTE_SUPPORT about the runtime gets this table back.
 *
 * Three rules keep it truthful:
 *
 * - list an attribute only where this code base actually acts on it.  What
 *   the PMIx client or server library consumes on our behalf - the fence's
 *   PMIX_COLLECT_DATA, PMIX_EMBED_BARRIER, the PMIx_Process_monitor
 *   directives - is registered by PMIx at its own levels, and echoing it
 *   here would claim it twice;
 * - where PRRTE accepts a deprecated spelling alongside the current one
 *   (PMIX_TAG_OUTPUT for PMIX_IOF_TAG_OUTPUT, and its siblings), advertise
 *   only the current one.  The old spelling still works; it is simply not
 *   something to recommend.  A deprecated attribute with no successor -
 *   PMIX_HWLOC_XML_V1, PMIX_PROC_URI, PMIX_IOF_STOP - is listed, because it
 *   is the only spelling that works;
 * - "NONE" means the API is supported but takes no host attribute; "N/A"
 *   that it takes no attributes at all.
 *
 * A blocking API and its non-blocking twin reach the same code, so they name
 * the same array.  Spelling each pair out separately is what let the Spawn
 * and Query lists drift apart from one another.
 *
 * Nothing checks this table against the code.  When you teach a server
 * upcall to honor a new directive - or stop honoring one - update it in the
 * same commit: a stale entry is worse than a missing one, since it promises
 * behavior that is not there.
 */

static char *prte_attrs_none[] = {"NONE", NULL};
static char *prte_attrs_na[] = {"N/A", NULL};

/* PMIx_Get: the direct-modex upcall.  PMIx arms no timer of its own on a
 * host request - deliberately, so as not to race the host that may also
 * honor one - but it does hand the caller's directives up, and the daemon
 * that services the request arms the caller's PMIX_TIMEOUT itself
 * (pmix_server_dmdx_recv). */
static char *prte_attrs_get[] = {"PMIX_GET_REFRESH_CACHE",
                                 "PMIX_REQUIRED_KEY",
                                 "PMIX_TIMEOUT",
                                 NULL};

/* PMIx_Fence, and the connect/disconnect operations built on it */
static char *prte_attrs_fence[] = {"PMIX_TIMEOUT",
                                   "PMIX_LOCAL_COLLECTIVE_STATUS",
                                   NULL};

static char *prte_attrs_connect[] = {"PMIX_TIMEOUT",
                                     "PMIX_LOCAL_COLLECTIVE_STATUS",
                                     "PMIX_PROC_INFO_ARRAY",
                                     "PMIX_JOB_INFO_ARRAY",
                                     NULL};

/* the publish/lookup family - served by the DVM's data server */
static char *prte_attrs_publish[] = {"PMIX_RANGE",
                                     "PMIX_PERSISTENCE",
                                     "PMIX_ACCESS_PERMISSIONS",
                                     "PMIX_ACCESS_USERIDS",
                                     "PMIX_ACCESS_GRPIDS",
                                     /* PRRTE's own - the Standard has no
                                      * attribute for republishing a key */
                                     PRTE_PUBLISH_REPLACE,
                                     NULL};

static char *prte_attrs_lookup[] = {"PMIX_RANGE",
                                    "PMIX_WAIT",
                                    "PMIX_TIMEOUT",
                                    NULL};

static char *prte_attrs_unpublish[] = {"PMIX_RANGE", NULL};

static char *prte_attrs_spawn[] = {"PMIX_PERSONALITY",
                                   /* where it runs */
                                   "PMIX_HOST",
                                   "PMIX_HOSTFILE",
                                   "PMIX_ADD_HOST",
                                   "PMIX_ADD_HOSTFILE",
                                   "PMIX_PREFIX",
                                   "PMIX_WDIR",
                                   "PMIX_WDIR_USER_SPECIFIED",
                                   "PMIX_SET_SESSION_CWD",
                                   "PMIX_PRELOAD_BIN",
                                   "PMIX_PRELOAD_FILES",
                                   "PMIX_EXEC_AGENT",
                                   /* environment */
                                   "PMIX_SET_ENVAR",
                                   "PMIX_ADD_ENVAR",
                                   "PMIX_UNSET_ENVAR",
                                   "PMIX_PREPEND_ENVAR",
                                   "PMIX_APPEND_ENVAR",
                                   "PMIX_ENVARS_HARVESTED",
                                   "PMIX_FWD_ENVIRONMENT",
                                   /* mapping, ranking, binding */
                                   "PMIX_PPR",
                                   "PMIX_MAPBY",
                                   "PMIX_RANKBY",
                                   "PMIX_BINDTO",
                                   "PMIX_MEMBIND",
                                   "PMIX_CPUS_PER_PROC",
                                   "PMIX_CPU_LIST",
                                   "PMIX_NO_PROCS_ON_HEAD",
                                   "PMIX_NO_OVERSUBSCRIBE",
                                   "PMIX_COLOCATE_PROCS",
                                   "PMIX_COLOCATE_NPERPROC",
                                   "PMIX_COLOCATE_NPERNODE",
                                   "PMIX_PSET_NAME",
                                   /* what to display about the placement */
                                   "PMIX_DISPLAY_MAP",
                                   "PMIX_DISPLAY_MAP_DETAILED",
                                   "PMIX_DISPLAY_ALLOCATION",
                                   "PMIX_DISPLAY_TOPOLOGY",
                                   "PMIX_DISPLAY_PROCESSORS",
                                   "PMIX_DISPLAY_PARSEABLE_OUTPUT",
                                   "PMIX_REPORT_BINDINGS",
                                   "PMIX_REPORT_PHYSICAL_CPUS",
                                   /* how the job behaves */
                                   "PMIX_RUNTIME_OPTIONS",
                                   "PMIX_ABORT_NON_ZERO_TERM",
                                   "PMIX_DO_NOT_LAUNCH",
                                   "PMIX_SHOW_LAUNCH_PROGRESS",
                                   "PMIX_SPAWN_CHILD_SEP",
                                   "PMIX_INDEX_ARGV",
                                   "PMIX_NON_PMI",
                                   "PMIX_GPU_SUPPORT",
                                   "PMIX_JOB_RECOVERABLE",
                                   "PMIX_MAX_RESTARTS",
                                   "PMIX_JOB_CONTINUOUS",
                                   "PMIX_NOTIFY_COMPLETION",
                                   /* who asked, and against what allocation */
                                   "PMIX_REQUESTOR_IS_TOOL",
                                   "PMIX_SPAWN_TOOL",
                                   "PMIX_SPAWN_RLIMITS",
                                   "PMIX_REQUESTED_GRPID",
                                   "PMIX_SESSION_ID",
                                   "PMIX_ALLOC_ID",
                                   "PMIX_ALLOC_REQ_ID",
                                   "PMIX_SPAWN_TARGET",
                                   "PMIX_SPAWN_ALLOC",
                                   /* debugger support */
                                   "PMIX_DEBUG_STOP_ON_EXEC",
                                   "PMIX_DEBUG_STOP_IN_INIT",
                                   "PMIX_DEBUG_STOP_IN_APP",
                                   "PMIX_DEBUGGER_DAEMONS",
                                   "PMIX_DEBUG_TARGET",
                                   "PMIX_DEBUG_DAEMONS_PER_NODE",
                                   "PMIX_DEBUG_DAEMONS_PER_PROC",
                                   /* output handling */
                                   "PMIX_IOF_TAG_OUTPUT",
                                   "PMIX_IOF_TAG_DETAILED_OUTPUT",
                                   "PMIX_IOF_TAG_FULLNAME_OUTPUT",
                                   "PMIX_IOF_RANK_OUTPUT",
                                   "PMIX_IOF_TIMESTAMP_OUTPUT",
                                   "PMIX_IOF_XML_OUTPUT",
                                   "PMIX_IOF_OUTPUT_RAW",
                                   "PMIX_IOF_OUTPUT_TO_FILE",
                                   "PMIX_IOF_OUTPUT_TO_DIRECTORY",
                                   "PMIX_IOF_FILE_PATTERN",
                                   "PMIX_IOF_FILE_ONLY",
                                   "PMIX_IOF_MERGE_STDERR_STDOUT",
                                   "PMIX_STDIN_TGT",
                                   "PMIX_LOG_AGG",
                                   "PMIX_AGGREGATE_HELP",
                                   /* timeouts */
                                   "PMIX_TIMEOUT",
                                   "PMIX_SPAWN_TIMEOUT",
                                   "PMIX_JOB_TIMEOUT",
                                   "PMIX_TIMEOUT_STACKTRACES",
                                   "PMIX_TIMEOUT_REPORT_STATE",
                                   NULL};

/* PMIx_Query_info: the keys we answer, followed by the qualifiers that
 * scope an answer */
static char *prte_attrs_query[] = {"PMIX_QUERY_NAMESPACES",
                                   "PMIX_QUERY_NAMESPACE_INFO",
                                   "PMIX_QUERY_SPAWN_SUPPORT",
                                   "PMIX_QUERY_DEBUG_SUPPORT",
                                   "PMIX_QUERY_PROC_TABLE",
                                   "PMIX_QUERY_LOCAL_PROC_TABLE",
                                   "PMIX_QUERY_NUM_PSETS",
                                   "PMIX_QUERY_PSET_NAMES",
                                   "PMIX_QUERY_PSET_MEMBERSHIP",
                                   "PMIX_QUERY_NUM_GROUPS",
                                   "PMIX_QUERY_GROUP_NAMES",
                                   "PMIX_QUERY_GROUP_MEMBERSHIP",
                                   "PMIX_QUERY_RESOLVE_PEERS",
                                   "PMIX_QUERY_RESOLVE_NODE",
                                   "PMIX_QUERY_ALLOCATION",
#ifdef PMIX_QUERY_ALLOC_IDS
                                   "PMIX_QUERY_ALLOC_IDS",
#endif
#ifdef PMIX_QUERY_ALLOC_PROPERTIES
                                   "PMIX_QUERY_ALLOC_PROPERTIES",
#endif
                                   "PMIX_QUERY_AVAILABLE_SLOTS",
                                   "PMIX_NUM_SLOTS",
                                   "PMIX_JOB_SIZE",
                                   "PMIX_HWLOC_XML_V1",
                                   "PMIX_HWLOC_XML_V2",
                                   "PMIX_PROC_URI",
                                   "PMIX_SERVER_URI",
                                   "PMIX_QUERY_PROC_RESOURCE_USAGE",
                                   "PMIX_QUERY_NODE_RESOURCE_USAGE",
                                   /* qualifiers */
                                   "PMIX_PROCID",
                                   "PMIX_RANK",
                                   "PMIX_NSPACE",
                                   "PMIX_GROUP_ID",
                                   "PMIX_HOSTNAME",
                                   "PMIX_NODEID",
                                   "PMIX_PSET_NAME",
                                   "PMIX_SESSION_ID",
                                   "PMIX_ALLOC_ID",
#ifdef PMIX_ALLOC_PROPERTY
                                   "PMIX_ALLOC_PROPERTY",
#endif
                                   NULL};

static char *prte_attrs_jobctrl[] = {"PMIX_JOB_CTRL_KILL",
                                     "PMIX_JOB_CTRL_TERMINATE",
                                     "PMIX_JOB_CTRL_SIGNAL",
                                     "PMIX_JOB_CTRL_DEFINE_PSET",
                                     "PMIX_JOB_CTRL_DELETE_PSET",
                                     "PMIX_GROUP_ASSIGN_CONTEXT_ID",
                                     NULL};

/* every group operation is parsed by one routine in grpcomm, so construct
 * and destruct take the same directives */
static char *prte_attrs_group[] = {"PMIX_GROUP_ASSIGN_CONTEXT_ID",
                                   "PMIX_GROUP_BOOTSTRAP",
                                   "PMIX_GROUP_ADD_MEMBERS",
                                   "PMIX_GROUP_INFO",
#if PRTE_PMIX_HAVE_GROUP_FT
                                   "PMIX_GROUP_FT_COLLECTIVE",
#endif
                                   "PMIX_PROC_INFO_ARRAY",
                                   "PMIX_LOCAL_COLLECTIVE_STATUS",
                                   "PMIX_TIMEOUT",
                                   NULL};

/* An allocation request is passed to whichever ras component owns the
 * allocation; only these reach a module that can act on them.  PMIX_HOST and
 * PMIX_HOSTFILE name the nodes of a PMIX_ALLOC_ACTIVATE request, which the
 * ras base serves itself. */
static char *prte_attrs_alloc[] = {"PMIX_ALLOC_ID",
                                   "PMIX_ALLOC_REQ_ID",
                                   "PMIX_ALLOC_NUM_NODES",
                                   "PMIX_ALLOC_NODE_LIST",
#if defined(PMIX_ALLOC_ACTIVATE)
                                   "PMIX_HOST",
                                   "PMIX_HOSTFILE",
#endif
                                   NULL};

static char *prte_attrs_session[] = {"PMIX_SESSION_CTRL_ID",
                                     "PMIX_REQUESTOR",
                                     "PMIX_SESSION_INSTANTIATE",
                                     "PMIX_SESSION_RESOURCES",
                                     "PMIX_SESSION_JOB",
                                     "PMIX_SESSION_APP",
                                     "PMIX_SESSION_PAUSE",
                                     "PMIX_SESSION_RESUME",
                                     "PMIX_SESSION_TERMINATE",
                                     "PMIX_SESSION_COMPLETE",
                                     "PMIX_SESSION_PREEMPT",
                                     "PMIX_SESSION_RESTORE",
                                     "PMIX_SESSION_SIGNAL",
                                     "PMIX_SESSION_EXTEND",
                                     "PMIX_SESSION_SEP",
                                     "PMIX_ALLOC_ID",
                                     "PMIX_ALLOC_REQ_ID",
                                     "PMIX_ALLOC_NODE_LIST",
                                     "PMIX_ALLOC_TIME",
#if defined(PMIX_ALLOC_INHERITANCE)
                                     "PMIX_ALLOC_INHERITANCE",
#endif
                                     "PMIX_PERSONALITY",
                                     "PMIX_USERID",
                                     "PMIX_GRPID",
                                     "PMIX_NSPACE",
                                     "PMIX_TIMEOUT",
                                     NULL};

/* the one directive our IOF pull upcall reads; the channels themselves are
 * a parameter of the call, not an attribute */
static char *prte_attrs_iofpull[] = {"PMIX_IOF_STOP", NULL};

static prte_regattr_input_t prte_attributes[] = {
    {.function = "PMIx_Init", .attrs = prte_attrs_none},
    {.function = "PMIx_Finalize", .attrs = prte_attrs_none},
    {.function = "PMIx_Abort", .attrs = prte_attrs_na},
    {.function = "PMIx_Fence", .attrs = prte_attrs_fence},
    {.function = "PMIx_Fence_nb", .attrs = prte_attrs_fence},
    {.function = "PMIx_Get", .attrs = prte_attrs_get},
    {.function = "PMIx_Get_nb", .attrs = prte_attrs_get},
    {.function = "PMIx_Publish", .attrs = prte_attrs_publish},
    {.function = "PMIx_Publish_nb", .attrs = prte_attrs_publish},
    {.function = "PMIx_Lookup", .attrs = prte_attrs_lookup},
    {.function = "PMIx_Lookup_nb", .attrs = prte_attrs_lookup},
    {.function = "PMIx_Unpublish", .attrs = prte_attrs_unpublish},
    {.function = "PMIx_Unpublish_nb", .attrs = prte_attrs_unpublish},
    {.function = "PMIx_Spawn", .attrs = prte_attrs_spawn},
    {.function = "PMIx_Spawn_nb", .attrs = prte_attrs_spawn},
    {.function = "PMIx_Connect", .attrs = prte_attrs_connect},
    {.function = "PMIx_Connect_nb", .attrs = prte_attrs_connect},
    {.function = "PMIx_Disconnect", .attrs = prte_attrs_fence},
    {.function = "PMIx_Disconnect_nb", .attrs = prte_attrs_fence},
    {.function = "PMIx_Query_info", .attrs = prte_attrs_query},
    {.function = "PMIx_Query_info_nb", .attrs = prte_attrs_query},
    {.function = "PMIx_Log", .attrs = prte_attrs_none},
    {.function = "PMIx_Log_nb", .attrs = prte_attrs_none},
    {.function = "PMIx_Job_control", .attrs = prte_attrs_jobctrl},
    {.function = "PMIx_Job_control_nb", .attrs = prte_attrs_jobctrl},
    {.function = "PMIx_Process_monitor", .attrs = prte_attrs_none},
    {.function = "PMIx_Process_monitor_nb", .attrs = prte_attrs_none},
    {.function = "PMIx_Group_construct", .attrs = prte_attrs_group},
    {.function = "PMIx_Group_construct_nb", .attrs = prte_attrs_group},
    {.function = "PMIx_Group_invite", .attrs = prte_attrs_none},
    {.function = "PMIx_Group_invite_nb", .attrs = prte_attrs_none},
    {.function = "PMIx_Group_join", .attrs = prte_attrs_none},
    {.function = "PMIx_Group_join_nb", .attrs = prte_attrs_none},
    {.function = "PMIx_Group_leave", .attrs = prte_attrs_none},
    {.function = "PMIx_Group_leave_nb", .attrs = prte_attrs_none},
    {.function = "PMIx_Group_destruct", .attrs = prte_attrs_group},
    {.function = "PMIx_Group_destruct_nb", .attrs = prte_attrs_group},
    {.function = "PMIx_Register_event_handler", .attrs = prte_attrs_none},
    {.function = "PMIx_Deregister_event_handler", .attrs = prte_attrs_na},
    {.function = "PMIx_Notify_event", .attrs = prte_attrs_none},
    {.function = "PMIx_IOF_pull", .attrs = prte_attrs_iofpull},
    {.function = "PMIx_IOF_deregister", .attrs = prte_attrs_none},
    {.function = "PMIx_IOF_push", .attrs = prte_attrs_none},
    {.function = "PMIx_Allocation_request", .attrs = prte_attrs_alloc},
    {.function = "PMIx_Allocation_request_nb", .attrs = prte_attrs_alloc},
    {.function = "PMIx_Session_control", .attrs = prte_attrs_session},
    {.function = ""},
};

static void send_error(int status, pmix_proc_t *idreq, pmix_proc_t *remote, int remote_room);
static void _mdxresp(int sd, short args, void *cbdata);
static void modex_resp(pmix_status_t status, char *data, size_t sz, void *cbdata);

static char *generate_dist = "fabric,gpu,network";
static bool share_hwloc_memory = true;

void pmix_server_register_params(void)
{
    int i;

    /* register a verbosity */
    prte_pmix_server_globals.verbosity = -1;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "server_verbose",
                                      "Debug verbosity for PMIx server",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &prte_pmix_server_globals.verbosity);
    if (0 <= prte_pmix_server_globals.verbosity) {
        prte_pmix_server_globals.output = pmix_output_open(NULL);
        pmix_output_set_verbosity(prte_pmix_server_globals.output,
                                  prte_pmix_server_globals.verbosity);
    }

    /* whether or not to wait for the universal server */
    prte_pmix_server_globals.wait_for_server = false;
    (void)
        pmix_mca_base_var_register("prte", "pmix", NULL, "wait_for_server",
                                   "Whether or not to wait for the session-level server to start",
                                   PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                   &prte_pmix_server_globals.wait_for_server);

    /* whether or not to support tool connections */
    prte_pmix_server_globals.tool_support = true;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "tool_support",
                                      "Whether or not to support tool connections",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &prte_pmix_server_globals.tool_support);

    /* whether a failure that terminates one job of a connected assemblage
     * terminates the rest of it.  The PMIx definition of "connected" asks a
     * host that terminates an application when one of its processes fails to
     * do the same to the whole assemblage; this is a switch because it
     * changes the fate of a job the failure did not happen in. */
    prte_pmix_server_globals.terminate_connected = true;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "terminate_connected",
                                      "Terminate every job in a connected assemblage when a failure terminates one of them",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &prte_pmix_server_globals.terminate_connected);

    /* whether or not to drop a session-level tool rendezvous point */
    prte_pmix_server_globals.session_server = false;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "session_server",
                                      "Whether or not to drop a session-level tool rendezvous point",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &prte_pmix_server_globals.session_server);

    /* the ID naming its session-level rendezvous file - the controller
     * computes one, and passes it to its daemons */
    prte_pmix_server_globals.session_rndz_id = UINT_MAX;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "session_rndz_id",
                                      "The ID naming this DVM's session-level PMIx rendezvous "
                                      "file. Set by the DVM controller for its daemons",
                                      PMIX_MCA_BASE_VAR_TYPE_UNSIGNED_INT,
                                      &prte_pmix_server_globals.session_rndz_id);

    /* whether or not to drop a system-level tool rendezvous point */
    prte_pmix_server_globals.system_server = false;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "system_server",
                                      "Whether or not to drop a system-level tool rendezvous point",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &prte_pmix_server_globals.system_server);

    /* whether or not to accept connection from foreign tools*/
    prte_pmix_server_globals.no_foreign_tools = true;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "no_foreign_tools",
                                      "Whether or not to reject tool connection requests "
                                      "from other users",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &prte_pmix_server_globals.no_foreign_tools);

    /* the highest rank a tool may give itself in a namespace of its own */
    prte_pmix_server_globals.tool_rank_limit = 1048576;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "tool_rank_limit",
                                      "A tool connecting under a namespace of its own may "
                                      "name itself only with a rank below this value. The "
                                      "rank indexes the array the tool's job keeps its "
                                      "processes in (default 1048576)",
                                      PMIX_MCA_BASE_VAR_TYPE_UNSIGNED_INT,
                                      &prte_pmix_server_globals.tool_rank_limit);

    /* how long a request for data of a job we have not heard of waits */
    prte_pmix_server_globals.dmdx_job_wait = 60;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "dmodex_job_wait",
                                      "Seconds a request for the data of a job this daemon "
                                      "has not yet heard of waits for the job to arrive "
                                      "before it is answered as not found (default 60)",
                                      PMIX_MCA_BASE_VAR_TYPE_UNSIGNED_INT,
                                      &prte_pmix_server_globals.dmdx_job_wait);
    prte_pmix_server_globals.dmdx_wait_max = 1024;
    (void) pmix_mca_base_var_register("prte", NULL, NULL, "dmodex_wait_max",
                                      "How many requests for the data of any one job this "
                                      "daemon has not yet heard of may wait at once. Beyond "
                                      "this, a new one for that job is answered as not found "
                                      "at once (default 1024)",
                                      PMIX_MCA_BASE_VAR_TYPE_UNSIGNED_INT,
                                      &prte_pmix_server_globals.dmdx_wait_max);

    /* the users a scheduler may run as, besides root and our own */
    prte_pmix_server_globals.scheduler_uids = NULL;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "scheduler_uids",
                                      "Comma-separated list of the users (names or numeric "
                                      "uids) a tool may run as to be accepted as the DVM's "
                                      "scheduler, in addition to root and the user the DVM "
                                      "runs as",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING,
                                      &prte_pmix_server_globals.scheduler_uids);

    /* where a batch job's output goes by default - see setup_batch_job()
     * in pmix_server_session.c */
    prte_pmix_server_globals.batch_output = "prte";
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "batch_output",
                                      "Where the output of a batch job goes when its request "
                                      "names no place: a scheduler-instantiated session's job "
                                      "whose requester is not connected to this DVM. A file "
                                      "stem, relative to the job's working directory (its "
                                      "owner's home directory if it has none) unless absolute; "
                                      "each process writes <stem>.<namespace>.<rank>.out and "
                                      ".err. Empty for no default (default: prte)",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING,
                                      &prte_pmix_server_globals.batch_output);

    /* whether or not to generate device distances */
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "generate_distances",
                                      "Device types whose distances are to be provided (default=fabric,gpu,network)",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING,
                                      &generate_dist);
    prte_pmix_server_globals.generate_dist = 0;
    if (NULL != generate_dist) {
        char **tmp = PMIx_Argv_split(generate_dist, ',');
        for (i=0; NULL != tmp[i]; i++) {
            if (0 == strcasecmp(tmp[i], "fabric")) {
                prte_pmix_server_globals.generate_dist |= PMIX_DEVTYPE_OPENFABRICS;
            } else if (0 == strcasecmp(tmp[i], "gpu")) {
                prte_pmix_server_globals.generate_dist |= PMIX_DEVTYPE_GPU;
            } else if (0 == strcasecmp(tmp[i], "network")) {
                prte_pmix_server_globals.generate_dist |= PMIX_DEVTYPE_NETWORK;
            }
        }
        PMIx_Argv_free(tmp);
    }

    prte_pmix_server_globals.system_controller = false;
    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "system_controller",
                                      "Whether or not to act as the system-wide controller",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &prte_pmix_server_globals.system_controller);

    (void) pmix_mca_base_var_register("prte", "pmix", NULL, "hwloc_shared_memory",
                                      "Whether or not to share HWLOC topology via shared memory",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &share_hwloc_memory);
}

static void timeout_cbfunc(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t*)cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "REQUEST TIMED OUT - LOCAL REFID %d REMOTE REFID %d",
                        req->local_index, req->remote_index);

    /* mark that we timed out */
    req->timed_out = true;
    /* the timer that brought us here has fired and is no longer armed */
    req->event_active = false;

    /* don't let the caller hang */
    if (0 <= req->remote_index) {
        /* This was a remote request, and it is now finished: we have told
         * the peer it timed out, and the index we answered under is one it
         * is free to reuse.  So stop retrying - leaving the two-second
         * cycle armed makes the daemon retry a dead request for the life of
         * the DVM, and a retry that finally succeeds sends a SECOND reply
         * under an index that by then belongs to some other request of
         * theirs, which is answered with data it never asked for. */
        send_error(PRTE_ERR_TIMEOUT, &req->tproc, &req->proxy, req->remote_index);
        if (req->cycle_active) {
            prte_event_del(&req->cycle);
            req->cycle_active = false;
        }
        if (0 <= req->local_index) {
            pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs,
                                        req->local_index, NULL);
            req->local_index = -1;
        }
        /* ...but we can only free it if nobody else holds it. A request
         * handed to the PMIx server library is released by the callback
         * that library still owes us */
        if (!req->inprogress) {
            PMIX_RELEASE(req);
        }
        return;
    }

    /* this was a local request */
    if (NULL != req->opcbfunc) {
        req->opcbfunc(PMIX_ERR_TIMEOUT, req->cbdata);
    } else if (NULL != req->mdxcbfunc) {
        req->mdxcbfunc(PMIX_ERR_TIMEOUT, NULL, 0, req->cbdata, NULL, NULL);
    } else if (NULL != req->spcbfunc) {
        req->spcbfunc(PMIX_ERR_TIMEOUT, NULL, req->cbdata);
    } else if (NULL != req->lkcbfunc) {
        req->lkcbfunc(PMIX_ERR_TIMEOUT, NULL, 0, req->cbdata);
    }
    /* note: we cannot release the req object because whomever
     * we gave it to (host or PMIx server library) is still
     * using it. We'll take care of it once the current holder
     * returns.
     */
}

/* NOTE: this function must be called from within an event! */
void prte_pmix_server_clear(pmix_proc_t *pname)
{
    int n;
    prte_pmix_server_req_t *req;

    for (n = 0; n < prte_pmix_server_globals.remote_reqs.size; n++) {
        req = (prte_pmix_server_req_t*)pmix_pointer_array_get_item(&prte_pmix_server_globals.remote_reqs, n);
        if (NULL != req) {
            /* Only requests that name a target proc are ours to clear.
             * A monitor request does not set tproc at all, and an empty
             * nspace is PMIx's wildcard - it matches everything - so
             * without this guard every job that ended took the outstanding
             * monitor requests with it. */
            if (PMIX_NSPACE_INVALID(req->tproc.nspace)) {
                continue;
            }
            if (!PMIX_CHECK_NSPACE(req->tproc.nspace, pname->nspace) ||
                !PMIX_CHECK_RANK(req->tproc.rank, pname->rank)) {
                continue;
            }
            /* delete the timeout event, if active */
            if (req->event_active) {
                prte_event_del(&req->ev);
            }
            /* delete the cycle event, if active */
            if (req->cycle_active) {
                prte_event_del(&req->cycle);
            }
            pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs, n, NULL);
            /* The slot is free again the moment we clear it, and the array
             * hands out the lowest free one - so a request we leave alive
             * here (because somebody else is holding it) must forget its
             * index, or the reply it eventually sends will clear the slot
             * that now belongs to an unrelated request and leave THAT
             * peer waiting. */
            req->local_index = -1;
            if (!req->inprogress) {
                /* Somebody is still waiting on the other end of this, and
                 * dropping it in silence leaves them waiting forever.  The
                 * proc it asked about is gone and its data with it, which is
                 * not an error - it is a question that no longer has an
                 * answer, so say exactly that.  A request that IS in progress
                 * is answered by whoever holds it. */
                send_error(PRTE_ERR_NOT_FOUND, &req->tproc, &req->proxy,
                           req->remote_index);
                /* if the request is in progress, then someone (host or PMIx server
                 * library) has the req object - so we cannot release it yet.
                 * We'll take care of it once the current holder returns.
                 * If that isn't the case, then release it */
                PMIX_RELEASE(req);
            }
        }
    }
}

/* provide a callback function for lost connections to allow us
 * to cleanup after any tools once they depart */
static void _lost_conn(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t*)cbdata;
    prte_job_t *jdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    // whichever it is, end the monitors it has running on other nodes
    prte_pmix_server_monitor_departed(&cd->proc);

    // check the source to see if it is a client or tool
    jdata = prte_get_job_data_object(cd->proc.nspace);
    if (NULL != jdata && !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        // client - do nothing, the ODLS will see it go away
        goto complete;
    }

    // Either a tool, or a peer we hold no job object for - which on a
    // daemon other than the master is what a tool looks like, since only
    // the master keeps one. Not knowing the job is therefore not a reason
    // to do nothing here; prte_pmix_server_tool_departed() decides, and on
    // the master it re-checks the TOOL flag before acting.
    //
    // A tool isn't a child of ours, so we cannot see a waitpid fire: this
    // is the only notice we get that a tool has dropped without finalizing
    // (a clean finalize arrives as the client_finalized upcall instead).
    prte_pmix_server_tool_departed(&cd->proc);

complete:
    // progress the PMIx event notification chain
    if (NULL != cd->evcbfunc) {
        cd->evcbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

static void lost_connection_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                                 const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                                pmix_info_t *results, size_t nresults,
                                pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    PRTE_HIDE_UNUSED_PARAMS(evhdlr_registration_id);

    // need to threadshift this into our own progress thread
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->status = status;
    memcpy(&cd->proc, source, sizeof(pmix_proc_t));
    cd->info = info;
    cd->ninfo = ninfo;
    cd->directives = results;
    cd->ndirs = nresults;
    cd->evcbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _lost_conn, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
}

static void regcbfunc(pmix_status_t status, size_t ref, void *cbdata)
{
    prte_pmix_lock_t *lock = (prte_pmix_lock_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(status, ref);

    PMIX_ACQUIRE_OBJECT(lock);
    lock->status = status;
    PRTE_PMIX_WAKEUP_THREAD(lock);
}

#if defined(PMIX_ALLOC_TIMEOUT_WARNING)
/* Relay the scheduler's allocation-timeout warning to the process that
 * requested the allocation. PRRTE is a pure relay here: it neither sets the
 * timeout nor generates the warning, only re-emits it as a directed event to
 * the recorded requestor - attributed to us, so the requestor cannot tell
 * who raised it. PMIx runs this handler for the event whoever raised it, a
 * client or tool of any user among them, so it is relayed only when the
 * scheduler raised it. */
static void _alloc_timeout_warning(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    size_t n, idx, nrinfo;
    char *alloc_id = NULL;
    uint32_t time_remaining = 0;
    bool have_time = false;
    prte_session_t *session;
    pmix_info_t *rinfo;
    pmix_data_array_t parray;
    pmix_proc_t ptarg;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    if (!prte_pmix_server_is_scheduler(&cd->proc)) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dropping an allocation-timeout warning from %s, "
                            "which is not the scheduler",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&cd->proc));
        goto done;
    }

    for (n = 0; n < cd->ninfo; n++) {
        if (PMIx_Check_key(cd->info[n].key, PMIX_ALLOC_ID)) {
            if (PMIX_STRING == cd->info[n].value.type) {
                alloc_id = cd->info[n].value.data.string;
            }
        } else if (PMIx_Check_key(cd->info[n].key, PMIX_TIME_REMAINING)) {
            if (PMIX_SUCCESS == PMIx_Value_get_number(&cd->info[n].value, &time_remaining,
                                                      PMIX_UINT32)) {
                have_time = true;
            }
        }
    }
    if (NULL == alloc_id) {
        goto done;
    }
    session = prte_get_session_object_from_id(alloc_id);
    if (NULL == session || PMIX_RANK_INVALID == session->requestor.rank) {
        goto done;
    }

    /* assemble a directed (custom-range) notification to the requestor only.
     * The event carries "prte.notify.donotloop" so our own notify_event
     * server upcall short-circuits instead of thread-shifting and re-xcasting
     * it.  Without the marker a blocking PMIx_Notify_event (on the progress
     * thread) would deadlock against the deferred upcall handler (see the
     * AGENTS.md rule on locally-originated notifications). */
    nrinfo = 3;  /* custom range + alloc id + donotloop marker */
    if (NULL != session->user_refid) {
        nrinfo++;
    }
    if (have_time) {
        nrinfo++;
    }
    PMIX_INFO_CREATE(rinfo, nrinfo);
    idx = 0;
    PMIX_LOAD_PROCID(&ptarg, session->requestor.nspace, session->requestor.rank);
    parray.type = PMIX_PROC;
    parray.size = 1;
    parray.array = &ptarg;
    /* PMIX_INFO_LOAD deep-copies the data array, so the stack copy is fine */
    PMIX_INFO_LOAD(&rinfo[idx++], PMIX_EVENT_CUSTOM_RANGE, &parray, PMIX_DATA_ARRAY);
    PMIX_INFO_LOAD(&rinfo[idx++], PMIX_ALLOC_ID, session->alloc_refid, PMIX_STRING);
    /* do not loop back through our own server upcall */
    PMIX_INFO_LOAD(&rinfo[idx++], "prte.notify.donotloop", NULL, PMIX_BOOL);
    if (NULL != session->user_refid) {
        PMIX_INFO_LOAD(&rinfo[idx++], PMIX_ALLOC_REQ_ID, session->user_refid, PMIX_STRING);
    }
    if (have_time) {
        PMIX_INFO_LOAD(&rinfo[idx++], PMIX_TIME_REMAINING, &time_remaining, PMIX_UINT32);
    }
    prte_pmix_server_notify_any_node(PMIX_ALLOC_TIMEOUT_WARNING, rinfo, nrinfo);
    PMIX_INFO_FREE(rinfo, nrinfo);

done:
    if (NULL != cd->evcbfunc) {
        cd->evcbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

static void alloc_timeout_warning_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                                       const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                                       pmix_info_t *results, size_t nresults,
                                       pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    PRTE_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, results, nresults);

    /* this executes on the PMIx progress thread, and we must access
     * the session tracker - shift to our event base. The info array
     * remains valid until we invoke the notification callback, so
     * carry the pointers across; who raised it is copied, and judged
     * there */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    if (NULL != source) {
        PMIX_XFER_PROCID(&cd->proc, source);
    } else {
        PMIX_LOAD_PROCID(&cd->proc, NULL, PMIX_RANK_INVALID);
    }
    cd->info = info;
    cd->ninfo = ninfo;
    cd->evcbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _alloc_timeout_warning, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
}
#endif

/*
 * Initialize global variables used w/in the server.
 */
#if defined(PMIX_SOCKET_MODE)
/* A PMIx server that takes its node's connections on a local socket makes
 * it, and the directory of its own it puts it in beneath our session
 * directory, for this user alone - and the session directory is this
 * user's alone too (mkdtemp). So a DVM told to accept tools of other users
 * could not be reached by one at all. Widen exactly the path to the socket:
 * its mode lets anyone connect, which PMIx follows by letting anyone into
 * its directory, and the session directory lets anyone pass through it -
 * but not list it, and every directory we make inside it stays this
 * user's alone (src/util/session_dir.c). What a tool that connects may
 * then do is judged by the user PMIx authenticated for it.
 *
 * A PMIx without the directive listens on loopback TCP, which every local
 * user can already reach, so there is nothing to widen. */
static int open_to_foreign_tools(void *ilist)
{
    uint32_t mode = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
    struct stat buf;
    pmix_status_t prc;
    int fd, rc = PRTE_SUCCESS;

    /* through a descriptor, so the directory changed is the one checked */
    fd = open(prte_process_info.top_session_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (0 > fd) {
        rc = PRTE_ERR_FILE_OPEN_FAILURE;
    } else {
        if (0 != fstat(fd, &buf) || geteuid() != buf.st_uid ||
            0 != fchmod(fd, (buf.st_mode & 07777) | S_IXGRP | S_IXOTH)) {
            rc = PRTE_ERR_FILE_OPEN_FAILURE;
        }
        close(fd);
    }
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }

    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SOCKET_MODE, &mode, PMIX_UINT32);
    return prte_pmix_convert_status(prc);
}
#endif

/* OMPI's job-family hash (opal_pmix_convert_nspace): the controller's
 * namespace less its trailing "-<pid>" - "prte-<host>" - hashed, and the
 * pid folded in. Unlike a job family it keeps all 32 bits, as nothing else
 * shares the word, and it never answers 0 or UINT32_MAX: the latter is
 * PRRTE's default session, and neither is taken as a real one */
uint32_t prte_pmix_server_compute_rndz_id(const char *nspace, pid_t pid)
{
    const char *end, *c;
    uint32_t hash = 0;

    end = (NULL == nspace) ? NULL : strrchr(nspace, '-');
    if (NULL == end) {
        end = (NULL == nspace) ? NULL : nspace + strlen(nspace);
    }
    for (c = nspace; NULL != c && c < end; c++) {
        hash += (uint32_t) (unsigned char) *c;
        hash += (hash << 10);
        hash ^= (hash >> 6);
    }
    hash += (hash << 3);
    hash ^= (hash >> 11);
    hash += (hash << 15);
    hash ^= (uint32_t) pid;
    if (0 == hash || UINT32_MAX == hash) {
        hash = 1;
    }
    return hash;
}

int pmix_server_init(void)
{
    int rc;
    void *ilist;
    pmix_data_array_t darray;
    pmix_info_t *info, myinf;
    size_t n, ninfo;
    pmix_value_t *val;
    char *tmp;
    pmix_status_t prc;
    prte_pmix_lock_t lock;
    bool flag;

    if (prte_pmix_server_globals.initialized) {
        return PRTE_SUCCESS;
    }
    prte_pmix_server_globals.initialized = true;

    /* setup the server's state variables */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.monitors, pmix_list_t);
    prte_pmix_server_connection_init();
    PMIX_CONSTRUCT(&prte_pmix_server_globals.local_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.local_reqs, 128, INT_MAX, 2);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.dmdx_waiting, pmix_hash_table_t);
    pmix_hash_table_init(&prte_pmix_server_globals.dmdx_waiting, 32);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.dmdx_wait_list, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.remote_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.remote_reqs, 128, INT_MAX, 2);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.notifications, pmix_list_t);
    prte_pmix_server_globals.server = *PRTE_NAME_INVALID;
    prte_pmix_server_globals.scheduler_connected = false;
    prte_pmix_server_globals.scheduler_lookup_done = false;
    prte_pmix_server_globals.scheduler_directives = NULL;
    prte_pmix_server_globals.nscheddirs = 0;
    prte_pmix_server_globals.primary_server = *PRTE_NAME_INVALID;
    prte_pmix_server_globals.primary_server_set = false;
    prte_pmix_server_globals.sched_uids = NULL;
    prte_pmix_server_globals.nsched_uids = 0;
    prte_pmix_server_globals.dvm_access = NULL;

    /* only the master accepts a scheduler. Its users are looked up now -
     * a name lookup may block, which a connection being accepted on the
     * progress thread cannot - and one naming nobody stops us here */
    if (PRTE_PROC_IS_MASTER) {
        rc = prte_pmix_server_scheduler_uids_resolve();
        if (PRTE_SUCCESS != rc) {
            return rc;
        }
    }
    PMIX_INFO_LIST_START(ilist);

    /* tell the server our hostname so we agree on it */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_HOSTNAME, prte_process_info.nodename, PMIX_STRING);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    /* give the server our event base to use for signal trapping */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_EXTERNAL_AUX_EVENT_BASE, prte_event_base, PMIX_POINTER);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    /* if PMIx is version 4 or higher, then we can pass our
     * topology object down to the server library for its use
     * and for passing to any local clients */
    mytopology.source = "hwloc";
    mytopology.topology = prte_hwloc_topology;
    PMIX_INFO_CONSTRUCT(&myinf);
    PMIX_LOAD_KEY(myinf.key, PMIX_TOPOLOGY2);
    myinf.value.type = PMIX_TOPO;
    myinf.value.data.topo = &mytopology;
    PMIX_INFO_LIST_INSERT(prc, ilist, &myinf);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }
    // tell the server to share this topology for us
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_SHARE_TOPOLOGY,
                       (void*)&share_hwloc_memory, PMIX_BOOL);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    /* tell the server our temp directory */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_TMPDIR,
                       prte_process_info.top_session_dir,
                       PMIX_STRING);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    /* tell the server to use its own internal monitoring */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_ENABLE_MONITORING,
                       NULL, PMIX_BOOL);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

      /* tell the server whether or not to enable tool connections */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_TOOL_SUPPORT,
                       (void*)&prte_pmix_server_globals.tool_support, PMIX_BOOL);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    /* tell the server whether or not to drop a session-level PMIx connection point */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_SESSION_SUPPORT,
                       &prte_pmix_server_globals.session_server, PMIX_BOOL);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }
    /* A session-level server's rendezvous file is named by an ID of its
     * host's choosing, PMIX_SESSION_RNDZ_ID: DVMs of different sessions
     * share a node, and a tool asks for the one it wants. The controller
     * computes the ID and hands it to its daemons. It is not passed as
     * PMIX_SESSION_ID, which is the scheduler's ID of the session and what
     * clients and tools read as such. A server told to be a session server
     * without an ID cannot be, and says so rather than run as something
     * else */
    if (prte_pmix_server_globals.session_server) {
        if (PRTE_PROC_IS_MASTER && UINT_MAX == prte_pmix_server_globals.session_rndz_id) {
            prte_pmix_server_globals.session_rndz_id =
                prte_pmix_server_compute_rndz_id(PRTE_PROC_MY_NAME->nspace, getpid());
        }
        if (UINT_MAX == prte_pmix_server_globals.session_rndz_id) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prted.txt", "session-server-no-id",
                           true, prte_process_info.nodename);
            PMIX_INFO_LIST_RELEASE(ilist);
            return PRTE_ERR_SILENT;
        }
#ifdef PMIX_SESSION_RNDZ_ID
        /* a PMIx without it names no session server's file by an ID */
        uint32_t ui32 = (uint32_t) prte_pmix_server_globals.session_rndz_id;
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SESSION_RNDZ_ID, &ui32, PMIX_UINT32);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
#endif
    }

#if PRTE_PMIX_RNDZ_DEFER
    /* With ras_base_launch_orted_on_hn, a daemon of ours (rank 1) runs on
     * this node and hosts every application proc here: the HNP takes none
     * (NO_USE_LOCAL). That daemon is the one a tool on this node naming
     * the DVM's namespace or session is to reach, and the two of us cannot
     * both hold the node's rendezvous files by those names - so the HNP
     * leaves them to it, and is found here by its pid alone (and as the
     * system server, if it is one) */
    if (PRTE_PROC_IS_MASTER && prte_ras_base.launch_orted_on_hn &&
        prte_pmix_server_globals.tool_support) {
        flag = true;
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_RNDZ_DEFER, &flag, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
    }
#endif

    if (PRTE_PROC_IS_MASTER) {
        // mark ourselves as a gateway server
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_GATEWAY, NULL, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
        /* if we have a parent or we are in persistent mode, then we
         * don't write out ourselves */
        if (NULL != getenv("PMIX_LAUNCHER_RNDZ_URI") || prte_persistent) {
            flag = false;
        } else {
            flag = true;
        }
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_IOF_LOCAL_OUTPUT, &flag, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
        /* tell the IOF system to format our output in XML, if requested */
        if (prte_xml_output) {
            flag = true;
            PMIX_INFO_LIST_ADD(prc, ilist, PMIX_IOF_XML_OUTPUT, &flag, PMIX_BOOL);
            if (PMIX_SUCCESS != prc) {
                PMIX_INFO_LIST_RELEASE(ilist);
                rc = prte_pmix_convert_status(prc);
                return rc;
            }
        }
        /* tell the server whether or not to drop a system-level
         * PMIx connection point - only do this for the HNP as, in
         * at least one case, a daemon can be colocated with the
         * HNP and would overwrite the server rendezvous file */
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_SYSTEM_SUPPORT,
                           (void*)&prte_pmix_server_globals.system_server, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }

        // tell if they want to allow tools from other users
        flag = !prte_pmix_server_globals.no_foreign_tools;
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_ALLOW_FOREIGN_TOOLS,
                           (void*)&flag, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
#if defined(PMIX_SOCKET_MODE)
        /* ...and saying so is not enough to let one in - see
         * open_to_foreign_tools() */
        if (flag) {
            rc = open_to_foreign_tools(ilist);
            if (PRTE_SUCCESS != rc) {
                PMIX_INFO_LIST_RELEASE(ilist);
                return rc;
            }
        }
#endif

        /* if requested and persistent, tell the server that we are the system
         * controller - don't do this for the non-persistent mode */
        if (prte_persistent && prte_pmix_server_globals.system_controller) {
            PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_SYS_CONTROLLER,
                               NULL, PMIX_BOOL);
            if (PMIX_SUCCESS != prc) {
                PMIX_INFO_LIST_RELEASE(ilist);
                rc = prte_pmix_convert_status(prc);
                return rc;
            }
            // connect to scheduler if one is around
            PMIX_INFO_LIST_ADD(prc, ilist, PMIX_CONNECT_TO_SCHEDULER,
                               NULL, PMIX_BOOL);
            if (PMIX_SUCCESS != prc) {
                PMIX_INFO_LIST_RELEASE(ilist);
                rc = prte_pmix_convert_status(prc);
                return rc;
            }
            PMIX_INFO_LIST_ADD(prc, ilist, PMIX_TOOL_CONNECT_OPTIONAL,
                               NULL, PMIX_BOOL);
            if (PMIX_SUCCESS != prc) {
                PMIX_INFO_LIST_RELEASE(ilist);
                rc = prte_pmix_convert_status(prc);
                return rc;
            }
#if PRTE_PMIX_HAVE_SERVER_UID_LIST
            /* the scheduler it finds has to run as a user that may be our
             * scheduler, as one attaching to us does (_toolconn) */
            {
                char *uids = prte_pmix_server_scheduler_uid_list();

                if (NULL == uids) {
                    PMIX_INFO_LIST_RELEASE(ilist);
                    return PRTE_ERR_OUT_OF_RESOURCE;
                }
                PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_UID, uids, PMIX_STRING);
                free(uids);
                if (PMIX_SUCCESS != prc) {
                    PMIX_INFO_LIST_RELEASE(ilist);
                    rc = prte_pmix_convert_status(prc);
                    return rc;
                }
            }
#endif
        }

    } else {
        /* prted's never locally output */
        flag = false;
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_IOF_LOCAL_OUTPUT, &flag, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
        /* A DVM that takes other users' tools takes them at every daemon,
         * not just at the master: a tool attaches to the daemon on its own
         * node - a prun in a job script, the one its environment names -
         * and the master decides what it may do, from the user PMIx
         * establishes for its connection here (_toolconn, and the
         * PRTE_PLM_TOOL_ATTACHED_CMD relay). Without saying so to PMIx, it
         * refuses every tool not of our user before we are asked. */
        flag = !prte_pmix_server_globals.no_foreign_tools;
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_ALLOW_FOREIGN_TOOLS,
                           (void*)&flag, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
#if defined(PMIX_SOCKET_MODE)
        /* ...and those tools, and - for a daemon running as root - the
         * processes it starts as other users (prte_pmix_server_job_run_as),
         * must reach this daemon's socket, by the same path the master
         * opens. PMIx still lets in only the processes it was told of, as
         * the user it was told. */
        if (flag) {
            rc = open_to_foreign_tools(ilist);
            if (PRTE_SUCCESS != rc) {
                PMIX_INFO_LIST_RELEASE(ilist);
                return rc;
            }
        }
#endif
    }

    /* if requested, tell the server library to output our PMIx URI */
    if (NULL != prte_pmix_server_globals.report_uri) {
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_TCP_REPORT_URI,
                           prte_pmix_server_globals.report_uri, PMIX_STRING);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
    }

    /* if we were started to support a singleton, then let the server library know */
    if (NULL != prte_pmix_server_globals.singleton) {
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SINGLETON,
                           prte_pmix_server_globals.singleton, PMIX_STRING);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
    }

    if (NULL != prte_progress_thread_cpus) {
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_BIND_PROGRESS_THREAD,
                           prte_progress_thread_cpus, PMIX_STRING);
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_BIND_REQUIRED,
                           (void*)&prte_bind_progress_thread_reqd, PMIX_BOOL);
    }

    /* The PMIx server takes connections from its own node only, on
     * loopback, where no network selection applies - so the OOB's
     * prte_if_include/prte_if_exclude are not passed to it: PMIx insists a
     * list leave it a loopback interface, and an include list naming only
     * real interfaces would fail the server's init. */

    /* if we were launched by a debugger, then we need to have
     * notification of our termination sent */
    if (PRTE_PROC_IS_MASTER && NULL != getenv("PMIX_LAUNCHER_PAUSE_FOR_TOOL")) {
        /* must be an explicit "true" - `flag` at this point still holds
         * whatever an unrelated earlier directive left in it */
        flag = true;
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_EVENT_SILENT_TERMINATION, &flag, PMIX_BOOL);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
    }

    /* tell the server what we are doing with FQDN */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_HOSTNAME_KEEP_FQDN, &prte_keep_fqdn_hostnames, PMIX_BOOL);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    /* tell the server our name so we agree on our identifier */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_NSPACE, prte_process_info.myproc.nspace, PMIX_STRING);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_SERVER_RANK, &prte_process_info.myproc.rank, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    /* convert to an info array */
    PMIX_INFO_LIST_CONVERT(prc, ilist, &darray);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }
    PMIX_INFO_LIST_RELEASE(ilist);
    info = (pmix_info_t*)darray.array;
    ninfo = darray.size;

    /* setup the local server. Tell PMIx how large our module is, so it
     * takes exactly the members we were compiled with - a library built
     * from newer headers than ours treats any member past them as NULL
     * rather than reading beyond the end of our structure. */
    if (PMIX_SUCCESS != (prc = PMIx_server_init2(&pmix_server, sizeof(pmix_server),
                                                 info, ninfo))) {
        /* pmix will provide a nice show_help output here */
        PMIX_INFO_FREE(info, ninfo);
        return prte_pmix_convert_status(prc);
    }
    PMIX_INFO_FREE(info, ninfo);

    /* PMIx's parameters are registered now: the message limit has to agree
     * with its unpack ceiling */
    rc = prte_oob_tcp_coordinate_limits();
    if (PRTE_SUCCESS != rc) {
        return rc;
    }
    rc = PRTE_SUCCESS;

    /* A persistent system controller asked PMIx to attach to a scheduler if
     * one is around (PMIX_CONNECT_TO_SCHEDULER, above). PMIx does so inside
     * PMIx_server_init and makes the scheduler its primary server, but says
     * nothing to us - the tool-connected upcall that records a scheduler
     * attaching to US never runs for a connection we made. Left unrecorded,
     * the first request bound for the scheduler (prte_pmix_set_scheduler)
     * tried to attach all over again and was refused PMIX_ERR_EXISTS, and a
     * session-control directive from the scheduler was not recognized as
     * the scheduler's. The primary server is the first PMIx lists. */
    if (PRTE_PROC_IS_MASTER && prte_persistent && prte_pmix_server_globals.system_controller) {
        pmix_proc_t *servers = NULL;
        size_t nservers = 0;

        prc = PMIx_tool_get_servers(&servers, &nservers);
        if (PMIX_SUCCESS == prc && 0 < nservers && NULL != servers) {
            PMIX_XFER_PROCID(&prte_pmix_server_globals.scheduler, &servers[0]);
            prte_pmix_server_globals.scheduler_connected = true;
            prte_pmix_server_globals.scheduler_lookup_done = true;
            PMIX_XFER_PROCID(&prte_pmix_server_globals.primary_server, &servers[0]);
            prte_pmix_server_globals.primary_server_set = true;
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s attached to scheduler %s at startup",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                PRTE_NAME_PRINT(&servers[0]));
        }
        if (NULL != servers) {
            PMIX_PROC_FREE(servers, nservers);
        }
    }

    /* find out what version of PMIx is being used - note that
     * it is NOT an error to not be able to retrieve this
     * value as it just means the PMIx library pre-dates
     * introduction of the ability to retrieve the version */
    prc = PMIx_Get(NULL, PMIX_VERSION_NUMERIC, NULL, 0, &val);
    if (PMIX_SUCCESS == prc) {
        // check the version
        if (val->data.uint32 < PRTE_PMIX_MINIMUM_VERSION) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prted.txt", "min-pmix-violation", true,
                           PRTE_PMIX_MINIMUM_VERSION, val->data.uint32);
            PMIX_VALUE_RELEASE(val);
            return PRTE_ERR_SILENT;
        }
        PMIX_VALUE_RELEASE(val);
    }

    /* register our support */
    for (n = 0; 0 != strlen(prte_attributes[n].function); n++) {
        prc = PMIx_Register_attributes(prte_attributes[n].function, prte_attributes[n].attrs);
        if (PMIX_SUCCESS != prc) {
            return prte_pmix_convert_status(prc);
        }
    }
    /* register our local resources */
    PMIX_INFO_LIST_START(ilist);

    /* register our hostname so everyone agrees on it */
    PMIX_INFO_LIST_ADD(prc, ilist, PMIX_HOSTNAME, prte_process_info.nodename, PMIX_STRING);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    // check for aliases
    if (NULL != prte_process_info.aliases) {
        tmp = PMIx_Argv_join(prte_process_info.aliases, ',');
        PMIX_INFO_LIST_ADD(prc, ilist, PMIX_HOSTNAME_ALIASES, tmp, PMIX_STRING);
        free(tmp);
        if (PMIX_SUCCESS != prc) {
            PMIX_INFO_LIST_RELEASE(ilist);
            rc = prte_pmix_convert_status(prc);
            return rc;
        }
    }
    /* convert to an info array */
    PMIX_INFO_LIST_CONVERT(prc, ilist, &darray);
    if (PMIX_SUCCESS != prc) {
        PMIX_INFO_LIST_RELEASE(ilist);
        rc = prte_pmix_convert_status(prc);
        return rc;
    }

    PMIX_INFO_LIST_RELEASE(ilist);
    info = (pmix_info_t*)darray.array;
    ninfo = darray.size;
    prc = PMIx_server_register_resources(info, ninfo, NULL, NULL);
    PMIX_INFO_FREE(info, ninfo);
    /* the blocking form of this call reports success as
     * PMIX_OPERATION_SUCCEEDED, not PMIX_SUCCESS. Treating that as a
     * failure returned from here with everything below it skipped - and
     * because prte_pmix_convert_status maps OPERATION_SUCCEEDED onto
     * PRTE_SUCCESS, the caller saw a clean init and nothing complained.
     * What silently went missing were the two event handlers registered
     * below, most consequentially "lost connection": without it a daemon
     * never learns that a tool departed, so the tool's job object is
     * never terminated and any allocation it reserved is never disposed
     * of - the nodes stay withheld from the general pool for the life of
     * the DVM, unusable by anyone. */
    if (PMIX_SUCCESS != prc && PMIX_OPERATION_SUCCEEDED != prc) {
        return prte_pmix_convert_status(prc);
    }

    /* register the "lost-connection" event handler */
    PRTE_PMIX_CONSTRUCT_LOCK(&lock);
    prc = PMIX_ERR_LOST_CONNECTION;
    ninfo = 1;
    PMIX_INFO_CREATE(info, ninfo);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "LOST-CONNECTION", PMIX_STRING);
    PMIx_Register_event_handler(&prc, 1,info, ninfo, lost_connection_hdlr, regcbfunc, &lock);
    PRTE_PMIX_WAIT_THREAD(&lock);
    prc = lock.status;
    PRTE_PMIX_DESTRUCT_LOCK(&lock);
    PMIX_INFO_FREE(info, ninfo);
    if (PMIX_SUCCESS != prc) {
        return prte_pmix_convert_status(prc);
    }

#if defined(PMIX_ALLOC_TIMEOUT_WARNING)
    /* register the allocation-timeout-warning relay handler */
    PRTE_PMIX_CONSTRUCT_LOCK(&lock);
    prc = PMIX_ALLOC_TIMEOUT_WARNING;
    ninfo = 1;
    PMIX_INFO_CREATE(info, ninfo);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "ALLOC-TIMEOUT-WARNING", PMIX_STRING);
    PMIx_Register_event_handler(&prc, 1, info, ninfo, alloc_timeout_warning_hdlr, regcbfunc, &lock);
    PRTE_PMIX_WAIT_THREAD(&lock);
    prc = lock.status;
    PRTE_PMIX_DESTRUCT_LOCK(&lock);
    PMIX_INFO_FREE(info, ninfo);
    rc = prte_pmix_convert_status(prc);
#endif

    return rc;
}

void pmix_server_start(void)
{
    /* setup our local data server */
    prte_data_server_init();

    /* setup recv for direct modex requests */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DIRECT_MODEX,
                  PRTE_RML_PERSISTENT, pmix_server_dmdx_recv, NULL);

    /* setup recv for replies to direct modex requests */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DIRECT_MODEX_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_dmdx_resp, NULL);

    /* setup recv for replies to proxy launch requests */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_LAUNCH_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_launch_resp, NULL);

    /* setup recv for replies from data server */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DATA_CLIENT,
                  PRTE_RML_PERSISTENT, pmix_server_keyval_client, NULL);

    /* setup recv for notifications */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_NOTIFICATION,
                  PRTE_RML_PERSISTENT, pmix_server_notify, NULL);

    /* setup recv for jobid return */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_TCONN_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_tconn_return, NULL);

    /* setup recv for alloc request response */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_SCHED_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_alloc_request_resp, NULL);

    /* setup recv for the master's answer to a query we could not answer */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_QUERY_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_query_resp, NULL);

    /* setup recv for monitor request */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_REQUEST,
                  PRTE_RML_PERSISTENT, pmix_server_monitor_request, NULL);

    /* setup recv for monitor response */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_monitor_resp, NULL);

    /* setup recv for the master's word on which nodes one may ask about */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_CHECK_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_monitor_check_resp, NULL);

    // setup recv for logging responses
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_LOGGING_RESP,
                  PRTE_RML_PERSISTENT, pmix_server_logging_resp, NULL);

    if (PRTE_PROC_IS_MASTER) {
        /* setup recv for logging requests */
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_LOGGING,
                      PRTE_RML_PERSISTENT, pmix_server_log, NULL);
        /* setup recv for help text relayed by a daemon - a prted cannot
         * deliver its own show_help, so it renders and sends it here */
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_SHOW_HELP,
                      PRTE_RML_PERSISTENT, prte_show_help_recv, NULL);
        /* setup recv for scheduler requests */
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_SCHED,
                      PRTE_RML_PERSISTENT, pmix_server_sched, NULL);
        /* setup recv for queries relayed by a daemon - slot counts, node
         * state and the session table live only here */
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_QUERY,
                      PRTE_RML_PERSISTENT, pmix_server_query_request, NULL);
        /* setup recv for daemons asking which nodes a monitor may cover */
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_CHECK,
                      PRTE_RML_PERSISTENT, pmix_server_monitor_check, NULL);
    }
}

void pmix_server_finalize(void)
{
    if (!prte_pmix_server_globals.initialized) {
        return;
    }

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s Finalizing PMIX server",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    /* queries held for a DVM that never started get their answer */
    prte_pmix_server_drop_early_queries();

    /* stop receives */
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DIRECT_MODEX);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DIRECT_MODEX_RESP);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_LAUNCH_RESP);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DATA_CLIENT);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_NOTIFICATION);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_TCONN_RESP);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_SCHED_RESP);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_QUERY_RESP);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_REQUEST);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_RESP);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_CHECK_RESP);
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_LOGGING_RESP);
    if (PRTE_PROC_IS_MASTER) {
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_LOGGING);
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_SCHED);
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_QUERY);
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_MONITOR_CHECK);
    }

    /* finalize our local data server */
    prte_data_server_finalize();

    free(prte_pmix_server_globals.sched_uids);
    prte_pmix_server_globals.sched_uids = NULL;
    prte_pmix_server_globals.nsched_uids = 0;
    prte_pmix_server_access_release_dvm();

    /* and the users we judged access for */
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);

    if (NULL != prte_pmix_server_globals.scheduler_directives) {
        PMIX_INFO_FREE(prte_pmix_server_globals.scheduler_directives,
                       prte_pmix_server_globals.nscheddirs);
        prte_pmix_server_globals.nscheddirs = 0;
    }

    /* cleanup collectives.  A request may still have a timer armed - the
     * two-second dmodex retry cycle, or a caller's timeout - and libevent
     * keeps a pointer to the event structure inside the request until it
     * is deleted.  Freeing the request first leaves that pointer dangling
     * in the base, which prte_event_base_close() then walks. */
    prte_pmix_server_req_t *cd;
    for (int i = 0; i < prte_pmix_server_globals.local_reqs.size; i++) {
        cd = (prte_pmix_server_req_t*)pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, i);
        if (NULL != cd) {
            if (cd->event_active) {
                prte_event_del(&cd->ev);
                cd->event_active = false;
            }
            if (cd->cycle_active) {
                prte_event_del(&cd->cycle);
                cd->cycle_active = false;
            }
            PMIX_RELEASE(cd);
        }
    }
    /* a request waiting for its job holds its armed cycle timer */
    while (NULL != (cd = (prte_pmix_server_req_t *)
                    pmix_list_remove_first(&prte_pmix_server_globals.dmdx_wait_list))) {
        if (cd->cycle_active) {
            prte_event_del(&cd->cycle);
            cd->cycle_active = false;
        }
        PMIX_RELEASE(cd);
    }
    for (int i = 0; i < prte_pmix_server_globals.remote_reqs.size; i++) {
        cd = (prte_pmix_server_req_t*)pmix_pointer_array_get_item(&prte_pmix_server_globals.remote_reqs, i);
        if (NULL != cd) {
            if (cd->event_active) {
                prte_event_del(&cd->ev);
                cd->event_active = false;
            }
            if (cd->cycle_active) {
                prte_event_del(&cd->cycle);
                cd->cycle_active = false;
            }
            PMIX_RELEASE(cd);
        }
    }

    PMIX_DESTRUCT(&prte_pmix_server_globals.remote_reqs);
    PMIX_DESTRUCT(&prte_pmix_server_globals.local_reqs);
    PMIX_DESTRUCT(&prte_pmix_server_globals.dmdx_waiting);
    PMIX_DESTRUCT(&prte_pmix_server_globals.dmdx_wait_list);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.notifications);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.monitors);
    prte_pmix_server_connection_finalize();

    /* shutdown the local server */
    prte_pmix_server_globals.initialized = false;
}

static void send_error(int status, pmix_proc_t *idreq, pmix_proc_t *remote, int remote_index)
{
    pmix_data_buffer_t *reply;
    pmix_status_t prc, pstatus;

    /* pack the status */
    pstatus = prte_pmix_convert_rc(status);
    PMIX_DATA_BUFFER_CREATE(reply);
    if (PMIX_SUCCESS != (prc = PMIx_Data_pack(NULL, reply, &pstatus, 1, PMIX_STATUS))) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }
    /* pack the id of the requested proc */
    if (PMIX_SUCCESS != (prc = PMIx_Data_pack(NULL, reply, idreq, 1, PMIX_PROC))) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }

    /* pack the remote daemon's request index */
    if (PMIX_SUCCESS != (prc = PMIx_Data_pack(NULL, reply, &remote_index, 1, PMIX_INT))) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }

    /* send the response */
    PRTE_RML_RELIABLE_SEND(prc, remote->rank, reply, PRTE_RML_TAG_DIRECT_MODEX_RESP);
    if (PRTE_SUCCESS != prc) {
        PRTE_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
    }
}


/* How many departed jobs to remember.  Most requests for one were in flight
 * when the job ended, so that window is short, but a process may start a
 * group operation naming a job long after it is over: this is as many as the
 * PMIx server remembers for that.  The bound is here because a persistent DVM
 * runs jobs without end and this list would otherwise grow with all of them. */
#define PRTE_MAX_DEPARTED_JOBS 256

/* Whether a job other than "except" that has a member in this group or process
 * set is still here. A departed job is not, even if something still holds its
 * object. */
static bool set_has_job(const prte_pmix_server_pset_t *set, const pmix_nspace_t except)
{
    size_t n;

    for (n = 0; n < set->num_members; n++) {
        if (!PMIX_CHECK_NSPACE_STRICT(set->members[n].nspace, except) &&
            NULL != prte_get_job_data_object(set->members[n].nspace) &&
            !prte_pmix_server_job_has_departed(set->members[n].nspace)) {
            return true;
        }
    }
    return false;
}

/* This job is ending: forget every group, or every process set defined while
 * the DVM runs, with no member job left. A destruct removes a group's record,
 * and a delete a set's, but nothing obliges a job to do either before it ends.
 * The master frees such a group's ID by the same rule
 * (prte_grpcomm_group_id_taken). A set named at launch goes with its job
 * (prte_pmix_server_psets_drop). */
static void sets_purge(pmix_list_t *sets, const pmix_nspace_t nspace)
{
    prte_pmix_server_pset_t *set, *next;

    PMIX_LIST_FOREACH_SAFE(set, next, sets, prte_pmix_server_pset_t) {
        if (NULL == set->jdata && !set_has_job(set, nspace)) {
            pmix_list_remove_item(sets, &set->super);
            PMIX_RELEASE(set);
        }
    }
}

void prte_pmix_server_job_departed(const pmix_nspace_t nspace)
{
    prte_namelist_t *nm;

    /* an assemblage, a group or a process set this job belonged to may now
     * have nobody left in it */
    prte_pmix_server_connection_purge(nspace);
    sets_purge(&prte_pmix_server_globals.groups, nspace);
    sets_purge(&prte_pmix_server_globals.psets, nspace);

    if (prte_pmix_server_job_has_departed(nspace)) {
        return;
    }
    while (PRTE_MAX_DEPARTED_JOBS <= pmix_list_get_size(&prte_pmix_server_globals.departed_jobs)) {
        nm = (prte_namelist_t *) pmix_list_remove_first(&prte_pmix_server_globals.departed_jobs);
        /* answers NULL for an empty list, and the loop bound above is the
         * only thing that says this one is not - screen it rather than hand
         * a NULL to the reference count */
        if (NULL == nm) {
            break;
        }
        PMIX_RELEASE(nm);
    }
    nm = PMIX_NEW(prte_namelist_t);
    PMIX_LOAD_PROCID(&nm->name, nspace, PMIX_RANK_WILDCARD);
    pmix_list_append(&prte_pmix_server_globals.departed_jobs, &nm->super);
}

void prte_pmix_server_psets_drop(prte_job_t *jdata)
{
    prte_pmix_server_pset_t *pst, *pst2;

    PMIX_LIST_FOREACH_SAFE(pst, pst2, &prte_pmix_server_globals.psets, prte_pmix_server_pset_t) {
        if (pst->jdata == jdata) {
            pmix_list_remove_item(&prte_pmix_server_globals.psets, &pst->super);
            PMIX_RELEASE(pst);
        }
    }
}

prte_pmix_server_pset_t *prte_pmix_server_pset_find(const char *name)
{
    prte_pmix_server_pset_t *pst;

    PMIX_LIST_FOREACH(pst, &prte_pmix_server_globals.psets, prte_pmix_server_pset_t) {
        if (NULL != pst->name && 0 == strcmp(name, pst->name)) {
            return pst;
        }
    }
    return NULL;
}

bool prte_pmix_server_pset_live(const prte_pmix_server_pset_t *set)
{
    pmix_nspace_t none;

    PMIX_LOAD_NSPACE(none, NULL);
    return (NULL != set->jdata || set_has_job(set, none));
}

void prte_pmix_server_pset_forget(const char *name)
{
    prte_pmix_server_pset_t *pst;

    while (NULL != (pst = prte_pmix_server_pset_find(name))) {
        pmix_list_remove_item(&prte_pmix_server_globals.psets, &pst->super);
        PMIX_RELEASE(pst);
    }
}

void prte_pmix_server_pset_define(const char *name, const pmix_proc_t *members, size_t nmembers)
{
    prte_pmix_server_pset_t *pst;
    pmix_status_t rc;

    /* one whose jobs have ended can still be here */
    prte_pmix_server_pset_forget(name);

    pst = PMIX_NEW(prte_pmix_server_pset_t);
    pst->name = strdup(name);
    pst->members = (pmix_proc_t *) malloc(nmembers * sizeof(pmix_proc_t));
    if (NULL == pst->members) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        PMIX_RELEASE(pst);
        return;
    }
    memcpy(pst->members, members, nmembers * sizeof(pmix_proc_t));
    pst->num_members = nmembers;
    pmix_list_append(&prte_pmix_server_globals.psets, &pst->super);

    rc = PMIx_server_define_process_set(members, nmembers, name);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
}

void prte_pmix_server_pset_delete(char *name)
{
    prte_job_t *jdata;
    prte_app_context_t *app;
    pmix_status_t rc;
    char *pset;
    int n, k;

    prte_pmix_server_pset_forget(name);

    /* A job is registered from its apps' attributes - again, on a daemon that
     * is asked for a key it does not hold, and for the first time on one that
     * joins the DVM later - and the name is in use for as long as an app has
     * it. So take it from the app that was given it. */
    for (n = 0; n < prte_job_data->size; n++) {
        jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, n);
        if (NULL == jdata) {
            continue;
        }
        for (k = 0; k < jdata->apps->size; k++) {
            app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, k);
            pset = NULL;
            if (NULL == app ||
                !prte_get_attribute(&app->attributes, PRTE_APP_PSET_NAME, (void **) &pset,
                                    PMIX_STRING) ||
                NULL == pset) {
                continue;
            }
            if (0 == strcmp(name, pset)) {
                prte_remove_attribute(&app->attributes, PRTE_APP_PSET_NAME);
            }
            free(pset);
        }
    }

    rc = PMIx_server_delete_process_set(name);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
}

pmix_status_t prte_pmix_server_pset_pack(pmix_data_buffer_t *buf, const char *name,
                                         const pmix_proc_t *members, size_t nmembers)
{
    pmix_status_t rc;
    int32_t num;

    if (INT32_MAX < nmembers) {
        return PMIX_ERR_BAD_PARAM;
    }
    num = (int32_t) nmembers;
    rc = PMIx_Data_pack(NULL, buf, (void *) &name, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, &num, 1, PMIX_INT32);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, (void *) members, num, PMIX_PROC);
    }
    return rc;
}

pmix_status_t prte_pmix_server_pset_unpack(pmix_data_buffer_t *buf, char **name,
                                           pmix_proc_t **members, int32_t *nmembers)
{
    pmix_status_t rc;
    int32_t cnt, num = 0;

    *name = NULL;
    *members = NULL;
    *nmembers = 0;

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buf, name, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS == rc && NULL == *name) {
        rc = PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_SUCCESS == rc) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buf, &num, &cnt, PMIX_INT32);
    }
    if (PMIX_SUCCESS == rc && (0 >= num || !prte_pmix_count_fits(buf, (size_t) num))) {
        rc = PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_SUCCESS == rc) {
        *members = PMIx_Proc_create(num);
        if (NULL == *members) {
            rc = PMIX_ERR_NOMEM;
        }
    }
    if (PMIX_SUCCESS == rc) {
        /* all of them, or the set is not the one sent */
        cnt = num;
        rc = PMIx_Data_unpack(NULL, buf, *members, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS == rc && cnt != num) {
            rc = PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER;
        }
    }
    if (PMIX_SUCCESS != rc) {
        if (NULL != *members) {
            PMIx_Proc_free(*members, num);
            *members = NULL;
        }
        free(*name);
        *name = NULL;
        return rc;
    }
    *nmembers = num;
    return PMIX_SUCCESS;
}

bool prte_pmix_server_job_has_departed(const pmix_nspace_t nspace)
{
    prte_namelist_t *nm;

    PMIX_LIST_FOREACH(nm, &prte_pmix_server_globals.departed_jobs, prte_namelist_t)
    {
        if (PMIX_CHECK_NSPACE(nm->name.nspace, nspace)) {
            return true;
        }
    }
    return false;
}

static void _mdxresp(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    pmix_data_buffer_t *reply;
    pmix_status_t prc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s XMITTING DATA FOR PROC %s:%u",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        req->tproc.nspace, req->tproc.rank);

    /* remove us from the pending array - unless a job teardown already
     * took us out of it, in which case the index names somebody else now */
    if (0 <= req->local_index) {
        pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs, req->local_index, NULL);
        req->local_index = -1;
    }

    /* If this request already timed out then the peer has had its answer
     * and has retired the index we would reply under - it may well have
     * given that index to a different request by now, which would receive
     * this payload as its own. The data is late; drop it. */
    if (req->timed_out) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s DATA FOR PROC %s:%u ARRIVED AFTER TIMEOUT - DISCARDING",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            req->tproc.nspace, req->tproc.rank);
        PMIX_RELEASE(req);
        return;
    }

    /* pack the status */
    PMIX_DATA_BUFFER_CREATE(reply);
    if (PMIX_SUCCESS != (prc = PMIx_Data_pack(NULL, reply, &req->pstatus, 1, PMIX_STATUS))) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        goto error;
    }
    /* pack the id of the requested proc */
    if (PMIX_SUCCESS != (prc = PMIx_Data_pack(NULL, reply, &req->tproc, 1, PMIX_PROC))) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        goto error;
    }

    /* pack the remote daemon's request index */
    if (PMIX_SUCCESS != (prc = PMIx_Data_pack(NULL, reply, &req->remote_index, 1, PMIX_INT))) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        goto error;
    }
    if (PMIX_SUCCESS == req->pstatus) {
        /* return any provided data */
        if (PMIX_SUCCESS != (prc = PMIx_Data_pack(NULL, reply, &req->sz, 1, PMIX_SIZE))) {
            PMIX_ERROR_LOG(prc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            goto error;
        }
        if (0 < req->sz) {
            if (PMIX_SUCCESS
                != (prc = PMIx_Data_pack(NULL, reply, req->data, req->sz, PMIX_BYTE))) {
                PMIX_ERROR_LOG(prc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                goto error;
            }
            free(req->data);
            req->data = NULL;
            req->sz = 0;
        }
    }

    /* send the response */
    PRTE_RML_RELIABLE_SEND(prc, req->proxy.rank, reply, PRTE_RML_TAG_DIRECT_MODEX_RESP);
    if (PRTE_SUCCESS != prc) {
        PRTE_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
    }

error:
    PMIX_RELEASE(req);
    return;
}

/* caddy for shifting a dmodex response - the req's own events may
 * be armed as timers, so the shift must use its own event */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_status_t status;
    char *data;
    size_t sz;
    prte_pmix_server_req_t *req;
} prte_dmdx_resp_caddy_t;
static void dmrcon(prte_dmdx_resp_caddy_t *p)
{
    p->status = PMIX_SUCCESS;
    p->data = NULL;
    p->sz = 0;
    p->req = NULL;
}
static void dmrdes(prte_dmdx_resp_caddy_t *p)
{
    if (NULL != p->data) {
        free(p->data);
    }
}
static PMIX_CLASS_INSTANCE(prte_dmdx_resp_caddy_t, pmix_object_t, dmrcon, dmrdes);

static void _modex_resp(int sd, short args, void *cbdata)
{
    prte_dmdx_resp_caddy_t *cd = (prte_dmdx_resp_caddy_t *) cbdata;
    prte_pmix_server_req_t *req = cd->req;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* clear any timeout event */
    if (req->event_active) {
        prte_event_del(&req->ev);
        req->event_active = false;
    }
    if (req->cycle_active) {
        prte_event_del(&req->cycle);
        req->cycle_active = false;
    }

    req->inprogress = false; // we are done processing this request
    req->pstatus = cd->status;
    /* transfer ownership of the data to the req - the caddy
     * destructor must not free it */
    req->data = cd->data;
    cd->data = NULL;
    req->sz = cd->sz;

    /* we are already on the progress thread, so just execute
     * the response directly */
    _mdxresp(0, 0, req);
    PMIX_RELEASE(cd);
}

/* the modex_resp function takes place in the local PMIx server's
 * progress thread - we must therefore thread-shift it so we can
 * access our global data. Note that we cannot touch the req at
 * all here: its fields and its timer events belong to the PRRTE
 * progress thread, and its own event structures may be armed as
 * timers, so the shift is carried by a separate caddy */
static void modex_resp(pmix_status_t status, char *data, size_t sz, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    prte_dmdx_resp_caddy_t *cd;

    cd = PMIX_NEW(prte_dmdx_resp_caddy_t);
    cd->status = status;
    cd->req = req;
    if (PMIX_SUCCESS == status && NULL != data && 0 < sz) {
        /* we need to preserve the data as the caller
         * will free it upon our return */
        cd->data = (char *) malloc(sz);
        if (NULL == cd->data) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        } else {
            memcpy(cd->data, data, sz);
            cd->sz = sz;
        }
    }
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _modex_resp, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
}

/* Answer a direct modex out of the job object.
 *
 * The keys this covers are the ones the DVM itself decided when it mapped
 * the job - see prte_pmix_server_derivable_key() - and none of them is data
 * the process publishes.  Asking our own PMIx server for them instead is
 * what used to hang the requester: that path parks the request until the
 * proc commits something, and a proc that only ever calls PMIx_Get commits
 * nothing, ever.  Both entry points into this file's dmodex service - the
 * receive and the retry it can defer to - therefore try this first.
 *
 * Our PMIx server checks the requester of what it is asked for, so what is
 * answered here has to be checked here.
 *
 * Returns true if the request has been answered and disposed of. */
static bool answer_from_job(prte_job_t *jdata, prte_proc_t *proc,
                            pmix_proc_t *pproc, const char *key,
                            const pmix_info_t *info, size_t ninfo,
                            pmix_proc_t *sender, int remote_index)
{
    prte_pmix_server_req_t *rq;
    pmix_data_buffer_t dbuf;
    pmix_byte_object_t bo = PMIX_BYTE_OBJECT_STATIC_INIT;
    pmix_status_t prc, permitted;

    if (NULL == key || !prte_pmix_server_derivable_key(key)) {
        return false;
    }
    permitted = prte_pmix_server_data_permitted(info, ninfo, jdata);
    if (PMIX_ERR_NOT_AVAILABLE == permitted) {
        /* the job is not registered here yet, so we cannot say. Returning
         * false parks the request on the retry cycle, as below */
        return false;
    }
    if (PMIX_SUCCESS != permitted) {
        goto reply;
    }
    /* The bindings arrive separately from the rest of the launch message,
     * and until ours land we cannot say where our own procs are bound -
     * deriving now would answer "nowhere", which is a different thing.
     * Returning false parks the request on the retry cycle, which comes
     * back through here once the slice has been applied. */
    if ((PMIx_Check_key(key, PMIX_CPUSET) || PMIx_Check_key(key, PMIX_LOCALITY_STRING)) &&
        NULL == proc->cpuset && prte_odls_base_awaiting_cpusets(jdata->nspace)) {
        return false;
    }
    PMIX_DATA_BUFFER_CONSTRUCT(&dbuf);
    prc = prte_pmix_server_derive_proc_data(jdata, proc, &dbuf);
    if (PMIX_SUCCESS != prc) {
        /* we could not build it - let the caller do this the ordinary way,
         * which at worst leaves the asker where it was before */
        PMIX_DATA_BUFFER_DESTRUCT(&dbuf);
        return false;
    }
    PMIX_DATA_BUFFER_UNLOAD(&dbuf, bo.bytes, bo.size);
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s dmdx: key %s for %s:%u ANSWERED FROM THE JOB (%lu bytes)",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), key,
                        pproc->nspace, pproc->rank, (unsigned long) bo.size);

reply:
    rq = PMIX_NEW(prte_pmix_server_req_t);
    pmix_asprintf(&rq->operation, "DMDX: %s:%d", __FILE__, __LINE__);
    rq->proxy = *sender;
    memcpy(&rq->tproc, pproc, sizeof(pmix_proc_t));
    rq->remote_index = remote_index;
    rq->pstatus = permitted;
    rq->data = (char *) bo.bytes;
    rq->sz = bo.size;
    /* _mdxresp clears our slot as it sends, so we must occupy one */
    rq->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.remote_reqs, rq);
    _mdxresp(0, 0, rq);
    return true;
}

/* Has this proc of ours finalized or terminated? A request for a key that our
 * PMIx server does not hold waits here for the proc to post it, but one that
 * is gone never will, and whoever asked would wait for the rest of the job.
 * Our PMIx server is asked straight away for such a proc: it knows whether the
 * proc is gone, and says so, or has initialized again, and waits for the key. */
bool prte_pmix_server_proc_has_left(prte_proc_t *proc)
{
    return PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_HAS_DEREG) ||
           PRTE_PROC_STATE_UNTERMINATED < proc->state;
}

static void dmdx_check(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t*)cbdata;
    prte_job_t *jdata;
    prte_proc_t *proc;
    struct timeval tv = {2, 0};
    pmix_value_t *pval = NULL;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    /* do we know about this job? */
    jdata = prte_get_job_data_object(req->tproc.nspace);
    if (NULL == jdata) {
        /* it may have arrived and departed while we were waiting for it -
         * see the same test in dmdx_recv */
        if (prte_pmix_server_job_has_departed(req->tproc.nspace)) {
            send_error(PRTE_ERR_NOT_FOUND, &req->tproc, &req->proxy, req->remote_index);
            if (req->event_active) {
                prte_event_del(&req->ev);
            }
            pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs,
                                        req->local_index, NULL);
            PMIX_RELEASE(req);
            return;
        }
        /* wait some more */
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dmdx:recv dmdx_check cannot find job object - delaying",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        PMIX_POST_OBJECT(req);
        prte_event_evtimer_add(&req->cycle, &tv);
        return;
    }

    /* we know about this job - look for the proc */
    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, req->tproc.rank);
    if (NULL == proc) {
        /* this is truly an error, so notify the sender */
        send_error(PRTE_ERR_NOT_FOUND, &req->tproc, &req->proxy, req->remote_index);
        if (req->event_active) {
            /* delete the timeout event */
            prte_event_del(&req->ev);
        }
        pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs, req->local_index, NULL);
        PMIX_RELEASE(req);
        return;
    }
    if (!PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_LOCAL)) {
        /* send back an error - they obviously have made a mistake */
        send_error(PRTE_ERR_NOT_FOUND, &req->tproc, &req->proxy, req->remote_index);
        if (req->event_active) {
            /* delete the timeout event */
            prte_event_del(&req->ev);
        }
        pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs, req->local_index, NULL);
        PMIX_RELEASE(req);
        return;
    }

    /* a placement key is ours to answer, and nothing about the process will
     * ever make the check below succeed for one - see answer_from_job() */
    if (answer_from_job(jdata, proc, &req->tproc, req->key, req->info, req->ninfo,
                        &req->proxy, req->remote_index)) {
        if (req->event_active) {
            prte_event_del(&req->ev);
        }
        pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs,
                                    req->local_index, NULL);
        PMIX_RELEASE(req);
        return;
    }

    if (NULL != req->key) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dmdx:check for key %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req->key);
        /* see if we have it */
        if (PMIX_SUCCESS != PMIx_Get(&req->tproc, req->key, req->info, req->ninfo, &pval) &&
            !prte_pmix_server_proc_has_left(proc)) {
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s dmdx:recv key %s not found - resetting wait",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req->key);
            PMIX_POST_OBJECT(req);
            prte_event_evtimer_add(&req->cycle, &tv);
            return;
        }
        if (NULL != pval) {
            PMIX_VALUE_RELEASE(pval);
        }
        /* fetch the payload */
    }

    /* ask our local PMIx server for the data - naming the requester the
     * requesting server named, so ours can check it may have the data */
    req->inprogress = true;
#if PRTE_PMIX_HAVE_DMODEX_REQUEST2
    rc = PMIx_server_dmodex_request2(&req->tproc, req->info, req->ninfo, modex_resp, req);
#else
    rc = PMIx_server_dmodex_request(&req->tproc, modex_resp, req);
#endif
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        req->inprogress = false;
        /* send_error answers in PRRTE codes and converts on the way out;
         * this one is already a PMIx status, so hand it over in the space
         * that function expects rather than converting it backwards */
        send_error(prte_pmix_convert_status(rc), &req->tproc, &req->proxy, req->remote_index);
        if (req->event_active) {
            /* delete the timeout event */
            prte_event_del(&req->ev);
        }
        pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs, req->local_index, NULL);
        PMIX_RELEASE(req);
        return;
    }
    return;
}

static void pmix_server_dmdx_recv(int status, pmix_proc_t *sender,
                                  pmix_data_buffer_t *buffer,
                                  prte_rml_tag_t tg, void *cbdata)
{
    int rc, index;
    int32_t cnt, timeout = 0;
    struct timeval tv = {0, 0};
    prte_job_t *jdata;
    prte_proc_t *proc;
    prte_pmix_server_req_t *req;
    pmix_proc_t pproc;
    pmix_status_t prc;
    pmix_info_t *info = NULL, *iptr;
    size_t ninfo;
    char *key = NULL;
    size_t sz, n, refreshidx;
    bool refresh_cache = false;
    pmix_value_t *pval = NULL;
    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    cnt = 1;
    if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, &pproc, &cnt, PMIX_PROC))) {
        PMIX_ERROR_LOG(prc);
        return;
    }
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s dmdx:recv processing request from proc %s for proc %s:%u",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender), pproc.nspace,
                        pproc.rank);
    /* and the remote daemon's tracking index */
    cnt = 1;
    if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, &index, &cnt, PMIX_INT))) {
        PMIX_ERROR_LOG(prc);
        return;
    }
    cnt = 1;
    /* from here on we know which request this is, and whoever made it waits
     * until it is answered */
    if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, &ninfo, &cnt, PMIX_SIZE))) {
        PMIX_ERROR_LOG(prc);
        send_error(prte_pmix_convert_status(prc), &pproc, sender, index);
        return;
    }
    if (!prte_pmix_count_fits_type(buffer, ninfo, PMIX_INFO)) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        send_error(PRTE_ERR_BAD_PARAM, &pproc, sender, index);
        return;
    }
    if (0 < ninfo) {
        PMIX_INFO_CREATE(info, ninfo);
        cnt = ninfo;
        if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, info, &cnt, PMIX_INFO))) {
            PMIX_ERROR_LOG(prc);
            PMIX_INFO_FREE(info, ninfo);
            send_error(prte_pmix_convert_status(prc), &pproc, sender, index);
            return;
        }
    }

    /* see if they want us to await a particular key before sending
     * the response */
    if (NULL != info) {
        for (sz = 0; sz < ninfo; sz++) {
            if (PMIX_CHECK_KEY(&info[sz], PMIX_REQUIRED_KEY)) {
                /* from the requesting client, whose value PMIx does not
                 * check against the key */
                if (PMIX_STRING != info[sz].value.type || NULL == info[sz].value.data.string) {
                    continue;
                }
                if (NULL != key) {
                    free(key);
                }
                key = strdup(info[sz].value.data.string);
                continue;
            }
            if (PMIX_CHECK_KEY(&info[sz], PMIX_TIMEOUT)) {
                prc = PMIx_Value_get_number(&info[sz].value, &timeout, PMIX_INT32);
                if (PMIX_SUCCESS != prc) {
                    PMIX_ERROR_LOG(prc);
                    PMIX_INFO_FREE(info, ninfo);
                    if (NULL != key) {
                        free(key);
                    }
                    send_error(prte_pmix_convert_status(prc), &pproc, sender, index);
                    return;
                }
                continue;
            }
            if (PMIX_CHECK_KEY(&info[sz], PMIX_GET_REFRESH_CACHE)) {
                refresh_cache = PMIX_INFO_TRUE(&info[sz]);
                refreshidx = sz;
                continue;
            }
        }
    }

    if (refresh_cache) {
        if (1 < ninfo) {
            // need to remove the refresh cache key to avoid loops
            PMIX_INFO_CREATE(iptr, ninfo - 1);
            sz = 0;
            for (n = 0; n < ninfo; n++) {
                if (n == refreshidx) {
                    continue;
                }
                PMIX_INFO_XFER(&iptr[sz], &info[n]);
                ++sz;
            }
            PMIX_INFO_FREE(info, ninfo);
            info = iptr;
            ninfo = sz;
        } else {
            // refresh was the only key
            PMIX_INFO_FREE(info, ninfo);
            info = NULL;
            ninfo = 0;
        }
    }

    /* do we know about this job? */
    jdata = prte_get_job_data_object(pproc.nspace);
    if (NULL == jdata) {
        /* Two things look like this, and they want opposite answers.  If the
         * job has already been and gone from here - our share of it finished
         * and we released it - then nothing will ever make this answerable,
         * and waiting means the asker waits forever. */
        if (prte_pmix_server_job_has_departed(pproc.nspace)) {
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s dmdx:recv request for departed job %s - not found",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), pproc.nspace);
            send_error(PRTE_ERR_NOT_FOUND, &pproc, sender, index);
            if (NULL != info) {
                PMIX_INFO_FREE(info, ninfo);
            }
            if (NULL != key) {
                free(key);
            }
            return;
        }
        /* not having the jdata means that we haven't unpacked the
         * the launch message for this job yet - this is a race
         * condition, so just log the request and we will fill
         * it later */
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dmdx:recv request cannot find job object - delaying",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        req = PMIX_NEW(prte_pmix_server_req_t);
        pmix_asprintf(&req->operation, "DMDX: %s:%d", __FILE__, __LINE__);
        req->proxy = *sender;
        memcpy(&req->tproc, &pproc, sizeof(pmix_proc_t));
        /* this array was unpacked off the wire, so it is ours to free -
         * unlike the one a local client's dmodex borrows from PMIx, which
         * is why the destructor frees only what "copy" claims */
        req->copy = true;
        req->info = info;
        req->ninfo = ninfo;
        if (NULL != key) {
            req->key = key;
            key = NULL;
        }
        /* store THEIR index to the request */
        req->remote_index = index;
        /* store it in my remote reqs, assigning the index in that array
         * to the req->local_index as this is MY index to the request */
        req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.remote_reqs, req);

        /* setup the cycle timer so we periodically wake up and try again */
        prte_event_evtimer_set(prte_event_base, &req->cycle, dmdx_check, req);
        req->cycle_active = true;
        PMIX_POST_OBJECT(req);
        tv.tv_sec = 2;
        prte_event_evtimer_add(&req->cycle, &tv);

        /* if they asked for a timeout, then set that too - arm it on the
         * request's own event, NOT on the retry cycle: adding to the cycle
         * would re-arm the 2-second retry with the timeout interval and
         * leave the timeout itself unarmed, so the request would never
         * time out */
        if (0 < timeout) {
            prte_event_evtimer_set(prte_event_base, &req->ev, timeout_cbfunc, req);
            req->event_active = true;
            PMIX_POST_OBJECT(req);
            tv.tv_sec = timeout;
            prte_event_evtimer_add(&req->ev, &tv);
        }
        return;
    }

    /* we know about this job - look for the proc */
    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, pproc.rank);
    if (NULL == proc) {
        /* this is truly an error, so notify the sender */
        send_error(PRTE_ERR_NOT_FOUND, &pproc, sender, index);
        if (NULL != info) {
            PMIX_INFO_FREE(info, ninfo);
        }
        if (NULL != key) {
            free(key);
        }
        return;
    }
    if (!PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_LOCAL)) {
        /* send back an error - they obviously have made a mistake */
        send_error(PRTE_ERR_NOT_FOUND, &pproc, sender, index);
        if (NULL != info) {
            PMIX_INFO_FREE(info, ninfo);
        }
        if (NULL != key) {
            free(key);
        }
        return;
    }

    /* If what they are asking for is something this DVM decided when it
     * mapped the job, answer it out of the job object and do not go near our
     * PMIx server.  We host this proc - the check above says so - so we hold
     * the placement and the binding, and neither of them is data the process
     * publishes. */
    if (answer_from_job(jdata, proc, &pproc, key, info, ninfo, sender, index)) {
        if (NULL != info) {
            PMIX_INFO_FREE(info, ninfo);
        }
        free(key);
        return;
    }

    if (NULL != key) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dmdx:recv checking for key %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), key);
        /* see if we have it */
        if (PMIX_SUCCESS != PMIx_Get(&pproc, key, info, ninfo, &pval) &&
            !prte_pmix_server_proc_has_left(proc)) {
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s dmdx:recv key %s not found - delaying",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), key);
            /* we don't - wait for awhile */
            req = PMIX_NEW(prte_pmix_server_req_t);
            pmix_asprintf(&req->operation, "DMDX: %s:%d", __FILE__, __LINE__);
            req->proxy = *sender;
            memcpy(&req->tproc, &pproc, sizeof(pmix_proc_t));
            req->copy = true;  // unpacked here, so ours to free
            req->info = info;
            req->ninfo = ninfo;
            req->key = key;
            key = NULL;
            req->remote_index = index;
            /* store it in my remote reqs, assigning the index in that array
             * to the req->local_index as this is MY index to the request */
            req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.remote_reqs, req);

            /* setup the cycle timer so we periodically wake up and try again */
            prte_event_evtimer_set(prte_event_base, &req->cycle, dmdx_check, req);
            req->cycle_active = true;
            PMIX_POST_OBJECT(req);
            tv.tv_sec = 2;
            prte_event_evtimer_add(&req->cycle, &tv);

            /* if they asked for a timeout, then set that too */
            if (0 < timeout) {
                prte_event_evtimer_set(prte_event_base, &req->ev, timeout_cbfunc, req);
                req->event_active = true;
                PMIX_POST_OBJECT(req);
                tv.tv_sec = timeout;
                prte_event_evtimer_add(&req->ev, &tv);
            }
            return;
        }
        /* go get the payload */
        if (NULL != pval) {
            PMIX_VALUE_RELEASE(pval);
        }
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dmdx:recv asking our PMIx server for key %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), key);
    }

    if (NULL != key) {
        free(key);
        key = NULL;
    }

    /* track the request since the call down to the PMIx server
     * is asynchronous */
    req = PMIX_NEW(prte_pmix_server_req_t);
    pmix_asprintf(&req->operation, "DMDX: %s:%d", __FILE__, __LINE__);
    req->proxy = *sender;
    memcpy(&req->tproc, &pproc, sizeof(pmix_proc_t));
    req->copy = true;  // unpacked here, so ours to free
    req->info = info;
    req->ninfo = ninfo;
    req->remote_index = index;
    /* store it in my remote reqs, assigning the index in that array
     * to the req->local_index as this is MY index to the request */
    req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.remote_reqs, req);

    /* if they asked for a timeout, then set that too */
    if (0 < timeout) {
        prte_event_evtimer_set(prte_event_base, &req->ev, timeout_cbfunc, req);
        req->event_active = true;
        PMIX_POST_OBJECT(req);
        tv.tv_sec = timeout;
        prte_event_evtimer_add(&req->ev, &tv);
    }

    /* ask our local PMIx server for the data */
    /* naming the requester the requesting server named, so our PMIx
     * server can check it may have the data. The info lives on the
     * request until modex_resp */
    req->inprogress = true;
#if PRTE_PMIX_HAVE_DMODEX_REQUEST2
    prc = PMIx_server_dmodex_request2(&pproc, req->info, req->ninfo, modex_resp, req);
#else
    prc = PMIx_server_dmodex_request(&pproc, modex_resp, req);
#endif
    if (PMIX_SUCCESS != prc) {
        PMIX_ERROR_LOG(prc);
        if (req->event_active) {
            /* delete the timeout event */
            prte_event_del(&req->ev);
        }
        if (req->cycle_active) {
            prte_event_del(&req->cycle);
        }
        req->inprogress = false;
        pmix_pointer_array_set_item(&prte_pmix_server_globals.remote_reqs, req->local_index, NULL);
        rc = prte_pmix_convert_status(prc);
        send_error(rc, &pproc, sender, index);
        /* nobody holds it now - the server never took it */
        PMIX_RELEASE(req);
        return;
    }
    return;
}

typedef struct {
    pmix_object_t super;
    char *data;
    /* the payload size as it came off the wire and as the modex callback
     * takes it - a size_t at both ends, so do not narrow it here */
    size_t ndata;
} datacaddy_t;
static void dccon(datacaddy_t *p)
{
    p->data = NULL;
    p->ndata = 0;
}
static void dcdes(datacaddy_t *p)
{
    if (NULL != p->data) {
        free(p->data);
    }
}
static PMIX_CLASS_INSTANCE(datacaddy_t,
                           pmix_object_t,
                           dccon, dcdes);

static void relcbfunc(void *relcbdata)
{
    datacaddy_t *d = (datacaddy_t *) relcbdata;

    PMIX_RELEASE(d);
}

void pmix_server_dmdx_resp(int status, pmix_proc_t *sender,
                           pmix_data_buffer_t *buffer,
                           prte_rml_tag_t tg, void *cbdata)
{
    int index, n;
    int32_t cnt;
    prte_pmix_server_req_t *req, *r;
    datacaddy_t *d;
    pmix_proc_t pproc;
    size_t psz;
    pmix_status_t prc, pret;
    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s dmdx:recv response recvd from proc %s with %d bytes",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender),
                        (int) buffer->bytes_used);

    d = PMIX_NEW(datacaddy_t);

    /* unpack the status */
    cnt = 1;
    if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, &pret, &cnt, PMIX_STATUS))) {
        PMIX_ERROR_LOG(prc);
        PMIX_RELEASE(d);
        return;
    }

    /* unpack the id of the target whose info we just received */
    cnt = 1;
    if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, &pproc, &cnt, PMIX_PROC))) {
        PMIX_ERROR_LOG(prc);
        PMIX_RELEASE(d);
        return;
    }

    /* unpack our tracking index */
    cnt = 1;
    if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, &index, &cnt, PMIX_INT))) {
        PMIX_ERROR_LOG(prc);
        PMIX_RELEASE(d);
        return;
    }

    /* Unload the remainder of the buffer.  We know which request this
     * answers by now, so a failure here is reported to it rather than
     * dropped: returning in silence leaves the client that asked blocked
     * in PMIx_Get with nothing left to wake it. */
    if (PMIX_SUCCESS == pret) {
        cnt = 1;
        if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, &psz, &cnt, PMIX_SIZE))) {
            PMIX_ERROR_LOG(prc);
            pret = prc;
            psz = 0;
        }
        if (PMIX_SUCCESS == pret && !prte_pmix_count_fits(buffer, psz)) {
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            pret = PMIX_ERR_BAD_PARAM;
            psz = 0;
        }
        if (PMIX_SUCCESS == pret && 0 < psz) {
            d->data = (char *) malloc(psz);
            if (NULL == d->data) {
                PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                pret = PMIX_ERR_NOMEM;
            } else {
                d->ndata = psz;
                cnt = psz;
                if (PMIX_SUCCESS != (prc = PMIx_Data_unpack(NULL, buffer, d->data, &cnt, PMIX_BYTE))) {
                    PMIX_ERROR_LOG(prc);
                    free(d->data);
                    d->data = NULL;
                    d->ndata = 0;
                    pret = prc;
                }
            }
        }
    }

    /* get the request out of the tracking array */
    req = (prte_pmix_server_req_t*)pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, index);
    /* The index arrived on the wire, and the slot it names is reused the
     * moment its previous occupant is retired - so a response that crossed
     * with a retirement can name a live request of an entirely different
     * kind.  local_reqs holds the scheduler relays too, and completing one
     * of those here would retire it without answering the daemon waiting on
     * it.  mdxcbfunc is the discriminator: PRTE_DMX_REQ is the only thing
     * that builds a direct-modex request and it always sets one, and no
     * other operation sets it at all. */
    if (NULL != req && NULL == req->mdxcbfunc) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s dmdx response for index %d found a %s request - dropping it",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), index,
                            (NULL == req->operation) ? "non-modex" : req->operation);
        req = NULL;
    }
    if (NULL == req) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "REQ WAS NULL IN ARRAY INDEX %d",
                            index);
        PMIX_RELEASE(d);
        return;
    }

    /* see if the same requester was also waiting for data from this target -
     * dmodex_req() parks only those behind another. Do so before answering
     * the request itself: its info names the requester, and is PMIx's to
     * free once it has the answer */
    for (n = 0; n < prte_pmix_server_globals.local_reqs.size; n++) {
        r = (prte_pmix_server_req_t*)pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, n);
        if (NULL == r || r == req) {
            continue;
        }
        /* Only a direct-modex request can be waiting on this answer, and
         * mdxcbfunc is what says one is: PRTE_DMX_REQ is the sole builder
         * of them and always sets it, while nothing else does.  Everything
         * else in local_reqs is matched here purely by accident of tproc
         * and would be retired without ever being answered.
         *
         * Two different kinds of entry get caught without this test.  The
         * operations that name no target at all - monitor, publish/lookup,
         * spawn, tool connection - carry the {"", PMIX_RANK_INVALID}
         * sentinel, and an empty nspace is PMIx's wildcard, so they match
         * every namespace.  Worse, the scheduler relays - allocate,
         * session control, group context id - deliberately record the
         * REQUESTING proc in tproc, which is a real identity that sails
         * past a sentinel check: a job-level fetch (rank WILDCARD) for the
         * requestor's own namespace covers it, and the relayed request is
         * released while the daemon that sent it, and its client, wait for
         * the life of the DVM.  For allocate and session control that
         * release is also one of three on an object built to take two. */
        if (NULL == r->mdxcbfunc || PMIX_NSPACE_INVALID(r->tproc.nspace)) {
            continue;
        }
        if (prte_pmix_server_same_target(&r->tproc, &pproc) &&
            prte_pmix_server_same_requester(r->info, r->ninfo, req->info, req->ninfo)) {
            PMIX_RETAIN(d);
            r->mdxcbfunc(pret, d->data, d->ndata, r->cbdata, relcbfunc, d);
            pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, n, NULL);
            PMIX_RELEASE(r);
        }
    }

    /* return the returned data to the requestor */
    PMIX_RETAIN(d);
    req->mdxcbfunc(pret, d->data, d->ndata, req->cbdata, relcbfunc, d);
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, index, NULL);
    PMIX_RELEASE(req);
    PMIX_RELEASE(d); // maintain accounting
}

/* Is this the very same target? Not PMIX_CHECK_PROCID, which takes a wildcard
 * rank for every rank: a request for a job's own data is not answered by what
 * comes back for one of its processes, nor the other way round. */
bool prte_pmix_server_same_target(const pmix_proc_t *a, const pmix_proc_t *b)
{
    return a->rank == b->rank && PMIX_CHECK_NSPACE(a->nspace, b->nspace);
}

/* These daemons are gone. What was asked of them for a process's data, and
 * whoever waits on that answer, will not hear from them. */
void prte_pmix_server_dmdx_daemons_lost(const pmix_rank_t *failed, size_t nfailed)
{
    prte_pmix_server_req_t *req;
    size_t i;
    int n;

    for (n = 0; n < prte_pmix_server_globals.local_reqs.size; n++) {
        req = prte_pmix_server_req_find(n, PRTE_PMIX_SERVER_REQ_DMODEX);
        if (NULL == req || PMIX_RANK_VALID < req->proxy.rank) {
            continue;
        }
        for (i = 0; i < nfailed; i++) {
            if (failed[i] == req->proxy.rank) {
                break;
            }
        }
        if (i == nfailed) {
            continue;
        }
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s DMODX REQ FOR %s:%u - ITS DAEMON %u IS GONE",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            req->tproc.nspace, req->tproc.rank, req->proxy.rank);
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, n, NULL);
        req->mdxcbfunc(PMIX_ERR_UNREACH, NULL, 0, req->cbdata, NULL, NULL);
        PMIX_RELEASE(req);
    }
}

static void _log_resp(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    pmix_data_buffer_t *buf;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);

    PMIX_DATA_BUFFER_CREATE(buf);

    // pack the requestors index
    rc = PMIx_Data_pack(NULL, buf, &req->remote_index, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto done;
    }

    // pack the operation's status
    rc = PMIx_Data_pack(NULL, buf, &req->pstatus, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto done;
    }

    /* send the result to the requestor */
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "Logging response %s sent to daemon %u",
                        PMIx_Error_string(req->pstatus), req->proxy.rank);

    PRTE_RML_RELIABLE_SEND(rc, req->proxy.rank, buf,
                  PRTE_RML_TAG_LOGGING_RESP);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }

done:
    PMIX_RELEASE(req);
}

static void log_cbfunc(pmix_status_t status, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "Logging callback called");

    if (PMIX_SUCCESS != status && PMIX_OPERATION_SUCCEEDED != status) {
        pmix_output(prte_pmix_server_globals.output, "LOG FAILED");
    }
    if (PMIX_OPERATION_SUCCEEDED == status) {
        req->pstatus = PMIX_SUCCESS;
    } else {
        req->pstatus = status;
    }

    /* the PMIx library invokes this on its progress thread, so we
     * must shift to our event base before responding over the RML */
    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, _log_resp, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
}


static void pmix_server_log(int status, pmix_proc_t *sender,
                            pmix_data_buffer_t *buffer,
                            prte_rml_tag_t tg, void *cbdata)
{
    int rc;
    int32_t cnt;
    size_t ndirs;
    prte_pmix_server_req_t *req = NULL;
    pmix_proc_t source;
    prte_job_t *jdata;
    bool noagg;
    bool flag;
    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "Logging info relayed by %s",
                        PRTE_NAME_PRINT(sender));

    req = PMIX_NEW(prte_pmix_server_req_t);
    memcpy(&req->proxy, sender, sizeof(pmix_proc_t));
    // unpack the requestor's local index - this is our remote_index
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &req->remote_index, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto respond;
    }

    /* unpack the source of the request */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &source, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto respond;
    }
    /* look up the job for this source */
    jdata = prte_get_job_data_object(source.nspace);
    if (NULL == jdata) {
        /* should never happen */
        PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
        rc = PMIX_ERR_NOT_FOUND;
        goto respond;
    }
    noagg = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_NOAGG_HELP);

    /* unpack the number of info */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &req->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto respond;
    }
    if (!prte_pmix_count_fits_type(buffer, req->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto respond;
    }
    if (0 < req->ninfo) {
        req->copy = true;
        PMIX_INFO_CREATE(req->info, req->ninfo);
        cnt = req->ninfo;
        rc = PMIx_Data_unpack(NULL, buffer, req->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto respond;
        }
    }

    /* unpack the number of directives */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ndirs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto respond;
    }
    if (!prte_pmix_count_fits_type(buffer, ndirs, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto respond;
    }

    /* if we are not going to aggregate, then indicate so */
    if (noagg) {
        req->ndirs = ndirs + 3;
    } else {
        req->ndirs = ndirs + 2;  // need to locally add two directives
    }
    PMIX_INFO_CREATE(req->directives, req->ndirs);
    req->dircopy = true;
    if (0 < ndirs) {
        cnt = ndirs;
        rc = PMIx_Data_unpack(NULL, buffer, req->directives, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto respond;
        }
    }

    /* indicate that only ONE PMIx log component should handle this request */
    PMIX_INFO_LOAD(&req->directives[ndirs], PMIX_LOG_ONCE, NULL, PMIX_BOOL);
    /* protect against infinite loop should the PMIx server push
     * this back up to us */
    PMIX_INFO_LOAD(&req->directives[ndirs+1], "prte.log.noloop", NULL, PMIX_BOOL);
    if (noagg) {
        flag = false;
        PMIX_INFO_LOAD(&req->directives[ndirs+2], PMIX_LOG_AGG, &flag, PMIX_BOOL);
    }

    /* pass the array down to be logged */
    rc = PMIx_Log_nb(req->info, req->ninfo, req->directives, req->ndirs, log_cbfunc, req);

respond:
    if (PMIX_SUCCESS != rc) {
        // callback fn will not be called - send a message to the requestor
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            rc = PMIX_SUCCESS;
        }
        log_cbfunc(rc, req); // will clear memory
    }
}

/* Caddy carrying an allocation result from the PMIx progress thread over to
 * the PRRTE progress thread.
 *
 * send_alloc_resp below can be invoked on the PMIx progress thread (e.g. as
 * the callback from PMIx_Session_control), and the golden rule for such a
 * callback is that it captures its arguments and posts an event, nothing more:
 * a prte_pmix_server_req_t is a PRRTE object owned by the PRRTE progress
 * thread, so recording the result on it there - let alone freeing the array it
 * was carrying - is a cross-thread write. This caddy is the capture buffer;
 * every mutation of the request happens in the shifted handler.
 *
 * It holds a reference on the request so it cannot be reclaimed underneath the
 * shift, and carries PMIx's release callback because the result array stays
 * valid only until that is invoked. */
typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    prte_pmix_server_req_t *req;
    pmix_status_t status;
    pmix_info_t *info;
    size_t ninfo;
    pmix_release_cbfunc_t rel;
    void *relcbdata;
} prte_alloc_resp_caddy_t;

static void arcon(prte_alloc_resp_caddy_t *p)
{
    p->req = NULL;
    p->status = PMIX_SUCCESS;
    p->info = NULL;
    p->ninfo = 0;
    p->rel = NULL;
    p->relcbdata = NULL;
}
static void ardes(prte_alloc_resp_caddy_t *p)
{
    if (NULL != p->req) {
        PMIX_RELEASE(p->req);
    }
}
static PMIX_CLASS_INSTANCE(prte_alloc_resp_caddy_t, pmix_object_t, arcon, ardes);

/* alloc callback to send the results to the requesting daemon.
 * Runs on the PRRTE progress thread. */
static void _send_alloc_resp(int sd, short args, void *cbdata)
{
    prte_alloc_resp_caddy_t *cd = (prte_alloc_resp_caddy_t*)cbdata;
    prte_pmix_server_req_t *req = cd->req;
    pmix_data_buffer_t *buf;
    pmix_status_t rc;
    bool own_info = (cd->info == req->info);
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* now safe to touch the request: record the result on it. Beware that some
     * callers pass the request's OWN info array back as the result (the RAS
     * base does) - do not free it in that case */
    req->pstatus = cd->status;
    if (req->copy && NULL != req->info && !own_info) {
        PMIX_INFO_FREE(req->info, req->ninfo);
        req->copy = false;
    }
    req->info = cd->info;
    req->ninfo = cd->ninfo;

    /* pack the status */
    PMIX_DATA_BUFFER_CREATE(buf);
    if (PMIX_SUCCESS != (rc = PMIx_Data_pack(NULL, buf, &req->pstatus, 1, PMIX_STATUS))) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto cleanup;
    }

    /* pack the remote daemon's request index */
    if (PMIX_SUCCESS != (rc = PMIx_Data_pack(NULL, buf, &req->remote_index, 1, PMIX_INT))) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto cleanup;
    }

    /* pack any provided info */
    if (PMIX_SUCCESS != (rc = PMIx_Data_pack(NULL, buf, &req->ninfo, 1, PMIX_SIZE))) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto cleanup;
    }

    if (0 < req->ninfo) {
        if (PMIX_SUCCESS != (rc = PMIx_Data_pack(NULL, buf, req->info, req->ninfo, PMIX_INFO))) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            goto cleanup;
        }
    }

    /* send the response */
    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s sending sched response to %s for their req %d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_NAME_PRINT(&req->proxy), req->remote_index);
    PRTE_RML_RELIABLE_SEND(rc, req->proxy.rank, buf, PRTE_RML_TAG_SCHED_RESP);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }

cleanup:
    /* Call the provided callback function. Every exit path comes through here:
     * a pack failure used to return early, leaking the request and never
     * releasing the results back to PMIx. */
    if (NULL != cd->rel) {
        cd->rel(cd->relcbdata);
    }
    if (!own_info) {
        /* the results were theirs, and have gone back to them */
        req->info = NULL;
        req->ninfo = 0;
    }

    /* Release the server op request data. The slot is another request's as
     * soon as it is let go, so forget it: "rel" may come back to clear it */
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
    req->local_index = -1;
    PMIX_RELEASE(req);
    PMIX_RELEASE(cd);
}

/* Run a relayed session-control directive on the progress thread.
 *
 * pmix_server_sched() is an RML RECEIVE callback, and serving a session
 * control means driving the PLM and xcasting daemon commands - work that
 * re-enters the RML to send while we are still inside its dispatch. The
 * allocation branch of that same handler posts an event to reach
 * prte_ras_base_modify for exactly this reason; do the same here rather than
 * calling inline, which wedged the master's event loop outright. */
static void _relayed_session_ctrl(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);
    prte_pmix_server_session_ctrl_local(req);
}

/* Pass a relayed resource-block definition on to the scheduler from the
 * progress thread: doing so may attach to the scheduler, which is no work for
 * an RML receive callback, so it is posted like the branches above */
static void _relayed_resblk(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);
    prte_pmix_server_resource_block_forward(req);
}

static void send_alloc_resp(pmix_status_t status,
                            pmix_info_t info[], size_t ninfo,
                            void *cbdata,
                            pmix_release_cbfunc_t release_fn,
                            void *release_cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t*)cbdata;
    prte_alloc_resp_caddy_t *cd;

    /* GOLDEN RULE: this can be invoked on the PMIx progress thread, so capture
     * the result and post it - touch no PRRTE state here. */
    cd = PMIX_NEW(prte_alloc_resp_caddy_t);
    if (NULL == cd) {
        /* nothing we can do but hand the results back */
        if (NULL != release_fn) {
            release_fn(release_cbdata);
        }
        return;
    }
    PMIX_RETAIN(req);
    cd->req = req;
    cd->status = status;
    cd->info = info;
    cd->ninfo = ninfo;
    cd->rel = release_fn;
    cd->relcbdata = release_cbdata;

    PRTE_PMIX_THREADSHIFT(cd, prte_event_base, _send_alloc_resp);
}

/* Answer a relayed scheduler request that we could not even parse.
 *
 * The requesting daemon is holding a tracker under the index it sent us and
 * nothing else will ever complete it, so an error reply is the only thing
 * that releases its client - dropping the request in silence leaves that
 * client blocked for the life of the DVM.  The reply carries just the status
 * and the index, which is all pmix_server_alloc_request_resp() reads when
 * the status is not success. */
static void send_sched_error(pmix_proc_t *dest, int refid, pmix_status_t st)
{
    pmix_data_buffer_t *reply;
    pmix_status_t prc;
    int rc;

    PMIX_DATA_BUFFER_CREATE(reply);
    prc = PMIx_Data_pack(NULL, reply, &st, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != prc) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }
    prc = PMIx_Data_pack(NULL, reply, &refid, 1, PMIX_INT);
    if (PMIX_SUCCESS != prc) {
        PMIX_ERROR_LOG(prc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }
    PRTE_RML_RELIABLE_SEND(rc, dest->rank, reply, PRTE_RML_TAG_SCHED_RESP);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(reply);
    }
}

/* release the one-element context-id result once it has been packed */
static void ctxid_relfn(void *cbdata)
{
    pmix_info_t *results = (pmix_info_t *) cbdata;

    PMIX_INFO_FREE(results, 1);
}

void pmix_server_sched(int status, pmix_proc_t *sender,
                       pmix_data_buffer_t *buffer,
                       prte_rml_tag_t tg, void *cbdata)
{
    pmix_status_t rc = PMIX_SUCCESS;
    uint8_t cmd;
    int32_t cnt;
    size_t ninfo = 0;
    pmix_alloc_directive_t allocdir;
    uint32_t sessionID;
    pmix_info_t *info = NULL, *ctxinfo;
    pmix_proc_t source;
    prte_pmix_server_req_t *req = NULL;
    size_t ctxid;
    int refid;
    pmix_resource_block_directive_t rbdir = 0;
    char *block = NULL;
    pmix_resource_unit_t *units = NULL;
    size_t nunits = 0;
    pmix_proc_t *procs = NULL;
    size_t nprocs = 0;
    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    /* unpack the command */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &cmd, &cnt, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    /* unpack the reference ID for this request */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &refid, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    /* now that we have the remote refID, we can at least send
     * a reply that the remote end can understand */

    /* unpack the source of the request */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &source, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto reply;
    }
    /* Every request here was relayed by another daemon for a process
     * attached to it, and the scheduler attaches to the master alone. A
     * relayed request in the scheduler's namespace therefore comes from
     * something else under its name, and the scheduler's authority is never
     * taken from one. */
    if (prte_pmix_server_scheduler_nspace(source.nspace)) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s refusing a request %s relayed in the scheduler's name %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender),
                            PRTE_NAME_PRINT(&source));
        rc = PMIX_ERR_NO_PERMISSIONS;
        goto reply;
    }

    if (PRTE_PMIX_ALLOC_REQ == cmd) {
        /* allocation request - unpack the directive */
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &allocdir, &cnt, PMIX_ALLOC_DIRECTIVE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto reply;
        }
    } else if (PRTE_PMIX_SESSION_CTRL == cmd) {
        /* session control request */
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &sessionID, &cnt, PMIX_UINT32);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto reply;
        }
    } else if (PRTE_PMIX_RESBLK == cmd) {
        /* a resource-block definition: the directive, the block's name and
         * its units - see the matching pack in prte_server_send_request() */
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &rbdir, &cnt, PMIX_RESBLOCK_DIRECTIVE);
        if (PMIX_SUCCESS == rc) {
            cnt = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &block, &cnt, PMIX_STRING);
        }
        if (PMIX_SUCCESS == rc && NULL == block) {
            rc = PMIX_ERR_BAD_PARAM;
        }
        if (PMIX_SUCCESS == rc) {
            cnt = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &nunits, &cnt, PMIX_SIZE);
        }
        if (PMIX_SUCCESS == rc && !prte_pmix_count_fits(buffer, nunits)) {
            rc = PMIX_ERR_BAD_PARAM;
        }
        if (PMIX_SUCCESS == rc && 0 < nunits) {
            units = PMIx_Resource_unit_create(nunits);
            if (NULL == units) {
                rc = PMIX_ERR_NOMEM;
            } else {
                cnt = (int32_t) nunits;
                rc = PMIx_Data_unpack(NULL, buffer, units, &cnt, PMIX_RESOURCE_UNIT);
            }
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto reply;
        }
    } else if (PRTE_PMIX_PSET == cmd) {
        /* a process set to define or delete: the targets of the request */
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &nprocs, &cnt, PMIX_SIZE);
        if (PMIX_SUCCESS == rc && !prte_pmix_count_fits(buffer, nprocs)) {
            nprocs = 0;
            rc = PMIX_ERR_BAD_PARAM;
        }
        if (PMIX_SUCCESS == rc && 0 < nprocs) {
            procs = PMIx_Proc_create(nprocs);
            if (NULL == procs) {
                rc = PMIX_ERR_NOMEM;
            } else {
                cnt = (int32_t) nprocs;
                rc = PMIx_Data_unpack(NULL, buffer, procs, &cnt, PMIX_PROC);
            }
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto reply;
        }
    }
    /* a group context-id request carries no field of its own - see the
     * matching pack in prte_server_send_request() */

    /* unpack the number of info */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto reply;
    }
    if (!prte_pmix_count_fits_type(buffer, ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto reply;
    }

    /* Need to add the requestor's ID to the info array, so allocate one
     * extra slot for it.  Note that ninfo must then be advanced to cover
     * that slot: it is both the count we hand downstream (the requestor
     * entry is the whole point of the expansion) and the count the request
     * destructor frees with. */
    if (0 < ninfo) {
        PMIX_INFO_CREATE(info, ninfo+1);
        cnt = ninfo;
        rc = PMIx_Data_unpack(NULL, buffer, info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_INFO_FREE(info, ninfo+1);
            goto reply;
        }
    } else {
        PMIX_INFO_CREATE(info, 1);
    }
    PMIX_INFO_LOAD(&info[ninfo], PMIX_REQUESTOR, &source, PMIX_PROC);
    ++ninfo;

    if (PRTE_PMIX_GROUP_CTXID == cmd) {
        /* A group formed by PMIx_Group_invite has no collective through which
         * to ask for a context id, so its leader asks through job control -
         * which lands on whichever daemon hosts the leader. The pool lives
         * only here on the master, so that daemon relayed it to us. Mint one
         * and answer; there is nothing asynchronous about it. */
        req = PMIX_NEW(prte_pmix_server_req_t);
        pmix_asprintf(&req->operation, "GROUPCTXID");
        req->remote_index = refid;
        req->copy = true;
        req->info = info;
        req->ninfo = ninfo;
        PMIX_PROC_LOAD(&req->proxy, sender->nspace, sender->rank);
        PMIX_PROC_LOAD(&req->tproc, source.nspace, source.rank);
        /* as on the session-control branch below, being on the tracker array
         * is not a reference - send_alloc_resp takes the second one that its
         * two releases consume */
        prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);
        req->infocbfunc = send_alloc_resp;
        req->cbdata = req;
        rc = prte_grpcomm_assign_context_id(&ctxid);
        if (PRTE_SUCCESS != rc) {
            send_alloc_resp(prte_pmix_convert_rc(rc), NULL, 0, req, NULL, NULL);
            return;
        }
        PMIX_INFO_CREATE(ctxinfo, 1);
        if (NULL == ctxinfo) {
            send_alloc_resp(PMIX_ERR_NOMEM, NULL, 0, req, NULL, NULL);
            return;
        }
        PMIX_INFO_LOAD(&ctxinfo[0], PMIX_GROUP_CONTEXT_ID, &ctxid, PMIX_SIZE);
        /* the reply is packed after a thread shift, so the array is handed
         * over with a release function rather than freed here */
        send_alloc_resp(PMIX_SUCCESS, ctxinfo, 1, req, ctxid_relfn, ctxinfo);
        return;
    }

    if (PRTE_PMIX_PSET == cmd) {
        req = PMIX_NEW(prte_pmix_server_req_t);
        pmix_asprintf(&req->operation, "PSET");
        req->procs = procs;
        req->nprocs = nprocs;
        req->remote_index = refid;
        req->copy = true;
        req->info = info;
        req->ninfo = ninfo;
        PMIX_PROC_LOAD(&req->proxy, sender->nspace, sender->rank);
        PMIX_PROC_LOAD(&req->tproc, source.nspace, source.rank);
        prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);
        req->infocbfunc = send_alloc_resp;
        req->cbdata = req;
        rc = prte_pmix_server_pset_request(req);
        if (PMIX_SUCCESS != rc) {
            send_alloc_resp(rc, NULL, 0, req, NULL, NULL);
        }
        return;
    }

    if (PRTE_PMIX_RESBLK == cmd) {
        req = PMIX_NEW(prte_pmix_server_req_t);
        pmix_asprintf(&req->operation, "RESOURCE BLOCK: %s %s",
                      PMIx_Resource_block_directive_string(rbdir), block);
        req->rbdir = rbdir;
        req->block = block;
        block = NULL;
        req->units = units;
        req->nunits = nunits;
        units = NULL;
        req->remote_index = refid;
        req->copy = true;
        req->info = info;
        req->ninfo = ninfo;
        PMIX_PROC_LOAD(&req->proxy, sender->nspace, sender->rank);
        PMIX_PROC_LOAD(&req->tproc, source.nspace, source.rank);
        /* answered through send_alloc_resp, which takes the reference the
         * request was created with - so, as on the session-control branch
         * below, no extra retain */
        prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);
        req->infocbfunc = send_alloc_resp;
        req->cbdata = req;
        prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, _relayed_resblk, req);
        PMIX_POST_OBJECT(req);
        prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
        return;
    }

    if (PRTE_PMIX_ALLOC_REQ == cmd) {
        req = PMIX_NEW(prte_pmix_server_req_t);
        pmix_asprintf(&req->operation, "ALLOCATE: %s",
                      PMIx_Alloc_directive_string(allocdir));
        req->allocdir = allocdir;
        req->remote_index = refid;
        req->copy = true;
        req->info = info;
        req->ninfo = ninfo;
        /* a client's PMIx_Allocation_request, relayed by its daemon */
        req->answer_when_queued = true;
        PMIX_PROC_LOAD(&req->proxy, sender->nspace, sender->rank);
        PMIX_PROC_LOAD(&req->tproc, source.nspace, source.rank);
        /* add this request to our local request tracker array. The
         * extra retain balances the TWO releases that fire when the
         * RAS completes this relayed request: it invokes
         * send_alloc_resp as the callback, whose cleanup tail
         * releases the req, AND hands it prte_pmix_server_req_release
         * as the release callback, which releases it again */
        PMIX_RETAIN(req);
        prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);
        // point to the proper callback function
        req->infocbfunc = send_alloc_resp;
        req->cbdata = req;  // so the callback function finds it correctly
        // pass this to the RAS framework for handling
        prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, prte_ras_base_modify, req);
        PMIX_POST_OBJECT(req);
        prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
        return;
    }

    // session control request

    req = PMIX_NEW(prte_pmix_server_req_t);
    pmix_asprintf(&req->operation, "SESSIONCTRL: %u", sessionID);
    req->sessionID = sessionID;
    req->remote_index = refid;
    req->copy = true;
    req->info = info;
    req->ninfo = ninfo;
    PMIX_PROC_LOAD(&req->proxy, sender->nspace, sender->rank);
    PMIX_PROC_LOAD(&req->tproc, source.nspace, source.rank);
    /* add this request to our local request tracker array. Unlike
     * the allocation branch above, do NOT retain here - only the
     * cleanup tail of send_alloc_resp releases this req (the
     * release callback on this path belongs to the PMIx library),
     * so an extra retain would leak it */
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);
    req->infocbfunc = send_alloc_resp;
    req->cbdata = req;

    /* see whether a scheduler is available to us - this is allowed to fail,
     * since a DVM running without one is its own authority over its sessions */
    rc = prte_pmix_set_scheduler();

    /* A request is executed here when there is no scheduler to defer to,
     * and passed to the scheduler otherwise. This is the decision
     * pass_request() makes for a request that arrives at the master
     * directly, so the same request is served or refused alike whichever
     * daemon the caller is attached to - except that a relayed request is
     * never the scheduler's own (see above), which pass_request() serves
     * here. */
    if (PMIX_SUCCESS != rc) {
        /* Hand it to the progress thread; it takes over the request from
         * there, answering through send_alloc_resp.
         *
         * Take the extra reference the allocation branch above takes, and for
         * the same reason: completing through send_alloc_resp consumes TWO
         * releases - the explicit one in _send_alloc_resp and the one its
         * caddy's destructor performs - whereas the answering side here
         * (answer_request) drops only the reference the request was created
         * with. Without this the last release runs the destructor while the
         * object lock is held, and the DVM master deadlocks against itself. */
        PMIX_RETAIN(req);
        prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE,
                       _relayed_session_ctrl, req);
        PMIX_POST_OBJECT(req);
        prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
        return;
    }

    rc = prte_pmix_server_session_to_scheduler(req, send_alloc_resp);
    if (PMIX_SUCCESS != rc) {
        goto reply;
    }
    return;

reply:
    if (NULL == req) {
        /* We never got far enough to build a tracker, but every path that
         * arrives here has already unpacked the requestor's index - so we
         * can still answer, and must: the daemon that relayed this to us is
         * holding a request under that index on behalf of a blocked client. */
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s unable to parse relayed scheduler command from %s: %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender),
                            PMIx_Error_string(rc));
        send_sched_error(sender, refid, rc);
        if (0 < ninfo) {
            PMIX_INFO_FREE(info, ninfo);
        }
        free(block);
        if (NULL != units) {
            PMIx_Resource_unit_free(units, nunits);
        }
        if (NULL != procs) {
            PMIx_Proc_free(procs, nprocs);
        }
    } else {
        /* send an error response */
        send_alloc_resp(rc, NULL, 0, req, NULL, NULL);
    }
    return;

}

int pmix_server_cache_job_info(prte_job_t *jdata, pmix_info_t *info)
{
    prte_info_item_t *kv;
    pmix_list_t *cache;

    /* cache for inclusion with job info at registration */
    kv = PMIX_NEW(prte_info_item_t);
    PMIX_INFO_XFER(&kv->info, info);
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE,
                           (void **) &cache, PMIX_POINTER)) {
        pmix_list_append(cache, &kv->super);
    } else {
        cache = PMIX_NEW(pmix_list_t);
        pmix_list_append(cache, &kv->super);
        prte_set_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE, PRTE_ATTR_GLOBAL,
                           (void *) cache, PMIX_POINTER);

    }
    return 0;
}

/****    INSTANTIATE LOCAL OBJECTS    ****/
static void opcon(prte_pmix_server_op_caddy_t *p)
{
    /* PMIX_NEW mallocs and does not zero, so a member this constructor
     * skips is whatever the previous occupant of the block left there -
     * the same trap rqcon() below documents for the request tracker.
     * Every member gets a value here, including the ones only one or two
     * paths use, because the caddy is a union of everything any operation
     * needs and a handler cannot tell which of them its creator set. */
    p->status = PMIX_SUCCESS;
    p->codes = NULL;
    p->ncodes = 0;
    /* the sentinel rather than a zeroed identity: zero is rank 0, which is
     * a real rank, and an empty nspace is PMIx's wildcard - so a caddy whose
     * creator never named a proc would compare equal to a live one under
     * PMIX_CHECK_PROCID.  rqcon() uses the same sentinel for the request
     * tracker's proc fields, for the same reason. */
    p->proc = *PRTE_NAME_INVALID;
    p->msg = NULL;
    memset(&p->proct, 0, sizeof(pmix_proc_t));
    p->procs = NULL;
    p->nprocs = 0;
    p->channels = 0;
    p->range = PMIX_RANGE_UNDEF;
    p->flag = false;
    p->eprocs = NULL;
    p->neprocs = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->directives = NULL;
    p->ndirs = 0;
    p->apps = NULL;
    p->napps = 0;
    p->queries = NULL;
    p->nqueries = 0;
    p->cbfunc = NULL;
    p->infocbfunc = NULL;
    p->toolcbfunc = NULL;
    p->spcbfunc = NULL;
    p->evcbfunc = NULL;
    p->cbdata = NULL;
    p->server_object = NULL;
}
PMIX_CLASS_INSTANCE(prte_pmix_server_op_caddy_t,
                    pmix_object_t,
                    opcon, NULL);

static void _req_release(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);
    if (0 <= req->local_index) {
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        req->local_index = -1;
    }
    PMIX_RELEASE(req);
}

void prte_pmix_server_req_release(void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;

    /* this is invoked on the PMIx progress thread, so we must
     * shift to our event base before touching the global
     * request array */
    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, _req_release, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
}

int prte_pmix_server_req_track(prte_pmix_server_req_t *req,
                               prte_pmix_server_req_kind_t kind)
{
    req->kind = kind;
    req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.local_reqs, req);
    return req->local_index;
}

prte_pmix_server_req_t *prte_pmix_server_req_find(int room, prte_pmix_server_req_kind_t kind)
{
    prte_pmix_server_req_t *req;

    if (0 > room || PRTE_PMIX_SERVER_REQ_UNKNOWN == kind) {
        return NULL;
    }
    req = (prte_pmix_server_req_t *) pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs,
                                                                 room);
    if (NULL == req || kind != req->kind) {
        return NULL;
    }
    return req;
}

static void rqcon(prte_pmix_server_req_t *p)
{
    p->kind = PRTE_PMIX_SERVER_REQ_UNKNOWN;
    p->event_active = false;
    p->cycle_active = false;
    p->job_waits = 0;
    p->inprogress = false;
    p->timed_out = false;
    p->operation = NULL;
    p->cmdline = NULL;
    p->key = NULL;
    p->status = PRTE_SUCCESS;
    p->pstatus = PMIX_SUCCESS;
    p->flag = true;
    p->launcher = false;
    p->scheduler = false;
    p->copy = false;
    p->dvm_held = false;
    p->answer_when_queued = false;
    p->purge = false;
    p->spawn_alloc = false;
    memset(&p->submitted, 0, sizeof(p->submitted));
    p->moncopy = false;
    p->dircopy = false;
    p->alloc_gid_named = false;
    p->local_index = -1;
    p->remote_index = -1;
    /* nobody, until the PMIx server says who - not root */
    p->uid = PRTE_INVALID_UID;
    p->gid = PRTE_INVALID_GID;
    p->pid = 0;
    p->allocdir = 0;
    p->sessionID = UINT32_MAX;
    p->rbdir = 0;
    p->block = NULL;
    p->units = NULL;
    p->nunits = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->monitor = NULL;
    p->directives = NULL;
    p->ndirs = 0;
    p->data = NULL;
    p->sz = 0;
    p->ndaemons = 0;
    p->nreported = 0;
    p->nsuccess = 0;
    /* constructed, deliberately not initialized: an empty bitmap is usable
     * and set_bit grows it from nothing, so a request that never fans out
     * pays nothing for carrying these */
    PMIX_CONSTRUCT(&p->expected_dmns, pmix_bitmap_t);
    PMIX_CONSTRUCT(&p->reported_dmns, pmix_bitmap_t);
    p->everyone = false;
    p->lacking = PMIX_SUCCESS;
    p->range = PMIX_RANGE_SESSION;
    p->proxy = *PRTE_NAME_INVALID;
    p->target = *PRTE_NAME_INVALID;
    /* PMIX_NEW mallocs - it does not zero - so a field the constructor
     * forgets is heap garbage, and this is the field almost every request
     * lookup in this directory matches on.  An operation that names no
     * target proc (monitor, publish/lookup, spawn, tool connection) leaves
     * it as we set it here, and the sentinel's empty nspace is what the
     * "does this request name a target at all" guards test for. */
    p->tproc = *PRTE_NAME_INVALID;
    p->procs = NULL;
    p->nprocs = 0;
    p->jdata = NULL;
    PMIX_DATA_BUFFER_CONSTRUCT(&p->msg);
    p->timeout = prte_pmix_server_globals.timeout;
    p->opcbfunc = NULL;
    p->mdxcbfunc = NULL;
    p->spcbfunc = NULL;
    p->lkcbfunc = NULL;
    p->rlcbfunc = NULL;
    p->toolcbfunc = NULL;
    p->infocbfunc = NULL;
    p->cbdata = NULL;
    p->rlcbdata = NULL;
    p->qcaddy = NULL;
    p->qresults = NULL;
    p->nkeys = 0;
}
static void rqdes(prte_pmix_server_req_t *p)
{
    if (NULL != p->operation) {
        free(p->operation);
    }
    if (NULL != p->procs) {
        PMIX_PROC_FREE(p->procs, p->nprocs);
    }
    if (NULL != p->info && p->copy) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (NULL != p->block) {
        free(p->block);
    }
    if (NULL != p->units) {
        PMIx_Resource_unit_free(p->units, p->nunits);
    }
    if (NULL != p->monitor && p->moncopy) {
        PMIX_INFO_FREE(p->monitor, 1);
    }
    if (NULL != p->directives && p->dircopy) {
        PMIX_INFO_FREE(p->directives, p->ndirs);
    }
    if (NULL != p->cmdline) {
        free(p->cmdline);
    }
    /* the modex payload, if we still hold one: _mdxresp frees it as it
     * packs and clears the pointer, so what survives to here is a reply
     * that was never sent */
    if (NULL != p->data) {
        free(p->data);
    }
    if (NULL != p->key) {
        free(p->key);
    }
    if (NULL != p->jdata) {
        PMIX_RELEASE(p->jdata);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&p->msg);
    PMIX_DESTRUCT(&p->expected_dmns);
    PMIX_DESTRUCT(&p->reported_dmns);
}
PMIX_CLASS_INSTANCE(prte_pmix_server_req_t,
                    pmix_list_item_t,
                    rqcon, rqdes);

static void pscon(prte_pmix_server_pset_t *p)
{
    p->name = NULL;
    p->jdata = NULL;
    p->members = NULL;
    p->num_members = 0;
}
static void psdes(prte_pmix_server_pset_t *p)
{
    if (NULL != p->name) {
        free(p->name);
    }
    if (NULL != p->jdata) {
        PMIX_RELEASE(p->jdata);
    }
    if (NULL != p->members) {
        free(p->members);
    }
}
PMIX_CLASS_INSTANCE(prte_pmix_server_pset_t,
                    pmix_list_item_t,
                    pscon, psdes);
