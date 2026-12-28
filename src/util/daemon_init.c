/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2019      Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      Geoffroy Vallee. All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2020      Triad National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <fcntl.h>
#include <sys/stat.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <stdlib.h>

#include "constants.h"
#include "src/util/daemon_init.h"

/* connect input to /dev/null */
static int detach_input(void)
{
    int fd;

    fd = open("/dev/null", O_RDONLY);
    if (0 > fd) {
        return PRTE_ERR_FATAL;
    }
    dup2(fd, STDIN_FILENO);
    if (fd != STDIN_FILENO) {
        close(fd);
    }
    return PRTE_SUCCESS;
}

int prte_daemon_detach_io(void)
{
    int fd;

    if (PRTE_SUCCESS != detach_input()) {
        return PRTE_ERR_FATAL;
    }

    /* what has been printed was meant for whoever is there now: output that
     * goes to a file or a pipe may still be held in the buffer */
    fflush(stdout);
    fflush(stderr);

    /* connect outputs to /dev/null */
    fd = open("/dev/null", O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (0 > fd) {
        return PRTE_ERR_FATAL;
    }
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    /* just to be safe, make sure we aren't trying
     * to close stdout or stderr! since we dup'd both
     * of them to the same fd, we can't just close it
     * since one of the two would still be open and
     * someone could attempt to use it.
     */
    if (fd != STDOUT_FILENO && fd != STDERR_FILENO) {
        close(fd);
    }

    return PRTE_SUCCESS;
}

int prte_daemon_init_callback(char *working_dir, int (*parent_fn)(pid_t))
{
#if defined(HAVE_FORK)
    pid_t pid;

    if ((pid = fork()) < 0) {
        return PRTE_ERROR;
    } else if (pid != 0) {
        /* parent goes bye-bye */
        int rc = 0;
        if (NULL != parent_fn) {
            rc = parent_fn(pid);
        }
        exit(rc);
    }

    /* child continues */
#    if defined(HAVE_SETSID)
    setsid(); /* become session leader - doing this confuses Cray aprun in some cases */
#    endif

    if (NULL != working_dir) {
        if (-1 == chdir(working_dir)) { /* change working directory */
            return PRTE_ERR_FATAL;
        }
    }

    if (NULL != parent_fn) {
        /* the parent waits to hear we are ready, so whatever we say until
         * then - why we could not start, above all - still reaches whoever
         * started us. The caller detaches the outputs once it has said it
         * is ready (prte_daemon_detach_io) */
        return detach_input();
    }
    return prte_daemon_detach_io();

#else /* HAVE_FORK */
    return PRTE_ERR_NOT_SUPPORTED;
#endif
}
