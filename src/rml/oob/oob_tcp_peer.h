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
 * Copyright (c) 2015-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      Amazon.com, Inc. or its affiliates.  All Rights
 *                         reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef _MCA_OOB_TCP_PEER_H_
#define _MCA_OOB_TCP_PEER_H_

#include "prte_config.h"

#include "src/event/event-internal.h"

#include "src/rml/oob/oob_tcp.h"
#include "src/rml/oob/oob_tcp_sendrecv.h"
#include "src/threads/pmix_threads.h"

typedef struct {
    pmix_list_item_t super;
    struct sockaddr_storage addr; // an address where a peer can be found
    int retries;                  // number of times we have tried to connect to this address
    prte_oob_tcp_state_t state;   // state of this address
    int if_mask;                  // if mask of this address
} prte_oob_tcp_addr_t;
PMIX_CLASS_DECLARATION(prte_oob_tcp_addr_t);

/* The length of each direction's message key: an HMAC-SHA256 output */
#define PRTE_OOB_TCP_MSGKEY_LEN 32

/* What a connection's messages are tagged under.
 *
 * Installed by prte_oob_tcp_peer_recv_connect_ack once the handshake has
 * succeeded and before tcp_peer_connected publishes CONNECTED, so a worker
 * never sees a connection without its keys.  From CONNECTED on, the send keys
 * belong to the thread servicing the socket's send event and the receive keys
 * to the one servicing its read event - both on peer->evbase.  Cleared when a
 * new socket is made for the peer: a new connection gets new keys, and both
 * sequence numbers start again at 0. */
typedef struct {
    bool on;                                     /* tag this connection's messages */
    uint8_t send_key[PRTE_OOB_TCP_MSGKEY_LEN];   /* our direction */
    uint8_t recv_key[PRTE_OOB_TCP_MSGKEY_LEN];   /* the far end's direction */
    uint64_t send_seq;                           /* the next message we send */
    uint64_t recv_seq;                           /* the next message we expect */
} prte_oob_tcp_msgauth_t;

/* object for tracking peers in the module */
typedef struct {
    pmix_list_item_t super;
    /* although not required, there is enough debug
     * value that retaining the name makes sense
     */
    pmix_proc_t name;
    char *auth_method; // method they used to authenticate
    int sd;
    pmix_list_t addrs;
    prte_oob_tcp_addr_t *active_addr;
    prte_oob_tcp_state_t state;
    uint64_t epoch;            /**< boot epoch the far end gave in the handshake of the
                                    connection held, 0 if none: a handshake giving a later one
                                    is a new instance of the daemon, which may replace it */
    bool established;          /**< did the connection currently held ever reach CONNECTED?
                                    Cleared by prte_oob_tcp_peer_close, so it always describes
                                    the connection being closed.  Separates a connection that
                                    died while still being established, whose untried addresses
                                    must still be tried, from the loss of a working one. */
    bool ever_connected;       /**< has a connection to this peer EVER reached CONNECTED?
                                    Unlike `established`, this is never cleared, so it answers
                                    a different question: not "is the connection being closed
                                    a working one" but "did this peer ever work at all".  That
                                    is what separates a daemon we have never reached - which
                                    may not have started, or may be behind a firewall - from
                                    one that was running and has since gone away, and the two
                                    need opposite advice. */
    bool no_direct;            /**< we gave up connecting to this peer, and it is not a
                                    routing-tree neighbour: what would go to it directly goes
                                    through the tree, until a connection to it comes up.  Main
                                    progress thread only. */
    int num_retries;
    time_t first_attempt; /**< wall-clock time of the first connection attempt in the current
                               retry sequence; 0 until the first retry is scheduled.  Used to
                               bound how long we chase a non-lifeline peer before healing to an
                               ancestor (see prte_oob_base.connect_max_time). */
    prte_event_base_t *evbase; /**< the base servicing this peer's socket once connected.
                                    Assigned round-robin at construction from
                                    prte_oob_base.ev_bases; equal to prte_event_base when no
                                    worker progress threads were requested.  The connection
                                    state machine and the handshake always run on
                                    prte_event_base - the events move here at CONNECTED. */
    pmix_mutex_t lock;         /**< guards send_msg/send_queue/send_ev_active, and the
                                    once-only state transition in prte_oob_tcp_peer_close.
                                    Held across queue manipulation only - never across a
                                    writev, and never across a callback. */
    prte_event_t send_event; /**< registration with event thread for send events */
    bool send_ev_active;
    prte_event_t recv_event; /**< registration with event thread for recv events */
    bool recv_ev_active;
    pmix_list_t send_queue;        /**< list of messages to send */
    prte_oob_tcp_send_t *send_msg; /**< current send in progress */
    prte_oob_tcp_recv_t *recv_msg; /**< current recv in progress */
    prte_oob_tcp_recv_t *reasm;    /**< a fragmented message whose FRAG_START has come and
                                        whose last FRAG has not; the next message on the
                                        connection must be its next FRAG */
    prte_oob_tcp_handshake_t hshake; /**< the peer's reply to a connection WE opened, as far as it
                                          has arrived.  Main progress thread only - the handshake
                                          always runs there - and emptied whenever a new socket is
                                          made for the peer.  An inbound handshake is read into its
                                          own conn op instead, since it arrives before we know
                                          which peer it is. */
    prte_event_t hs_deadline;  /**< how long a connection WE opened has to finish its
                                    handshake (prte_oob_base.handshake_timeout), the outbound
                                    twin of the conn op's deadline.  Armed when the HELLO goes
                                    out, disarmed at CONNECTED or when the socket goes - except
                                    to a nack, after which it bounds the wait for the far end's
                                    own dial.  Main progress thread only. */
    bool hs_deadline_active;
    prte_oob_tcp_msgauth_t msgauth; /**< the keys and sequence numbers this connection's
                                         messages are tagged with - see the type */
} prte_oob_tcp_peer_t;
PMIX_CLASS_DECLARATION(prte_oob_tcp_peer_t);

/* state machine for processing peer data */
typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    pmix_proc_t peer;
    uint16_t af_family;
    char *net;
    char *port;
} prte_oob_tcp_peer_op_t;
PMIX_CLASS_DECLARATION(prte_oob_tcp_peer_op_t);

/* Throw away whatever the peer's connection was part way through reading:
 * the message being read, and a fragmented message being reassembled.  For
 * a connection that is closed or replaced - nothing part way through the old
 * stream means anything on a new one. */
PRTE_EXPORT void prte_oob_tcp_recv_reset(prte_oob_tcp_peer_t *peer);

#define PRTE_ACTIVATE_TCP_CMP_OP(p, cbfunc)                     \
    do {                                                        \
        prte_oob_tcp_peer_op_t *pop;                            \
        pop = PMIX_NEW(prte_oob_tcp_peer_op_t);                 \
        PMIX_XFER_PROCID(&pop->peer, &(p)->name);               \
        PRTE_PMIX_THREADSHIFT(pop, prte_event_base, (cbfunc));  \
    } while (0);

#endif /* _MCA_OOB_TCP_PEER_H_ */
