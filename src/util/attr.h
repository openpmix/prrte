/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2021      The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * Copyright (c) 2026      SiPearl.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PRTE_ATTRS_H
#define PRTE_ATTRS_H

#include "prte_config.h"
#include "types.h"

/*** FLAG FOR SETTING ATTRIBUTES - INDICATES IF THE
 *** ATTRIBUTE IS TO BE SHARED WITH REMOTE PROCS OR NOT
 */
#define PRTE_ATTR_LOCAL  true  // for local use only
#define PRTE_ATTR_GLOBAL false // include when sending this object

/* define the mininum value of the PRTE keys just in
 * case someone someday puts a layer underneath us */
#define PRTE_ATTR_KEY_BASE 0

/*** ATTRIBUTE FLAGS - never sent anywwhere ***/
typedef uint8_t prte_app_context_flags_t;
#define PRTE_APP_FLAG_USED_ON_NODE  0x01    // is being used on the local node
#define PRTE_APP_FLAG_TOOL          0x02    // this app describes daemons to be co-launched
                                            //    with the application procs in the other apps
                                            //    and does not count against allocation
#define PRTE_APP_FLAG_COMPUTED      0x04    // num procs for this app were computed and not
                                            //    given by the user


/* APP_CONTEXT ATTRIBUTE KEYS */
#define PRTE_APP_HOSTFILE            1  // string  - hostfile
#define PRTE_APP_ADD_HOSTFILE        2  // string  - hostfile to be added
#define PRTE_APP_DASH_HOST           3  // string  - hosts specified with -host option
#define PRTE_APP_ADD_HOST            4  // string  - hosts to be added
#define PRTE_APP_USER_CWD            5  // bool  - user specified cwd
#define PRTE_APP_SSNDIR_CWD          6  // bool  - use session dir as cwd
#define PRTE_APP_PRELOAD_BIN         7  // bool  - move binaries to remote nodes prior to exec
#define PRTE_APP_PRELOAD_FILES       8  // string  - files to be moved to remote nodes prior to exec
#define PRTE_APP_SSTORE_LOAD         9  // string
#define PRTE_APP_RECOV_DEF          10 // bool  - whether or not a recovery policy was defined
#define PRTE_APP_MAX_RESTARTS       11 // int32 - max number of times a process can be restarted
#define PRTE_APP_MIN_NODES          12 // int64 - min number of nodes required
#define PRTE_APP_MANDATORY          13 // bool - flag if nodes requested in -host are "mandatory" vs "optional"
#define PRTE_APP_MAX_PPN            14 // uint32 - maximum number of procs/node for this app
#define PRTE_APP_PMIX_PREFIX        15 // string - PMIX_PREFIX value for application procs
#define PRTE_APP_NO_CACHEDIR        16 // bool - flag that a cache dir is not to be specified for a Singularity container
#define PRTE_APP_SET_ENVAR          17 // prte_envar_t - set the given envar to the specified value
#define PRTE_APP_UNSET_ENVAR        18 // string - name of envar to unset, if present
#define PRTE_APP_PREPEND_ENVAR      19 // prte_envar_t - prepend the specified value to the given envar
#define PRTE_APP_APPEND_ENVAR       20 // prte_envar_t - append the specified value to the given envar
#define PRTE_APP_ADD_ENVAR          21 // prte_envar_t - add envar, do not override pre-existing one
#define PRTE_APP_PSET_NAME          23 // string - user-assigned name for the process
                                       //          set containing the given process
#define PRTE_APP_PES_PER_PROC       24 // uint16_t - number of cpus to be assigned to each process
#define PRTE_APP_PPR                25 // string - this app's ppr pattern, "N:object", in the same
                                       //          spelling as the job-level PRTE_JOB_PPR. The object
                                       //          is part of the pattern: an app that asks for
                                       //          "2:package" is not asking for the job's object
                                       //          twice per node
#define PRTE_APP_MAPBY              26 /* uint16_t mapping policy enum */
#define PRTE_APP_RANKBY             27 /* uint16_t ranking policy enum */
#define PRTE_APP_BINDTO             28 /* uint16_t binding policy enum */
#define PRTE_APP_MAP_FILE           29 /* char* path to seq or rankfile */
#define PRTE_APP_MAP_DEVICE         30 /* char* device class or name for --map-by device= */
#define PRTE_APP_MAP_INTERLEAVE     39 /* char* level to interleave the device list across */
#define PRTE_APP_MAP_SHARED         40 /* bool: devices may be shared by several procs */
#define PRTE_APP_MAP_NDEV           41 /* uint16_t: devices assigned to each proc */
#define PRTE_APP_HWT_CPUS           31 /* bool: use hwthreads as CPUs */
#define PRTE_APP_CORE_CPUS          32 /* bool: use cores as CPUs */
#define PRTE_APP_CPUSET             33 /* char* comma-delimited CPU ranges */
#define PRTE_APP_BINDING_LIMIT      34 /* uint16_t max procs per binding target */
/* effective map/rank/bind policies resolved for this app during per-app
 * dispatch, recorded so the map display can show per-app policy lines. Local
 * to the HNP - never packed/sent. */
#define PRTE_APP_RESOLVED_MAPBY     35 /* uint16_t resolved mapping policy */
#define PRTE_APP_RESOLVED_RANKBY    36 /* uint16_t resolved ranking policy */
#define PRTE_APP_RESOLVED_BINDTO    37 /* uint16_t resolved binding policy */
/* the mapping component that placed this app, recorded by the rmaps base once
 * a mapper accepts it. There is no matching "which mapper to use" key: the
 * mapping policy is the choice of mapper. Local to the HNP - never
 * packed/sent. */
#define PRTE_APP_LAST_MAPPER        38 /* char* mapping component that placed this app */
/* nodes the DVM is to be extended across before this app is launched. Unlike
 * PRTE_APP_ADD_HOST this adds nothing to the allocation - it can only name
 * nodes the allocation already contains, and merely asks that a daemon be
 * started on them. */
#define PRTE_APP_ACTIVATE_HOSTS     42 /* char* hosts to bring into the DVM */
/* this app's "--membind": the prte_hwloc_base_memattr_t to bind its procs'
 * memory by. Takes precedence over the job's PRTE_JOB_MEMBIND. */
#define PRTE_APP_MEMBIND            43 /* uint16_t memory binding attribute */
#define PRTE_APP_MAP_NIC            44 /* uint16_t: NICs from its GPU's root complex given to each proc */

#define PRTE_APP_MAX_KEY 100

/*** NODE FLAGS - never sent anywhere ***/
typedef uint8_t prte_node_flags_t;
#define PRTE_NODE_FLAG_DAEMON_LAUNCHED  0x01 // whether or not the daemon on this node has been launched
#define PRTE_NODE_FLAG_LOC_VERIFIED     0x02 // whether or not the location has been verified - used for
                                             // environments where the daemon's final destination is uncertain
#define PRTE_NODE_FLAG_OVERSUBSCRIBED   0x04 // whether or not this node is oversubscribed
#define PRTE_NODE_FLAG_MAPPED           0x08 // whether we have been added to the current map
#define PRTE_NODE_FLAG_SLOTS_GIVEN      0x10 // the number of slots was specified - used only in non-managed environments
#define PRTE_NODE_NON_USABLE            0x20 // the node is hosting a tool and is NOT to be used for jobs
#define PRTE_NODE_FLAG_SLOTS_FROM_CORES 0x40 // the slot count was derived by counting the node's cores (the
                                             // default prte_set_default_slots policy), so a job that asks for
                                             // hwthreads as its cpus may count the node's hwthreads instead

/*** NODE ATTRIBUTE KEYS - never sent anywhere ***/
#define PRTE_NODE_START_KEY PRTE_APP_MAX_KEY

// PRTE_NODE_START_KEY + 1 RETIRED (was PRTE_NODE_USERNAME - the DVM reaches every node as its own user) - do not reuse
// PRTE_NODE_START_KEY + 2 RETIRED (was PRTE_NODE_LAUNCH_ID) - do not reuse
#define PRTE_NODE_HOSTID        (PRTE_NODE_START_KEY + 3) // pmix_rank_t - if this "node" is a coprocessor being hosted on a different node, then
                                                          // we need to know the id of our "host" to help any procs on us to determine locality
#define PRTE_NODE_SERIAL_NUMBER (PRTE_NODE_START_KEY + 5) // string - serial number: used if node is a coprocessor
#define PRTE_NODE_PORT          (PRTE_NODE_START_KEY + 6) // int32 - Alternate port to be passed to plm
#define PRTE_NODE_ADD_SLOTS     (PRTE_NODE_START_KEY + 7) // bool - slots are being added to existing node
#define PRTE_NODE_ALLOC_ID      (PRTE_NODE_START_KEY + 8) // uint32_t - allocation ID of the session to which this node belongs
#define PRTE_NODE_REPORTED_CPUS (PRTE_NODE_START_KEY + 9) // string - the cpus (hwloc list of PU OS indices) this node's daemon
                                                          // may use, as it reported them under --uniform-nodes in place of a
                                                          // topology; checked against the topology the node inherits

#define PRTE_NODE_MAX_KEY (PRTE_NODE_START_KEY + 100)

/*** JOB FLAGS - included in prte_job_t transmissions ***/
typedef uint16_t prte_job_flags_t;
#define PRTE_JOB_FLAGS_T PRTE_UINT16
#define PRTE_JOB_FLAG_UPDATED           0x0001 // job has been updated and needs to be included in the pidmap message
#define PRTE_JOB_FLAG_LAUNCH_PENDING    0x0002 // registered to launch, launch message not yet broadcast (master only)
#define PRTE_JOB_FLAG_RESTARTED         0x0004 // some procs in this job are being restarted
#define PRTE_JOB_FLAG_ABORTED           0x0008 // did this job abort?
#define PRTE_JOB_FLAG_TERMINATING       0x0010 // check_complete has begun this job's termination (master only)
#define PRTE_JOB_FLAG_FORWARD_OUTPUT    0x0020 // forward output from the apps
#define PRTE_JOB_FLAG_DO_NOT_MONITOR    0x0040 // do not monitor apps for termination
#define PRTE_JOB_FLAG_FORWARD_COMM      0x0080 //
#define PRTE_JOB_FLAG_SUSPENDED         0x0100 // job's procs have been stopped by a session
                                               // pause/preempt directive and await a resume/restore
#define PRTE_JOB_FLAG_RESTART           0x0200 //
#define PRTE_JOB_FLAG_PROCS_MIGRATING   0x0400 // some procs in job are migrating from one node to another
#define PRTE_JOB_FLAG_OVERSUBSCRIBED    0x0800 // at least one node in the job is oversubscribed
#define PRTE_JOB_FLAG_TOOL              0x1000 // job is a tool and doesn't count against allocations
#define PRTE_JOB_FLAG_LAUNCHER          0x2000 // job is also a launcher
#define PRTE_JOB_FLAG_ERR_REPORTED      0x4000 // error report for job has been output
#define PRTE_JOB_FLAG_EXTERNAL_DATA     0x8000 // job has used an external data server (master only)

/***   JOB ATTRIBUTE KEYS   ***/
#define PRTE_JOB_START_KEY PRTE_NODE_MAX_KEY

#define PRTE_JOB_LAUNCH_MSG_SENT            (PRTE_JOB_START_KEY +   1) // timeval - time launch message was sent
#define PRTE_JOB_LAUNCH_MSG_RECVD           (PRTE_JOB_START_KEY +   2) // timeval - time launch message was recvd
#define PRTE_JOB_MAX_LAUNCH_MSG_RECVD       (PRTE_JOB_START_KEY +   3) // timeval - max time for launch msg to be received
#define PRTE_JOB_CKPT_STATE                 (PRTE_JOB_START_KEY +   5) // size_t - ckpt state
#define PRTE_JOB_SNAPSHOT_REF               (PRTE_JOB_START_KEY +   6) // string - snapshot reference
#define PRTE_JOB_SNAPSHOT_LOC               (PRTE_JOB_START_KEY +   7) // string - snapshot location
#define PRTE_JOB_SNAPC_INIT_BAR             (PRTE_JOB_START_KEY +   8) // prte_grpcomm_coll_id_t - collective id
#define PRTE_JOB_SNAPC_FINI_BAR             (PRTE_JOB_START_KEY +   9) // prte_grpcomm_coll_id_t - collective id
#define PRTE_JOB_NUM_NONZERO_EXIT           (PRTE_JOB_START_KEY +  10) // int32 - number of procs with non-zero exit codes
#define PRTE_SPAWN_TIMEOUT_EVENT            (PRTE_JOB_START_KEY +  11) // prte_ptr (prte_timer_t*) - timer event for failure detect/response
                                                                       // if fails to launch
#define PRTE_JOB_ABORTED_PROC               (PRTE_JOB_START_KEY +  12) // prte_ptr (prte_proc_t*) - proc that caused abort to happen
#define PRTE_JOB_MAPPER                     (PRTE_JOB_START_KEY +  13) // bool - job consists of MapReduce mappers
#define PRTE_JOB_REDUCER                    (PRTE_JOB_START_KEY +  14) // bool - job consists of MapReduce reducers
#define PRTE_JOB_COMBINER                   (PRTE_JOB_START_KEY +  15) // bool - job consists of MapReduce combiners
#define PRTE_JOB_INDEX_ARGV                 (PRTE_JOB_START_KEY +  16) // bool - automatically index argvs
// PRTE_JOB_START_KEY + 17 RETIRED (was PRTE_JOB_NO_VM) - do not reuse
#define PRTE_JOB_SPIN_FOR_DEBUG             (PRTE_JOB_START_KEY +  18) // bool - the prted's are to spin while waiting for debugger
#define PRTE_JOB_CONTINUOUS                 (PRTE_JOB_START_KEY +  19) // bool - job consists of continuously operating apps
#define PRTE_JOB_RECOVER_DEFINED            (PRTE_JOB_START_KEY +  20) // bool - recovery policy has been defined
// PRTE_JOB_START_KEY + 22 RETIRED (was PRTE_JOB_NON_PRTE_JOB) - do not reuse
#define PRTE_JOB_STDOUT_TARGET              (PRTE_JOB_START_KEY +  23) // pmix_nspace_t - job that is to receive the stdout (on its
                                                                       //      stdin) from this one
#define PRTE_JOB_POWER                      (PRTE_JOB_START_KEY +  24) // string - power setting for nodes in job
#define PRTE_JOB_MAX_FREQ                   (PRTE_JOB_START_KEY +  25) // string - max freq setting for nodes in job
#define PRTE_JOB_MIN_FREQ                   (PRTE_JOB_START_KEY +  26) // string - min freq setting for nodes in job
#define PRTE_JOB_GOVERNOR                   (PRTE_JOB_START_KEY +  27) // string - governor used for nodes in job
#define PRTE_JOB_FAIL_NOTIFIED              (PRTE_JOB_START_KEY +  28) // bool - abnormal term of proc within job has been reported
#define PRTE_JOB_TERM_NOTIFIED              (PRTE_JOB_START_KEY +  29) // bool - normal term of job has been reported
#define PRTE_JOB_PEER_MODX_ID               (PRTE_JOB_START_KEY +  30) // prte_grpcomm_coll_id_t - collective id
#define PRTE_JOB_INIT_BAR_ID                (PRTE_JOB_START_KEY +  31) // prte_grpcomm_coll_id_t - collective id
#define PRTE_JOB_FINI_BAR_ID                (PRTE_JOB_START_KEY +  32) // prte_grpcomm_coll_id_t - collective id
// PRTE_JOB_START_KEY + 33 RETIRED (was PRTE_JOB_FWDIO_TO_TOOL) - do not reuse
#define PRTE_JOB_LAUNCHED_DAEMONS           (PRTE_JOB_START_KEY +  35) // bool - Job caused new daemons to be spawned
#define PRTE_JOB_REPORT_BINDINGS            (PRTE_JOB_START_KEY +  36) // bool - Report process bindings
#define PRTE_JOB_CPUSET                     (PRTE_JOB_START_KEY +  37) // string - "soft" cgroup envelope for the job
#define PRTE_JOB_NOTIFICATIONS              (PRTE_JOB_START_KEY +  38) // string - comma-separated list of desired notifications+methods
#define PRTE_JOB_ROOM_NUM                   (PRTE_JOB_START_KEY +  39) // int - number of remote request's hotel room
#define PRTE_JOB_LAUNCH_PROXY               (PRTE_JOB_START_KEY +  40) // pmix_proc_t - name of spawn requestor
#define PRTE_JOB_NSPACE_REGISTERED          (PRTE_JOB_START_KEY +  41) // bool - job has been registered with embedded PMIx server
#define PRTE_JOB_FIXED_DVM                  (PRTE_JOB_START_KEY +  42) // bool - do not change the size of the DVM for this job
#define PRTE_JOB_DVM_JOB                    (PRTE_JOB_START_KEY +  43) // bool - job is using a DVM
#define PRTE_JOB_CANCELLED                  (PRTE_JOB_START_KEY +  44) // bool - job was cancelled
#define PRTE_JOB_OUTPUT_TO_FILE             (PRTE_JOB_START_KEY +  45) // string - path to use as basename of files to which
                                                                       //       stdout/err is to be directed
#define PRTE_JOB_MERGE_STDERR_STDOUT        (PRTE_JOB_START_KEY +  46) // bool - merge stderr into stdout stream
#define PRTE_JOB_TAG_OUTPUT                 (PRTE_JOB_START_KEY +  47) // bool - tag stdout/stderr
#define PRTE_JOB_TIMESTAMP_OUTPUT           (PRTE_JOB_START_KEY +  48) // bool - timestamp stdout/stderr
#define PRTE_JOB_MULTI_DAEMON_SIM           (PRTE_JOB_START_KEY +  49) // bool - multiple daemons/node to simulate large cluster
// offset 50 is RETIRED - it was PRTE_JOB_NOTIFY_COMPLETION, the write half of a
// directive whose read half asked for PRTE_JOB_SILENT_TERMINATION below, so the
// two never met. PMIX_NOTIFY_COMPLETION now records its negation there instead.
// Do not reuse this offset.
#define PRTE_JOB_TRANSPORT_KEY              (PRTE_JOB_START_KEY +  51) // string - transport keys assigned to this job
#define PRTE_JOB_INFO_CACHE                 (PRTE_JOB_START_KEY +  52) // pmix_list_t - list of prte_value_t to be included in job_info
#define PRTE_JOB_SILENT_TERMINATION         (PRTE_JOB_START_KEY +  54) // bool - do not generate an event notification when job
                                                                       //        normally terminates
#define PRTE_JOB_SET_ENVAR                  (PRTE_JOB_START_KEY +  55) // prte_envar_t - set the given envar to the specified value
#define PRTE_JOB_UNSET_ENVAR                (PRTE_JOB_START_KEY +  56) // string - name of envar to unset, if present
#define PRTE_JOB_PREPEND_ENVAR              (PRTE_JOB_START_KEY +  57) // prte_envar_t - prepend the specified value to the given envar
#define PRTE_JOB_APPEND_ENVAR               (PRTE_JOB_START_KEY +  58) // prte_envar_t - append the specified value to the given envar
#define PRTE_JOB_ADD_ENVAR                  (PRTE_JOB_START_KEY +  59) // prte_envar_t - add envar, do not override pre-existing one
#define PRTE_JOB_APP_SETUP_DATA             (PRTE_JOB_START_KEY +  60) // pmix_byte_object_t - blob containing app setup data
#define PRTE_JOB_OUTPUT_TO_DIRECTORY        (PRTE_JOB_START_KEY +  61) // string - path of directory to which stdout/err is to be directed
#define PRTE_JOB_STOP_ON_EXEC               (PRTE_JOB_START_KEY +  62) // bool - stop on first instruction for debugger attach
#define PRTE_JOB_SPAWN_NOTIFIED             (PRTE_JOB_START_KEY +  63) // bool - process requesting a spawn operation has been notified of result
#define PRTE_JOB_DISPLAY_MAP                (PRTE_JOB_START_KEY +  64) // bool - display job map
#define PRTE_JOB_DISPLAY_DEVEL_MAP          (PRTE_JOB_START_KEY +  65) // bool - display devel level job map
#define PRTE_JOB_DISPLAY_TOPO               (PRTE_JOB_START_KEY +  66) // bool - display topology with job map
// 67 was removed option diffable map
#define PRTE_JOB_DISPLAY_ALLOC              (PRTE_JOB_START_KEY +  68) // bool - display allocation
#define PRTE_JOB_DO_NOT_LAUNCH              (PRTE_JOB_START_KEY +  69) // bool - do not launch job
#define PRTE_JOB_XML_OUTPUT                 (PRTE_JOB_START_KEY +  70) // bool - print in xml format
#define PRTE_JOB_TIMEOUT                    (PRTE_JOB_START_KEY +  71) // int32 - number of seconds job can run before terminating it as timed out
#define PRTE_JOB_STACKTRACES                (PRTE_JOB_START_KEY +  72) // bool - include process stack traces in timeout report
#define PRTE_JOB_REPORT_STATE               (PRTE_JOB_START_KEY +  73) // bool - include process state in timeout report
#define PRTE_JOB_TIMEOUT_EVENT              (PRTE_JOB_START_KEY +  74) // prte_ptr (prte_timer_t*) - timer event for job timeout
#define PRTE_JOB_TRACE_TIMEOUT_EVENT        (PRTE_JOB_START_KEY +  75) // prte_ptr (prte_timer_t*) - timer event for stacktrace collection
#define PRTE_JOB_INHERIT                    (PRTE_JOB_START_KEY +  76) // bool - job inherits parent's mapping/ranking/binding policies
#define PRTE_JOB_PES_PER_PROC               (PRTE_JOB_START_KEY +  77) // uint16_t - number of cpus to be assigned to each process
#define PRTE_JOB_MAP_DEVICE                 (PRTE_JOB_START_KEY +  78) // char* - device class or name for --map-by device=
#define PRTE_JOB_MAP_INTERLEAVE             (PRTE_JOB_START_KEY + 128) // char* - level to interleave the device list across
#define PRTE_JOB_MAP_SHARED                 (PRTE_JOB_START_KEY + 129) // bool - devices may be shared by several procs
#define PRTE_JOB_MAP_NDEV                   (PRTE_JOB_START_KEY + 130) // uint16_t - devices assigned to each proc
#define PRTE_JOB_HWT_CPUS                   (PRTE_JOB_START_KEY +  79) // bool - job requests hwthread cpus
#define PRTE_JOB_CORE_CPUS                  (PRTE_JOB_START_KEY +  80) // bool - job requests core cpus
#define PRTE_JOB_PPR                        (PRTE_JOB_START_KEY +  81) // char* - string specifying the procs-per-resource pattern
#define PRTE_JOB_NOINHERIT                  (PRTE_JOB_START_KEY +  82) // bool do NOT inherit parent's mapping/ranking/binding policies
#define PRTE_JOB_FILE                       (PRTE_JOB_START_KEY +  83) // char* - file to use for sequential or rankfile mapping
#define PRTE_JOB_DO_NOT_RESOLVE             (PRTE_JOB_START_KEY +  84) // bool - do not resolve nodes
#define PRTE_JOB_DEBUG_TARGET               (PRTE_JOB_START_KEY +  85) // pmix_proc_t - application proc to co-locate daemons with
#define PRTE_JOB_DEBUG_DAEMONS_PER_NODE     (PRTE_JOB_START_KEY +  86) // uint16_t - Number of debug daemons per node
#define PRTE_JOB_DEBUG_DAEMONS_PER_PROC     (PRTE_JOB_START_KEY +  87) // uint16_t - Number of debug daemons per application proc
#define PRTE_JOB_STOP_IN_INIT               (PRTE_JOB_START_KEY +  88) // bool - stop in PMIx_Init
#define PRTE_JOB_STOP_IN_APP                (PRTE_JOB_START_KEY +  89) // bool - stop at app-determined location
#define PRTE_JOB_BREAKPOINT                 (PRTE_JOB_START_KEY + 131) // char* - string ID of the app-determined location at which to stop
#define PRTE_JOB_SPAWN_ALLOC                (PRTE_JOB_START_KEY + 132) // pmix_data_array_t* - an entire allocation request (PMIX_SPAWN_ALLOC)
                                                                       // to be executed before this job is launched: the array's first
                                                                       // element carries the directive, the rest are the request's info
#define PRTE_JOB_SPAWN_ALLOC_ID             (PRTE_JOB_START_KEY + 133) // char* - PMIX_ALLOC_ID of the allocation obtained FOR this job by
                                                                       // PRTE_JOB_SPAWN_ALLOC. Present only while the job owes that
                                                                       // allocation a release should it fail to launch
#define PRTE_JOB_SPAWN_ALLOC_STATUS         (PRTE_JOB_START_KEY + 134) // int32_t - the spawn status held while the allocation obtained for a
                                                                       // failed job is handed back, and delivered once it has been
#define PRTE_JOB_ENVARS_HARVESTED           (PRTE_JOB_START_KEY +  90) // envars have already been harvested
#define PRTE_JOB_OUTPUT_NOCOPY              (PRTE_JOB_START_KEY +  91) // bool - do not copy output to stdout/err
#define PRTE_JOB_RANK_OUTPUT                (PRTE_JOB_START_KEY +  92) // bool - tag stdout/stderr with rank
#define PRTE_SPAWN_TIMEOUT                  (PRTE_JOB_START_KEY +  93) // int32 - number of seconds to spawn before terminating it as timed out
#define PRTE_JOB_RAW_OUTPUT                 (PRTE_JOB_START_KEY +  94) // bool - do not buffer output
#define PRTE_JOB_EXEC_AGENT                 (PRTE_JOB_START_KEY +  95) // char* - string specifying the cmd to use when exec'ing the local proc
#define PRTE_JOB_NOAGG_HELP                 (PRTE_JOB_START_KEY +  96) // bool - do not aggregate show_help messages
#define PRTE_JOB_COLOCATE_PROCS             (PRTE_JOB_START_KEY +  97) // pmix_data_array_t - colocate this job's procs with the given ones
#define PRTE_JOB_COLOCATE_NPERPROC          (PRTE_JOB_START_KEY +  98) // uint16_t - number of procs to colocate at each proc
#define PRTE_JOB_COLOCATE_NPERNODE          (PRTE_JOB_START_KEY +  99) // uint16_t - number of procs to colocate on node of each proc
#define PRTE_JOB_TAG_OUTPUT_DETAILED        (PRTE_JOB_START_KEY + 100) // bool - include [hostname:pid] in output stream tag
#define PRTE_JOB_TAG_OUTPUT_FULLNAME        (PRTE_JOB_START_KEY + 101) // bool - use full namespace in output stream tag
#define PRTE_JOB_ERROR_NONZERO_EXIT         (PRTE_JOB_START_KEY + 102) // bool - mark it as an error if a proc exits with non-zero status
#define PRTE_JOB_CONTROLS                   (PRTE_JOB_START_KEY + 103) // char* - Directives controlling job behavior
#define PRTE_JOB_SHOW_PROGRESS              (PRTE_JOB_START_KEY + 104) // bool - show launch progress of this job
#define PRTE_JOB_RECOVERABLE                (PRTE_JOB_START_KEY + 105) // bool - job processes can be recovered, do not terminate upon
                                                                       //        process failure
#define PRTE_JOB_NOTIFY_ERRORS              (PRTE_JOB_START_KEY + 106) // bool - provide PMIx events on errors
#define PRTE_JOB_AUTORESTART                (PRTE_JOB_START_KEY + 107) // bool - automatically restart failed processes
#define PRTE_JOB_OUTPUT_PROCTABLE           (PRTE_JOB_START_KEY + 108) // char* - string specifying where the output is to go, with a '-'
                                                                       //         indicating stdout, '+' indicating stderr, else path
#define PRTE_JOB_DISPLAY_PROCESSORS         (PRTE_JOB_START_KEY + 109) // char* - string displaying nodes whose avail CPUs
                                                                       //         are to be displayed
#define PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT   (PRTE_JOB_START_KEY + 110) // bool - display output in machine parsable format
#define PRTE_JOB_EXTEND_DVM                 (PRTE_JOB_START_KEY + 111) // bool - DVM is being extended
#define PRTE_JOB_SESSION_ID                 (PRTE_JOB_START_KEY + 112) // uint32_t - session id of this job
#define PRTE_JOB_ALLOC_ID                   (PRTE_JOB_START_KEY + 113) // char* - string identifier assigned by the host for the session
                                                                       //         within which the job is to execute
#define PRTE_JOB_REF_ID                     (PRTE_JOB_START_KEY + 114) // char* - string identifier assigned by the user to an allocation
                                                                       //         request - carried along with the session that resulted
                                                                       //         from the request
#define PRTE_JOB_BINDING_LIMIT              (PRTE_JOB_START_KEY + 115) // (uint16_t) - Max number of procs to bind to specified
                                                                       //          target type before moving to next target
#define PRTE_JOB_CHILD_SEP                  (PRTE_JOB_START_KEY + 116) // bool - child job is to be considered independent
                                                                       //        from its parent, do not terminate if
                                                                       //        parent dies first
#define PRTE_JOB_GPU_SUPPORT                (PRTE_JOB_START_KEY + 117) // bool - enable/disable GPU support in app
#define PRTE_JOB_PREFIX                     (PRTE_JOB_START_KEY + 118) // string - PRTE_PREFIX for daemons
#define PRTE_JOB_PMIX_PREFIX                (PRTE_JOB_START_KEY + 119) // string - PMIX_PREFIX for daemons
#define PRTE_JOB_FWD_ENVIRONMENT            (PRTE_JOB_START_KEY + 120) // bool - forward local environment to procs in this job
#define PRTE_JOB_REPORT_PHYSICAL_CPUS       (PRTE_JOB_START_KEY + 121) // bool - report using physical (vs logical) cpu IDs
#define PRTE_JOB_ALLOC_DISPLAYED            (PRTE_JOB_START_KEY + 122) // bool - allocation has been displayed
#define PRTE_JOB_DO_NOT_SPAWN               (PRTE_JOB_START_KEY + 123) // bool - do not spawn app procs
#define PRTE_JOB_SPAWN_TARGET               (PRTE_JOB_START_KEY + 124) // char* - comma-delimited list of PMIX_ALLOC_ID strings naming the
                                                                       // allocations (sessions) this job may map onto; empty token = default session
#define PRTE_JOB_OUTPUT_FILE_PATTERN        (PRTE_JOB_START_KEY + 125) // bool - treat PRTE_JOB_OUTPUT_TO_FILE as a name pattern the user
                                                                       // controls instead of annotating it with nspace and rank
#define PRTE_JOB_REPORT_CHILD_SEP           (PRTE_JOB_START_KEY + 126) // bool - report the exit status of child jobs separately: return the
                                                                       // primary job's status only, rather than the first non-zero status
                                                                       // returned by the primary job or any job it spawned
#define PRTE_JOB_NO_IOF_INHERIT             (PRTE_JOB_START_KEY + 127) // bool - this job is NOT to inherit the output forwarding of the job
                                                                       // that spawned it. Recorded by the mapper, which is where the
                                                                       // inherit question is resolved, and read where the job's PMIx
                                                                       // information is built, which is where it has to be told to PMIx.
                                                                       // Deliberately NOT PRTE_JOB_NOINHERIT: that one is consulted when
                                                                       // this job later becomes a parent itself, so reusing it would make
                                                                       // a non-inheriting child silently refuse to pass mapping,
                                                                       // ranking and binding on to a grandchild

#define PRTE_JOB_XTERM                      (PRTE_JOB_START_KEY + 135) // char* - "--xterm" value: the ranks whose output is to be shown
                                                                       // in their own xterm window, in prte_parse_xterm_option() syntax.
                                                                       // A job attribute - not a DVM-wide setting - because a persistent
                                                                       // DVM's daemons were started long before the job that asks for it

#define PRTE_JOB_OWNER_UID                  (PRTE_JOB_START_KEY + 136) // uint32_t - the user the job belongs to, as recorded on the HNP
                                                                       // (jdata->uid). Carried to every daemon so each can name the owner
                                                                       // when it registers the job with PMIx - PMIx decides who may access
                                                                       // a job's data by it
#define PRTE_JOB_OWNER_GID                  (PRTE_JOB_START_KEY + 137) // uint32_t - that user's group, as recorded on the HNP (jdata->gid)
#define PRTE_JOB_MEMBIND                    (PRTE_JOB_START_KEY + 138) // uint16_t - the job's "--membind": the prte_hwloc_base_memattr_t
                                                                       // to bind its procs' memory by, unless an app gives its own
                                                                       // (PRTE_APP_MEMBIND). Takes precedence over the
                                                                       // hwloc_default_membind MCA parameter
#define PRTE_JOB_NO_PARENT_PROC             (PRTE_JOB_START_KEY + 139) // bool - a tool asked for this job for itself, so it has no
                                                                       // parent process - even when the tool holds an application
                                                                       // process's identity, as a prun in a job script does. Not
                                                                       // linked into its requester's spawn tree, connected to it,
                                                                       // or told it has a PMIX_PARENT_ID
#define PRTE_JOB_MAP_NIC                    (PRTE_JOB_START_KEY + 140) // uint16_t - NICs from its GPU's root complex given to each proc
#define PRTE_JOB_ADD_TO_NSPACE              (PRTE_JOB_START_KEY + 141) // char* - the running job a spawn request is adding its procs to
                                                                       // (PMIX_SPAWN_ADD_TO_NSPACE). Set on the request, which is
                                                                       // never itself a job: its apps join the named one
#define PRTE_JOB_GROW_APP                   (PRTE_JOB_START_KEY + 142) // int32_t - index of the first app a grow in flight added to
                                                                       // this job: the mapper places only that app and those after it
#define PRTE_JOB_GROW_RANK                  (PRTE_JOB_START_KEY + 143) // uint32_t - first rank a grow in flight added to this job. A
                                                                       // daemon reports the launch and registration of those ranks
                                                                       // only - the ones below were counted when the job started
#define PRTE_JOB_NSPACE_UPDATE              (PRTE_JOB_START_KEY + 144) // bool - register the job with the PMIx server as an update of
                                                                       // the namespace it already holds (PMIX_NSPACE_UPDATE)
#define PRTE_JOB_RLIMITS                    (PRTE_JOB_START_KEY + 145) // char* - the resource limits the job's requester asked its procs
                                                                       // to run under (PMIX_SPAWN_RLIMITS), checked at the spawn. Each
                                                                       // daemon lowers a child's limits to them before it execs

#define PRTE_JOB_PSET_NAME                  (PRTE_JOB_START_KEY + 146) // char* - name of the job's launch process set
#define PRTE_JOB_PSETOP_ID                  (PRTE_JOB_START_KEY + 147) // char* - id of the set operation that launched the job
#define PRTE_JOB_DPP_ROOT                   (PRTE_JOB_START_KEY + 148) // char* - nspace of the job a set operation launched
                                                                       //         this job's procs for

#define PRTE_JOB_MAX_KEY (PRTE_JOB_START_KEY + 200)

/*** PROC FLAGS - never sent anywhere ***/
typedef uint16_t prte_proc_flags_t;
#define PRTE_PROC_FLAG_ALIVE            0x0001 // proc has been launched and has not yet terminated
#define PRTE_PROC_FLAG_ABORT            0x0002 // proc called abort
#define PRTE_PROC_FLAG_UPDATED          0x0004 // proc has been updated and need to be included in the next pidmap message
#define PRTE_PROC_FLAG_LOCAL            0x0008 // indicate that this proc is local
#define PRTE_PROC_FLAG_REPORTED         0x0010 // indicate proc has reported in
#define PRTE_PROC_FLAG_REG              0x0020 // proc has registered
#define PRTE_PROC_FLAG_HAS_DEREG        0x0040 // proc has deregistered
#define PRTE_PROC_FLAG_AS_MPI           0x0080 // proc is MPI process
#define PRTE_PROC_FLAG_IOF_COMPLETE     0x0100 // IOF has completed
#define PRTE_PROC_FLAG_WAITPID          0x0200 // waitpid fired
#define PRTE_PROC_FLAG_RECORDED         0x0400 // termination has been recorded
#define PRTE_PROC_FLAG_DATA_IN_SM       0x0800 // modex data has been stored in the local shared memory region
#define PRTE_PROC_FLAG_DATA_RECVD       0x1000 // modex data for this proc has been received
#define PRTE_PROC_FLAG_SM_ACCESS        0x2000 // indicate if process can read modex data from shared memory region
#define PRTE_PROC_FLAG_TERM_REPORTED    0x4000 // proc termination has been reported
#define PRTE_PROC_FLAG_KILL_PENDING     0x8000 // ordered to die while its fork was still in flight


/***   PROCESS ATTRIBUTE KEYS   ***/
#define PRTE_PROC_START_KEY PRTE_JOB_MAX_KEY

// PRTE_PROC_START_KEY + 1 RETIRED (was PRTE_PROC_NOBARRIER) - do not reuse
#define PRTE_PROC_PRIOR_NODE        (PRTE_PROC_START_KEY + 5) // void* - pointer to prte_node_t where this proc last executed
#define PRTE_PROC_NRESTARTS         (PRTE_PROC_START_KEY + 6) // int32 - number of times this process has been restarted
#define PRTE_PROC_RESTART_TIME      (PRTE_PROC_START_KEY + 7) // timeval - time of last restart
#define PRTE_PROC_FAST_FAILS        (PRTE_PROC_START_KEY + 8) // int32 - number of failures in "fast" window
#define PRTE_PROC_CKPT_STATE        (PRTE_PROC_START_KEY + 9)  // size_t - ckpt state
#define PRTE_PROC_SNAPSHOT_REF      (PRTE_PROC_START_KEY + 10) // string - snapshot reference
#define PRTE_PROC_SNAPSHOT_LOC      (PRTE_PROC_START_KEY + 11) // string - snapshot location
#define PRTE_PROC_NODENAME          (PRTE_PROC_START_KEY + 12) // string - node where proc is located, used only by tools
#define PRTE_PROC_CGROUP            (PRTE_PROC_START_KEY + 13) // string - name of cgroup this proc shall be assigned to
#define PRTE_PROC_NBEATS            (PRTE_PROC_START_KEY + 14) // int32 - number of heartbeats in current window
#define PRTE_PROC_DEVICE_ID         (PRTE_PROC_START_KEY + 15) // pmix_data_array_t of pmix_device_t - the devices this proc was mapped against, always an array even for one

#define PRTE_PROC_MAX_KEY (PRTE_PROC_START_KEY + 100)

/*** RML ATTRIBUTE keys ***/
#define PRTE_RML_START_KEY              PRTE_PROC_MAX_KEY
#define PRTE_RML_TRANSPORT_TYPE         (PRTE_RML_START_KEY + 1) // string - null terminated string containing transport type
#define PRTE_RML_PROTOCOL_TYPE          (PRTE_RML_START_KEY + 2) // string - protocol type (e.g., as returned by fi_info)
#define PRTE_RML_CONDUIT_ID             (PRTE_RML_START_KEY + 3) // prte_rml_conduit_t - conduit_id for this transport
#define PRTE_RML_INCLUDE_COMP_ATTRIB    (PRTE_RML_START_KEY + 4) // string - comma delimited list of RML component names to be considered
#define PRTE_RML_EXCLUDE_COMP_ATTRIB    (PRTE_RML_START_KEY + 5) // string - comma delimited list of RML component names to be excluded
#define PRTE_RML_TRANSPORT_ATTRIB       (PRTE_RML_START_KEY + 6) // string - comma delimited list of transport types to be considered
                                                                 // (e.g., "fabric,ethernet")
#define PRTE_RML_QUALIFIER_ATTRIB       (PRTE_RML_START_KEY + 7) // string - comma delimited list of qualifiers (e.g., routed=direct,bandwidth=xxx)
#define PRTE_RML_PROVIDER_ATTRIB        (PRTE_RML_START_KEY + 8) // string - comma delimited list of provider names to be considered
#define PRTE_RML_PROTOCOL_ATTRIB        (PRTE_RML_START_KEY + 9) // string - comma delimited list of protocols to be considered (e.g., tcp,udp)
#define PRTE_RML_ROUTED_ATTRIB          (PRTE_RML_START_KEY + 10) // string - comma delimited list of routed modules to be considered

#define PRTE_RML_MAX_KEY (PRTE_RML_START_KEY + 100)

#define PRTE_ATTR_KEY_MAX PRTE_RML_MAX_KEY

/*** SESSION FLAGS ***/
typedef uint16_t prte_session_flags_t;
#define PRTE_SESSION_FLAG_DYNAMIC       0x0001 // session was dynamically allocated
#define PRTE_SESSION_FLAG_RESERVED      0x0002 // nodes withheld from default pool
#define PRTE_SESSION_FLAG_DETACHED      0x0004 // session lifetime is independent of its owning
                                               // namespace (PMIX_SESSION_SEP) - the inheritance
                                               // disposition is not fired when that namespace ends
#define PRTE_SESSION_FLAG_PAUSED        0x0008 // every job in the session has been stopped by a
                                               // PMIX_SESSION_PAUSE directive
#define PRTE_SESSION_FLAG_SCHEDULER     0x0010 // session was instantiated by the scheduler via
                                               // PMIx_Session_control, so its completion must be
                                               // reported back to the scheduler
#define PRTE_SESSION_FLAG_TERMINATING   0x0020 // a PMIX_SESSION_TERMINATE is in flight - the
                                               // session is reclaimed once its jobs have retired
#define PRTE_SESSION_FLAG_AUTO_COMPLETE 0x0040 // the session exists to run the jobs it was
                                               // instantiated with, so it is reclaimed when the
                                               // last of them retires rather than persisting
                                               // until an explicit terminate
#define PRTE_SESSION_FLAG_GROUP_ACCESS  0x0100 // the members of owner_gid may use and change the
                                               // session: its group was named for it, not filled
                                               // in from the requester's own
#define PRTE_SESSION_FLAG_LIMIT_HELD    0x0080 // the session's time limit was set by the scheduler
                                               // or by a user who may change the DVM, so only they
                                               // may change it (prte_pmix_server_session_set_limit)
#define PRTE_SESSION_FLAG_PENDING       0x0200 // the scheduler has queued the request for this
                                               // allocation but not granted it: the session holds
                                               // no nodes, and only the lookups that say so find
                                               // it (see prte_get_pending_session)
#define PRTE_SESSION_FLAG_LAUNCHING     0x0400 // the job the scheduler instantiated the session
                                               // with is being launched, and the scheduler has
                                               // not yet been answered: the answer, not a
                                               // completion report, settles the session until
                                               // then (instantiate_spawn_cb)


/*** FLAG OPS ***/
#define PRTE_FLAG_SET(p, f)   ((p)->flags |= (f))
#define PRTE_FLAG_UNSET(p, f) ((p)->flags &= ~(f))
#define PRTE_FLAG_TEST(p, f)  ((p)->flags & (f))

PRTE_EXPORT const char *prte_attr_key_to_str(prte_attribute_key_t key);

/*** BOOLEAN ATTRIBUTES ARE THREE-STATE ***
 *
 * A boolean attribute answers one of three things, and conflating the last
 * two is the defect this type exists to prevent:
 *
 *   PRTE_ATTR_TRUE     - it is on the list, and its value is true
 *   PRTE_ATTR_FALSE    - it is on the list, and its value is false
 *   PRTE_ATTR_NOT_SET  - it is not on the list, so NOBODY HAS SAID
 *
 * "Not set" is not a truth value.  It is what a caller consults a default
 * for - an MCA parameter, a personality's policy, an inherited setting -
 * and a reader that cannot tell it from "false" cannot apply one.
 *
 * Booleans therefore have their own accessor rather than riding
 * prte_get_attribute(), which answers only "found / not found" and would
 * report all three states through a bool.  That is not a hypothetical
 * hazard: it is how PMIX_DO_NOT_LAUNCH=false came to mean "do not launch",
 * a false value being present and every reader testing presence.
 */
typedef enum {
    PRTE_ATTR_NOT_SET = 0,
    PRTE_ATTR_FALSE,
    PRTE_ATTR_TRUE
} prte_attr_state_t;

/* Retrieve a BOOLEAN attribute's state. The value is the return, so there is
 * no storage to pass in and nothing to unload. */
PRTE_EXPORT prte_attr_state_t prte_get_bool_attribute(pmix_list_t *attributes,
                                                      prte_attribute_key_t key);

/* Shorthand for the commonest question - "was this explicitly turned ON?" -
 * where NOT_SET and FALSE are the same answer because the caller has a
 * default of its own and it is "off".  Reach for prte_get_bool_attribute()
 * directly wherever the three states differ; that is the whole reason it
 * returns them. */
#define PRTE_ATTR_IS_TRUE(attrs, key) \
    (PRTE_ATTR_TRUE == prte_get_bool_attribute((attrs), (key)))

/* Record a BOOLEAN attribute's value. Both truths are STORED - a false one
 * is not the same as an absent one, and removing it would throw away the
 * fact that someone said so. Use prte_remove_attribute() to return a key to
 * the "nobody has said" state. */
PRTE_EXPORT int prte_set_bool_attribute(pmix_list_t *attributes, prte_attribute_key_t key,
                                        bool local, bool value);

/* Retrieve the named attribute from a list.  NOT for PMIX_BOOL - see above. */
PRTE_EXPORT bool prte_get_attribute(pmix_list_t *attributes, prte_attribute_key_t key, void **data,
                                    pmix_data_type_t type);

/* Set the named attribute in a list, overwriting any prior entry.
 * NOT for PMIX_BOOL - see above. */
PRTE_EXPORT int prte_set_attribute(pmix_list_t *attributes, prte_attribute_key_t key, bool local,
                                   void *data, pmix_data_type_t type);

/* Remove the named attribute from a list */
PRTE_EXPORT void prte_remove_attribute(pmix_list_t *attributes, prte_attribute_key_t key);

PRTE_EXPORT prte_attribute_t *prte_fetch_attribute(pmix_list_t *attributes, prte_attribute_t *prev,
                                                   prte_attribute_key_t key);

/* Add an attribute to the front of a list, keeping any prior entry with the
 * same key - use for the multi-valued attributes (the envar directives) when
 * the new entry must be applied BEFORE the ones already there.  Note that
 * prepending a block of entries one at a time reverses that block: walk the
 * source in reverse if its internal order matters. */
PRTE_EXPORT int prte_prepend_attribute(pmix_list_t *attributes, prte_attribute_key_t key,
                                       bool local, void *data, pmix_data_type_t type);

/* Add an attribute to the end of a list, keeping any prior entry with the
 * same key.  This is what preserves the order a set of multi-valued
 * attributes was generated in - which, for the envar directives, is the
 * order the user gave them on the command line. */
PRTE_EXPORT int prte_append_attribute(pmix_list_t *attributes, prte_attribute_key_t key,
                                      bool local, void *data, pmix_data_type_t type);

PRTE_EXPORT int prte_attr_load(prte_attribute_t *kv, void *data, pmix_data_type_t type);

PRTE_EXPORT int prte_attr_unload(prte_attribute_t *kv, void **data, pmix_data_type_t type);

PRTE_EXPORT char *prte_attr_print_list(pmix_list_t *attributes);

/*
 * Register a handler for converting attr keys to strings
 *
 * Handlers will be invoked by prte_attr_key_to_str to return the appropriate value.
 */
typedef char *(*prte_attr2str_fn_t)(prte_attribute_key_t key);

PRTE_EXPORT int prte_attr_register(const char *project, prte_attribute_key_t key_base,
                                   prte_attribute_key_t key_max, prte_attr2str_fn_t converter);

/** FOR DIAGNOSTIC PURPOSES **/
#define PRTE_SHOW_ATTRS(a)                                                          \
    do {                                                                            \
        char *_output = prte_attr_print_list((a));                                  \
        fprintf(stderr, "[%s:%s:%d]\n%s\n", __FILE__, __func__, __LINE__, _output); \
        free(_output);                                                              \
    } while (0)
#endif

// forward declarations
struct prte_proc_t;
struct prte_node_t;
struct prte_app_context_t;
struct prte_job_t;
struct prte_session_t;

PRTE_EXPORT char* prte_print_proc_flags(struct prte_proc_t *p);
PRTE_EXPORT char* prte_print_node_flags(struct prte_node_t *p);
PRTE_EXPORT char* prte_print_app_flags(struct prte_app_context_t *p);
PRTE_EXPORT char* prte_print_job_flags(struct prte_job_t *p);
PRTE_EXPORT char* prte_print_session_flags(struct prte_session_t *ptr);
