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
 * Copyright (c) 2014-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2022 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/**
 * @file
 *
 */
#ifndef PRTE_UTIL_DASH_HOST_H
#define PRTE_UTIL_DASH_HOST_H

#include "prte_config.h"

#include "src/class/pmix_list.h"

#include "src/runtime/prte_globals.h"

BEGIN_C_DECLS

/* What is wrong with the host list is told to the requester req describes
 * (prte_requester_info_job()/_proc(), see prte_show_help_info) - whoever
 * named it; NULL, 0 for the DVM's own, which tells everyone. */
PRTE_EXPORT int prte_util_add_dash_host_nodes(pmix_list_t *nodes, char *hosts,
                                              const pmix_info_t *req, size_t nreq);

PRTE_EXPORT int prte_util_filter_dash_host_nodes(pmix_list_t *nodes, char *hosts, bool remove,
                                                 const pmix_info_t *req, size_t nreq);

PRTE_EXPORT int prte_util_get_ordered_dash_host_list(pmix_list_t *nodes, char *hosts,
                                                     const pmix_info_t *req, size_t nreq);

PRTE_EXPORT int prte_util_dash_host_compute_slots(prte_node_t *node, char *hosts);

/* Whether a host's name, or the name of the user to reach it as, is one a
 * host or a user may have: letters, digits, '.', '-' and '_', and not
 * beginning with '-'. Every list of hosts a request can carry is checked
 * against it, since the launch agent puts these names on a command line. */
PRTE_EXPORT bool prte_util_host_name_ok(const char *s);

/* The longest node name taken from a resource manager or a daemon */
#define PRTE_NODE_NAME_MAX 255

/* Whether a node's name, as a resource manager or a daemon reporting in
 * gives it, is one PRRTE takes: not empty, at most PRTE_NODE_NAME_MAX
 * bytes, no space or control character, and not beginning with '-'.
 * Anything else is allowed - these names are not ours to narrow - and the
 * places that print them escape what their format needs. */
PRTE_EXPORT bool prte_util_node_name_ok(const char *s);

END_C_DECLS

#endif
