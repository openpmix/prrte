/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2021 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2010 Oracle and/or its affiliates.  All rights reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017-2020 IBM Corporation.  All rights reserved.
 * Copyright (c) 2017-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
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
 * Global params for PRTE
 */
#ifndef PRTE_RUNTIME_PRTE_GLOBALS_H
#define PRTE_RUNTIME_PRTE_GLOBALS_H

#include "prte_config.h"
#include "types.h"

#include <sys/types.h>
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_pointer_array.h"
#include "src/class/pmix_ring_buffer.h"
#include "src/class/pmix_value_array.h"
#include "src/event/event-internal.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/threads/pmix_threads.h"

#include "src/grpcomm/grpcomm.h"
#include "src/mca/plm/plm_types.h"
#include "src/rml/rml_types.h"
#include "src/runtime/runtime.h"
#include "src/util/attr.h"
#include "src/util/pmix_cmd_line.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"

BEGIN_C_DECLS

PRTE_EXPORT extern int prte_debug_verbosity;           /* instantiated in src/runtime/prte_init.c */
PRTE_EXPORT extern char *prte_prohibited_session_dirs; /* instantiated in src/runtime/prte_init.c */
PRTE_EXPORT extern char *prte_job_ident;           /* instantiated in src/runtime/prte_globals.c */
PRTE_EXPORT extern bool prte_execute_quiet;        /* instantiated in src/runtime/prte_globals.c */
PRTE_EXPORT extern bool prte_report_silent_errors; /* instantiated in src/runtime/prte_globals.c */
PRTE_EXPORT extern bool prte_event_base_active;    /* instantiated in src/runtime/prte_init.c */
PRTE_EXPORT extern bool prte_proc_is_bound;        /* instantiated in src/runtime/prte_init.c */
PRTE_EXPORT extern int prte_progress_thread_debug; /* instantiated in src/runtime/prte_init.c */
PRTE_EXPORT extern char *prte_tool_basename;       // argv[0] of prun or one of its symlinks
PRTE_EXPORT extern char *prte_tool_actual;         // actual tool executable
PRTE_EXPORT extern char *prte_progress_thread_cpus;
PRTE_EXPORT extern bool prte_bind_progress_thread_reqd;
PRTE_EXPORT extern bool prte_show_launch_progress;
PRTE_EXPORT extern bool prte_bootstrap_setup;
PRTE_EXPORT extern bool prte_silence_shared_fs;
PRTE_EXPORT extern pmix_show_help_file_t prte_show_help_data[];
PRTE_EXPORT extern bool prte_elastic_mode;

/**
 * Global indicating where this process was bound to at launch (will
 * be NULL if !prte_proc_is_bound)
 */
PRTE_EXPORT extern hwloc_cpuset_t
    prte_proc_applied_binding; /* instantiated in src/runtime/prte_init.c */

/* "no user recorded". uid_t/gid_t are unsigned, and (uid_t)-1 is the value
 * the setresuid family already reserves for "leave this alone", so no real
 * account can carry it. */
#define PRTE_INVALID_UID ((uid_t) -1)
#define PRTE_INVALID_GID ((gid_t) -1)

/* Shortcut for some commonly used names */
#define PRTE_NAME_WILDCARD (&prte_name_wildcard)
PRTE_EXPORT extern pmix_proc_t prte_name_wildcard; /** instantiated in src/runtime/prte_init.c */
#define PRTE_NAME_INVALID (&prte_name_invalid)
PRTE_EXPORT extern pmix_proc_t prte_name_invalid; /** instantiated in src/runtime/prte_init.c */
#define PRTE_JOBID_WILDCARD (prte_nspace_wildcard)
PRTE_EXPORT extern pmix_nspace_t
    prte_nspace_wildcard; /** instantiated in src/runtime/prte_init.c */

#define PRTE_PROC_MY_NAME   (&prte_process_info.myproc)
#define PRTE_PROC_MY_PROCID (&prte_process_info.myproc) // backward compatibility synonym

/* The job to attribute a diagnostic to: the one it is about, or our own
 * when there is no job in hand.
 *
 * prte_show_help() scopes duplicate suppression by job, so every call has
 * to name one.  Many of them sit on paths where the job object may not
 * exist yet, or where NULL means "set the DVM-wide default rather than
 * this job's value" - policy parsing takes exactly that form - so a bare
 * jdata->nspace at those sites is a crash on the error path, which is the
 * one path nobody exercises.  Evaluates its argument twice; every caller
 * passes a plain variable. */
#define PRTE_JOB_NSPACE(j) \
    ((NULL == (j)) ? PRTE_PROC_MY_NAME->nspace : (j)->nspace)

/* define a special name that point to my parent (aka the process that spawned me) */
#define PRTE_PROC_MY_PARENT (&prte_process_info.my_parent)

/* define a special name that belongs to prte master */
#define PRTE_PROC_MY_HNP (&prte_process_info.my_hnp)

/* define some types so we can store the generic
 * values and still *know* how to convert it for PMIx */
typedef int prte_status_t;
typedef uint32_t prte_proc_state_t; // assigned values in src/mca/plm/plm_types.h
#define PRTE_PROC_STATE_T PMIX_UINT32

/* define the results values for comparisons so we can change them in only one place */
#define PRTE_VALUE1_GREATER +1
#define PRTE_VALUE2_GREATER -1
#define PRTE_EQUAL          0

/* error manager callback function */
typedef void (*prte_err_cb_fn_t)(pmix_proc_t *proc, prte_proc_state_t state, void *cbdata);

/* define an object for timer events */
typedef struct {
    pmix_object_t super;
    struct timeval tv;
    prte_event_t *ev;
    void *payload;
} prte_timer_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_timer_t);

PRTE_EXPORT extern int prte_exit_status;

/* define some common keys used in PRTE */
#define PRTE_DB_DAEMON_VPID "prte.daemon.vpid"

/* Spawn directive naming nodes the DVM is to be extended across before the
 * accompanying job is launched.  This is not a PMIx attribute: PMIx has no
 * standard way to say "start a daemon on a node I already hold", and the
 * operation is deliberately weaker than PMIX_ADD_HOST - it can only name
 * nodes the allocation already contains.  The value is a string in
 * --host syntax. */
#define PRTE_ACTIVATE_HOSTS "prte.activate.hosts"

/* Spawn directive giving the directory the tool was run in, against which the
 * relative names in the app's preload directives are to be read.  The app's
 * working directory will not do: "--wdir" and "--set-cwd-to-session-dir"
 * replace it.  The value is an absolute path. */
#define PRTE_PRELOAD_DIR "prte.preload.dir"

/* Spawn directive carrying the "--xterm" value: the ranks whose output is to
 * be displayed in their own xterm window.  PMIx has no attribute for this.
 * The value is a string in prte_parse_xterm_option() syntax. */
#define PRTE_XTERM_RANKS "prte.xterm.ranks"

/* State Machine lists */
PRTE_EXPORT extern pmix_list_t prte_job_states;
PRTE_EXPORT extern pmix_list_t prte_proc_states;

/* a clean output channel without prefix */
PRTE_EXPORT extern int prte_clean_output;

#define PRTE_GLOBAL_ARRAY_BLOCK_SIZE 64
#define PRTE_GLOBAL_ARRAY_MAX_SIZE   INT_MAX

/* define a default error return code for PRTE */
#define PRTE_ERROR_DEFAULT_EXIT_CODE 1

/**
 * Define a macro for updating the prte_exit_status
 * The macro provides a convenient way of doing this
 * so that we can add thread locking at some point
 * since the prte_exit_status is a global variable.
 *
 * Ensure that we do not overwrite the exit status if it has
 * already been set to some non-zero value. If we don't make
 * this check, then different parts of the code could overwrite
 * each other's exit status in the case of abnormal termination.
 *
 * For example, if a process aborts, we would record the initial
 * exit code from the aborted process. However, subsequent processes
 * will have been aborted by signal as we kill the job. We don't want
 * the subsequent processes to overwrite the original exit code so
 * we can tell the user the exit code from the process that caused
 * the whole thing to happen.
 */
#define PRTE_UPDATE_EXIT_STATUS(newstatus)                                                     \
    do {                                                                                       \
        if (0 == prte_exit_status && 0 != newstatus) {                                         \
            PMIX_OUTPUT_VERBOSE((1, prte_debug_output, "%s:%s(%d) updating exit status to %d", \
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), __FILE__, __LINE__,       \
                                 newstatus));                                                  \
            prte_exit_status = newstatus;                                                      \
        }                                                                                      \
    } while (0);

/* Set the exit status even though one has already been recorded.
 *
 * PRTE_UPDATE_EXIT_STATUS keeps the FIRST non-zero status, which is right
 * when several parts of a dying job all have an opinion: the first one is
 * the cause and the rest are consequences. It is wrong in one place. A
 * proxy tool (prterun) asks for its job with PMIx_Spawn and is told the
 * outcome by its return; that answer is the tool's exit status by
 * definition. But the DVM state machine runs in the same process, and when
 * the job fails to launch on EVERY node there is nothing left to account
 * for, so its own termination path can reach PRTE_UPDATE_EXIT_STATUS with
 * the job's per-proc reason - PMIX_ERR_EXE_NOT_ACCESSIBLE, say - before
 * PMIx_Spawn has returned PMIX_ERR_JOB_FAILED_TO_LAUNCH to the tool. The
 * tool's answer is then refused as "already set", and the same failure
 * exits 183 instead of 75 depending on which won.
 *
 * It is a race, so it is intermittent: measured at 3 in 14 on a four-node
 * swarm. A partial failure never shows it - the ranks that did start keep
 * the accounting alive past the tool's exit, so the state machine is not
 * done in time - which is why the two disagreed.
 */
#define PRTE_FORCE_EXIT_STATUS(newstatus)                                              \
    do {                                                                               \
        PMIX_OUTPUT_VERBOSE((1, prte_debug_output, "%s:%s(%d) forcing exit status %d", \
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), __FILE__, __LINE__,   \
                             newstatus));                                              \
        prte_exit_status = newstatus;                                                  \
    } while (0);

/* sometimes we need to reset the exit status - for example, when we
 * are restarting a failed process
 */
#define PRTE_RESET_EXIT_STATUS()                                                       \
    do {                                                                               \
        PMIX_OUTPUT_VERBOSE((1, prte_debug_output, "%s:%s(%d) reseting exit status",   \
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), __FILE__, __LINE__)); \
        prte_exit_status = 0;                                                          \
    } while (0);

/* define a set of flags to control the launch of a job */
typedef uint16_t prte_job_controls_t;
#define PRTE_JOB_CONTROL PRTE_UINT16

/* global type definitions used by RTE - instanced in prte_globals.c */

/************
 * Declare this to allow us to use it before fully
 * defining it - resolves potential circular definition
 */
struct prte_proc_t;
struct prte_job_t;
struct prte_job_map_t;
struct prte_schizo_base_module_t;

/************/

/* define an object for storing node topologies */
typedef struct {
    pmix_object_t super;
    int index;
    hwloc_topology_t topo;
} prte_topology_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_topology_t);

/* Default reservation inheritance disposition: a reservation becomes
 * unreserved within the session when its owning namespace terminates. Defined
 * as PMIX_ALLOC_INHERIT_DEFAULT when the installed PMIx provides the type, else
 * the equivalent literal so the runtime builds against an inheritance-unaware
 * PMIx (which performs this disposition unconditionally). */
#if defined(PMIX_ALLOC_INHERIT_DEFAULT)
#    define PRTE_INHERIT_DEFAULT_VALUE PMIX_ALLOC_INHERIT_DEFAULT
#else
#    define PRTE_INHERIT_DEFAULT_VALUE 3
#endif

/* Object for tracking allocations. Two different operations create one:
 * a granted allocation request (PMIx_Allocation_request PMIX_ALLOC_NEW -
 * a user asking for resources, decided by the scheduler or, with none, by
 * the selected ras module; see prte_ras_base_modify), and a scheduler's
 * directive to instantiate a session over resources it has already decided
 * on (PMIx_Session_control PMIX_SESSION_INSTANTIATE; see
 * pmix_server_session.c). The object is the same either way. */
typedef struct{
    pmix_object_t super;
    prte_session_flags_t flags;
    int index;
    uint32_t session_id;
    char *user_refid;   // PMIX_ALLOC_REQ_ID
    char *alloc_refid;  // PMIX_ALLOC_ID
    char *alloc_module; // name of RAS module that created this allocation
    struct timeval timeout;  // time limit on session
    time_t expires;          // when that limit runs out, or 0 if none is in force
    /* Armed event that terminates the session when its time limit expires.
     * Set when a session control directive asked for one (PMIX_ALLOC_TIME or
     * PMIX_TIMEOUT on PMIX_SESSION_INSTANTIATE or _EXTEND), or - with no
     * scheduler - when an allocation request did (PMIX_ALLOC_TIME on
     * PMIX_ALLOC_NEW or _EXTEND); see prte_pmix_server_session_set_limit and
     * PRTE_SESSION_FLAG_LIMIT_HELD for who may change it. Cancelled when the
     * session is torn down. NULL whenever no limit is in force. */
    prte_timer_t *timer;
    /* Termination status of each job that ran in this session, accumulated as
     * the jobs retire because the job objects themselves do not survive to
     * the end of the session. Reported to the instantiating scheduler in the
     * PMIX_SESSION_COMPLETE notification, which is required to carry them.
     * Only populated for a scheduler-instantiated session. */
    pmix_info_t *results;
    size_t nresults;
    pmix_pointer_array_t *nodes;
    pmix_pointer_array_t *jobs;
    /* The single namespace the reservation was created for (PMIX_ALLOC_TARGET,
     * else the job being spawned for the allocation a spawn carries, else the
     * requester). Empty for the default session. Says where the
     * session's notifications go and whose subtree drains it; who may use
     * or change it is owner_uid's question, not this one's. */
    pmix_nspace_t owner;
    /* Retained reference to the owning namespace's job object, so its children
     * subtree stays walkable for CHILD-flavored drain even after the owning
     * namespace terminates. NULL for the default session. Released at teardown. */
    struct prte_job_t *owner_job;
    /* The process that requested this allocation (req->tproc). Target of the
     * relayed PMIX_ALLOC_TIMEOUT_WARNING. Refreshed on EXTEND. */
    pmix_proc_t requestor;
    /* The process that made the request this allocation was created for,
     * and its command line - kept as they were, unlike requestor. A
     * PMIX_ALLOC_REQ_ID names the allocation only to processes of this
     * namespace (prte_get_session_object_from_refid), and both are returned
     * by PMIX_QUERY_ALLOC_PROPERTIES so a user can tell its allocations
     * apart. Set by prte_session_set_requested_by(); an invalid rank, and a
     * NULL command line, when there was no such request (an allocation
     * found at startup) or the command line was not known. */
    pmix_proc_t requested_by;
    char *requested_cmd;
    /* The user the reservation was granted to, taken from the requesting
     * tool's connection. The USER owns the reservation: spawning onto it and
     * managing it are decided by uid (prte_pmix_server_session_usable_uid,
     * prte_pmix_server_session_permitted_uid), since a tool namespace lasts
     * only as long as the command that made it. PRTE_INVALID_UID when the
     * requester presented no identity, which leaves it to root and our own
     * user. */
    uid_t owner_uid;
    /* that user's group - its members may use the session too, when it was
     * named for it (PRTE_SESSION_FLAG_GROUP_ACCESS), but not manage it.
     * PRTE_INVALID_GID when none is known */
    gid_t owner_gid;
    /* Disposition recorded at creation, governing teardown when the owning
     * namespace (NONE/DEFAULT) or the last derived child (CHILD/CHILD_DEFAULT)
     * terminates. Stored as the uint8_t underlying pmix_alloc_inheritance_t so
     * the struct compiles against a PMIx that lacks the type; defaults to the
     * value of PMIX_ALLOC_INHERIT_DEFAULT. */
    uint8_t inheritance;
    /* Order in which this DVM acquired its allocations, from 1; 0 until the
     * session is registered. Served as PMIX_ALLOC_SEQUENCE. */
    uint32_t acquisition;
    /* when the scheduler granted the allocation, zero if unknown; served as
     * PMIX_ALLOC_GRANT_TIME */
    struct timeval granted;
    /* when the master received the request it granted, on the same clock;
     * zero if unknown; served as PMIX_ALLOC_SUBMIT_TIME */
    struct timeval submitted;
} prte_session_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_session_t);

/**
 * Information about a specific application to be launched in the RTE.
 */
typedef struct {
    /** Parent object */
    pmix_object_t super;
    /** the job this app belongs to */
    struct prte_job_t *job;
    /** Unique index when multiple apps per job */
    prte_app_idx_t idx;
    /** Absolute pathname of argv[0] */
    char *app;
    /** Number of copies of this process that are to be launched */
    int32_t num_procs;
    /** How many of them have terminated.  Counted only at the master, which
     * is the only process that sees every proc of the job stop, and used to
     * decide when this APPLICATION - as distinct from the job - is over.
     * Not packed: a daemon has no use for it. */
    int32_t num_terminated;
    /** Array of pointers to the proc objects for procs of this app_context
     * NOTE - not always used
     */
    pmix_pointer_array_t procs;
    /** State of the app_context */
    prte_app_state_t state;
    /** First MPI rank of this app_context in the job */
    pmix_rank_t first_rank;
    /** Standard argv-style array, including a final NULL pointer */
    char **argv;
    /** Standard environ-style array, including a final NULL pointer */
    char **env;
    /** Current working directory for this app */
    char *cwd;
    /* flags */
    prte_app_context_flags_t flags;
    /* provide a list of attributes for this app_context in place
     * of having a continually-expanding list of fixed-use values.
     * This is a list of prte_value_t's, with the intent of providing
     * flexibility without constantly expanding the memory footprint
     * every time we want some new (rarely used) option
     */
    pmix_list_t attributes;
    // store the result of parsing this app's cmd line
    pmix_cli_result_t cli;
} prte_app_context_t;

PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_app_context_t);

typedef struct {
    /** Base object so this can be put on a list */
    pmix_list_item_t super;
    /* index of this node object in global array */
    int32_t index;
    /** String node name */
    char *name;
    char *rawname;  // name originally given in allocation, if different from name
    /** aliases */
    char **aliases;
    /* daemon on this node */
    struct prte_proc_t *daemon;
    /* track the unassigned cpus */
    hwloc_cpuset_t available;
    /* cache the cpuset prior to mapping a job for easy reset */
    hwloc_cpuset_t jobcache;
    /** number of procs on this node that take a slot - every proc but a
     * tool's (see prte_app_is_tool) */
    prte_node_rank_t num_procs;
    /** number of tool procs on this node - debugger daemons, and the procs
     * of a job spawned as a tool's.  They take no slot, so they are kept
     * out of num_procs and slots_inuse, but they count toward
     * prte_rmaps_base_max_procs_per_node with everything else */
    prte_node_rank_t num_tool_procs;
    /* array of pointers to procs on this node */
    pmix_pointer_array_t *procs;
    /** State of this node */
    prte_node_state_t state;
    /** A "soft" limit on the number of slots available on the node.
        This will typically correspond to the number of physical CPUs
        that we have been allocated on this note and would be the
        "ideal" number of processes for us to launch. */
    int32_t slots;
    /** Slots available for use in the current mapping operation. This
     *  may differ on a per-job basis from the overall allocated slots
     *  thru use of the -host option and possibly other means */
    int32_t slots_available;
    /** How many processes have already been launched, used by one or
        more jobs on this node. */
    int32_t slots_inuse;
    /** A "hard" limit (if set -- a value of 0 implies no hard limit)
        on the number of slots that can be allocated on a given
        node. This is for some environments (e.g. grid) there may be
        fixed limits on the number of slots that can be used.

        This value also could have been a boolean - but we may want to
        allow the hard limit be different than the soft limit - in
        other words allow the node to be oversubscribed up to a
        specified limit.  For example, if we have two processors, we
        may want to allow up to four processes but no more. */
    int32_t slots_max;
    /* system topology for this node */
    prte_topology_t *topology;
    // topology diff from referenced topology
    hwloc_topology_diff_t topodiff;
    /* flags */
    prte_node_flags_t flags;
    /* list of prte_attribute_t */
    pmix_list_t attributes;
    /* session that owns this node; NULL means the node belongs to the
     * default session (the general, unreserved pool). Not reference-counted
     * to avoid an ownership cycle with prte_session_t->nodes. */
    prte_session_t *session;
} prte_node_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_node_t);

/* What a process connected to its PMIx server as, going by which of its
 * host's functions the PMIx server called. A job's processes are all of one
 * type, set by the first to connect. Packed as PMIX_UINT8. */
typedef uint8_t prte_conn_type_t;
#define PRTE_CONN_NONE   0 /* has not connected */
#define PRTE_CONN_CLIENT 1
#define PRTE_CONN_TOOL   2
#define PRTE_CONN_MIXED  3 /* of a job alone: both, and it is being ended for it */

typedef struct prte_job_t {
    /** Base object so this can be put on a list */
    pmix_list_item_t super;
    /* record the exit status for this job */
    int exit_code;
    /* personality for this job */
    char **personality;
    struct prte_schizo_base_module_t *schizo;
    /* jobid for this job */
    pmix_nspace_t nspace;
    // session directory for this job
    char *session_dir;
    int index; // index in the job array where this is stored
    /* offset to the total number of procs so shared memory
     * components can potentially connect to any spawned jobs*/
    pmix_rank_t offset;
    /* Session this job is running in.  A COUNTED reference: a reservation is
     * torn down while the jobs that ran in it may still be alive, and the
     * job-side pointer has to keep the object it names valid for as long as
     * the job can read it.  Set with prte_set_job_session(), released by the
     * job destructor.  There is no cycle to fear - session->jobs[] borrows. */
    prte_session_t *session;
    /* app_context array for this job */
    pmix_pointer_array_t *apps;
    /* number of app_contexts in the array */
    prte_app_idx_t num_apps;
    /* rank desiring stdin - for now, either one rank, all ranks
     * (wildcard), or none (invalid)
     */
    pmix_rank_t stdin_target;
    /* total slots allocated to this job */
    int32_t total_slots_alloc;
    /* number of procs in this job */
    pmix_rank_t num_procs;
    /* array of pointers to procs in this job */
    pmix_pointer_array_t *procs;
    /* map of the job */
    struct prte_job_map_t *map;
    /* bookmark for where we are in mapping - this
     * indicates the node where we stopped
     */
    prte_node_t *bookmark;
    /* state of the overall job */
    prte_job_state_t state;
    /* what its processes connect as */
    prte_conn_type_t conn_type;
    /* number of procs mapped */
    pmix_rank_t num_mapped;
    /* number of procs launched */
    pmix_rank_t num_launched;
    /* number of procs reporting contact info */
    pmix_rank_t num_reported;
    /* number of procs terminated */
    pmix_rank_t num_terminated;
    /* number of daemons reported launched so we can track progress */
    pmix_rank_t num_daemons_reported;
    /* number of procs ready for debug */
    pmix_rank_t num_ready_for_debug;
    /* originator of a dynamic spawn */
    pmix_proc_t originator;
    /* Daemons that have someone interested in this job's output, by rank
     * within our own namespace. A tool's IOF subscription is held by the
     * PMIx server of the daemon that tool attached to, and only that
     * server can deliver to it - so the HNP has to relay a copy of this
     * job's output to every daemon in this set.
     *
     * It is a SET rather than the single "originator" it replaces because
     * there can legitimately be several: the daemon hosting the tool that
     * launched the job, plus any daemon whose tool later asked for this
     * job's output through PMIx_IOF_pull, plus - for a spawned job - the
     * ones its parent had.
     *
     * HNP-local; never packed. Nothing below the HNP relays, so no other
     * daemon has any use for it. */
    pmix_bitmap_t iof_daemons;
    /* Stdin flow control - see src/mca/iof/AGENTS.md. None of it is packed.
     *
     * stdin_behind: one of this job's procs on THIS node is not keeping up
     * with its stdin, and we have asked for it to be paused.
     *
     * stdin_producers: the processes that have pushed stdin to this job
     * through us (pmix_proclist_t) - on the master, the daemons that relay
     * it for their own tools among them.
     *
     * stdin_paused: they have been told to pause on this job's account.
     *
     * stdin_daemons: on the master, the other daemons that have said procs
     * of theirs are behind and have not yet said they caught up, by rank. */
    bool stdin_behind;
    bool stdin_paused;
    pmix_list_t stdin_producers;
    pmix_bitmap_t stdin_daemons;
    /* number of local procs */
    pmix_rank_t num_local_procs;
    /* flags */
    prte_job_flags_t flags;
    /* attributes */
    pmix_list_t attributes;
    /* launch msg buffer */
    pmix_data_buffer_t launch_msg;
    /* track children of this job */
    pmix_list_t children;
    /* track the launcher of these jobs */
    pmix_nspace_t launcher;
    /* The user this job belongs to. For a TOOL job, the PMIX_USERID/PMIX_GRPID
     * the tool presented when it connected; a job launched on request inherits
     * its parent's (plm_base_receive.c), so identity descends the job tree from
     * the tool that started it. PRTE_INVALID_UID/GID when nobody presented one.
     * HNP-local; never packed - a launched job's owner reaches the daemons as
     * PRTE_JOB_OWNER_UID/GID, which they name to PMIx when they register it.
     * This is also what lets a reservation be reached by a LATER tool the
     * same user ran: a tool namespace is minted per invocation, so namespace
     * identity alone would make an allocation unusable by everything except
     * the one command that asked for it. */
    uid_t uid;
    gid_t gid;
    /* Our copy of who may access the job - a pmix_access_t (void here, since
     * an older PMIx has no such type), built from the info we register the
     * job with. NULL until then. See prted/pmix/pmix_server_access.c */
    void *access;
    /* Sessions this job may map onto, resolved from PRTE_JOB_SPAWN_TARGET on the
     * HNP after the ownership check. HNP-local; never packed (rebuilt from the
     * attribute if ever needed). Defaults to { jdata->session } when no spawn
     * target was given. Each entry is a COUNTED reference, for the same reason
     * jdata->session is; the destructor releases every entry and then frees
     * the array. */
    prte_session_t **target_sessions;
    size_t num_target_sessions;
    /* track the number of stack traces recv'd, and whether we asked for
     * them - only the master asks, and a reply nobody asked for is dropped */
    uint32_t ntraces;
    char **traces;
    bool traces_requested;
    // store the result of parsing this app's cmd line
    pmix_cli_result_t cli;
} prte_job_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_job_t);

/* Whether the procs of this app are a tool's: a debugger daemon, or any
 * proc of a job spawned as a tool's.  One test for every place that counts
 * procs onto a node or off it - the counts go wrong the moment two of them
 * disagree.  A spawn flags a tool job's apps as well (pmix_server_dyn.c),
 * and both flags reach the daemons, so either one is enough. */
static inline bool prte_app_is_tool(const prte_job_t *jdata, const prte_app_context_t *app)
{
    return ((NULL != jdata && PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) ||
            (NULL != app && PRTE_FLAG_TEST(app, PRTE_APP_FLAG_TOOL)));
}

/* What is known of a proc's launch. The state word cannot say: it moves on
 * when the proc ends, and a proc can end before its launch is reported. */
typedef enum {
    /* nothing has been heard */
    PRTE_PROC_LAUNCH_UNKNOWN = 0,
    /* the odls has handed it to a fork that has not reported back */
    PRTE_PROC_LAUNCH_IN_FLIGHT,
    /* it was started - whatever has become of it since */
    PRTE_PROC_LAUNCH_STARTED,
    /* it could not be started */
    PRTE_PROC_LAUNCH_FAILED
} prte_proc_launch_t;

struct prte_proc_t {
    /** Base object so this can be put on a list */
    pmix_list_item_t super;
    /* process name */
    pmix_proc_t name;
    /* the vpid of my parent - the daemon vpid for an app
     * or the vpid of the parent in the routing tree of
     * a daemon */
    pmix_rank_t parent;
    /* pid */
    pid_t pid;
    /* local rank amongst my peers on the node
     * where this is running - this value is
     * needed by MPI procs so that the lowest
     * rank on a node can perform certain fns -
     * e.g., open an sm backing file
     */
    prte_local_rank_t local_rank;
    /* local rank on the node across all procs
     * and jobs known to this HNP - this is
     * needed so that procs can do things like
     * know which static IP port to use
     */
    prte_node_rank_t node_rank;
    /* rank of this proc within its app context - this
     * will just equal its vpid for single app_context
     * applications
     */
    int32_t app_rank;
    /* rank of this proc amongst its peers within the
     * NUMA region to which it is bound */
    prte_local_rank_t numa_rank;
    /* Last state used to trigger the errmgr for this proc */
    prte_proc_state_t last_errmgr_state;
    /* process state */
    prte_proc_state_t state;
    /* how its launch went - progress thread only */
    prte_proc_launch_t launch;
    /* what it connected as */
    prte_conn_type_t conn_type;
    /* exit code */
    prte_exit_code_t exit_code;
    /* the app_context that generated this proc */
    prte_app_idx_t app_idx;
    /* pointer to the node where this proc is executing */
    prte_node_t *node;
    /* pointer to the object on that node where the
     * proc is mapped */
    hwloc_obj_t obj;
    /* cpuset where the proc is bound */
    char *cpuset;
    /* the cpus it took from its node's available ones, where those are not
     * the ones its binding implies because some were in use already: empty
     * if it took none, NULL to go by the binding. Known only to the HNP,
     * which gives them back */
    char *cpus_taken;
    /* RML contact info */
    char *rml_uri;
    /* some boolean flags */
    prte_proc_flags_t flags;
    /* list of prte_value_t attributes */
    pmix_list_t attributes;
};
typedef struct prte_proc_t prte_proc_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_proc_t);

/* Record that a proc of an application job connected as the given type.
 * Returns false, recording nothing, if its job is already of the other. */
PRTE_EXPORT bool prte_job_note_conn(prte_job_t *jdata, prte_proc_t *proc, prte_conn_type_t type);

/** Get session object.
 *
 * None of the lookups below returns a session flagged
 * PRTE_SESSION_FLAG_PENDING: that is an allocation the scheduler has queued
 * and not granted, so there is nothing in it to spawn onto, extend, release
 * or control, and naming it is "not found" as it was before the scheduler
 * answered. Only the cancel path and the allocation queries want one, and
 * they ask for it with prte_get_pending_session(). A check that an id is
 * free asks prte_session_id_in_use() or prte_session_alloc_id_in_use(),
 * which do count pending sessions - the id is taken. */
PRTE_EXPORT prte_session_t *prte_get_session_object(const uint32_t session_id);
PRTE_EXPORT prte_session_t *prte_get_session_object_from_id(const char *id);
/* The pending session (PRTE_SESSION_FLAG_PENDING) whose PMIX_ALLOC_ID is id,
 * or NULL */
PRTE_EXPORT prte_session_t *prte_get_pending_session(const char *id);
/* Whether a registered session, pending or not, has this session id or
 * this PMIX_ALLOC_ID */
PRTE_EXPORT bool prte_session_id_in_use(const uint32_t session_id);
PRTE_EXPORT bool prte_session_alloc_id_in_use(const char *id);
/* The allocation that the processes of namespace nspace requested under
 * PMIX_ALLOC_REQ_ID refid. A req_id need not be unique, so it names an
 * allocation only to the job that made the request: PRTE_ERR_NOT_FOUND when
 * that job made none under refid, and PRTE_ERR_BAD_PARAM when it made more
 * than one - those can only be named by their PMIX_ALLOC_ID. */
PRTE_EXPORT int prte_get_session_object_from_refid(const char *nspace, const char *refid,
                                                   prte_session_t **session);
/* Record proc as the process whose request created the session, with its
 * command line where the DVM knows it (see prte_session_t.requested_by). */
PRTE_EXPORT void prte_session_set_requested_by(prte_session_t *session,
                                               const pmix_proc_t *proc);

PRTE_EXPORT int prte_set_session_object(prte_session_t *session);

/* Reach allocation state that only the DVM master holds.
 *
 * A prted's node pool carries a node's *identity* and nothing else: the
 * nidmap ships names, aliases, daemon vpids and pool slots (see
 * src/util/nidmap.c), and no writer of prte_node_t::slots, slots_max,
 * slots_inuse or state runs anywhere but the master - the ras components,
 * the hostfile and dash_host parsers, and plm_base_setup_virtual_machine()
 * are all master-only.  Likewise prte_sessions on a prted holds the default session
 * and nothing more, because every other session is created by the master's
 * allocation paths.  So a daemon reading either gets a default-constructed
 * zero that is indistinguishable from a real answer.
 *
 * These are the only sanctioned way into that state.  On the master they
 * succeed and hand back exactly what a direct read would have; anywhere else
 * they return PRTE_ERR_NOT_AUTHORITATIVE having touched nothing, which is the
 * caller's cue to ask the master instead.  Answering from here rather than
 * from a list of "keys that need the master" is deliberate: the set of such
 * keys is not knowable in advance, but the set of *reads* that cannot be
 * satisfied locally is exactly this, and it is enforced at the point of use.
 *
 * prte_get_allocation_session() finds a pending session
 * (PRTE_SESSION_FLAG_PENDING) as well as a granted one, since the allocation
 * queries report both; prte_get_allocated_nodes() finds only a granted one,
 * since a pending one holds no nodes.
 *
 * A NULL allocid means the DVM-wide allocation.  Do not reach past these to
 * prte_node_pool or prte_sessions for capacity or session state - a checker
 * run by "make check" fails the build if pmix_server_queries.c does. */
PRTE_EXPORT int prte_get_allocated_nodes(const char *allocid,
                                         pmix_pointer_array_t **nodes);
PRTE_EXPORT int prte_get_allocation_session(const char *allocid,
                                            prte_session_t **session);
PRTE_EXPORT int prte_get_allocation_sessions(pmix_pointer_array_t **sessions);

/* Reach a proc's runtime state - the fields nobody but the daemon hosting
 * that proc ever writes.
 *
 * A daemon's copy of a job's proc array is the snapshot the launch message
 * carried: pid, state and exit_code as the master packed them.  From then on
 * a daemon advances those fields for its own local children and for nothing
 * else, and no message carries a peer daemon's updates back down the tree -
 * no daemon needs them.  So an entry for a proc hosted elsewhere still reads
 * PRTE_PROC_STATE_INIT and pid 0 for the life of the DVM, which is
 * indistinguishable from a real answer: a rank that exited long ago reports
 * itself as one that has not started yet.
 *
 * The hosting daemon does tell the master (PRTE_PLM_UPDATE_PROC_STATE), so
 * this succeeds on the master for every proc, and on a daemon only for a
 * proc that daemon hosts.  Anywhere else it returns
 * PRTE_ERR_NOT_AUTHORITATIVE having touched nothing, which is the caller's
 * cue to ask the master instead.  Any out parameter may be NULL. */
PRTE_EXPORT int prte_get_proc_runtime_state(const prte_proc_t *proc,
                                            prte_proc_state_t *state,
                                            pid_t *pid,
                                            prte_exit_code_t *exit_code);

/* Point a job at the session it runs in, maintaining the reference count on
 * both the outgoing and the incoming session.  Every assignment to
 * prte_job_t::session must go through this. */
PRTE_EXPORT void prte_set_job_session(prte_job_t *jdata, prte_session_t *session);

/**
 * Get a job data object
 * We cannot just reference a job data object with its jobid as
 * the jobid is no longer an index into the array. This change
 * was necessitated by modification of the jobid to include
 * an mpirun-unique qualifer to eliminate any global name
 * service
 */
PRTE_EXPORT prte_job_t *prte_get_job_data_object(const pmix_nspace_t job);
PRTE_EXPORT prte_job_t *prte_get_spawn_parent(prte_job_t *jdata);
PRTE_EXPORT bool prte_job_requested_by_tool(prte_job_t *jdata);

/**
 * Set a job data object - returns an error if it cannot add the object
 * to the array
 */
PRTE_EXPORT int prte_set_job_data_object(prte_job_t *jdata);

/** What a packed job carries.
 *
 * The launch message is broadcast to every daemon, but a proc's cpuset is
 * of interest only to the daemon that will fork it - so the launch path
 * leaves the cpusets out and sends each daemon its own slice point to
 * point (prte_odls_base_send_cpuset_slices). Every other caller packs
 * everything.
 *
 * The mode is packed at the head of the buffer so the decoder reads what
 * is there rather than being told out of band; prte_job_unpack hands it
 * back so the caller can tell "not sent" from "not bound".
 */
typedef uint8_t prte_job_pack_mode_t;
#define PRTE_JOB_PACK_ALL        0 // everything, including each proc's cpuset
#define PRTE_JOB_PACK_NO_CPUSETS 1 // cpusets are being scattered separately

/** Pack/unpack a job object. "mode" may be NULL on the unpack if the
 * caller does not care which shape arrived. */
PRTE_EXPORT int prte_job_pack(pmix_data_buffer_t *bkt, prte_job_t *job,
                              prte_job_pack_mode_t mode);
PRTE_EXPORT int prte_job_unpack(pmix_data_buffer_t *bkt, prte_job_t **job,
                                prte_job_pack_mode_t *mode);
PRTE_EXPORT int prte_job_copy(prte_job_t **dest, prte_job_t *src);
PRTE_EXPORT void prte_job_print(char **output, prte_job_t *jdata);

/** Pack/unpack an app-context */
PRTE_EXPORT int prte_app_pack(pmix_data_buffer_t *bkt, prte_app_context_t *app);
PRTE_EXPORT int prte_app_unpack(pmix_data_buffer_t *bkt, prte_app_context_t **app);
PRTE_EXPORT int prte_app_copy(prte_app_context_t **dest, prte_app_context_t *src);
PRTE_EXPORT void prte_app_print(char **output, prte_job_t *jdata, prte_app_context_t *src);

/** Pack/unpack a proc*/
/* "devices" says whether this job's procs carry a device assignment.  It is
 * a parameter rather than something read back off the job because the job's
 * map is packed AFTER the proc array - so a decoder reading a proc has not
 * yet seen the mapping policy, and deriving the answer there would skip a
 * field the packer wrote and desynchronize the rest of the buffer. */
PRTE_EXPORT int prte_proc_pack(pmix_data_buffer_t *bkt, prte_proc_t *proc,
                               bool devices, prte_job_pack_mode_t mode);
PRTE_EXPORT int prte_proc_unpack(pmix_data_buffer_t *bkt, prte_proc_t *proc,
                                 bool devices, prte_job_pack_mode_t mode);
PRTE_EXPORT int prte_proc_copy(prte_proc_t **dest, prte_proc_t *src);
PRTE_EXPORT void prte_proc_print(char **output, prte_job_t *jdata, prte_proc_t *src);

/** Pack/unpack a job map */
PRTE_EXPORT int prte_map_pack(pmix_data_buffer_t *bkt, struct prte_job_map_t *map);
PRTE_EXPORT int prte_map_unpack(pmix_data_buffer_t *bkt, struct prte_job_map_t **map);
PRTE_EXPORT int prte_map_copy(struct prte_job_map_t **dest, struct prte_job_map_t *src);
PRTE_EXPORT void prte_map_print(char **output, prte_job_t *jdata);

PRTE_EXPORT int prte_node_pack(pmix_data_buffer_t *bkt, prte_node_t *node);
PRTE_EXPORT int prte_node_unpack(pmix_data_buffer_t *bkt, prte_node_t **node);
PRTE_EXPORT int prte_node_copy(prte_node_t **dest, prte_node_t *src);
PRTE_EXPORT void prte_node_print(char **output, prte_job_t *jdata, prte_node_t *src);

/**
 * Get a proc data object
 */
PRTE_EXPORT prte_proc_t *prte_get_proc_object(const pmix_proc_t *proc);

/**
 * Get the daemon vpid hosting a given proc
 */
PRTE_EXPORT pmix_rank_t prte_get_proc_daemon_vpid(const pmix_proc_t *proc);

/* Get the hostname of a proc */
PRTE_EXPORT char *prte_get_proc_hostname(const pmix_proc_t *proc);

/* get the node rank of a proc */
PRTE_EXPORT prte_node_rank_t prte_get_proc_node_rank(const pmix_proc_t *proc);

/* check to see if two nodes match */
PRTE_EXPORT prte_node_t* prte_node_match(pmix_list_t *nodes, const char *name);
PRTE_EXPORT bool prte_nptr_match(prte_node_t *n1, prte_node_t *n2);
/* Is this node of the pool one the DVM was not extended to because it had
 * already reached prte_max_vm_size? */
PRTE_EXPORT bool prte_node_over_vm_size(prte_node_t *node);
PRTE_EXPORT bool prte_quickmatch(prte_node_t *nd, char *name);

/* global variables used by RTE - instanced in prte_globals.c */
PRTE_EXPORT extern bool prte_debug_daemons_flag;
PRTE_EXPORT extern bool prte_debug_daemons_file_flag;
PRTE_EXPORT extern bool prte_leave_session_attached;
PRTE_EXPORT extern char *prte_data_server_uri;
PRTE_EXPORT extern bool prte_dvm_ready;
/* Latched true the first time the DVM finishes starting, and never cleared.
 * prte_dvm_ready is NOT this: it is cleared and re-set on every grow, session
 * instantiate and teardown, so it answers "is a size change in flight", not
 * "have we started". The difference is what tells a startup failure - where
 * the HNP's terminal is the only place the user can be looking - from a
 * failure during operation, where a tool is holding the connection and the
 * HNP must stay quiet. See deliver_locally() in src/util/prte_show_help.c. */
PRTE_EXPORT extern bool prte_dvm_started;
PRTE_EXPORT extern pmix_pointer_array_t *prte_cache;
PRTE_EXPORT extern bool prte_persistent;
PRTE_EXPORT extern bool prte_dvm_key_stdin;

/* --- DVM launch fence --- */

/* tracks in-progress daemon launch campaigns (grow and shrink combined) */
PRTE_EXPORT extern int prte_dvm_launch_fence;

/* app jobs parked at VM_READY → MAP while a campaign is active */
PRTE_EXPORT extern pmix_pointer_array_t *prte_held_jobs;

/* app jobs parked at LAUNCH_APPS while a shrink campaign is active */
PRTE_EXPORT extern pmix_pointer_array_t *prte_prelaunch_held_jobs;

/* one entry per in-progress shrink campaign */
typedef struct {
    pmix_list_item_t super;
    pmix_rank_t     *targets;   /* daemon ranks being terminated */
    int              ntargets;  /* initial count */
    int              pending;   /* targets not yet known to have departed */
    /* requester recorded so the spec's phase-two completion event can be
     * directed at the process that issued the PMIX_ALLOC_RELEASE; left unset
     * (have_requester == false) for a scheduler-driven release */
    pmix_proc_t      requester;
    char            *alloc_id;       /* PMIX_ALLOC_ID of the allocation, or NULL */
    char            *req_id;         /* requester's PMIX_ALLOC_REQ_ID, or NULL */
    bool             have_requester;
    /* a session the scheduler instantiated, torn down whole, whose nodes
     * this campaign returns: reported complete to the scheduler once they
     * have gone, and not before (retained, or NULL) */
    prte_session_t  *session;
    /* used to thread-shift the shrink-broadcast completion callback off the
     * grpcomm xcast call stack and onto a fresh event (see the collective
     * shrink-completion handler in ras_base_allocate.c) */
    prte_event_t     ev;
} prte_shrink_campaign_t;
PMIX_CLASS_DECLARATION(prte_shrink_campaign_t);

/* list of active shrink campaigns */
PRTE_EXPORT extern pmix_list_t prte_shrink_campaigns;

/* one entry per in-progress grow (daemon-launch) campaign.  The campaign
 * records the specific daemon ranks being launched so that the launch fence
 * is only affected by those ranks: an unrelated daemon loss during a grow
 * must not consume the fence, and concurrent campaigns must be tracked
 * independently.  The fence contribution (ntargets) is held in full until
 * the campaign is drained at a safe point — on success in vm_ready, after
 * the WIREUP xcast, or on failure when one of the targets dies — so that
 * jobs held at the VM_READY → MAP boundary are not admitted before the new
 * daemons are wired up. */
/* One recipient of a grow's phase-two completion event, with the ids naming
 * which of its requests completed. */
typedef struct {
    pmix_proc_t      requester;
    char            *alloc_id;       /* PMIX_ALLOC_ID of the allocation, or NULL */
    char            *req_id;         /* requester's PMIX_ALLOC_REQ_ID, or NULL */
} prte_grow_requester_t;

typedef struct {
    pmix_list_item_t super;
    pmix_rank_t     *targets;   /* daemon ranks being launched */
    int              ntargets;  /* count, == this campaign's fence contribution */
    /* Everyone this campaign answers for. A campaign covers whatever awaited
     * a daemon when setup_virtual_machine ran, which can be several grows.
     * Empty for the initial bring-up or a scheduler-driven push. */
    prte_grow_requester_t *requesters;
    int              nrequesters;
} prte_grow_campaign_t;
PMIX_CLASS_DECLARATION(prte_grow_campaign_t);

/* list of active grow campaigns */
PRTE_EXPORT extern pmix_list_t prte_grow_campaigns;

PRTE_EXPORT extern bool prte_allow_run_as_root;
PRTE_EXPORT extern bool prte_fwd_environment;
PRTE_EXPORT extern bool prte_xml_output;

/* PRTE OOB port flags */
PRTE_EXPORT extern bool prte_static_ports;
PRTE_EXPORT extern char *prte_oob_static_ports;

/* nodename flags */
PRTE_EXPORT extern bool prte_keep_fqdn_hostnames;
PRTE_EXPORT extern bool prte_show_resolved_nodenames;
PRTE_EXPORT extern int prte_hostname_cutoff;
PRTE_EXPORT extern bool prte_do_not_resolve;

/* debug flags */
PRTE_EXPORT extern pmix_rank_t prted_debug_failure;
PRTE_EXPORT extern int prted_debug_failure_delay;

PRTE_EXPORT extern bool prte_never_launched;
PRTE_EXPORT extern bool prte_devel_level_output;
PRTE_EXPORT extern bool prte_display_topo_with_map;

PRTE_EXPORT extern char **prte_launch_environ;

PRTE_EXPORT extern bool prte_hnp_is_allocated;
PRTE_EXPORT extern bool prte_allocation_required;
PRTE_EXPORT extern char *prte_set_slots;
PRTE_EXPORT extern bool prte_set_slots_override;
PRTE_EXPORT extern bool prte_hnp_connected;
PRTE_EXPORT extern bool prte_nidmap_communicated;
PRTE_EXPORT extern bool prte_node_info_communicated;

/* launch agents */
PRTE_EXPORT extern char *prte_launch_agent;
PRTE_EXPORT extern char **prted_cmd_line;

/* exit flags */
PRTE_EXPORT extern bool prte_abnormal_term_ordered;
PRTE_EXPORT extern bool prte_routing_is_enabled;
PRTE_EXPORT extern bool prte_dvm_abort_ordered;
PRTE_EXPORT extern bool prte_prteds_term_ordered;
PRTE_EXPORT extern bool prte_allowed_exit_without_sync;
/* set on a daemon that has been named as a target of an in-progress DVM shrink:
 * it converts the daemon's response to lifeline loss / broadcast completion from
 * "recover" to "depart".  Set only while processing PRTE_DAEMON_SHRINK_CMD when
 * the daemon finds its own rank among the targets, so it can never fire on a
 * genuine, unrelated fault. */
PRTE_EXPORT extern bool prte_dvm_leaving;

PRTE_EXPORT extern int prte_timeout_usec_per_proc;
PRTE_EXPORT extern float prte_max_timeout;
PRTE_EXPORT extern prte_timer_t *prte_mpiexec_timeout;

/* global arrays for data storage */
PRTE_EXPORT extern pmix_pointer_array_t *prte_sessions;
PRTE_EXPORT extern pmix_pointer_array_t *prte_job_data;
PRTE_EXPORT extern pmix_pointer_array_t *prte_node_pool;
PRTE_EXPORT extern pmix_pointer_array_t *prte_node_topologies;
PRTE_EXPORT extern pmix_pointer_array_t *prte_local_children;
PRTE_EXPORT extern pmix_rank_t prte_total_procs;
PRTE_EXPORT extern char *prte_base_compute_node_sig;
PRTE_EXPORT extern bool prte_homo_nodes;

/* whether or not to report launch progress */
PRTE_EXPORT extern bool prte_report_launch_progress;

/* allocation specification */
PRTE_EXPORT extern char *prte_default_hostfile;
PRTE_EXPORT extern bool prte_default_hostfile_given;
PRTE_EXPORT extern int prte_num_allocated_nodes;
PRTE_EXPORT extern char *prte_default_dash_host;
PRTE_EXPORT extern prte_session_t *prte_default_session;

/* tool communication controls */
PRTE_EXPORT extern bool prte_report_events;
PRTE_EXPORT extern char *prte_report_events_uri;

/* exit status reporting */
PRTE_EXPORT extern bool prte_report_child_jobs_separately;
PRTE_EXPORT extern struct timeval prte_child_time_to_exit;

/* length of stat history to keep */
PRTE_EXPORT extern int prte_stat_history_size;

/* maximum size of virtual machine - used to subdivide allocation */
PRTE_EXPORT extern int prte_max_vm_size;

/* binding directives for daemons to restrict them
 * to certain cores
 */
PRTE_EXPORT extern char *prte_daemon_cores;

/* Max time to wait for stack straces to return */
PRTE_EXPORT extern int prte_stack_trace_wait_timeout;

/* whether or not hwloc shmem support is available */
PRTE_EXPORT extern bool prte_hwloc_shmem_available;

extern char *prte_signal_string;
extern char *prte_stacktrace_output_filename;
extern char *prte_net_private_ipv4;
extern char *prte_set_max_sys_limits;
extern char *prte_if_include;
extern char *prte_if_exclude;
extern char *prte_param_files;
extern char* prte_override_param_file;
extern bool prte_suppress_override_warning;

#if PRTE_PICKY_COMPILERS
#define PRTE_HIDE_UNUSED_PARAMS(...)                \
    do {                                            \
        int __x = 3;                                \
        prte_hide_unused_params(__x, __VA_ARGS__);  \
} while(0)

PMIX_EXPORT void prte_hide_unused_params(int x, ...);

#else
#define PRTE_HIDE_UNUSED_PARAMS(...)
#endif

END_C_DECLS

#endif /* PRTE_RUNTIME_PRTE_GLOBALS_H */
