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
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * In windows, many of the socket functions return an EWOULDBLOCK
 * instead of \ things like EAGAIN, EINPROGRESS, etc. It has been
 * verified that this will \ not conflict with other error codes that
 * are returned by these functions \ under UNIX/Linux environments
 */

#include "prte_config.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <fcntl.h>
#ifdef HAVE_SYS_UIO_H
#    include <sys/uio.h>
#endif
#ifdef HAVE_NET_UIO_H
#    include <net/uio.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include "src/include/prte_socket_errno.h"
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#    include <arpa/inet.h>
#endif
#ifdef HAVE_NETINET_TCP_H
#    include <netinet/tcp.h>
#endif

#include "prte_stdint.h"
#include "src/event/event-internal.h"
#include "src/mca/prtebacktrace/prtebacktrace.h"
#include "src/util/error.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "types.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/mca/state/state.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"
#include "src/util/prte_hmac.h"

#include "src/rml/oob/oob_tcp.h"
#include "src/rml/oob/oob_tcp_common.h"
#include "src/rml/oob/oob_tcp_connection.h"
#include "src/rml/oob/oob_tcp_peer.h"

#define OOB_SEND_MAX_RETRIES 3

void prte_oob_tcp_queue_msg(int sd, short args, void *cbdata)
{
    prte_oob_tcp_send_t *snd = (prte_oob_tcp_send_t *) cbdata;
    prte_oob_tcp_peer_t *peer;
    bool connect_needed = false;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(snd);
    peer = (prte_oob_tcp_peer_t *) snd->peer;

    pmix_mutex_lock(&peer->lock);
    /* if there is no message on-deck, put this one there */
    if (NULL == peer->send_msg) {
        peer->send_msg = snd;
    } else {
        /* add it to the queue */
        pmix_list_append(&peer->send_queue, &snd->super);
    }

    /* Whether or not the caller asked us to activate, a CONNECTED peer must
     * have its send event running - the last of us to observe the connection
     * is the one that has to start it.
     *
     * This is not the same test as `snd->activate`, and the difference is a
     * hang.  A message queued as *pending* (activate false) is one the send
     * path found unconnected, and the connection is being driven for it
     * already.  That used to mean "somebody else will start the send", which
     * was true while this ran on the same thread as the connection state
     * machine: tcp_peer_connected() pulled the pending message off the queue
     * and armed the event.  Now that we run on the peer's own base the two
     * interleave, and if tcp_peer_connected() gets there FIRST it finds an
     * empty queue, arms nothing, and publishes CONNECTED - after which we
     * arrive, park the message on deck, and, seeing activate false, arm
     * nothing either.  The message then sits on a connected peer with a dead
     * send event forever, which is exactly how an 8-node radix-2 launch was
     * observed to wedge with every thread idle in epoll_wait.
     */
    if (MCA_OOB_TCP_CONNECTED == peer->state) {
        if (NULL != peer->send_msg && !peer->send_ev_active) {
            peer->send_ev_active = true;
            PMIX_POST_OBJECT(peer);
            prte_event_add(&peer->send_event, 0);
        }
    } else if (snd->activate) {
        /* the peer went away between the time the send path found it
         * connected and the time we got here.  The connection state
         * machine belongs to the main progress thread, so ask for it
         * there rather than reaching into the peer's state word from
         * whichever thread is servicing this socket. */
        connect_needed = true;
    }
    pmix_mutex_unlock(&peer->lock);

    if (connect_needed) {
        PRTE_ACTIVATE_TCP_CONN_STATE(peer, prte_oob_tcp_peer_start_connect);
    }
}

/* Write as much of a message as the socket will take.
 *
 * A message is its header, its payload and - on a connection that tags its
 * messages - the tag behind them, and `msg->sent` says how far into that run
 * of bytes it has got.  Each call builds the iovecs from that point on and
 * advances it by what writev took, so a write may end anywhere, header and
 * tag included.
 *
 * Runs only on the thread servicing the peer's socket, and that thread alone
 * sends, one message at a time in queue order: so the sequence number taken
 * when a message is tagged here is its place on the wire. */
size_t prte_oob_tcp_frag_size = PRTE_OOB_TCP_FRAG_SIZE;

void prte_oob_tcp_send_restart(prte_oob_tcp_send_t *s)
{
    s->sent = 0;
    s->tagged = false;
    if (MCA_OOB_TCP_FRAG == s->hdr.type ||
        (MCA_OOB_TCP_FRAG_START == s->hdr.type && 0 < s->done)) {
        s->hdr.type = MCA_OOB_TCP_FRAG_START;
        s->hdr.nbytes = htonl((uint32_t) sizeof(s->total_net));
    }
    s->done = 0;
}

/* Move a fragmented send on to its next wire message, once the one in `hdr`
 * is on the wire.  Says whether there is one: false for an unfragmented
 * message, and for a fragmented one whose last FRAG has gone. */
static bool next_fragment(prte_oob_tcp_send_t *msg)
{
    size_t left;

    if (MCA_OOB_TCP_FRAG == msg->hdr.type) {
        msg->done += ntohl(msg->hdr.nbytes);
    } else if (MCA_OOB_TCP_FRAG_START != msg->hdr.type) {
        return false;
    }
    left = msg->total - msg->done;
    if (0 == left) {
        return false;
    }
    msg->hdr.type = MCA_OOB_TCP_FRAG;
    msg->hdr.nbytes = htonl((uint32_t) (left < prte_oob_tcp_frag_size ? left
                                                                      : prte_oob_tcp_frag_size));
    msg->sent = 0;
    msg->tagged = false;
    return true;
}

/* Write the wire message in `hdr` - the whole message, or one of its
 * fragments - from wherever the last write stopped. */
static int send_one(prte_oob_tcp_peer_t *peer, prte_oob_tcp_send_t *msg)
{
    prte_oob_tcp_msgauth_t *ma = &peer->msgauth;
    struct iovec iov[3];
    char *base[3];
    size_t len[3], hdrlen, plen, total, off;
    int i, iov_count = 0, retries = 0;
    ssize_t remain, rc;

    hdrlen = PRTE_OOB_TCP_HDR_LEN(&msg->hdr);
    plen = ntohl(msg->hdr.nbytes);
    base[0] = (char *) &msg->hdr;
    len[0] = hdrlen;
    if (MCA_OOB_TCP_FRAG_START == msg->hdr.type) {
        /* the length of the message whose fragments follow */
        base[1] = (char *) &msg->total_net;
    } else if (NULL != msg->data) {
        /* relay message - just send that data */
        base[1] = msg->data + msg->done;
    } else if (NULL != msg->msg) {
        /* buffer send */
        base[1] = msg->msg->dbuf->base_ptr + msg->done;
    } else {
        /* a relay with no payload */
        base[1] = NULL;
    }
    len[1] = plen;

    /* Tag it the first time it is written - and only then: a write that
     * took nothing leaves the message where it was, and must not take a
     * second sequence number for it.  The header is in network order
     * already, which is how the receiver sees it too. */
    if (ma->on && !msg->tagged) {
        prte_oob_tcp_msg_tag(ma->send_key, ma->send_seq, &msg->hdr, hdrlen, base[1], plen,
                             msg->tag);
        ++ma->send_seq;
        msg->tagged = true;
    }
    base[2] = (char *) msg->tag;
    len[2] = msg->tagged ? sizeof(msg->tag) : 0;

    total = len[0] + len[1] + len[2];
    if (msg->sent >= total) {
        return PRTE_SUCCESS;
    }
    /* what is left, from where the last write stopped - skipping anything
     * of no length, since an empty payload may have no pointer at all */
    off = msg->sent;
    for (i = 0; i < 3; i++) {
        if (off >= len[i]) {
            off -= len[i];
            continue;
        }
        iov[iov_count].iov_base = base[i] + off;
        iov[iov_count].iov_len = len[i] - off;
        ++iov_count;
        off = 0;
    }
    remain = (ssize_t) (total - msg->sent);

retry:
    rc = writev(peer->sd, iov, iov_count);
    if (PMIX_LIKELY(rc == remain)) {
        /* the whole message is on the wire */
        msg->sent = total;
        return PRTE_SUCCESS;
    } else if (rc < 0) {
        if (prte_socket_errno == EINTR) {
            goto retry;
        } else if (prte_socket_errno == EAGAIN) {
            /* tell the caller to keep this message on active,
             * but let the event lib cycle so other messages
             * can progress while this socket is busy
             */
            ++retries;
            if (retries < OOB_SEND_MAX_RETRIES) {
                goto retry;
            }
            return PRTE_ERR_RESOURCE_BUSY;
        } else if (prte_socket_errno == EWOULDBLOCK) {
            /* tell the caller to keep this message on active,
             * but let the event lib cycle so other messages
             * can progress while this socket is busy
             */
            ++retries;
            if (retries < OOB_SEND_MAX_RETRIES) {
                goto retry;
            }
            return PRTE_ERR_WOULD_BLOCK;
        } else {
            /* we hit an error and cannot progress this message */
            if (!prte_prteds_term_ordered && !prte_abnormal_term_ordered) {
                pmix_output(0, "oob:tcp: send_msg: write failed: %s (%d) [sd = %d]",
                            strerror(prte_socket_errno), prte_socket_errno, peer->sd);
            }
            return PRTE_ERR_UNREACH;
        }
    }
    /* short writev. This usually means the kernel buffer is full, so there
     * is no point retrying now - note how far it got and come back when the
     * socket is writable */
    msg->sent += (size_t) rc;
    return PRTE_ERR_RESOURCE_BUSY;
}

/* Write the message: PRTE_SUCCESS once all of it - every fragment of a
 * fragmented one - is on the wire.  The fragments go out back to back, so
 * the message stays on deck until its last one has gone. */
static int send_msg(prte_oob_tcp_peer_t *peer, prte_oob_tcp_send_t *msg)
{
    int rc;

    while (PRTE_SUCCESS == (rc = send_one(peer, msg))) {
        if (!next_fragment(msg)) {
            break;
        }
    }
    return rc;
}

/*
 * A file descriptor is available/ready for send. Check the state
 * of the socket and take the appropriate action.
 */
void prte_oob_tcp_send_handler(int sd, short flags, void *cbdata)
{
    prte_oob_tcp_peer_t *peer = (prte_oob_tcp_peer_t *) cbdata;
    prte_oob_tcp_send_t *msg;
    int rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, flags);

    PMIX_ACQUIRE_OBJECT(peer);
    /* the on-deck message can be swapped out from under us by a close running
     * on the main progress thread, so take a guarded look at it */
    pmix_mutex_lock(&peer->lock);
    msg = peer->send_msg;
    pmix_mutex_unlock(&peer->lock);

    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s tcp:send_handler called to send to peer %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name));

    switch (peer->state) {
    case MCA_OOB_TCP_CONNECTING:
    case MCA_OOB_TCP_CLOSED:
        /* the socket is still being connected, so its events are still bound
         * to prte_event_base - the connection state machine never runs on a
         * worker base */
        pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                            "%s tcp:send_handler %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            prte_oob_tcp_state_print(peer->state));
        prte_oob_tcp_peer_complete_connect(peer);
        /* de-activate the send event until the connection
         * handshake completes
         */
        if (peer->send_ev_active) {
            prte_event_del(&peer->send_event);
            peer->send_ev_active = false;
        }
        break;
    case MCA_OOB_TCP_CONNECTED:
        pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                            "%s tcp:send_handler SENDING TO %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            (NULL == peer->send_msg) ? "NULL" : PRTE_NAME_PRINT(&peer->name));
        if (NULL != msg) {
            pmix_output_verbose(2, prte_oob_base.output,
                                "oob:tcp:send_handler SENDING MSG");
            if (PRTE_SUCCESS == (rc = send_msg(peer, msg))) {
                /* this msg is complete */
                if (NULL != msg->data || NULL == msg->msg) {
                    /* the relay is complete - release the data */
                    pmix_output_verbose(2, prte_oob_base.output,
                                        "%s MESSAGE RELAY COMPLETE TO %s OF %lu BYTES ON SOCKET %d",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                        PRTE_NAME_PRINT(&(peer->name)),
                                        (unsigned long) (0 < msg->total ? msg->total
                                                                        : ntohl(msg->hdr.nbytes)),
                                        peer->sd);
                    pmix_mutex_lock(&peer->lock);
                    peer->send_msg = NULL;
                    pmix_mutex_unlock(&peer->lock);
                    PMIX_RELEASE(msg);
                } else {
                    /* we are done - notify the RML */
                    prte_rml_send_t *snd = msg->msg;
                    pmix_output_verbose(2, prte_oob_base.output,
                                        "%s MESSAGE SEND COMPLETE TO %s OF %lu BYTES ON SOCKET %d",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                        PRTE_NAME_PRINT(&(peer->name)),
                                        (unsigned long) (0 < msg->total ? msg->total
                                                                        : ntohl(msg->hdr.nbytes)),
                                        peer->sd);
                    snd->status = PRTE_SUCCESS;
                    msg->msg = NULL; // the completion owns it now
                    pmix_mutex_lock(&peer->lock);
                    peer->send_msg = NULL;
                    pmix_mutex_unlock(&peer->lock);
                    PMIX_RELEASE(msg);
                    /* the callback runs on the main progress thread - never
                     * under the peer lock, and never on a worker base */
                    PRTE_OOB_COMPLETE_SEND(peer, snd);
                }
                /* fall thru to queue the next message */
            } else if (PRTE_ERR_RESOURCE_BUSY == rc || PRTE_ERR_WOULD_BLOCK == rc) {
                /* exit this event and let the event lib progress */
                return;
            } else {
                // report the error
                if (!prte_prteds_term_ordered && !prte_abnormal_term_ordered) {
                    pmix_output(
                        0, "%s-%s prte_oob_tcp_peer_send_handler: "
                        "unable to send message ON SOCKET %d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_NAME_PRINT(&(peer->name)), peer->sd);
                }
                prte_oob_tcp_peer_close(peer);
                return;
            }

            /* if current message completed - progress any pending sends by
             * moving the next in the queue into the "on-deck" position. Note
             * that this doesn't mean we send the message right now - we will
             * wait for another send_event to fire before doing so. This gives
             * us a chance to service any pending recvs.
             */
            pmix_mutex_lock(&peer->lock);
            if (NULL == peer->send_msg) {
                peer->send_msg = (prte_oob_tcp_send_t *) pmix_list_remove_first(&peer->send_queue);
            }
            pmix_mutex_unlock(&peer->lock);
        }

        /* if nothing else to do unregister for send event notifications */
        pmix_mutex_lock(&peer->lock);
        if (NULL == peer->send_msg && peer->send_ev_active) {
            prte_event_del(&peer->send_event);
            peer->send_ev_active = false;
        }
        pmix_mutex_unlock(&peer->lock);
        break;
    default:
        pmix_output(
            0, "%s-%s prte_oob_tcp_peer_send_handler: invalid connection state (%d) on socket %d",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&(peer->name)), peer->state,
            peer->sd);
        pmix_mutex_lock(&peer->lock);
        if (peer->send_ev_active) {
            prte_event_del(&peer->send_event);
            peer->send_ev_active = false;
        }
        pmix_mutex_unlock(&peer->lock);
        break;
    }
}

static int read_bytes(prte_oob_tcp_peer_t *peer)
{
    int rc;

    /* read until all bytes recvd or error */
    while (0 < peer->recv_msg->rdbytes) {
        rc = read(peer->sd, peer->recv_msg->rdptr, peer->recv_msg->rdbytes);
        if (rc < 0) {
            if (prte_socket_errno == EINTR) {
                continue;
            } else if (prte_socket_errno == EAGAIN) {
                /* tell the caller to keep this message on active,
                 * but let the event lib cycle so other messages
                 * can progress while this socket is busy
                 */
                return PRTE_ERR_RESOURCE_BUSY;
            } else if (prte_socket_errno == EWOULDBLOCK) {
                /* tell the caller to keep this message on active,
                 * but let the event lib cycle so other messages
                 * can progress while this socket is busy
                 */
                return PRTE_ERR_WOULD_BLOCK;
            }
            /* we hit an error and cannot progress this message - report
             * the error back to the RML and let the caller know
             * to abort this message
             */
            pmix_output_verbose(OOB_TCP_DEBUG_FAIL, prte_oob_base.output,
                                "%s-%s prte_oob_tcp_msg_recv: readv failed: %s (%d)",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&(peer->name)),
                                strerror(prte_socket_errno), prte_socket_errno);
            // if (NULL != mca_oob_tcp.oob_exception_callback) {
            // mca_oob_tcp.oob_exception_callback(&peer->name, PRTE_RML_PEER_DISCONNECTED);
            //}
            return PRTE_ERR_COMM_FAILURE;
        } else if (rc == 0) {
            /* the remote peer closed the connection - report that condition
             * and let the caller know
             */
            pmix_output_verbose(OOB_TCP_DEBUG_FAIL, prte_oob_base.output,
                                "%s-%s prte_oob_tcp_msg_recv: peer closed connection",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&(peer->name)));
            // if (NULL != mca_oob_tcp.oob_exception_callback) {
            //   mca_oob_tcp.oob_exception_callback(&peer->peer_name, PRTE_RML_PEER_DISCONNECTED);
            //}
            return PRTE_ERR_COMM_FAILURE;
        }
        /* we were able to read something, so adjust counters and location */
        peer->recv_msg->rdbytes -= rc;
        peer->recv_msg->rdptr += rc;
    }

    /* we read the full data block */
    return PRTE_SUCCESS;
}

/* Does the message just read carry the tag the far end should have given
 * it - under its direction's key, as the next message in that direction?
 * Advances the expected number when it does, so a message repeated, sent out
 * of order or left out fails at the next one.  Runs on the thread servicing
 * the socket, which alone reads the receive keys. */
static bool recv_tag_ok(prte_oob_tcp_peer_t *peer)
{
    prte_oob_tcp_recv_t *m = peer->recv_msg;
    uint8_t expect[PRTE_POLY1305_TAG_LEN];
    bool ok;

    prte_oob_tcp_msg_tag(peer->msgauth.recv_key, peer->msgauth.recv_seq, m->wirehdr,
                         sizeof(m->wirehdr), m->data, m->hdr.nbytes, expect);
    ok = prte_secure_equal(expect, m->tag, sizeof(expect));
    if (ok) {
        ++peer->msgauth.recv_seq;
    }
    return ok;
}

void prte_oob_tcp_recv_reset(prte_oob_tcp_peer_t *peer)
{
    /* the message being read first: a FRAG's payload is the reassembly's
     * buffer, borrowed, and its recv object does not free it */
    if (NULL != peer->recv_msg) {
        PMIX_RELEASE(peer->recv_msg);
        peer->recv_msg = NULL;
    }
    if (NULL != peer->reasm) {
        PMIX_RELEASE(peer->reasm);
        peer->reasm = NULL;
    }
}

/* Is the header just read one this connection may carry now?  A whole
 * message of no more than a fragment, or the FRAG_START of a longer one -
 * unless a message is being reassembled, when nothing may come but its next
 * FRAG: no larger than a fragment, no more than the message still lacks, and
 * of the same message. */
static bool frame_ok(prte_oob_tcp_peer_t *peer)
{
    prte_oob_tcp_hdr_t *h = &peer->recv_msg->hdr;
    prte_oob_tcp_recv_t *r = peer->reasm;

    if (NULL != r) {
        return MCA_OOB_TCP_FRAG == h->type && 0 < h->nbytes &&
               h->nbytes <= prte_oob_tcp_frag_size && h->nbytes <= r->total - r->got &&
               h->origin == r->hdr.origin && h->dst == r->hdr.dst && h->tag == r->hdr.tag &&
               h->seq_num == r->hdr.seq_num && h->epoch == r->hdr.epoch;
    }
    if (MCA_OOB_TCP_USER == h->type) {
        return h->nbytes <= prte_oob_tcp_frag_size;
    }
    return MCA_OOB_TCP_FRAG_START == h->type && sizeof(uint64_t) == h->nbytes;
}

/* refuse a message of `size` bytes from the peer as over the limit, and
 * close the connection */
static void too_big(prte_oob_tcp_peer_t *peer, size_t size, size_t limit)
{
    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "msg-too-big", true,
                   PRTE_NAME_PRINT(&peer->name), PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                   (unsigned long) size, (unsigned long) limit);
    peer->state = MCA_OOB_TCP_FAILED;
    prte_oob_tcp_peer_close(peer);
}

/* Make room in the reassembly for the next `n` bytes of its message.  The
 * length a FRAG_START gives is what the sender says it will send, so the
 * buffer is not allocated to it up front: it starts at a fragment - or the
 * whole message, if smaller - and doubles whenever a FRAG would not fit, up
 * to the length.  Memory then follows what has arrived, and growing copies
 * at most once more than the message holds.  Only one FRAG is read at a
 * time, and this runs before its read points into the buffer, so nothing
 * is left pointing at a block realloc has moved.  False if the room cannot
 * be had; the buffer already held is still the reassembly's. */
static bool reasm_room(prte_oob_tcp_recv_t *r, size_t n)
{
    size_t need = r->got + n, want;
    char *p;

    if (need <= r->alloc) {
        return true;
    }
    if (0 == r->alloc) {
        want = prte_oob_tcp_frag_size;
    } else if (r->alloc > r->total / 2) {
        want = r->total;
    } else {
        want = 2 * r->alloc;
    }
    if (want < need) {
        want = need;
    }
    if (want > r->total) {
        want = r->total;
    }
    p = (char *) realloc(r->data, want);
    if (NULL == p) {
        return false;
    }
    r->data = p;
    r->alloc = want;
    return true;
}

/* A FRAG_START is in and its tag has checked out: take the length it gives,
 * and keep its recv object as the reassembly - nothing is allocated for the
 * message until its first FRAG arrives.  False if the message cannot be
 * taken, the connection then being closed. */
static bool start_reassembly(prte_oob_tcp_peer_t *peer)
{
    prte_oob_tcp_recv_t *m = peer->recv_msg;
    size_t limit = prte_oob_tcp_msg_limit();
    uint64_t net, total;

    memcpy(&net, m->data, sizeof(net));
    total = prte_ntoh64(net);
    /* a sender fragments only a message longer than a fragment */
    if (total <= (uint64_t) prte_oob_tcp_frag_size) {
        pmix_output(0, "%s a fragmented message from %s is only %llu bytes - closing the connection",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name),
                    (unsigned long long) total);
        peer->state = MCA_OOB_TCP_FAILED;
        prte_oob_tcp_peer_close(peer);
        return false;
    }
    if (total > (uint64_t) SIZE_MAX || (0 < limit && total > (uint64_t) limit)) {
        too_big(peer, (total > (uint64_t) SIZE_MAX) ? SIZE_MAX : (size_t) total, limit);
        return false;
    }
    free(m->data);
    m->data = NULL;
    m->total = (size_t) total;
    m->got = 0;
    m->alloc = 0;   // the first FRAG makes room for itself
    peer->reasm = m;
    peer->recv_msg = NULL;
    return true;
}

/*
 * Dispatch to the appropriate action routine based on the state
 * of the connection with the peer.
 */

void prte_oob_tcp_recv_handler(int sd, short flags, void *cbdata)
{
    prte_oob_tcp_peer_t *peer = (prte_oob_tcp_peer_t *) cbdata;
    int rc;
    prte_rml_send_t *snd;
    pmix_byte_object_t bo;
    PRTE_HIDE_UNUSED_PARAMS(sd, flags);

    PMIX_ACQUIRE_OBJECT(peer);

    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s:tcp:recv:handler called for peer %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name));

    switch (peer->state) {
    case MCA_OOB_TCP_CONNECT_ACK:
        if (PRTE_SUCCESS == (rc = prte_oob_tcp_peer_recv_connect_ack(peer, peer->sd,
                                                                     &peer->hshake, NULL))) {
            /* we connected!  tcp_peer_connected() has already run beneath the
             * ack and done everything connecting means: the socket's events
             * now live on peer->evbase, both are armed, and the peer reads
             * CONNECTED.  Touch none of it here.  A worker may already own
             * the socket - and may already have failed a send on it and
             * closed the peer - so writing CONNECTED again from this thread
             * could bring a closed peer back to life with no socket, and
             * every later message to it would queue behind a send event that
             * can never fire. */
            pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                "%s:tcp:recv:handler connection to %s complete",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name));
        } else if (PRTE_ERR_WOULD_BLOCK != rc) {
            /* Nothing more to do: every failure has already disposed of the
             * connection.  Closing the peer again here is not harmless - each
             * close of a connection still being established starts a fresh
             * attempt, so a second one ran two attempts at once and the later
             * closed the earlier's socket from under its armed events.  A
             * handshake still arriving just waits for the next read event. */
            pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                "%s UNABLE TO COMPLETE CONNECT ACK WITH %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name));
        }
        break;
    case MCA_OOB_TCP_CONNECTED:
        pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                            "%s:tcp:recv:handler CONNECTED", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        /* allocate a new message and setup for recv */
        if (NULL == peer->recv_msg) {
            pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                "%s:tcp:recv:handler allocate new recv msg",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            peer->recv_msg = PMIX_NEW(prte_oob_tcp_recv_t);
            if (NULL == peer->recv_msg) {
                pmix_output(
                    0, "%s-%s prte_oob_tcp_peer_recv_handler: unable to allocate recv message\n",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&(peer->name)));
                return;
            }
            /* start by reading the fixed part of the header - the nspace
             * that trails it is only as long as the header says it is, and
             * the header has to be in hand to know that */
            peer->recv_msg->rdptr = (char *) &peer->recv_msg->hdr;
            peer->recv_msg->rdbytes = PRTE_OOB_TCP_HDR_FIXED;
        }
        /* if the header hasn't been completely read, read it */
        if (!peer->recv_msg->hdr_recvd) {
            pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                "%s:tcp:recv:handler read hdr", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            if (PRTE_SUCCESS == (rc = read_bytes(peer))) {
                /* completed reading the fixed part of the header */
                peer->recv_msg->hdr_recvd = true;
                /* keep it as it arrived - the tag is over these bytes */
                memcpy(peer->recv_msg->wirehdr, &peer->recv_msg->hdr, PRTE_OOB_TCP_HDR_FIXED);
                /* convert the header */
                MCA_OOB_TCP_HDR_NTOH(&peer->recv_msg->hdr);
                /* only the connect handshake sends a namespace - a message
                 * names its ranks in ours (see oob_tcp_hdr.h), and one that
                 * says otherwise is not from a daemon of this build */
                if (0 != peer->recv_msg->hdr.nslen) {
                    pmix_output(0, "%s a message from %s carries a namespace - closing the connection",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name));
                    peer->state = MCA_OOB_TCP_FAILED;
                    prte_oob_tcp_peer_close(peer);
                    return;
                }
                /* and every message is from one daemon to another: neither
                 * rank may be a sentinel, which a receive posted for one
                 * daemon would take as a match, and a wildcard destination
                 * as addressed to us */
                if (PMIX_RANK_VALID < peer->recv_msg->hdr.origin ||
                    PMIX_RANK_VALID < peer->recv_msg->hdr.dst) {
                    pmix_output(0, "%s a message from %s names rank %u to rank %u - "
                                "closing the connection",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name),
                                (unsigned) peer->recv_msg->hdr.origin,
                                (unsigned) peer->recv_msg->hdr.dst);
                    peer->state = MCA_OOB_TCP_FAILED;
                    prte_oob_tcp_peer_close(peer);
                    return;
                }
                if (!frame_ok(peer)) {
                    pmix_output(0, "%s a message from %s is out of place (type %u, %lu bytes%s) - "
                                "closing the connection",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name),
                                (unsigned) peer->recv_msg->hdr.type,
                                (unsigned long) peer->recv_msg->hdr.nbytes,
                                (NULL == peer->reasm) ? "" : ", mid-message");
                    peer->state = MCA_OOB_TCP_FAILED;
                    prte_oob_tcp_peer_close(peer);
                    return;
                }
                /* fall thru - there is no nspace to read */
            } else if (PRTE_ERR_RESOURCE_BUSY == rc || PRTE_ERR_WOULD_BLOCK == rc) {
                /* exit this event and let the event lib progress */
                return;
            } else {
                /* close the connection */
                pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                    "%s:tcp:recv:handler error reading bytes - closing connection",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
                prte_oob_tcp_peer_close(peer);
                return;
            }
        }

        /* the header names its ranks in our nspace, which the empty one it
         * carries stands for once it is terminated */
        if (peer->recv_msg->hdr_recvd && !peer->recv_msg->nspace_recvd) {
            PRTE_OOB_TCP_HDR_END_NSPACE(&peer->recv_msg->hdr);
            peer->recv_msg->nspace_recvd = true;

            /* if this is a zero-byte message, then we are done */
            if (0 == peer->recv_msg->hdr.nbytes) {
                pmix_output_verbose(OOB_TCP_DEBUG_CONNECT,
                                    prte_oob_base.output,
                                    "%s RECVD ZERO-BYTE MESSAGE FROM %s for tag %d",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    PRTE_NAME_PRINT(&peer->name), peer->recv_msg->hdr.tag);
                peer->recv_msg->data = NULL; // make sure
            } else {
                pmix_output_verbose(OOB_TCP_DEBUG_CONNECT,
                                    prte_oob_base.output,
                                    "%s:tcp:recv:handler allocate data region of size %lu",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    (unsigned long) peer->recv_msg->hdr.nbytes);
                if (MCA_OOB_TCP_FRAG == peer->recv_msg->hdr.type) {
                    /* the next piece of the message being reassembled,
                     * read straight into place - its whole length was
                     * checked at its FRAG_START, and frame_ok() has held
                     * this piece to what is still to come */
                    if (!reasm_room(peer->reasm, peer->recv_msg->hdr.nbytes)) {
                        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                        peer->state = MCA_OOB_TCP_FAILED;
                        prte_oob_tcp_peer_close(peer);
                        return;
                    }
                    peer->recv_msg->data = peer->reasm->data + peer->reasm->got;
                    peer->recv_msg->borrowed = true;
                } else {
                    size_t limit = prte_oob_tcp_msg_limit();

                    if (0 < limit && peer->recv_msg->hdr.nbytes > limit) {
                        too_big(peer, peer->recv_msg->hdr.nbytes, limit);
                        return;
                    }
                    /* allocate the data region */
                    peer->recv_msg->data = (char *) malloc(peer->recv_msg->hdr.nbytes);
                    if (NULL == peer->recv_msg->data) {
                        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                        peer->state = MCA_OOB_TCP_FAILED;
                        prte_oob_tcp_peer_close(peer);
                        return;
                    }
                }
                /* point to it */
                peer->recv_msg->rdptr = peer->recv_msg->data;
                peer->recv_msg->rdbytes = peer->recv_msg->hdr.nbytes;
            }
            peer->recv_msg->total = peer->recv_msg->hdr.nbytes;
            /* fall thru and attempt to read the data */
        }

        if (peer->recv_msg->nspace_recvd) {
            pmix_proc_t origin, dest;

            /* the header carries the two ranks and the nspace they share */
            PRTE_OOB_TCP_HDR_PROC(&peer->recv_msg->hdr, peer->recv_msg->hdr.origin, &origin);
            PRTE_OOB_TCP_HDR_PROC(&peer->recv_msg->hdr, peer->recv_msg->hdr.dst, &dest);

            /* continue to read the data block - we start from
             * wherever we left off, which could be at the
             * beginning or somewhere in the message
             */
            rc = read_bytes(peer);
            if (PRTE_SUCCESS == rc && peer->msgauth.on && !peer->recv_msg->data_recvd) {
                /* the payload is in; the tag follows it */
                peer->recv_msg->data_recvd = true;
                peer->recv_msg->rdptr = (char *) peer->recv_msg->tag;
                peer->recv_msg->rdbytes = sizeof(peer->recv_msg->tag);
                rc = read_bytes(peer);
            }
            if (PRTE_SUCCESS == rc) {
                /* Nothing in a message is acted on - not its epoch, not
                 * its delivery, not its relay - until its tag has checked
                 * out.  A message that fails is not skipped: the stream
                 * can no longer be relied on, so the connection goes. */
                if (peer->msgauth.on && !recv_tag_ok(peer)) {
                    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt",
                                   "msg-auth-failed", true, prte_process_info.nodename,
                                   PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                   PRTE_NAME_PRINT(&peer->name),
                                   (unsigned long long) peer->msgauth.recv_seq);
                    peer->state = MCA_OOB_TCP_FAILED;
                    prte_oob_tcp_peer_close(peer);
                    return;
                }
                if (MCA_OOB_TCP_FRAG_START == peer->recv_msg->hdr.type) {
                    /* the message's fragments follow */
                    (void) start_reassembly(peer);
                    return;
                }
                if (MCA_OOB_TCP_FRAG == peer->recv_msg->hdr.type) {
                    prte_oob_tcp_recv_t *r = peer->reasm;

                    r->got += peer->recv_msg->hdr.nbytes;
                    PMIX_RELEASE(peer->recv_msg);
                    peer->recv_msg = NULL;
                    if (r->got < r->total) {
                        return;
                    }
                    /* the last one: the reassembly is the message, and
                     * carries its origin, destination, tag and epoch */
                    peer->recv_msg = r;
                    peer->reasm = NULL;
                }
                /* we recvd all of the message */
                pmix_output_verbose(
                    OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                    "%s RECVD COMPLETE MESSAGE FROM %s (ORIGIN %s) OF %d BYTES FOR DEST %s TAG %d",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&peer->name),
                    PRTE_NAME_PRINT(&origin), (int) peer->recv_msg->total,
                    PRTE_NAME_PRINT(&dest), peer->recv_msg->hdr.tag);

                /* Incarnation guard (bootstrap only): a departed daemon can
                 * reboot into the same rank and return with a strictly-greater
                 * boot epoch. Drop traffic stamped with a stale (older) epoch
                 * for a daemon rank so the old incarnation's late messages are
                 * not confused with the new one. Only daemon-namespace traffic
                 * is checked -- tool namespaces reuse rank numbers. The full
                 * message has already been read off the socket, so dropping
                 * here leaves the byte stream correctly framed. */
                if (prte_bootstrap_setup &&
                    PMIX_CHECK_NSPACE(origin.nspace, PRTE_PROC_MY_NAME->nspace) &&
                    !prte_rml_epoch_ok(origin.rank, peer->recv_msg->hdr.epoch)) {
                    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                        "%s DROPPING STALE-INCARNATION MSG FROM %s epoch %lu",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                        PRTE_NAME_PRINT(&origin),
                                        (unsigned long) peer->recv_msg->hdr.epoch);
                    PMIX_RELEASE(peer->recv_msg);
                    peer->recv_msg = NULL;
                    return;
                }

                /* am I the intended recipient (header was already converted back to host order)? */
                if (PMIX_CHECK_PROCID_STRICT(&dest, PRTE_PROC_MY_NAME)) {
                    /* yes - post it to the RML for delivery */
                    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT,
                                        prte_oob_base.output,
                                        "%s DELIVERING TO RML tag = %d seq_num = %d",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), peer->recv_msg->hdr.tag,
                                        peer->recv_msg->hdr.seq_num);
                    PRTE_RML_POST_MESSAGE(&origin, peer->recv_msg->hdr.tag,
                                          peer->recv_msg->hdr.seq_num, peer->recv_msg->data,
                                          peer->recv_msg->total);
                    /* PMIx_Data_load took ownership of the payload */
                    peer->recv_msg->data = NULL;
                    PMIX_RELEASE(peer->recv_msg);
                } else {
                    /* not for us - we are an intermediate hop. Re-enter the
                     * OOB send path, which will route the message on toward
                     * its final destination via the next hop in the tree.
                     */
                    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT,
                                        prte_oob_base.output,
                                        "%s TCP RELAYING ROUTED MESSAGE FOR %s",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                        PRTE_NAME_PRINT(&dest));
                    snd = PMIX_NEW(prte_rml_send_t);
                    PMIX_XFER_PROCID(&snd->dst, &dest);
                    PMIX_XFER_PROCID(&snd->origin, &origin);
                    /* preserve the origin's epoch across the relay (the
                     * constructor defaulted it to our own epoch) */
                    snd->epoch = peer->recv_msg->hdr.epoch;
                    snd->tag = peer->recv_msg->hdr.tag;
                    bo.bytes = peer->recv_msg->data;
                    bo.size = peer->recv_msg->total;
                    PMIX_DATA_BUFFER_CREATE(snd->dbuf);
                    rc = PMIx_Data_load(snd->dbuf, &bo);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                    }
                    snd->seq_num = peer->recv_msg->hdr.seq_num;
                    /* activate the OOB send state */
                    PRTE_OOB_SEND(snd);
                    /* cleanup */
                    peer->recv_msg->data = NULL;
                    PMIX_RELEASE(peer->recv_msg);
                }
                peer->recv_msg = NULL;
                return;
            } else if (PRTE_ERR_RESOURCE_BUSY == rc || PRTE_ERR_WOULD_BLOCK == rc) {
                /* exit this event and let the event lib progress */
                return;
            } else {
                /* report the error and close the connection */
                pmix_output(0, "%s-%s prte_oob_tcp_peer_recv_handler: unable to recv message",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&(peer->name)));
                prte_oob_tcp_peer_close(peer);
                return;
            }
        }
        break;
    default:
        pmix_output(0, "%s-%s prte_oob_tcp_peer_recv_handler: invalid socket state(%d)",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&(peer->name)),
                    peer->state);
        prte_oob_tcp_peer_close(peer);
        break;
    }
}

static void snd_cons(prte_oob_tcp_send_t *ptr)
{
    memset(&ptr->hdr, 0, sizeof(prte_oob_tcp_hdr_t));
    ptr->msg = NULL;
    ptr->data = NULL;
    ptr->total = 0;
    ptr->done = 0;
    ptr->total_net = 0;
    ptr->sent = 0;
    ptr->tagged = false;
    memset(ptr->tag, 0, sizeof(ptr->tag));
}
/* an OOB send owns the RML message attached to it until that message is
 * completed - completion clears the pointer, so anything still attached
 * here (a send abandoned when its peer was torn down) is ours to release.
 * If we relay a msg, the data in the relay belongs to us as well and must
 * be free'd
 */
static void snd_des(prte_oob_tcp_send_t *ptr)
{
    if (NULL != ptr->msg) {
        PMIX_RELEASE(ptr->msg);
    }
    if (NULL != ptr->data) {
        free(ptr->data);
    }
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_send_t, pmix_list_item_t, snd_cons, snd_des);

static void rcv_cons(prte_oob_tcp_recv_t *ptr)
{
    memset(&ptr->hdr, 0, sizeof(prte_oob_tcp_hdr_t));
    ptr->hdr_recvd = false;
    ptr->nspace_recvd = false;
    ptr->data_recvd = false;
    memset(ptr->wirehdr, 0, sizeof(ptr->wirehdr));
    memset(ptr->tag, 0, sizeof(ptr->tag));
    ptr->data = NULL;
    ptr->rdptr = NULL;
    ptr->rdbytes = 0;
    ptr->total = 0;
    ptr->got = 0;
    ptr->alloc = 0;
    ptr->borrowed = false;
}
/* the payload buffer belongs to the recv object until somebody takes it: the
 * two paths that hand it on (deliver locally, relay onward) clear the pointer
 * first, so anything still here - a message dropped as a stale incarnation, or
 * a partial recv abandoned when the peer was closed - is ours to free
 */
static void rcv_des(prte_oob_tcp_recv_t *ptr)
{
    if (NULL != ptr->data && !ptr->borrowed) {
        free(ptr->data);
    }
}
PMIX_CLASS_INSTANCE(prte_oob_tcp_recv_t, pmix_list_item_t, rcv_cons, rcv_des);
