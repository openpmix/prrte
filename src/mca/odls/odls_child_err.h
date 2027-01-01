/*
 * Copyright (c) 2026-2027 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 * What a child says to the daemon that forked it when it cannot start its
 * application. On its own, and including nothing of PRRTE's or PMIx's,
 * because prte_run_group (base/prte_run_group.c) says it too, and links
 * neither.
 */

#ifndef PRTE_MCA_ODLS_CHILD_ERR_H
#define PRTE_MCA_ODLS_CHILD_ERR_H

#include <stdbool.h>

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
    PRTE_ODLS_CHILD_ERR_GROUP,          /* could not take on the job's group */
    /* neither: the child is about to exec the application, and this is the
     * last it can say. Sent only where the pipe stays open after that */
    PRTE_ODLS_CHILD_EXECING,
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

#endif
