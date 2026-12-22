/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2010-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2014-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef _MCA_OOB_TCP_COMMON_H_
#define _MCA_OOB_TCP_COMMON_H_

#include "prte_config.h"

#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif

#include "src/rml/oob/oob_tcp.h"
#include "src/rml/oob/oob_tcp_peer.h"

/* Flags for every write to a connection.  A write to one the far end has
 * closed is to fail with EPIPE, which its caller deals with, and not raise
 * SIGPIPE as well: the signal says nothing about which connection it was, and
 * the callers have no use for it.  Where there is no such flag,
 * prte_oob_tcp_set_socket_options() asks the socket itself. */
#if defined(MSG_NOSIGNAL)
#    define PRTE_OOB_TCP_SEND_FLAGS MSG_NOSIGNAL
#else
#    define PRTE_OOB_TCP_SEND_FLAGS 0
#endif

PRTE_EXPORT void prte_oob_tcp_set_socket_options(int sd);
PRTE_EXPORT char *prte_oob_tcp_state_print(prte_oob_tcp_state_t state);
PRTE_EXPORT prte_oob_tcp_peer_t *prte_oob_tcp_peer_lookup(const pmix_proc_t *name);
/* Make, or find, the peer `hop` from the contact URI fetched for it (in
 * oob_base_stubs.c).  NULL if the URI is malformed, or names any process but
 * `hop`, or names us.  The URI is split in place while it is read. */
PRTE_EXPORT prte_oob_tcp_peer_t *prte_oob_base_process_uri(char *uri, const pmix_proc_t *hop);
#endif /* _MCA_OOB_TCP_COMMON_H_ */
