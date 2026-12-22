/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2017 Los Alamos National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014      NVIDIA Corporation.  All rights reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2017      IBM Corporation.  All rights reserved.
 * Copyright (c) 2020      Amazon.com, Inc. or its affiliates.  All Rights
 *                         reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * In windows, many of the socket functions return an EWOULDBLOCK
 * instead of things like EAGAIN, EINPROGRESS, etc. It has been
 * verified that this will not conflict with other error codes that
 * are returned by these functions under UNIX/Linux environments
 */

#include "prte_config.h"
#include "types.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <fcntl.h>
#ifdef HAVE_NET_IF_H
#    include <net/if.h>
#endif
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#    include <arpa/inet.h>
#endif
#ifdef HAVE_NETDB_H
#    include <netdb.h>
#endif
#include <ctype.h>
#include <sys/socket.h>

#ifndef MIN
#    define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#include "src/class/pmix_list.h"
#include "src/event/event-internal.h"
#include "src/include/prte_socket_errno.h"
#include "src/runtime/prte_worker_pool.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_if.h"
#include "src/util/error.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_show_help.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/rml/rml.h"
#include "src/mca/state/state.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/threads/pmix_threads.h"
#include "src/util/attr.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_parse_options.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_hmac.h"

#include "src/rml/oob/oob_tcp_peer.h"
#include "src/rml/oob/oob_tcp.h"
#include "src/rml/oob/oob_tcp_common.h"
#include "src/rml/oob/oob_tcp_connection.h"
#include "src/rml/oob/oob_tcp_listener.h"
#include "src/rml/oob/oob_tcp_peer.h"

void prte_mca_oob_tcp_component_lost_connection(int fd, short args, void *cbdata)
{
    prte_oob_tcp_peer_op_t *pop = (prte_oob_tcp_peer_op_t *) cbdata;
    bool lateral;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    PMIX_ACQUIRE_OBJECT(pop);

    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s tcp:lost connection called for peer %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&pop->peer));

    if (!prte_finalizing) {
        /* Asked first: route_lost() forgets a lateral link once it has told
         * the collective using it. */
        lateral = prte_rml_is_lateral_only(pop->peer.rank);
        /* activate the proc state */
        if (PRTE_SUCCESS != prte_rml_route_lost(pop->peer.rank)) {
            PRTE_ACTIVATE_PROC_STATE(&pop->peer, PRTE_PROC_STATE_LIFELINE_LOST);
        } else if (!lateral ||
                   (prte_elastic_mode && !prte_rml_is_node_up(pop->peer.rank))) {
            /* A lateral link that drops does not make the daemon at the other
             * end dead: if it is, its neighbours in the routing tree say so.
             * The exception is one already recorded as gone.  A completed
             * shrink records its targets that way while they are still
             * leaving, and waits for this to tell it that one has left. */
            PRTE_ACTIVATE_PROC_STATE(&pop->peer, PRTE_PROC_STATE_COMM_FAILED);
        }
    }
    PMIX_RELEASE(pop);
}

void prte_mca_oob_tcp_component_failed_to_connect(int fd, short args, void *cbdata)
{
    prte_oob_tcp_peer_op_t *pop = (prte_oob_tcp_peer_op_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    PMIX_ACQUIRE_OBJECT(pop);

    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s tcp:failed_to_connect called for peer %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&pop->peer));

    /* if we are terminating, then don't attempt to reconnect */
    if (prte_prteds_term_ordered || prte_finalizing || prte_abnormal_term_ordered) {
        PMIX_RELEASE(pop);
        return;
    }

    /* activate the proc state */
    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s tcp:failed_to_connect unable to reach peer %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&pop->peer));

    /* A daemon we only wanted a lateral link to is not a routing-tree fault,
     * and not being able to reach it directly does not make it dead: what was
     * queued to it is on its way through the tree (tcp_peer_give_up()).  It
     * stays registered as lateral, in case it connects to us instead. */
    if (prte_rml_is_lateral_only(pop->peer.rank)) {
        PMIX_RELEASE(pop);
        return;
    }

    /* In a bootstrapped DVM the daemons boot independently, so a parent may
     * simply not be up yet when we time out on it.  Rather than treat that as
     * a fatal failure to connect, we heal the routing tree the same way we do
     * when a live parent is lost: prte_rml_route_lost promotes us to the next
     * ancestor and returns SUCCESS (a COMM_FAILED recovery), or returns an
     * error for the HNP itself - which we never reach here, because the HNP is
     * retried forever rather than being allowed to time out. */
    if (prte_bootstrap_setup) {
        if (PRTE_SUCCESS != prte_rml_route_lost(pop->peer.rank)) {
            PRTE_ACTIVATE_PROC_STATE(&pop->peer, PRTE_PROC_STATE_LIFELINE_LOST);
        } else {
            PRTE_ACTIVATE_PROC_STATE(&pop->peer, PRTE_PROC_STATE_COMM_FAILED);
        }
    } else {
        PRTE_ACTIVATE_PROC_STATE(&pop->peer, PRTE_PROC_STATE_FAILED_TO_CONNECT);
    }
    PMIX_RELEASE(pop);
}


/* OOB TCP Class instances */

static void peer_cons(prte_oob_tcp_peer_t *peer)
{
    peer->auth_method = NULL;
    peer->sd = -1;
    /* claim the next base in the process-wide worker pool.  With no workers
     * configured - or before the pool is up, or after it is gone - this is
     * prte_event_base, which is where peer sockets were serviced before any
     * of this existed. */
    peer->evbase = prte_worker_pool_assign();
    PMIX_CONSTRUCT(&peer->lock, pmix_mutex_t);
    PMIX_CONSTRUCT(&peer->addrs, pmix_list_t);
    peer->active_addr = NULL;
    peer->state = MCA_OOB_TCP_UNCONNECTED;
    peer->epoch = 0;
    peer->established = false;
    peer->ever_connected = false;
    peer->no_direct = false;
    peer->num_retries = 0;
    peer->first_attempt = 0;
    PMIX_CONSTRUCT(&peer->send_queue, pmix_list_t);
    peer->send_msg = NULL;
    peer->recv_msg = NULL;
    peer->reasm = NULL;
    peer->send_ev_active = false;
    peer->recv_ev_active = false;
    memset(&peer->hshake, 0, sizeof(peer->hshake));
    memset(&peer->hs_deadline, 0, sizeof(peer->hs_deadline));
    peer->hs_deadline_active = false;
    memset(&peer->msgauth, 0, sizeof(peer->msgauth));
}
static void peer_des(prte_oob_tcp_peer_t *peer)
{
    if (NULL != peer->auth_method) {
        free(peer->auth_method);
    }
    if (peer->send_ev_active) {
        prte_event_del(&peer->send_event);
    }
    if (peer->recv_ev_active) {
        prte_event_del(&peer->recv_event);
    }
    if (peer->hs_deadline_active) {
        prte_event_del(&peer->hs_deadline);
    }
    if (0 <= peer->sd) {
        pmix_output_verbose(2, prte_oob_base.output,
                            "%s CLOSING SOCKET %d",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), peer->sd);
        CLOSE_THE_SOCKET(peer->sd);
    }
    PMIX_LIST_DESTRUCT(&peer->addrs);
    /* the on-deck message is not in the send queue, so it has to be
     * disposed of separately - along with anything still queued behind
     * it, each of which still owns its RML message */
    if (NULL != peer->send_msg) {
        PMIX_RELEASE(peer->send_msg);
    }
    PMIX_LIST_DESTRUCT(&peer->send_queue);
    prte_oob_tcp_recv_reset(peer);
    prte_oob_tcp_handshake_clear(&peer->hshake);
    prte_secure_zero(&peer->msgauth, sizeof(peer->msgauth));
    PMIX_DESTRUCT(&peer->lock);
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_peer_t, pmix_list_item_t, peer_cons, peer_des);

static void padd_cons(prte_oob_tcp_addr_t *ptr)
{
    memset(&ptr->addr, 0, sizeof(ptr->addr));
    ptr->retries = 0;
    ptr->state = MCA_OOB_TCP_UNCONNECTED;
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_addr_t, pmix_list_item_t, padd_cons, NULL);

static void pop_cons(prte_oob_tcp_peer_op_t *pop)
{
    pop->net = NULL;
    pop->port = NULL;
}
static void pop_des(prte_oob_tcp_peer_op_t *pop)
{
    if (NULL != pop->net) {
        free(pop->net);
    }
    if (NULL != pop->port) {
        free(pop->port);
    }
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_peer_op_t, pmix_object_t, pop_cons, pop_des);

static void cop_cons(prte_oob_tcp_conn_op_t *cop)
{
    cop->peer = NULL;
    memset(&cop->hshake, 0, sizeof(cop->hshake));
    cop->sd = -1;
    cop->pending = false;
    memset(&cop->from, 0, sizeof(cop->from));
    /* set only for an inbound connection, and armed only then */
    memset(&cop->deadline, 0, sizeof(cop->deadline));
    cop->deadline_active = false;
}
static void cop_des(prte_oob_tcp_conn_op_t *cop)
{
    if (cop->deadline_active) {
        prte_event_del(&cop->deadline);
        cop->deadline_active = false;
    }
    prte_oob_tcp_pending_release(cop);
    prte_oob_tcp_handshake_clear(&cop->hshake);
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_conn_op_t, pmix_object_t, cop_cons, cop_des);

static void phost_cons(prte_oob_tcp_pending_host_t *ph)
{
    memset(&ph->addr, 0, sizeof(ph->addr));
    ph->count = 0;
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_pending_host_t, pmix_list_item_t, phost_cons, NULL);

static void nicaddr_cons(prte_oob_tcp_nicaddr_t *ptr)
{
    ptr->af_family = PF_UNSPEC;
    memset(&ptr->addr, 0, sizeof(ptr->addr));
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_nicaddr_t, pmix_list_item_t, nicaddr_cons, NULL);
