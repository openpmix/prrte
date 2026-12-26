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
 * Copyright (c) 2013-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef _MCA_OOB_TCP_SENDRECV_H_
#define _MCA_OOB_TCP_SENDRECV_H_

#include "prte_config.h"

#include <assert.h>

#include "src/class/pmix_list.h"
#include "src/include/types.h"
#include "src/util/pmix_string_copy.h"

#include "src/rml/oob/oob.h"
#include "src/rml/oob/oob_tcp.h"
#include "src/rml/oob/oob_tcp_hdr.h"
#include "src/rml/rml.h"
#include "src/threads/pmix_threads.h"
#include "src/util/prte_poly1305.h"

/* forward declare */
struct prte_oob_tcp_peer_t;

/* tcp structure for sending a message */
typedef struct {
    pmix_list_item_t super;
    prte_event_t ev;
    struct prte_oob_tcp_peer_t *peer;
    bool activate;
    prte_oob_tcp_hdr_t hdr;
    prte_rml_send_t *msg;
    char *data;
    /* The whole payload's length, and how much of it the FRAG messages
     * already on the wire carried.  `hdr` is the header of the wire message
     * being written now - for a fragmented message, the FRAG_START or one of
     * its FRAGs - and `total_net` is the FRAG_START's payload. */
    size_t total;
    size_t done;
    uint64_t total_net;
    /* How much of the wire message being written has gone on the wire: one offset into the
     * header, the payload and - when the connection tags its messages - the
     * tag behind it, taken as one run of bytes.  0 until the first write. */
    size_t sent;
    /* whether `tag` holds this message's tag.  Made on the first write, on
     * the thread servicing the socket, so the order sequence numbers are
     * taken in is the order the messages go on the wire; cleared, with
     * `sent`, when the message is started again on a new connection. */
    bool tagged;
    uint8_t tag[PRTE_POLY1305_TAG_LEN];
} prte_oob_tcp_send_t;
PMIX_CLASS_DECLARATION(prte_oob_tcp_send_t);

/* The fragment size: PRTE_OOB_TCP_FRAG_SIZE.  A test lowers it, so that
 * fragmenting is exercised without a message of 64 MiB; nothing else sets
 * it, and every daemon of a DVM uses the same value. */
PRTE_EXPORT extern size_t prte_oob_tcp_frag_size;

/* Size a send for a payload of `len` bytes, with its header still in host
 * order: as one USER message, or - past the fragment size - as a FRAG_START
 * and its FRAGs. */
static inline void prte_oob_tcp_send_size(prte_oob_tcp_send_t *s, size_t len)
{
    s->total = len;
    s->done = 0;
    s->total_net = prte_hton64((uint64_t) len);
    if (len > prte_oob_tcp_frag_size) {
        s->hdr.type = MCA_OOB_TCP_FRAG_START;
        s->hdr.nbytes = (uint32_t) sizeof(s->total_net);
    } else {
        s->hdr.nbytes = (uint32_t) len;
    }
}

/* Start a send again from its beginning - from its FRAG_START, if it is
 * fragmented - as a new connection needs it. */
PRTE_EXPORT void prte_oob_tcp_send_restart(prte_oob_tcp_send_t *s);

/* tcp structure for recving a message */
typedef struct {
    pmix_list_item_t super;
    prte_oob_tcp_hdr_t hdr;
    bool hdr_recvd;
    /* the nspace trails the fixed part of the header and is read separately,
     * so "we have the header" is two steps, not one */
    bool nspace_recvd;
    /* the payload is in, and - on a connection that tags its messages -
     * what is being read now is the tag behind it */
    bool data_recvd;
    /* the fixed header exactly as it came off the wire, before it was
     * converted: what the sender's tag covers */
    uint8_t wirehdr[PRTE_OOB_TCP_HDR_FIXED];
    uint8_t tag[PRTE_POLY1305_TAG_LEN];
    char *data;
    char *rdptr;
    size_t rdbytes;
    /* The whole message's length.  For a fragmented message the recv object
     * of its FRAG_START is kept as peer->reasm and becomes the message:
     * `data` is its payload so far, `got` how much of it its FRAGs have
     * brought, and `alloc` how much of the length `data` has room for - it
     * grows as FRAGs arrive (reasm_room).  A FRAG's own recv object reads
     * straight into that buffer, and `borrowed` says its `data` is not its
     * own to free. */
    size_t total;
    size_t got;
    size_t alloc;
    bool borrowed;
} prte_oob_tcp_recv_t;
PMIX_CLASS_DECLARATION(prte_oob_tcp_recv_t);

/* Queue a message to be sent to a specified peer. The macro
 * checks to see if a message is already in position to be
 * sent - if it is, then the message provided is simply added
 * to the peer's message queue. If not, then the provided message
 * is placed in the "ready" position
 *
 * If the provided boolean is true, then the send event for the
 * peer is checked and activated if not already active. This allows
 * the macro to either immediately send the message, or to queue
 * it as "pending" for later transmission - e.g., after the
 * connection procedure is completed
 *
 * The queue lives with the thread that services the peer's socket, so this
 * shifts onto the peer's own base rather than prte_event_base.  With no OOB
 * worker threads the two are the same object and this is the shift it always
 * was.
 *
 * p => pointer to prte_oob_tcp_peer_t
 * s => pointer to prte_oob_tcp_send_t
 * f => true if send event is to be activated
 */
#define MCA_OOB_TCP_QUEUE_MSG(p, s, f)                                          \
    do {                                                                        \
        (s)->peer = (struct prte_oob_tcp_peer_t *) (p);                         \
        (s)->activate = (f);                                                    \
        PRTE_PMIX_THREADSHIFT((s), (p)->evbase, prte_oob_tcp_queue_msg);        \
    } while (0)

/* queue a message for transmission to a connected peer - must
 * provide the following params:
 *
 * m - the RML message to be sent
 * p - the peer (next hop) to send it to
 */
#define MCA_OOB_TCP_QUEUE_SEND(m, p)                                                           \
    do {                                                                                       \
        prte_oob_tcp_send_t *_s;                                                               \
        pmix_output_verbose(5, prte_oob_base.output,                                           \
                            "%s:[%s:%d] queue send to %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), \
                            __FILE__, __LINE__, PRTE_NAME_PRINT(&((m)->dst)));                 \
        _s = PMIX_NEW(prte_oob_tcp_send_t);                                                    \
        /* Both ends are this daemon's own namespace, so none goes on the    \
         * wire - see oob_tcp_hdr.h.  Asserted rather than derived: it is     \
         * what the receiver reconstructs the two procids from. */            \
        assert(PMIX_CHECK_NSPACE((m)->origin.nspace, PRTE_PROC_MY_NAME->nspace)                \
               && PMIX_CHECK_NSPACE((m)->dst.nspace, PRTE_PROC_MY_NAME->nspace));              \
        _s->hdr.origin = (m)->origin.rank;                                                     \
        _s->hdr.dst = (m)->dst.rank;                                                           \
        _s->hdr.nslen = 0;                                                                     \
        _s->hdr.type = MCA_OOB_TCP_USER;                                                       \
        _s->hdr.tag = (m)->tag;                                                                \
        _s->hdr.seq_num = (m)->seq_num;                                                        \
        _s->hdr.epoch = (m)->epoch;                                                            \
        /* point to the actual message */                                                      \
        _s->msg = (m);                                                                         \
        /* size it: one message, or fragments */                                               \
        prte_oob_tcp_send_size(_s, (m)->dbuf->bytes_used);                                     \
        /* prep header for xmission */                                                         \
        MCA_OOB_TCP_HDR_HTON(&_s->hdr);                                                        \
        /* add to the msg queue for this peer */                                               \
        MCA_OOB_TCP_QUEUE_MSG((p), _s, true);                                                  \
    } while (0)

/* queue a message to be sent to a peer once its connection has finished
 * being established. On prte_event_base only, and queued before this returns:
 * the connection is made there too, and if it fails that very thread takes back
 * what is queued. Posted to the peer's own base instead, the message could
 * arrive after that, and stay on a peer nothing would service again. Must
 * provide the following params:
 *
 * m - the RML message to be sent
 * p - the peer (next hop) to send it to
 */
#define MCA_OOB_TCP_QUEUE_PENDING(m, p)                                                           \
    do {                                                                                          \
        prte_oob_tcp_send_t *_s;                                                                  \
        pmix_output_verbose(5, prte_oob_base.output,                                              \
                            "%s:[%s:%d] queue pending to %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), \
                            __FILE__, __LINE__, PRTE_NAME_PRINT(&((m)->dst)));                    \
        _s = PMIX_NEW(prte_oob_tcp_send_t);                                                       \
        /* both ends are our own namespace - see MCA_OOB_TCP_QUEUE_SEND */                        \
        assert(PMIX_CHECK_NSPACE((m)->origin.nspace, PRTE_PROC_MY_NAME->nspace)                   \
               && PMIX_CHECK_NSPACE((m)->dst.nspace, PRTE_PROC_MY_NAME->nspace));                 \
        _s->hdr.origin = (m)->origin.rank;                                                        \
        _s->hdr.dst = (m)->dst.rank;                                                              \
        _s->hdr.nslen = 0;                                                                        \
        _s->hdr.type = MCA_OOB_TCP_USER;                                                          \
        _s->hdr.tag = (m)->tag;                                                                   \
        _s->hdr.seq_num = (m)->seq_num;                                                           \
        _s->hdr.epoch = (m)->epoch;                                                               \
        /* point to the actual message */                                                         \
        _s->msg = (m);                                                                            \
        /* size it: one message, or fragments */                                                  \
        prte_oob_tcp_send_size(_s, (m)->dbuf->bytes_used);                                        \
        /* prep header for xmission */                                                            \
        MCA_OOB_TCP_HDR_HTON(&_s->hdr);                                                           \
        /* add to the msg queue for this peer */                                                  \
        _s->peer = (struct prte_oob_tcp_peer_t *) (p);                                            \
        _s->activate = false;                                                                     \
        prte_oob_tcp_queue_msg(-1, 0, _s);                                                        \
    } while (0)

#endif /* _MCA_OOB_TCP_SENDRECV_H_ */
