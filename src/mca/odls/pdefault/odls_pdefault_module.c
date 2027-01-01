/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2008 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2010 Oracle and/or its affiliates.  All rights reserved.
 * Copyright (c) 2007      Evergrid, Inc. All rights reserved.
 * Copyright (c) 2008-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2010      IBM Corporation.  All rights reserved.
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017      Rutgers, The State University of New Jersey.
 *                         All rights reserved.
 * Copyright (c) 2017      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * There is a complicated sequence of events that occurs when the
 * parent forks a child process that is intended to launch the target
 * executable.
 *
 * Before the child process exec's the target executable, it might tri
 * to set the affinity of that new child process according to a
 * complex series of rules.  This binding may fail in a myriad of
 * different ways.  A lot of this code deals with reporting that error
 * occurately to the end user.  This is a complex task in itself
 * because the child process is not "really" an PRTE process -- all
 * error reporting must be proxied up to the parent who can use normal
 * PRTE error reporting mechanisms.
 *
 * Here's a high-level description of what is occurring in this file:
 *
 * - parent opens a pipe
 * - parent forks a child
 * - parent blocks reading on the pipe: the pipe will either close
 *   (indicating that the child successfully exec'ed) or the child will
 *   write some proxied error data up the pipe
 *
 * - the child tries to set affinity and do other housekeeping in
 *   preparation of exec'ing the target executable
 * - if the child fails anywhere along the way, it sends a message up
 *   the pipe to the parent indicating what happened -- including a
 *   rendered error message detailing the problem (i.e., human-readable).
 * - it is important that the child renders the error message: there
 *   are so many errors that are possible that the child is really the
 *   only entity that has enough information to make an accuate error string
 *   to report back to the user.
 * - the parent reads this message + rendered string in and uses PRTE
 *   reporting mechanisms to display it to the user
 * - if the problem was only a warning, the child continues processing
 *   (potentially eventually exec'ing the target executable).
 * - if the problem was an error, the child exits and the parent
 *   handles the death of the child as appropriate (i.e., this ODLS
 *   simply reports the error -- other things decide what to do).
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <stdlib.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <errno.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_WAIT_H
#    include <sys/wait.h>
#endif
#include <signal.h>
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif
#ifdef HAVE_SYS_PARAM_H
#    include <sys/param.h>
#endif
#ifdef HAVE_NETDB_H
#    include <netdb.h>
#endif
#include <stdlib.h>
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif /* HAVE_SYS_STAT_H */
#include <stdarg.h>
#ifdef HAVE_SYS_SELECT_H
#    include <sys/select.h>
#endif
#ifdef HAVE_DIRENT_H
#    include <dirent.h>
#endif
#include <ctype.h>
#ifdef HAVE_SYS_PTRACE_H
#    include <sys/ptrace.h>
#endif

#include "src/class/pmix_pointer_array.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_getcwd.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/sys_limits.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/mca/iof/base/iof_base_setup.h"
#include "src/mca/plm/plm.h"
#include "src/mca/state/state.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"

#include "src/mca/odls/base/base.h"
#include "src/prted/pmix/pmix_server.h"
#include "odls_pdefault.h"

/* the highest signal number this platform defines, used to sweep every
 * signal back to its default disposition before we exec */
#ifndef _NSIG
#    define _NSIG 32
#endif

/*
 * Module functions (function pointers used in a struct)
 */
static int launch_local_procs(pmix_data_buffer_t *data);
static int kill_local_procs(pmix_pointer_array_t *procs);
static int signal_local_procs(const pmix_proc_t *proc, int32_t signal);
static int restart_proc(prte_proc_t *child);

/*
 * Explicitly declared functions so that we can get the noreturn
 * attribute registered with the compiler.
 */
static void do_child(prte_odls_spawn_caddy_t *cd, int write_fd,
                     int gate_fd) __prte_attribute_noreturn__;

/*
 * Module
 */
prte_odls_base_module_t prte_odls_pdefault_module = {
    .get_add_procs_data = prte_odls_base_default_get_add_procs_data,
    .launch_local_procs = launch_local_procs,
    .kill_local_procs = kill_local_procs,
    .signal_local_procs = signal_local_procs,
    .restart_proc = restart_proc
};

/* deliver a signal to a specified pid. */
static int odls_default_kill_local(pid_t pid, int signum)
{

    /* Refuse anything but a child's own group (prte_odls_base_child_pid_ok).
     * Both this function and send_signal() turn a pid into a process GROUP, and
     * kill(0) / kill(-0) means "every process in the CALLER's group" -
     * which is the daemon itself, its other children, and in a prterun the
     * launching tool too. A child sits at pid 0 whenever it has not forked
     * yet, failed to launch, or has already been reaped, so this is
     * reachable rather than theoretical; the base layer gates on it, and so
     * do we, because the consequence of getting it wrong once is the node's
     * daemon killing itself. A pid of 1 is worse: kill(-1) signals every
     * process the daemon may. */
    if (!prte_odls_base_child_pid_ok(pid)) {
        PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                             "%s odls:pdefault:kill refused for pid %d",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) pid));
        return PRTE_ERR_BAD_PARAM;
    }

#if HAVE_SETPGID
    /* Signal the process group the child was given at fork, so that any
     * processes it started see the signal too - that group and no other.
     * The child, running as the job's owner, may have moved itself into
     * another group of the session: that one is not ours to signal, so the
     * child is then signalled on its own as well, while the group we made
     * still holds whatever it started before it moved. A group with
     * nobody left in it answers ESRCH. */
    if (0 != kill(-pid, signum)) {
        if (ESRCH != errno) {
            PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                                 "%s odls:pdefault:SENT KILL %d TO PGRP %d GOT ERRNO %d",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), signum, (int) pid, errno));
            return errno;
        }
    }
    if (pid == getpgid(pid)) {
        PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                             "%s odls:pdefault:SENT KILL %d TO PGRP %d SUCCESS",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), signum, (int) pid));
        return 0;
    }
#endif

    if (0 != kill(pid, signum)) {
        if (ESRCH != errno) {
            PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                                 "%s odls:pdefault:SENT KILL %d TO PID %d GOT ERRNO %d",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), signum, (int) pid, errno));
            return errno;
        }
    }
    PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                         "%s odls:pdefault:SENT KILL %d TO PID %d SUCCESS",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), signum, (int) pid));
    return 0;
}

static int kill_local_procs(pmix_pointer_array_t *procs)
{
    int rc;

    rc = prte_odls_base_default_kill_local_procs(procs, odls_default_kill_local);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
    }
    return rc;
}

static void set_handler_default(int sig)
{
    struct sigaction act;

    act.sa_handler = SIG_DFL;
    act.sa_flags = 0;
    sigemptyset(&act.sa_mask);

    sigaction(sig, &act, (struct sigaction *) 0);
}

/* Close the descriptors from first up to, but not including, end - or all
 * from first on, with an end of -1. In the forked child. */
static void close_fds(int first, int end)
{
    long fd = 0, fdmax = 0;

    if (0 <= end && first >= end) {
        return;
    }
#if defined(HAVE_CLOSE_RANGE) && HAVE_DECL_CLOSE_RANGE
    if (0 == close_range((unsigned int) first, (0 > end) ? ~0U : (unsigned int) end - 1, 0)) {
        return;
    }
    /* the syscall can be missing at RUNTIME even when it was present
       at build time (an older kernel, or a seccomp policy that denies
       it) - fall back rather than leaving descriptors open */
#elif defined(HAVE_CLOSEFROM) && HAVE_DECL_CLOSEFROM
    if (0 > end) {
        closefrom(first);
        return;
    }
#endif
    fdmax = (0 > end) ? sysconf(_SC_OPEN_MAX) : (long) end;
    for (fd = first; fd < fdmax; fd++) {
        close((int) fd);
    }
}

static void do_child(prte_odls_spawn_caddy_t *cd, int write_fd, int gate_fd)
{
    int i;
    int keep[2] = {-1, -1};
    char byte;
    sigset_t sigs;

    /* Wait for the parent to release us.  Our pid is recorded by the
       thread that forked us - a worker thread - while the SIGCHLD reaper
       runs on the progress thread and attributes each pid it reaps by
       scanning the wait trackers for that same field.  A process that can
       run to completion before the store lands therefore matches no
       tracker at all, and its exit status is discarded: the proc never
       leaves RUNNING, the job never counts it terminated, and the launch
       hangs with all of its output already printed.  Nothing below this
       point - not even a failure report, which _exit()s - can happen until
       the parent has written the gate byte, so there is no window in which
       we can die unattributably.  A closed gate (EOF) releases us too, so
       a parent that dies mid-fork cannot strand us here. */
    while (0 > read(gate_fd, &byte, 1) && EINTR == errno) {
        continue;
    }
    close(gate_fd);

#if HAVE_SETPGID
    /* Set a new process group for this child, so that any
     * signals we send to it will reach any children it spawns */
    setpgid(0, 0);
#endif

    /* Everything from here to execve() runs in the async-signal-safe
       window after fork(): fork() copied only the calling thread and
       left any lock another thread held frozen in this child, so calling
       malloc/stdio/opendir/show_help can deadlock intermittently under
       load.  We therefore restrict ourselves to async-signal-safe calls
       and report any failure by writing a fixed-size record up the pipe
       (prte_odls_base_child_fail / _warn); the parent renders the
       human-readable diagnostic. */

    /* Setup the pipe to be close-on-exec */
    i = pmix_fd_set_cloexec(write_fd);
    if (0 != i) {
        prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_IOF_SETUP, errno);
        /* Does not return */
    }

    if (NULL != cd->child) {
        /* setup stdout/stderr so that any error messages that we
           may print out will get displayed back at prun.

           NOTE: Definitely do this AFTER we check contexts so
           that any error message from those two functions doesn't
           come out to the user. IF we didn't do it in this order,
           THEN a user who gives us a bad executable name or
           working directory would get N error messages, where
           N=num_procs. This would be very annoying for large
           jobs, so instead we set things up so that prun
           always outputs a nice, single message indicating what
           happened
        */
        if (PRTE_FLAG_TEST(cd->jdata, PRTE_JOB_FLAG_FORWARD_OUTPUT)) {
            if (PRTE_SUCCESS != prte_iof_base_setup_child(&cd->opts, &cd->env)) {
                prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_IOF_SETUP, errno);
                /* Does not return */
            }
        }

        /* now set any child-level controls such as binding */
        prte_odls_base_set(cd, write_fd);

    } else if (!PRTE_FLAG_TEST(cd->jdata, PRTE_JOB_FLAG_FORWARD_OUTPUT)) {
        /* tie stdin/out/err/internal to /dev/null */
        int fdnull;
        for (i = 0; i < 3; i++) {
            fdnull = open("/dev/null", O_RDONLY, 0);
            if (0 > fdnull) {
                prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_NEG_FD, errno);
                /* Does not return */
            }
            if (fdnull > i && i != write_fd) {
                dup2(fdnull, i);
            }
            close(fdnull);
        }
    }

    /* Close all open file descriptors except stdin/stdout/stderr and the
       pipe up to the parent.  We cannot scan /proc/self/fd with
       opendir/readdir (as pmix_close_open_file_descriptors does): that
       allocates, and we are in the async-signal-safe window between fork()
       and execve().

       Prefer a bulk close syscall.  The portable fallback is a close()
       loop bounded by sysconf(_SC_OPEN_MAX), and that bound is routinely
       1048576 on a modern system, which makes the loop cost roughly 137ms
       of pure syscall time for EVERY process launched - while the daemon
       that forked us is blocked reading our pipe for the whole of it.
       close_range()/closefrom() collapse that to a single syscall (~1us
       measured), and both are async-signal-safe.

       Either way we must keep write_fd, and the program to execute for a
       job that runs under another group. */
    keep[0] = write_fd;
    if (NULL != cd->group && 0 <= cd->group->fd) {
        keep[1] = cd->group->fd;
        if (keep[1] < keep[0]) {
            keep[0] = keep[1];
            keep[1] = write_fd;
        }
    }
    close_fds(3, keep[0]);
    if (0 <= keep[1]) {
        close_fds(keep[0] + 1, keep[1]);
        close_fds(keep[1] + 1, -1);
    } else {
        close_fds(keep[0] + 1, -1);
    }

    /* Set signal handlers back to the default.  Do this close to
       the exec() because the event library may (and likely will)
       reset them.  If we don't do this, the event library may
       have left some set that, at least on some OS's, don't get
       reset via fork() or exec().  Hence, the launched process
       could be unkillable (for example).

       Every signal has to be covered, not just the handful the daemon
       itself traps.  exec() resets a *handled* signal to its default, but
       an *ignored* one stays ignored across it - and libevent's kqueue
       backend implements signal events by setting the signal to SIG_IGN
       (everything except SIGCHLD; see kqueue.c).  The daemon registers a
       signal event for every signal it is willing to forward, which by
       default is all of them, so on macOS and the BSDs every process PRRTE
       launched came up with SIGUSR1, SIGUSR2, SIGALRM, SIGCONT and the
       rest already ignored.  A forwarded signal then arrived at the
       application and was silently discarded: the whole --forward-signals
       path reached the app and did nothing.  SIGKILL and SIGSTOP cannot be
       changed and simply fail here, which is harmless. */

    for (i = 1; i < _NSIG; i++) {
        set_handler_default(i);
    }

    /* Unblock all signals, for many of the same reasons that we
       set the default handlers, above.  This is noticable on
       Linux where the event library blocks SIGTERM, but we don't
       want that blocked by the launched process. */
    sigprocmask(0, 0, &sigs);
    sigprocmask(SIG_UNBLOCK, &sigs, 0);

    /* Run under the limits the job's requester asked for, where they are
     * lower than ours (prte_rlimits_lower never raises one). Lowering a
     * limit needs no privilege, so this could come after the credentials
     * change as well; it comes before, with the rest the parent prepared */
    prte_rlimits_lower(cd->rlimits, cd->nrlimits);

    /* Become the job's owner, when that is not who we are. Here: after the
     * binding and the descriptors, which need nothing of the user, and
     * before the working directory and the exec, so the kernel judges both
     * as the user. */
    prte_odls_base_set_credentials(cd, write_fd);

    /* Or stay who we are, and take another of our groups: that is done by
     * executing a program, which then does what is left to do here */
    if (NULL != cd->group) {
        prte_odls_base_group_exec(cd, write_fd);
        /* Does not return */
    }

    /* take us to the correct wdir */
    if (NULL != cd->wdir) {
        if (0 != chdir(cd->wdir)) {
            prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_WDIR, errno);
            /* Does not return */
        }
    }

#if PRTE_HAVE_STOP_ON_EXEC
    {
        if (cd->stop_on_exec) {
            errno = 0;
            i = ptrace(PRTE_TRACEME, 0, 0, 0);
            if (0 != errno) {
                prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_STOP_ON_EXEC, errno);
                /* Does not return */
            }
        }
    }
#endif

    /* Exec the new executable */
    execve(cd->cmd, cd->argv, cd->env);
    /* If we get here, an error has occurred.  We cannot render the
       diagnostic here (it would require getcwd/strerror/allocation), but
       stat() is async-signal-safe, and made here it is made as the job's
       owner: it tells a directory, and a script whose "#!" interpreter is
       missing, from the rest. The parent used to make it - as the
       daemon's user, which may see what the owner cannot. */
    {
        int err = errno;
        struct stat sb;

        if (0 == stat(cd->cmd, &sb)) {
            if (S_ISDIR(sb.st_mode)) {
                prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_EXEC_ISDIR, err);
            } else if (ENOENT == err) {
                prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_EXEC_INTERP, err);
            }
        }
        prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_EXEC, err);
    }
    /* Does not return */
}

/* Map a captured errno onto a human-readable binding failure string. The
   child cannot format this itself (it is between fork() and execve()), so
   it sends only the errno and we render here in the parent. */
static const char *bind_errmsg(int errnum)
{
    switch (errnum) {
    case 0:
        return "unable to apply the requested binding";
    case ENOSYS:
        return "hwloc indicates binding is not supported on this system";
    case EXDEV:
        return "hwloc indicates binding cannot be enforced on this system";
    case PRTE_ODLS_MEMATTR_NODATA:
        return "no NUMA node local to the process' CPUs, and usable by it, has a value "
               "for the requested memory attribute";
    default:
        return strerror(errnum);
    }
}

/* Render, in the parent, the diagnostic for a failure the child reported
   as a fixed-size code + errno record.  All allocation, stat(), getcwd(),
   and show_help happen here where they are safe.  Every message is about
   this child's job and names it, so that duplicate suppression on a
   persistent DVM does not fold one job's report into an earlier job's. */
static void render_child_msg(prte_odls_spawn_caddy_t *cd, prte_odls_pipe_err_msg_t *msg)
{
    unsigned long rank = (NULL == cd->child) ? 0UL : (unsigned long) cd->child->app_rank;

    switch (msg->which) {
    case PRTE_ODLS_CHILD_ERR_IOF_SETUP:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "iof setup failed", true,
                           prte_process_info.nodename, cd->app->app);
        break;
    case PRTE_ODLS_CHILD_ERR_NEG_FD:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "neg-fd", true,
                           prte_process_info.nodename, "/dev/null");
        break;
    case PRTE_ODLS_CHILD_ERR_WDIR:
        prte_show_help_job(cd->jdata, "help-prun.txt", "prun:wdir-not-found", true, "prted",
                           (NULL == cd->wdir) ? "<none>" : cd->wdir,
                           prte_process_info.nodename, rank);
        break;
    case PRTE_ODLS_CHILD_ERR_STOP_ON_EXEC:
        prte_show_help_job(cd->jdata, "help-prun.txt", "prun:stop-on-exec", true, "prted",
                           strerror(msg->errnum), prte_process_info.nodename, rank);
        break;
    case PRTE_ODLS_CHILD_ERR_BIND:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "binding generic error", true,
                           prte_process_info.nodename, cd->app->app, bind_errmsg(msg->errnum));
        break;
    case PRTE_ODLS_CHILD_ERR_BIND_MEM:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "memory binding error", true,
                           prte_process_info.nodename, cd->app->app, bind_errmsg(msg->errnum));
        break;
    case PRTE_ODLS_CHILD_WARN_NOT_BOUND:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "not bound", true,
                           prte_process_info.nodename, cd->app->app, bind_errmsg(msg->errnum));
        break;
    case PRTE_ODLS_CHILD_WARN_MEM_NOT_BOUND:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "memory not bound", true,
                           prte_process_info.nodename, cd->app->app, bind_errmsg(msg->errnum));
        break;
    case PRTE_ODLS_CHILD_ERR_CREDENTIALS:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "credentials", true,
                           prte_process_info.nodename, cd->app->app, (unsigned long) cd->cred_uid,
                           (unsigned long) cd->cred_gid, strerror(msg->errnum));
        break;
    case PRTE_ODLS_CHILD_ERR_GROUP:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "job-group", true,
                           prte_process_info.nodename, cd->app->app,
                           (unsigned long) cd->cred_gid, strerror(msg->errnum));
        break;
    case PRTE_ODLS_CHILD_WARN_INCORRECT:
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "incorrectly bound", true,
                           prte_process_info.nodename, cd->app->app);
        break;
    case PRTE_ODLS_CHILD_ERR_EXEC:
    case PRTE_ODLS_CHILD_ERR_EXEC_ISDIR:
    case PRTE_ODLS_CHILD_ERR_EXEC_INTERP:
    default: {
        char dir[PRTE_PATH_MAX];
        const char *wdir;
        const char *errmsg;

        /* the child's working dir at exec time is the app's wdir if one
           was given, otherwise the daemon's cwd (it never chdir'd) */
        if (NULL != cd->wdir) {
            wdir = cd->wdir;
        } else if (NULL != getcwd(dir, sizeof(dir))) {
            wdir = dir;
        } else {
            wdir = "<unknown>";
        }
        /* strerror() alone is misleading for the two shapes that reach
           execve() most often, so the child names them (it made the stat,
           as the job's owner).  A directory is X_OK on most systems - it
           means "searchable" - so it sails through the check_context_app()
           test in the base and only fails here, as a bare "Permission
           denied".  And ENOENT on a file that plainly exists is not a
           missing executable at all: it is a script whose "#!" line names
           an interpreter that is missing. */
        if (PRTE_ODLS_CHILD_ERR_EXEC_ISDIR == msg->which) {
            errmsg = "it is a directory, not an executable";
        } else if (PRTE_ODLS_CHILD_ERR_EXEC_INTERP == msg->which) {
            errmsg = "the executable has a bad interpreter on its first line";
        } else {
            errmsg = strerror(msg->errnum);
        }
        prte_show_help_job(cd->jdata, "help-prte-odls-default.txt", "execve error", true,
                           prte_process_info.nodename, wdir, cd->app->app, errmsg);
        break;
    }
    }
}

static int do_parent(prte_odls_spawn_caddy_t *cd, int read_fd)
{
    int rc;
    prte_odls_pipe_err_msg_t msg;

    if (cd->opts.connect_stdin) {
        close(cd->opts.p_stdin[0]);
    }
    close(cd->opts.p_stdout[1]);
    close(cd->opts.p_stderr[1]);

    /* Block reading fixed-size records from the pipe.  The child may send
       zero or more non-fatal warnings before either exec'ing successfully
       (the pipe closes with no further data) or reporting a fatal error. */
    while (1) {
        rc = pmix_fd_read(read_fd, sizeof(msg), &msg);

        /* If the pipe closed, then the child successfully launched */
        if (PMIX_ERR_TIMEOUT == rc) {
            if (NULL != cd->group && NULL != cd->group->argv) {
                /* unless sg was to run it, which then never got as far as
                 * saying so (below) */
                msg.which = PRTE_ODLS_CHILD_ERR_GROUP;
                msg.errnum = EPERM;
                render_child_msg(cd, &msg);
                close(read_fd);
                return PRTE_ERR_SILENT;
            }
            break;
        }

        /* If Something Bad happened in the read, error out */
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            close(read_fd);
            rc = prte_pmix_convert_status(rc);
            return rc;
        }

        /* Otherwise, we got a warning or error message from the child.
         *
         * NB: none of this writes to the child object, and nothing in this
         * file may.  We run on a worker thread while the progress thread's
         * reaper and IOF handlers can reach the same object; the base
         * records what our return code says, on the progress thread (see
         * spawn_done in odls_base_default_fns.c).  The pid is the one
         * exception, and it is published behind the gate. */

        /* sg may stay, as the parent of what it runs, and hold the pipe
         * open for as long as the application runs: its closing would say
         * nothing, so we are told instead */
        if (PRTE_ODLS_CHILD_EXECING == msg.which) {
            break;
        }

        /* Render the human-readable diagnostic here in the parent, where
           allocation and show_help are safe. */
        render_child_msg(cd, &msg);

        /* If msg.fatal is true, then the child exited with an error.
           Otherwise, whatever we just printed was a warning, so loop
           around and see what else is on the pipe (or if the pipe
           closed, indicating that the child launched
           successfully). */
        if (msg.fatal) {
            close(read_fd);
            return PRTE_ERR_SILENT;
        }
    }

    /* If we got here, it means that the pipe closed without
       indication of a fatal error, meaning that the child process
       launched successfully. */
    close(read_fd);

    return PRTE_SUCCESS;
}

/**
 *  Fork/exec the specified processes
 */
static int fork_local_proc(void *cdptr)
{
    prte_odls_spawn_caddy_t *cd = (prte_odls_spawn_caddy_t *) cdptr;
    int p[2], gate[2];
    pid_t pid;
    char byte = 0;
    int rc;
    prte_proc_t *child = cd->child;

    /* Default the argv if the app didn't provide one.  Do this here in
       the parent, before the fork, so the child - which runs in the
       async-signal-safe window before execve() - does not have to
       allocate. */
    if (NULL == cd->argv) {
        cd->argv = malloc(sizeof(char *) * 2);
        if (NULL == cd->argv) {
            PRTE_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        cd->argv[0] = strdup(cd->app->app);
        cd->argv[1] = NULL;
    }

    /* A pipe is used to communicate between the parent and child to
       indicate whether the exec ultimately succeeded or failed.  The
       child sets the pipe to be close-on-exec; the child only ever
       writes anything to the pipe if there is an error (e.g.,
       executable not found, exec() fails, etc.).  The parent does a
       blocking read on the pipe; if the pipe closed with no data,
       then the exec() succeeded.  If the parent reads something from
       the pipe, then the child was letting us know why it failed. */
    if (pipe(p) < 0) {
        PRTE_ERROR_LOG(PMIX_ERR_SYS_LIMITS_PIPES);
        return PMIX_ERR_SYS_LIMITS_PIPES;
    }

    /* what the child executes, if it is to run under another group */
    rc = prte_odls_base_group_prepare(cd, p[1]);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        close(p[0]);
        close(p[1]);
        return rc;
    }

    /* A second pipe runs the other way and gates the child.  We fork on a
       worker thread, so the store of the child's pid races the progress
       thread's SIGCHLD reaper - which has nothing but that pid with which
       to attribute a reaped child to its wait tracker.  Holding the child
       at the far end of this pipe until we have stored its pid means the
       child cannot exit - or even fail - before the reaper is able to
       recognize it.  See the comment at the head of do_child(). */
    if (pipe(gate) < 0) {
        PRTE_ERROR_LOG(PMIX_ERR_SYS_LIMITS_PIPES);
        close(p[0]);
        close(p[1]);
        return PMIX_ERR_SYS_LIMITS_PIPES;
    }

    /* Fork off the child */
    pid = fork();
    if (0 < pid && 0 < prte_odls_globals.fork_publish_delay) {
        /* Fault injection: widen the window between the fork and the store
           below, which is the window a child used to be able to die in
           without the reaper being able to attribute it.  The gate makes
           that harmless, and a launch under this delay is what proves it. */
        usleep((useconds_t) prte_odls_globals.fork_publish_delay);
    }
    if (NULL != child) {
        child->pid = pid;
    }

    if (pid < 0) {
        PRTE_ERROR_LOG(PMIX_ERR_SYS_LIMITS_CHILDREN);
        /* nobody inherited these - the fork is what failed - and nothing
           downstream will close them: do_parent() is never reached */
        close(gate[0]);
        close(gate[1]);
        close(p[0]);
        close(p[1]);
        return PMIX_ERR_SYS_LIMITS_CHILDREN;
    }

    if (pid == 0) {
        close(p[0]);
        close(gate[1]);
        do_child(cd, p[1], gate[0]);
        /* Does not return */
    }

    close(gate[0]);
    /* the pid is stored above; make it visible before the write that
       releases the child, so the reaper - which sees the child's exit no
       earlier than the child sees this byte - cannot read a stale field */
    if (NULL != child) {
        PMIX_POST_OBJECT(child);
    }
    while (0 > write(gate[1], &byte, 1) && EINTR == errno) {
        continue;
    }
    close(gate[1]);

    close(p[1]);
    return do_parent(cd, p[0]);
}

/**
 * Launch all processes allocated to the current node.
 */

static int launch_local_procs(pmix_data_buffer_t *data)
{
    int rc;
    pmix_nspace_t job;

    /* construct the list of children we are to launch - the base
     * function activates the local launch once any required local
     * support setup has asynchronously completed */
    rc = prte_odls_base_default_construct_child_list(data, &job, fork_local_proc);
    if (PRTE_SUCCESS != rc) {
        PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                             "%s odls:pdefault:launch:local failed to construct child list on error %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_ERROR_NAME(rc)));
        return rc;
    }

    return PRTE_SUCCESS;
}

/**
 * Send a signal to a pid, or to the process group a negative one names.
 * Note that if we get an error, we set the return value and let the upper
 * layer print out the message.
 */
static int send_one(pid_t pid, int signal)
{
    int rc = PRTE_SUCCESS;

    PMIX_OUTPUT_VERBOSE((1, prte_odls_base_framework.framework_output,
                         "%s sending signal %d to pid %ld", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         signal, (long) pid));

    if (kill(pid, signal) != 0) {
        switch (errno) {
        case EINVAL:
            rc = PRTE_ERR_BAD_PARAM;
            break;
        case ESRCH:
            /* This case can occur when we deliver a signal to a
               process that is no longer there.  This can happen if
               we deliver a signal while the job is shutting down.
               This does not indicate a real problem, so just
               ignore the error.  */
            break;
        case EPERM:
            rc = PRTE_ERR_PERM;
            break;
        default:
            rc = PRTE_ERROR;
        }
    }

    return rc;
}

static int send_signal(pid_t pd, int signal)
{
    int rc;

    /* see the note in odls_default_kill_local(): kill(0) / kill(-0) is the
     * daemon's own process group, and kill(-1) every process it may signal */
    if (!prte_odls_base_child_pid_ok(pd)) {
        PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                             "%s odls:pdefault:signal refused for pid %d",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) pd));
        return PRTE_ERR_BAD_PARAM;
    }

#if HAVE_SETPGID
    /* send to the process group the child was given at fork, so that any
     * children of our children also receive the signal - that group, and
     * the child on its own once it has left it (see
     * odls_default_kill_local()) */
    if (!prte_odls_globals.signal_direct_children_only) {
        rc = send_one(-pd, signal);
        if (PRTE_SUCCESS != rc || pd == getpgid(pd)) {
            return rc;
        }
    }
#endif
    return send_one(pd, signal);
}

static int signal_local_procs(const pmix_proc_t *proc, int32_t signal)
{
    int rc;

    rc = prte_odls_base_default_signal_local_procs(proc, signal, send_signal);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    return PRTE_SUCCESS;
}

static int restart_proc(prte_proc_t *child)
{
    int rc;

    /* restart the local proc */
    rc = prte_odls_base_default_restart_proc(child, fork_local_proc);
    if (PRTE_SUCCESS != rc) {
        PMIX_OUTPUT_VERBOSE((2, prte_odls_base_framework.framework_output,
                             "%s odls:pdefault:restart_proc failed to launch on error %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_ERROR_NAME(rc)));
    }
    return rc;
}
