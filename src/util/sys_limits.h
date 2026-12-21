/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2013      Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2014-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021      Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PRTE_SYS_LIMITS_H
#define PRTE_SYS_LIMITS_H

#include "prte_config.h"

#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_RESOURCE_H
#    include <sys/resource.h>
#endif

BEGIN_C_DECLS

/* define a structure to hold the various limits we find
 * so that users can neatly access them
 */
typedef struct prte_sys_limits_t {
    bool initialized;
    int num_files;
    int num_procs;
    size_t file_size;
} prte_sys_limits_t;

/* since we only want to do this once, we will store the
 * values in the following locations - provide access here
 */
PRTE_EXPORT extern prte_sys_limits_t prte_sys_limits;

/* Get the system resource limits and, if requested, set
 * them to the specified limit
 */
PRTE_EXPORT int prte_util_init_sys_limits(char **errmsg);

/**
 * Get pagesize
 */
PRTE_EXPORT int prte_getpagesize(void);

/* One resource limit a job's requester asked its procs to run under
 * (PMIX_SPAWN_RLIMITS): the RLIMIT_ resource, and its soft and hard values,
 * each RLIM_INFINITY for "unlimited" */
typedef struct {
    int resource;
    rlim_t soft;
    rlim_t hard;
} prte_rlimit_t;

/* Parse a PMIX_SPAWN_RLIMITS value - a comma-delimited list of
 * "<resource>=<soft>:<hard>", the resource named as its RLIMIT_ constant
 * in lower case without the prefix, each value a decimal number or
 * "unlimited". A resource this system does not have is skipped, as the
 * attribute allows. PRTE_ERR_BAD_PARAM for a NULL value, an entry that is
 * not of that form, a soft value above its hard one, or a name given
 * twice (two names for one resource, as macOS has, are both kept). On success *out (NULL when nothing is left) is the caller's to
 * free, and *n says how many it holds. */
PRTE_EXPORT int prte_rlimits_parse(const char *spec, prte_rlimit_t **out, size_t *n);

/* This process's own limits, as a PMIX_SPAWN_RLIMITS value for a job it
 * asks for - every resource prte_rlimits_parse() knows on this system.
 * NULL if none could be read; the caller frees it */
PRTE_EXPORT char *prte_rlimits_collect(void);

/* Lower this process's limits to those given, where they are lower: each
 * soft and hard limit becomes the smaller of its current value and the one
 * asked for, and a soft limit is never left above its hard one. No limit
 * is raised. For a forked child before it execs: async-signal-safe, and it
 * reports nothing - lowering a limit is open to any process */
PRTE_EXPORT void prte_rlimits_lower(const prte_rlimit_t *lims, size_t n);

END_C_DECLS

#endif /* PRTE_STRNCPY_H */
