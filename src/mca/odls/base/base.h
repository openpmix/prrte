/*
 * Copyright (c) 2004-2006 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2013      Los Alamos National Security, LLC.  All rights reserved.
 * Copyright (c) 2017-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      SiPearl.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 */

#ifndef MCA_ODLS_BASE_H
#define MCA_ODLS_BASE_H

/*
 * includes
 */
#include "prte_config.h"

#if PRTE_HAVE_SCHED_SETAFFINITY
#    ifndef _GNU_SOURCE
#        define _GNU_SOURCE
#    endif
#    include <sched.h>
#endif

#include "src/hwloc/hwloc-internal.h"
#include "src/mca/mca.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/iof/base/iof_base_setup.h"
#include "src/mca/odls/odls.h"
#include "src/util/sys_limits.h"
#include <errno.h>

/* The errno recorded in membind_prep_errno when a memory binding by
 * attribute found no node to bind to - no local, allowed NUMA node with a
 * value for the attribute. Neither set_mempolicy() nor sched_setaffinity()
 * returns it, so bind_errmsg() can name the cause instead of printing
 * strerror(). */
#ifdef ENODATA
#define PRTE_ODLS_MEMATTR_NODATA ENODATA
#else
#define PRTE_ODLS_MEMATTR_NODATA ENOENT
#endif

BEGIN_C_DECLS

/*
 * General ODLS types
 */

typedef struct {
    /** Verbose/debug output stream */
    int output;
    bool signal_direct_children_only;
    char *exec_agent;
    /* send each daemon its own procs' bindings instead of broadcasting
     * everybody's to everybody */
    bool scatter_cpusets;
    /* launches and cpuset slices that are waiting for each other */
    pmix_list_t pending_slices;
    /* wait trackers of children that ended before their launch reported */
    pmix_list_t early_exits;
    /* microseconds to stall between fork() and the store of the child's
     * pid - a fault-injection hook, see odls_base_frame.c */
    int fork_publish_delay;
    /* the groups this daemon has found a way to run a job under, other
     * than its own - prte_odls_group_t, see odls_base_group.c */
    pmix_list_t groups;
} prte_odls_globals_t;

/* How a child of ours comes to run under a group that is not ours. Made
 * once, on the progress thread, and never changed after that, so the
 * threads that fork may read it */
typedef struct {
    pmix_list_item_t super;
    gid_t gid;
    /* a copy of prte_run_group that runs under gid: open, or where the
     * system cannot execute an open file, its path */
    int fd;
    char *path;
    /* or, when neither will do, the sg command that runs it */
    char **argv;
} prte_odls_group_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_odls_group_t);

PRTE_EXPORT extern prte_odls_globals_t prte_odls_globals;

/*
 * MCA framework
 */
PRTE_EXPORT extern pmix_mca_base_framework_t prte_odls_base_framework;
/*
 * Select an available component.
 */
PRTE_EXPORT int prte_odls_base_select(void);

/* define a function that will fork a local proc */
typedef int (*prte_odls_base_fork_local_proc_fn_t)(void *cd);

/*
 * Default functions that are common to most environments - can
 * be overridden by specific environments if they need something
 * different (e.g., bproc)
 */
PRTE_EXPORT int prte_odls_base_default_get_add_procs_data(pmix_data_buffer_t *data,
                                                          pmix_nspace_t job);

PRTE_EXPORT int prte_odls_base_default_construct_child_list(pmix_data_buffer_t *data,
                                                            pmix_nspace_t *job,
                                                            prte_odls_base_fork_local_proc_fn_t fork_local);

/* Send each daemon in the job's map the bindings of the procs it is about
 * to fork - the part of the launch message that is of no use to anybody
 * else.  Called on the master, immediately before the launch message is
 * broadcast; the two arrive in either order and the receiver waits for
 * whichever is second. */
PRTE_EXPORT int prte_odls_base_send_cpuset_slices(prte_job_t *jdata);

/* True while this daemon holds the job but has not yet been sent the
 * bindings of the procs it will fork.  A binding question about one of them
 * has no answer yet - and "no cpuset" would be the wrong one. */
PRTE_EXPORT bool prte_odls_base_awaiting_cpusets(const pmix_nspace_t nspace);

/* Drop whatever this daemon has parked for a job - a slice with no launch
 * yet, or a launch still waiting for its slice.  Called when the DVM cleans
 * the job up: past that point neither half will ever be completed, and a
 * parked launch that outlived its job would register and fork the procs of
 * a job that is over if the other half arrived after all. */
PRTE_EXPORT void prte_odls_base_discard_slices(const pmix_nspace_t nspace);

/* Receive one - registered on PRTE_RML_TAG_LAUNCH_SLICE by every daemon,
 * including the master (which never receives one). */
PRTE_EXPORT void prte_odls_base_recv_cpuset_slice(int status, pmix_proc_t *sender,
                                                  pmix_data_buffer_t *buffer,
                                                  prte_rml_tag_t tag, void *cbdata);

PRTE_EXPORT void prte_odls_base_spawn_proc(int fd, short sd, void *cbdata);

/* Apply the job's, then the app's, envar directives (SET/ADD/UNSET/
 * PREPEND/APPEND) to app->env. Called by the launch path once per app;
 * exported so the unit tests can exercise the semantics directly. */
PRTE_EXPORT void prte_odls_base_process_envars(prte_job_t *jdata,
                                               prte_app_context_t *app);

/* define an object for fork/exec the local proc */
typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    char *cmd;
    char *wdir;
    char **argv;
    char **env;
    prte_job_t *jdata;
    prte_app_context_t *app;
    prte_proc_t *child;
    bool index_argv;
    /* The job attributes the fork path consults, resolved on the progress
     * thread before dispatch.  The fork runs on a worker, and the job's
     * attribute list is not safe to walk from one: the progress thread can
     * add to it at the same moment - the prted errmgr does when a sibling
     * of this proc fails - and a list append links the new item in before
     * its own next pointer is set. */
    bool do_not_spawn;
    bool stop_on_exec;
    bool report_bindings;
    bool hwt_cpus;
    bool report_physical_cpus;
    char *exec_agent;
    /* the job's "--xterm" value (PRTE_JOB_XTERM), and - when it names
     * this caddy's child - the xterm command to run the child under,
     * both settled on the progress thread before dispatch */
    char *xterm_spec;
    char **xterm_argv;
    /* Who the child runs as (prte_pmix_server_job_run_as), settled on the
     * progress thread before dispatch. When cred_switch is set the child
     * takes these groups, group and user before it execs - all looked up
     * here, because the child may make only async-signal-safe calls and a
     * group lookup is not one. cred_uid/cred_gid are the user and group
     * its PMIx registration names either way. */
    bool cred_switch;
    uid_t cred_uid;
    gid_t cred_gid;
    gid_t *cred_gids;
    int cred_ngids;
    /* set when the child stays our user and takes only the group cred_gid:
     * cred_setgid when we are root, and can just do it. Else group, which
     * says what to execute in place of the application, and the arguments
     * and environment to give it (prte_odls_base_group_prepare) -
     * group_stack is the place in that environment for the child to put
     * its stack limit. group is not ours to release. */
    bool cred_setgid;
    prte_odls_group_t *group;
    char **group_argv;
    char **group_env;
    char *group_stack;
    prte_iof_base_io_conf_t opts;
    prte_odls_base_fork_local_proc_fn_t fork_local;
    /* CPU/memory binding computed by the parent
       (prte_odls_base_prepare_binding) for the child to apply in the
       async-signal-safe window before execve(), so the child does no
       allocation or parsing of its own. */
    hwloc_cpuset_t bind_cpuset;         /* target cpu set, NULL if no binding */
    bool bind_fatal;                    /* preparation hit a required-binding error */
    bool do_membind;                    /* also apply the memory binding policy */
    prte_hwloc_base_memattr_t membind_memattr; /* --membind for this child's app,
                                                  else its job's, else the MCA
                                                  default - resolved on the
                                                  progress thread with the rest */
    hwloc_membind_policy_t membind_policy;
    int membind_flags;
    int membind_prep_errno;             /* nonzero: report this instead of
                                           attempting the memory binding */
    int membind_mode;                   /* MPOL_* mode for set_mempolicy() */
    unsigned long *membind_nodemask;    /* NULL for MPOL_DEFAULT */
    unsigned long membind_maxnode;      /* bits in membind_nodemask */
#if PRTE_HAVE_SCHED_SETAFFINITY
    cpu_set_t *bind_mask;               /* CPU_ALLOC'd mask for sched_setaffinity */
    size_t bind_masksize;               /* CPU_ALLOC_SIZE of bind_mask */
#endif
    /* the resource limits the job's requester asked for (PRTE_JOB_RLIMITS),
     * parsed here for the child to lower its own to before it execs - it
     * may make only async-signal-safe calls, and parsing is not one */
    prte_rlimit_t *rlimits;
    size_t nrlimits;
} prte_odls_spawn_caddy_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_odls_spawn_caddy_t);

/* define an object for starting local launch */
typedef struct {
    pmix_object_t object;
    prte_event_t *ev;
    pmix_nspace_t job;
    prte_odls_base_fork_local_proc_fn_t fork_local;
    int retries;
} prte_odls_launch_local_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_odls_launch_local_t);

#define PRTE_ACTIVATE_LOCAL_LAUNCH(j, f)                           \
    do {                                                           \
        prte_odls_launch_local_t *ll;                              \
        ll = PMIX_NEW(prte_odls_launch_local_t);                   \
        PMIX_LOAD_NSPACE(ll->job, (j));                            \
        ll->fork_local = (f);                                      \
        prte_event_set(prte_event_base, ll->ev, -1, PRTE_EV_WRITE, \
                       prte_odls_base_default_launch_local, ll);   \
        prte_event_active(ll->ev, PRTE_EV_WRITE, 1);               \
    } while (0);

PRTE_EXPORT void prte_odls_base_default_launch_local(int fd, short sd, void *cbdata);

PRTE_EXPORT void prte_odls_base_default_wait_local_proc(int fd, short sd, void *cbdata);

/* define a function type to signal a local proc */
typedef int (*prte_odls_base_signal_local_fn_t)(pid_t pid, int signum);

/* Check an app's working directory, if check_cwd, and its executable, if
 * check_app, as uid/gid, in a child. With check_cwd the directory is
 * entered, falling back to that user's home directory when usercwd is
 * false, and on success app->cwd and *wdir take what was used and the
 * absolute directory, and the app's PWD is set; without it the directory
 * is only entered. With check_app the executable is resolved through the
 * app's PATH and checked for execution, and app->app takes what was found
 * - so it is called once the app's environment is complete. Returns PMIx's PMIX_ERR_JOB_WDIR_NOT_ACCESSIBLE,
 * PMIX_ERR_JOB_EXE_NOT_FOUND or PMIX_ERR_EXE_NOT_ACCESSIBLE as
 * pmix_util_check_context_cwd()/_app() would. Used for a job whose owner
 * is not the daemon's own user. */
PRTE_EXPORT int prte_odls_base_check_as_owner(prte_app_context_t *app, char **wdir, uid_t uid,
                                              gid_t gid, bool usercwd, bool check_cwd,
                                              bool check_app);

PRTE_EXPORT int
prte_odls_base_default_signal_local_procs(const pmix_proc_t *proc, int32_t signal,
                                          prte_odls_base_signal_local_fn_t signal_local);

/* define a function type for killing a local proc */
typedef int (*prte_odls_base_kill_local_fn_t)(pid_t pid, int signum);

/* define a function type to detect that a child died */
typedef bool (*prte_odls_base_child_died_fn_t)(prte_proc_t *child);

PRTE_EXPORT int prte_odls_base_default_kill_local_procs(pmix_pointer_array_t *procs,
                                                        prte_odls_base_kill_local_fn_t kill_local);

PRTE_EXPORT int prte_odls_base_default_restart_proc(prte_proc_t *child,
                                                    prte_odls_base_fork_local_proc_fn_t fork_local);

/*
 * Preload binary/files functions
 */
PRTE_EXPORT int prte_odls_base_preload_files_app_context(prte_app_context_t *context);

/* Binding support.
 *
 * prte_odls_base_prepare_binding runs in the parent before the fork: it
 * parses the mapper's cpuset, classifies the binding, precomputes the
 * memory-binding policy and (where available) the raw sched_setaffinity
 * mask, and emits any --report-bindings / warning output. It stashes the
 * result on the caddy.  prte_odls_base_set then runs in the forked child,
 * in the async-signal-safe window before execve(), and only issues the
 * bind syscalls, reporting failures up the pipe. */
PRTE_EXPORT void prte_odls_base_prepare_binding(prte_odls_spawn_caddy_t *cd);

/* Translate the caddy's cpu binding into the mode and kernel nodemask that
 * set_mempolicy(2) takes, exactly as hwloc_set_membind() would - the child
 * then has only the syscall left to issue. Called by
 * prte_odls_base_prepare_binding in the parent; exported (and compiled on
 * every platform, not just the ones that can issue the syscall) so the unit
 * tests can drive it directly against a known topology. */
PRTE_EXPORT void prte_odls_base_prepare_mempolicy(prte_odls_spawn_caddy_t *cd);
PRTE_EXPORT void prte_odls_base_set(prte_odls_spawn_caddy_t *cd, int write_fd);

/*
 * Async-signal-safe child->parent error reporting. These are called from
 * inside the forked child, in the window between fork() and execve(),
 * where only async-signal-safe operations are permitted. They write a
 * fixed-size record (no strings, no allocation, no show_help) up the pipe
 * to the waiting parent, which renders the human-readable diagnostic from
 * the code and errno. child_fail is fatal - it reports the failure and
 * terminates the child with _exit(); child_warn reports a non-fatal
 * condition and returns so the child can continue toward execve().
 */
PRTE_EXPORT void prte_odls_base_child_fail(int write_fd, int exit_status,
                                           prte_odls_child_err_t which,
                                           int errnum) __prte_attribute_noreturn__;
PRTE_EXPORT void prte_odls_base_child_warn(int write_fd, prte_odls_child_err_t which,
                                           int errnum);

/* In the forked child: become the user, group and groups the caddy names
 * (cd->cred_switch), and check that it took - reporting a failure up the
 * pipe, which does not return. Nothing to do when no switch is asked for.
 * Async-signal-safe; see odls_base_cred.c. */
PRTE_EXPORT void prte_odls_base_set_credentials(prte_odls_spawn_caddy_t *cd, int write_fd);

/* Find how a child of ours can be made to run under gid, a group of our
 * user's that is not the one we run under - the way found before, or one
 * that has now been seen to work. None: PRTE_ERR_SILENT, the reasons having
 * been shown to jdata's requester, and nothing of the job may be started.
 * We must not be root. Progress thread only; see odls_base_group.c. */
PRTE_EXPORT int prte_odls_base_group_get(prte_job_t *jdata, gid_t gid, prte_odls_group_t **out);

/* Before the fork: build what cd's child executes to reach cd->group, and
 * then its application. write_fd is where it is to report. Nothing to do
 * without a cd->group. */
PRTE_EXPORT int prte_odls_base_group_prepare(prte_odls_spawn_caddy_t *cd, int write_fd);

/* In the forked child: execute it. Async-signal-safe. */
PRTE_EXPORT void prte_odls_base_group_exec(prte_odls_spawn_caddy_t *cd,
                                           int write_fd) __prte_attribute_noreturn__;

/* Whether `pid` names a child a module may signal, as its process group or
 * on its own.  A child is put in a group of its own at fork, whose id is
 * its pid, so nothing else qualifies: not 0 or a negative value - kill(0)
 * and kill(-0) are the caller's own group, the daemon's - and not 1, since
 * kill(-1) is every process the daemon may signal; nor the daemon itself
 * or its own group. */
PRTE_EXPORT bool prte_odls_base_child_pid_ok(pid_t pid);


/* Fail every local child of job "ns" belonging to app index "j" (UINT_MAX
 * for "every app"), recording status "s" as the proc's exit code.
 *
 * NB: "s" is stored verbatim and may be a PMIx status or a PRRTE one -
 * prte_render_launch_failure() switches on both. Do not convert it on the
 * way in; see the note in this framework's AGENTS.md. */
#define PRTE_ODLS_SET_ERROR(ns, s, j)                                                   \
do {                                                                                    \
    int _idx;                                                                           \
    prte_proc_t *_cld;                                                                  \
    unsigned int _j = (unsigned int)(j);                                                \
    int _s = (s);                                                                       \
    for (_idx = 0; _idx < prte_local_children->size; _idx++) {                          \
        _cld = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, _idx);  \
        if (NULL == _cld) {                                                             \
            continue;                                                                   \
        }                                                                               \
        if (PMIX_CHECK_NSPACE((ns), _cld->name.nspace) &&                               \
            (UINT_MAX == _j || _j == _cld->app_idx)) {                                  \
            _cld->exit_code = _s;                                                       \
            PRTE_ACTIVATE_PROC_STATE(&_cld->name, PRTE_PROC_STATE_FAILED_TO_LAUNCH);    \
        }                                                                               \
    }                                                                                   \
} while(0)

END_C_DECLS
#endif
