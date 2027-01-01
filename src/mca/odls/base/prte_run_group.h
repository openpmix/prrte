/*
 * Copyright (c) 2027      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 * What a daemon and prte_run_group say to each other - see
 * prte_run_group.c for what each variable means.
 */

#ifndef PRTE_ODLS_RUN_GROUP_H
#define PRTE_ODLS_RUN_GROUP_H

/* where it is installed, under the libexec directory */
#define PRTE_RG_HELPER_DIR  "prte"
#define PRTE_RG_HELPER_NAME "prte_run_group"

#define PRTE_RG_GID   "PRTE_RG_GID"
#define PRTE_RG_FD    "PRTE_RG_FD"
#define PRTE_RG_STACK "PRTE_RG_STACK"
#define PRTE_RG_TRACE "PRTE_RG_TRACE"
#define PRTE_RG_SAY   "PRTE_RG_SAY"
#define PRTE_RG_WDIR  "PRTE_RG_WDIR"
#define PRTE_RG_CMD   "PRTE_RG_CMD"
#define PRTE_RG_NA    "PRTE_RG_NA"
#define PRTE_RG_NE    "PRTE_RG_NE"
#define PRTE_RG_ARG   "PRTE_RG_A"
#define PRTE_RG_ENV   "PRTE_RG_E"

/* its one argument, when asked only whether it was given the group */
#define PRTE_RG_CHECK "check"

/* its exit status: the group is not the one named */
#define PRTE_RG_EXIT_NO_GROUP 3
/* and when it was not told what to do */
#define PRTE_RG_EXIT_USAGE 4

#endif
