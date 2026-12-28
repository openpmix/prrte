/* Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2010-2011 Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2014-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 */

#ifndef PRTE_MCA_ODLS_TYPES_H
#define PRTE_MCA_ODLS_TYPES_H

#include "prte_config.h"
#include "types.h"

#include "src/pmix/pmix-internal.h"

BEGIN_C_DECLS

/* define the orted command flag type */
typedef uint8_t prte_daemon_cmd_flag_t;
#define PRTE_DAEMON_CMD PMIX_UINT8

/*
 * Definitions needed for communication
 */
#define PRTE_DAEMON_CONTACT_QUERY_CMD     (prte_daemon_cmd_flag_t) 1
#define PRTE_DAEMON_KILL_LOCAL_PROCS      (prte_daemon_cmd_flag_t) 2
#define PRTE_DAEMON_SIGNAL_LOCAL_PROCS    (prte_daemon_cmd_flag_t) 3
#define PRTE_DAEMON_ADD_LOCAL_PROCS       (prte_daemon_cmd_flag_t) 4
#define PRTE_DAEMON_HEARTBEAT_CMD         (prte_daemon_cmd_flag_t) 6
#define PRTE_DAEMON_EXIT_CMD              (prte_daemon_cmd_flag_t) 7
#define PRTE_DAEMON_PROCESS_AND_RELAY_CMD (prte_daemon_cmd_flag_t) 9
#define PRTE_DAEMON_NULL_CMD              (prte_daemon_cmd_flag_t) 11

/* commands for use by tools */
#define PRTE_DAEMON_REPORT_JOB_INFO_CMD  (prte_daemon_cmd_flag_t) 14
#define PRTE_DAEMON_REPORT_NODE_INFO_CMD (prte_daemon_cmd_flag_t) 15
#define PRTE_DAEMON_REPORT_PROC_INFO_CMD (prte_daemon_cmd_flag_t) 16
#define PRTE_DAEMON_SPAWN_JOB_CMD        (prte_daemon_cmd_flag_t) 17
#define PRTE_DAEMON_TERMINATE_JOB_CMD    (prte_daemon_cmd_flag_t) 18
#define PRTE_DAEMON_HALT_VM_CMD          (prte_daemon_cmd_flag_t) 19
#define PRTE_DAEMON_HALT_DVM_CMD         (prte_daemon_cmd_flag_t) 20
#define PRTE_DAEMON_REPORT_JOB_COMPLETE  (prte_daemon_cmd_flag_t) 21
#define PRTE_DAEMON_DEFINE_PSET          (prte_daemon_cmd_flag_t) 50
#define PRTE_DAEMON_DELETE_PSET          (prte_daemon_cmd_flag_t) 51

/* request proc resource usage */
#define PRTE_DAEMON_TOP_CMD (prte_daemon_cmd_flag_t) 22

/* bootstrap */
#define PRTE_DAEMON_NAME_REQ_CMD (prte_daemon_cmd_flag_t) 23
#define PRTE_DAEMON_CHECKIN_CMD  (prte_daemon_cmd_flag_t) 24
#define PRTE_TOOL_CHECKIN_CMD    (prte_daemon_cmd_flag_t) 25

/* process msg command */
#define PRTE_DAEMON_PROCESS_CMD (prte_daemon_cmd_flag_t) 26

/* process called "errmgr.abort_procs" */
#define PRTE_DAEMON_ABORT_PROCS_CALLED (prte_daemon_cmd_flag_t) 28

/* add procs for the DVM */
#define PRTE_DAEMON_DVM_ADD_PROCS (prte_daemon_cmd_flag_t) 30

/* for debug purposes, get stack traces from all application procs */
#define PRTE_DAEMON_GET_STACK_TRACES (prte_daemon_cmd_flag_t) 31

/* for memory profiling */
#define PRTE_DAEMON_GET_MEMPROFILE (prte_daemon_cmd_flag_t) 32

/* tell DVM daemons to cleanup resources from job */
#define PRTE_DAEMON_DVM_CLEANUP_JOB_CMD (prte_daemon_cmd_flag_t) 34

#define PRTE_DAEMON_SHRINK_CMD (prte_daemon_cmd_flag_t) 35

/* a session has ended - drop what was published to last as long as it did */
#define PRTE_DAEMON_SESSION_ENDED_CMD (prte_daemon_cmd_flag_t) 36

/*
 * Identifies which point in the child's setup/exec sequence failed. The
 * child code that runs between fork() and execve() must be
 * async-signal-safe, so it cannot format a message or call show_help
 * (which allocates, reads the help file, and scans directories); instead
 * it reports one of these codes plus errno up the pipe, and the parent
 * renders the human-readable diagnostic. The WARN_* codes describe a
 * non-fatal condition (e.g., a degraded binding) after which the child
 * continues on toward execve().
 */
typedef enum {
    PRTE_ODLS_CHILD_ERR_NONE = 0,
    /* fatal errors - the child exits after reporting */
    PRTE_ODLS_CHILD_ERR_IOF_SETUP,      /* stdio/IOF child setup failed */
    PRTE_ODLS_CHILD_ERR_NEG_FD,         /* open("/dev/null") returned < 0 */
    PRTE_ODLS_CHILD_ERR_BIND,           /* required cpu binding failed */
    PRTE_ODLS_CHILD_ERR_BIND_MEM,       /* required memory binding failed */
    PRTE_ODLS_CHILD_ERR_WDIR,           /* chdir to the working dir failed */
    PRTE_ODLS_CHILD_ERR_STOP_ON_EXEC,   /* ptrace(TRACEME) failed */
    PRTE_ODLS_CHILD_ERR_EXEC,           /* execve failed */
    PRTE_ODLS_CHILD_ERR_CREDENTIALS,    /* could not become the job's owner */
    PRTE_ODLS_CHILD_ERR_EXEC_ISDIR,     /* execve failed: the executable is a directory */
    PRTE_ODLS_CHILD_ERR_EXEC_INTERP,    /* execve failed with ENOENT on a file that is
                                         * there: its "#!" interpreter is missing */
    /* non-fatal warnings - the child continues on toward execve */
    PRTE_ODLS_CHILD_WARN_NOT_BOUND,     /* could not apply cpu binding */
    PRTE_ODLS_CHILD_WARN_MEM_NOT_BOUND, /* could not apply memory binding */
    PRTE_ODLS_CHILD_WARN_INCORRECT      /* daemon bound but proc left unbound */
} prte_odls_child_err_t;

/*
 * Fixed-size record written up the pipe from the child to the parent. It
 * carries no strings and needs no allocation, so it is safe to emit from
 * the async-signal-safe window between fork() and execve(). The parent
 * renders the message from "which" and "errnum".
 */
typedef struct {
    /* True if the child has died; false if this is just a warning to
       be printed. */
    bool fatal;
    /* Relevant only if fatal==true */
    int exit_status;
    /* which failure occurred (prte_odls_child_err_t) */
    int which;
    /* errno captured at the point of failure (0 if not applicable) */
    int errnum;
} prte_odls_pipe_err_msg_t;

END_C_DECLS

#endif
