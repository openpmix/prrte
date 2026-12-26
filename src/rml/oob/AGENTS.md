# `src/rml/oob` — the TCP transport

This directory is the OOB ("out of band") transport: the code that actually
moves an RML message's bytes across a socket to the next daemon in the routing
tree. It is one layer below the RML API and routing logic in the parent
directory; read [`../AGENTS.md`](../AGENTS.md) first for the whole picture, and
[`docs/how-things-work/rml/oob.rst`](../../../docs/how-things-work/rml/oob.rst)
for the narrative walkthrough.

## History: one transport, not a framework

OOB was once an MCA framework with pluggable transport *components* (each with
swappable *modules*) — TCP, and room for others. PRRTE only ever shipped TCP.
The framework was collapsed into this single directory. Comments or names that
speak of "trying the next component," "another transport module," or a
component-selection loop are **historical cruft** — there is exactly one
transport, TCP. If you find such language, fix it. Do **not** reintroduce the
component/module abstraction to "make it pluggable" unless a real second
transport actually exists; that abstraction is precisely what was removed.

## File map

| File | Responsibility |
|------|----------------|
| `oob.h` | The `prte_oob_base` global (peers list, interfaces, listeners, TCP tuning params) and the `PRTE_OOB_SEND` entry macro that thread-shifts a send onto the progress thread. |
| `oob_base_stubs.c` | `prte_oob_base_send_nb` — resolve the next hop (via `prte_rml_get_route`, or the target itself for a `direct` send), find or create its TCP peer, and queue the message (connecting first if needed). Also URI build (`get_addr`) and parse (`prte_oob_base_process_uri` / `set_addr`), including the bootstrap fallbacks. |
| `oob_tcp.c` | OOB `open`/`close`/`register`: MCA parameter registration, local interface discovery, listener startup, the connection-handshake `recv_handler`, and `simulate_node_failure` (test hook). |
| `oob_tcp_component.c` | Class instances for peers/addresses/messages, plus the `lost_connection` and `failed_to_connect` event handlers. |
| `oob_tcp_connection.c` | The per-peer connection state machine: connect with retry/backoff, the IDENT ack/nack handshake, accept, and close. |
| `oob_tcp_listener.c` | Listening sockets - one per selected address, sharing a port - and the accept path. |
| `oob_tcp_sendrecv.c`, `.h` | The socket send/recv event handlers and their queueing macros. The recv-completion path decides **deliver locally vs. relay onward**. |
| `oob_tcp_hdr.h` | The on-wire message header, `prte_oob_tcp_hdr_t`. |
| `oob_tcp_peer.h` | The peer object (`prte_oob_tcp_peer_t`): name, addresses, socket, state, send queue, retry bookkeeping. |
| `oob_tcp_common.[ch]` | Socket-option helpers and state-name strings. |
| `help-oob-tcp.txt` | `pmix_show_help` text for TCP errors. |

## The send path in one paragraph

`PRTE_OOB_SEND(msg)` thread-shifts to `prte_oob_base_send_nb`
(`oob_base_stubs.c`). It drops the message if the destination is down or the
retry budget (`prte_rml_max_retries`) is exhausted, reporting failure through
the send callback. Otherwise it computes the next hop with
`prte_rml_get_route(dst)` — or, for a `direct` send, uses `dst` itself, falling
back to the routed hop if that peer cannot be resolved — and looks up that
hop's `prte_oob_tcp_peer_t`. If no
peer exists it obtains the contact URI (directly for the HNP, from the PMIx
store otherwise, or — in a bootstrapped DVM — synthesized via
`prte_ess_base_bootstrap_peer_uri`) and builds one with
`prte_oob_base_process_uri`, which refuses a URI that names any process but
the hop it was fetched for - the peer is made under the URI's name, so one
naming another rank, or a wildcard, would file the hop's messages under it.
Peers are found by exact name (`PMIX_CHECK_PROCID_STRICT` in
`prte_oob_tcp_peer_lookup`): a wildcard rank names no peer, and the plain
check would match it to the first one on the list. If the
peer is connected the message is queued for immediate send
(`MCA_OOB_TCP_QUEUE_SEND`); otherwise it is queued pending
(`MCA_OOB_TCP_QUEUE_PENDING`) and the connection state machine in
`oob_tcp_connection.c` is started. Once the socket is up and the IDENT
handshake has completed, the send handler in `oob_tcp_sendrecv.c` writes the
header, the payload and - on a connection that tags its messages - the tag.

## The recv path in one paragraph

When a peer's socket has delivered a complete message - and, on a connection
that tags its messages, the tag behind it, which has checked out - the recv
handler in `oob_tcp_sendrecv.c` inspects `hdr.dst`. If it is us, it calls
`PRTE_RML_POST_MESSAGE` to hand the message up to the RML matching layer. If it
is not us, this daemon is an intermediate hop: the handler rebuilds a
`prte_rml_send_t` with the same `origin`/`dst` and re-enters `PRTE_OOB_SEND`, so
relaying is just "send again from here."

## The wire header

Every message carries a `prte_oob_tcp_hdr_t` (`oob_tcp_hdr.h`): the origin's
boot `epoch`, the `origin` and final `dst` **ranks**, the `tag`, a sequence
number, the payload length, and a message `type` (`IDENT`/`PROBE` for the
handshake, `USER` for a normal message). It is exchanged **only** among daemons
of the same DVM, which all run the same build, so it is **not** a stable ABI —
you may change its layout, but every daemon must agree; there is no versioning.

Five rules that are not obvious from the struct:

- **A data message carries no namespace at all.** Its wire length is exactly
  `PRTE_OOB_TCP_HDR_FIXED` — 30 bytes — and the receiver rebuilds both procids
  with *its own* nspace via `PRTE_OOB_TCP_HDR_PROC()`. Three things make that
  safe rather than merely usually-true: only `ess/hnp` and the prted path open
  an OOB endpoint (no tool and no application process has one), every send
  entry point takes a **rank** which `send_buffer()` resolves in
  `PRTE_PROC_MY_NAME->nspace`, and a relay only forwards traffic of its own
  job. So a foreign namespace is unrepresentable, not just unused. This is
  what the header costs now; it began as two whole `pmix_proc_t` at 552 bytes
  and rides *every* RML message — for a cpuset slice with 101 bytes of
  payload it was 85% of the message.
- **The connect handshake does carry one, and that is where it is checked.**
  `tcp_peer_read_handshake` refuses a peer whose nspace is not ours (and
  refuses one that gives none, which would otherwise fall back to ours and
  defeat the check). Once per connection, instead of restated on every
  message. Do not remove it to "simplify": it is the enforcement that lets
  every other header omit the field.
- **`nslen` describes the wire length by itself.** The handshake sets it and
  a data header sets it to zero. The handshake reader takes the fixed part,
  then `nslen` characters, then supplies the terminator
  (`PRTE_OOB_TCP_HDR_END_NSPACE`); the data path refuses a header whose
  `nslen` is not zero and closes the connection, so the namespace a message
  is read in is always ours. Anything that sends or reads a header uses
  `PRTE_OOB_TCP_HDR_FIXED` and `PRTE_OOB_TCP_HDR_LEN()`, **never**
  `sizeof(prte_oob_tcp_hdr_t)` — the struct is 288 bytes, because the nspace
  array is the receiver's landing space.
- **`nspace_recvd` is still the flag that says the names are complete**, set
  once the empty namespace has been terminated. Nothing in the data path
  builds a `pmix_proc_t` from the header before it.
- **Every multi-byte field is byte-order converted**, by
  `MCA_OOB_TCP_HDR_HTON`/`_NTOH`. Add a field, extend both macros — a field
  that is quietly not converted works perfectly until two daemons differ in
  endianness. `nslen` is a single byte and needs no conversion, which is why
  the length macros may be used on a header in either order.
- **The fixed part goes on the wire whole, padding included.** The handshake
  builds its header on the stack, so zero it before filling it in; leaving a
  field (or the padding) undefined ships uninitialized bytes and trips every
  memory checker.

## A connection proves it holds the DVM key before anything else

**GOLDEN RULE: nothing outside the handshake record may change at the word of
a connection that has not finished authenticating.** No peer is created,
looked up for modification, adopted by `retry()`, or nacked into giving up its
own attempt until the far end has proved it holds the DVM key
(`src/util/prte_dvm_key.h`). The listening port answers whatever connects to
it, and before this existed all it took to become "connected daemon of rank
N" - which is then trusted with launch commands - was naming the DVM's
namespace and version, both of which are plainly visible (the namespace and
the HNP's contact are on every prted's command line, the version is what
`prte --version` prints). A daemon of a different DVM, a leftover process
from an earlier one, or anything else that connected could be taken for a
peer, and the connection-race handling below could then replace a working
connection on its say-so.

The exchange, ahead of the IDENT exchange it leaves untouched
(`tcp_peer_auth_step()` in `oob_tcp_connection.c`):

| | dialer | listener |
|---|---|---|
| 1 | `AUTH_HELLO` (its nonce) | |
| 2 | | `AUTH_CHALLENGE` (its nonce, its proof) |
| 3 | checks the proof, then `AUTH_RESPONSE` (its proof) **and the IDENT** | |
| 4 | | checks the proof; only now reads the IDENT |

Rules that are easy to break:

- **A proof covers both nonces, both ranks, the namespace and a role byte**
  (`prte_oob_tcp_auth_mac()`). Drop the role byte and a listener's proof can
  be sent back to it as a dialer's; drop the ranks and a daemon's own proof,
  carried between two of its connections, could pass for another's. If what
  goes into a proof changes, change `PRTE_OOB_TCP_AUTH_LABEL` too (it went to
  `prte-oob-auth-3` when the mode byte left the proof along with the
  setting it recorded).
- **A successful handshake leaves the keys its messages are tagged under**
  (`peer->msgauth`). The
  connection key is an HMAC under the DVM key of the same endpoints a proof
  covers, under its own label (`PRTE_OOB_TCP_MSG_LABEL`); each direction's
  key is an HMAC of it with `"D"` or `"L"`, so a message cannot be reflected
  back to the end that tagged it (`prte_oob_tcp_msg_keys()`). They are
  installed at the end of `prte_oob_tcp_peer_recv_connect_ack`, after
  `retry()` has settled which socket survives and before anything publishes
  `CONNECTED` - so no worker ever sees a connection without them - and
  cleared when a new socket is made for the peer. Both sequence numbers start
  at 0 on every connection.
- **A message is tagged on its first write, on the thread servicing the
  socket** (`send_msg()`), and never again on that connection. That thread
  alone sends, one message at a time in queue order, so the sequence number
  taken there is the message's place on the wire; tagged when queued, from
  whichever thread queued it, the numbers could go out of order. `msg->sent`
  is one offset into header, payload and tag together, so a write may stop
  anywhere and the next carries on from there; a write that took nothing
  must not take a second number, which is what `msg->tagged` is for.
- **Nothing in a message is acted on until its tag has checked out**
  (`recv_tag_ok()`): not the epoch check, not delivery, not the relay. The
  tag is over the fixed header **as it came off the wire** - the recv object
  keeps a copy (`wirehdr`) before `MCA_OOB_TCP_HDR_NTOH` converts it - then
  the payload, under the receive key and the next expected number, which
  advances only on a match. So a message repeated, out of order, left out, or
  tagged in our own direction fails, as well as one that was changed. A
  failure is not skipped: the stream can no longer be relied on, so the
  connection is closed (`msg-auth-failed`, `peer_close`). The
  header's own bounds - `nslen` zero, a type and length the connection may
  carry now (`frame_ok()`, see "Messages longer than a fragment"), the
  message under `prte_max_msg_size` - are still checked before the payload
  is read, because they decide what is
  allocated and read; the tag can only be checked once all of it is in.
- **The dialer gives its proof only after checking the listener's.** Whatever
  answers at a dead daemon's address learns nothing.
- **The proven rank is the identity.** The IDENT must name the rank the HELLO
  claimed and the RESPONSE proved (`hs->auth.rank`), and a HELLO claiming a
  sentinel rank (above `PMIX_RANK_VALID`) or our own is refused - a sentinel
  matches other ranks in a non-strict comparison.
- **Authentication messages have exact sizes**, checked on the header before
  anything is allocated (`tcp_peer_read_handshake`), like everything else an
  unproven peer says.
- **`prte_oob_tcp_handshake_reset()` keeps `hs->auth`; `_clear()` wipes it.**
  The handshake is now several messages on one connection, so the per-message
  reset must not forget how far authentication got. A new socket
  (`tcp_peer_create_socket`) and a destructor clear.
- **Refusals are rate-limited** (`report_refusal()`, which `auth_refuse()`
  and the handshake reader's own refusals both use): a misconfigured process
  can produce them endlessly, so only the first few reach
  `pmix_output(0, ...)`. A handshake message that cannot be sent is held to
  the same number, counted apart (`report_send_failure()`): whatever connects
  and leaves causes one. Anything quoted from the connection - a namespace,
  a version string - goes through `printable_copy()` first, which shows each
  byte outside printable ASCII as `?`.
- **There is no setting for either.** Every connection is authenticated and
  every message after the handshake is tagged; the parameters that once
  turned them off (`prte_oob_authenticate`) or on
  (`prte_oob_authenticate_messages`) are gone. Measured in
  `contrib/dockerswarm` (20 nodes, radix 2, optimized build), tagging cost
  about 5% of a launch carrying a 400 KB environment and nothing outside the
  noise in a fence collecting 15 MB per daemon; a tag is about 2.3 us per
  message plus ~1.4 GB/s of payload. Do not add a switch back for cost
  without numbers that say otherwise.

This authenticates endpoints and every message after the handshake (the
bullets above on `msgauth`, tagging and checking). Nothing is encrypted, and
every daemon of the DVM holds the key.

## A connection may hold a descriptor only so long, and only so many inbound ones may

Every inbound connection that has not finished its handshake holds a
descriptor for something that may never complete it. So it is counted
overall against `prte_oob_max_pending` (default half the fd limit) and per
source host against `prte_oob_max_pending_per_host` (default 64), refused
when either is full, and given a deadline (`prte_oob_handshake_timeout`,
default 30 s, `handshake_expired()`). The conn op's destructor gives back
both counts and the deadline - it is the one place every ending passes
through - so a new exit path needs no bookkeeping of its own.

Two things about the counting are easy to undo by "simplifying":

- **The overall count starts at `accept()`, in the listen thread.**
  `prte_oob_tcp_pending_reserve()` takes the place before the descriptor is
  queued for the main thread, and `prte_oob_accept_reserved(..., true)` does
  not take it again. Counted only once the main thread took the connection
  up, as it used to be, descriptors piled up in that queue without limit
  while the main thread was busy. So `num_pending` is a `prte_atomic_int_t`:
  the listen thread adds, the main thread gives back. The event-driven
  listener, which accepts on the main thread, reserves inside
  `pending_admit()` instead.
- **An IPv6 host is a prefix, not an address.** `same_host()` compares the
  leading `prte_oob_pending_ipv6_prefix` bits (default 64) - a host may use
  any address in its /64, so counting by full address gave one host the
  whole overall limit. A v4-mapped address is compared whole.
- **All of loopback is one host.** Every address in 127.0.0.0/8 is this
  host, and a local process may connect from any of them, so `same_host()`
  counts them as one - compared whole, each was a host of its own and the
  per-host limit did not limit a local process at all.
- **Neither end handshakes without a key.** The dialer refuses to send a
  HELLO when `prte_dvm_key_ready` is false (`tcp_peer_send_hello`), and the
  listener refuses one (`auth_refuse` at the top of the inbound branch of
  `tcp_peer_auth_step`): the proofs would otherwise be made and checked
  under whatever the key buffer holds.
- **A blocking send waits, and not for ever.**
  `prte_oob_tcp_peer_send_blocking()` sends the handshake's small messages
  on a non-blocking socket. When the socket is full it `poll()`s for room,
  for no longer than `prte_oob_handshake_timeout` seconds in all, and then
  fails the send; it used to retry `send()` at once, spinning on the
  progress thread for as long as the peer did not read.

A connection **we** open has the same deadline (`peer->hs_deadline`, armed by
`prte_oob_tcp_peer_arm_deadline()` where the HELLO goes out and the peer enters
`CONNECT_ACK`). Whatever accepted the dial - at the port of a daemon that has
gone or not yet started, which a static bootstrap port makes easy to sit on -
may never answer, and the read event fires only on bytes or a close, so
nothing else ends that wait. On expiry the attempt is a failed address:
`peer_close` moves on to the next one with the queue intact, and reports the
peer when none is left, which in a bootstrapped DVM is what lets the tree heal
round a parent that is not there. It is disarmed at `CONNECTED`, when a new
socket is made, when `retry()` abandons our attempt for the peer's, and in
`peer_close`'s still-connecting branch; all of those run on `prte_event_base`,
where the timer lives.

**A nack leaves that deadline running, on purpose.** The nacked end closes its
socket, goes `UNCONNECTED` and holds its queue for the connection the far end
is making - with no socket, so the deadline is the only thing left that can
end the wait. On expiry in `UNCONNECTED` it dials again. It used to do nothing
there, and a far end that exited between its nack and its dial left the peer
waiting for good: when the HNP died, two daemons re-homing to each other at
once could leave the lower-ranked one, and its application processes, running
with a dead daemon as its lifeline.

And when `accept()` still fails for want of descriptors or memory
(`accept_error_is_exhaustion()`: `EMFILE`, `ENFILE`, `ENOBUFS`, `ENOMEM`), the
listener **pauses and resumes** - the listen thread sleeps a second watching
only its stop pipe, the event listener takes its event off the base and
re-adds it from `listener->backoff`. It used to close for good, and idle
connections alone got it there; after that no daemon could ever join, rejoin
or reconnect. Do not "simplify" that back into a close.

## The connect handshake is read without waiting

The listening port accepts a connection from anything that can reach it, and
the IDENT handshake that follows is read on the **main progress thread**. So
it is read as its bytes arrive and never by waiting for them:
`prte_oob_tcp_peer_recv_connect_ack` takes whatever the socket has into a
`prte_oob_tcp_handshake_t` and returns `PRTE_ERR_WOULD_BLOCK` when that is not
yet everything; the caller comes back on the socket's next read event. It used
to loop in `recv()` until the handshake was complete, and one byte sent to the
port by anything at all - then silence - stopped the daemon dead: blocked in
the kernel on Linux, spinning on `EAGAIN` on macOS, where an accepted socket
inherits the listener's non-blocking flag. A job that should have ended in
three seconds ran until the stray connection closed.

Where the partial handshake lives depends on which way the connection runs,
because an inbound one arrives before we know whose it is:

| direction | record | re-entered by |
|---|---|---|
| inbound (`recv_handler` in `oob_tcp.c`) | the accept op's `hshake` | re-adding the op's one-shot read event |
| outbound, our dial (`CONNECT_ACK` in `oob_tcp_sendrecv.c`) | `peer->hshake` | the peer's persistent read event |

Three things keep that sound:

- **An accepted socket is made non-blocking before its handshake is read**
  (`prte_oob_accept_connection`), and one that cannot be is closed instead.
  Linux never lets an accepted socket inherit `O_NONBLOCK`, and a blocking one
  turns "read what has arrived" back into "wait for it".
- **The header is judged before any payload is sized from it.** The nspace
  check, the message type, and the IDENT's minimum and maximum length
  (an ack flag, and at most `PRTE_OOB_TCP_IDENT_MAX` in all) run as soon as
  the fixed header and its nspace are in, so a connection that is not ours
  never gets to name an allocation. The IDENT's bound is what an IDENT
  holds, not `prte_max_msg_size`, which is for messages.
  The payload is allocated one byte longer than sent and terminated, which lets
  the version compare be a plain `strcmp`.
- **`peer->hshake` is emptied whenever a new socket is made for the peer**
  (`tcp_peer_create_socket`), so a reply half-read on an abandoned attempt
  cannot be finished with the next attempt's bytes.

## A failed handshake has already been dealt with - do not close it again

Every failure `prte_oob_tcp_peer_recv_connect_ack` returns other than
`PRTE_ERR_WOULD_BLOCK` has already disposed of the connection: the peer
closed, or the bare socket when there is no peer. `tcp_peer_send_connect_ack`
by contrast closes nothing, and each of its three callers closes the peer once.

This is not tidiness. Closing a peer whose connection is still being
established **starts a new connection attempt** - that is how
`prte_oob_tcp_peer_close` rotates to the peer's next address - so a second
close schedules a second attempt alongside the first. The second one then
closes the first's socket, whose send event is armed, and re-sets that event:
an assertion in a debug build and a corrupted event queue in an optimized one.
Three places did exactly that: `tcp_peer_send_connect_ack` closed the peer and
then its callers closed it again (and `try_connect` dialed again on top, on
the theory that a failed send meant a simultaneous connect), and the
`CONNECT_ACK` handler closed after every handshake failure the ack had already
handled.

For the same reason **`prte_oob_tcp_peer_try_connect` dials only a peer in
`CONNECTING`**, which every path that schedules it sets first. A retry parked
on a timer outlives the attempt that parked it, and by the time it fires the
peer may have connected by dialing *us* - `retry()` lets that win - or have
nacked us so that it does the dialing. Without the test the stale retry closed
the live connection's socket to open its own.

## Messages longer than a fragment

The header's `nbytes` is 32 bits, and a message - a fence release carrying
the gathered modex of a large job is the one that gets there - can be
larger. It used to be cut short: the sender stored the length in 32 bits
without a check and wrote only that many bytes, and reported success. So a
message longer than `prte_oob_tcp_frag_size` (`PRTE_OOB_TCP_FRAG_SIZE`,
64 MiB; fixed - a test lowers it, nothing else) goes out as fragments:

- **A FRAG_START, then FRAGs.** The FRAG_START's payload is the whole
  message's length, eight bytes in network order. Then come FRAG messages of
  at most a fragment each until that many bytes have come. Each is a wire
  message of its own, with its own header and, on a tagged connection, its
  own tag and sequence number, and every one carries the message's origin,
  destination, tag, seq_num and epoch. A message that fits a fragment goes
  out as one USER message, exactly as before.
- **Back to back.** `send_msg()` writes the fragments in turn
  (`next_fragment()` moves `hdr` on to the next one) and keeps the message
  on deck until the last has gone, so nothing else for that peer goes out in
  between. A small message for the same peer waits behind a large one, as it
  waited behind a large single write before.
- **The receiver allocates as fragments arrive.** At the FRAG_START, after
  checking the length against the limit, it keeps that recv object as
  `peer->reasm` and allocates nothing: the length is what the sender says
  it will send, not bytes in hand. Each FRAG makes room for itself first
  (`reasm_room()`): the buffer starts at a fragment, or the whole message
  if smaller, and doubles whenever a FRAG would not fit, up to the length,
  so memory follows what has arrived and growing copies at most once more
  than the message holds. The FRAG's recv object then reads straight into
  the reassembly's buffer - `borrowed` says the buffer is not its own to
  free; only one FRAG is read at a time and the room is made before its
  read points into the buffer, so a realloc never strands it - and when the
  bytes come to the length the reassembly becomes the message, delivered or
  relayed exactly as a whole one is. The whole message used to be
  allocated at the FRAG_START, so a FRAG_START naming 16 GiB cost 16 GiB
  before a byte of it arrived.
- **Out of place is a framing error.** `frame_ok()` runs as soon as a header
  is in. With no message being reassembled, a connection carries a USER
  message of no more than a fragment, or a FRAG_START whose payload is eight
  bytes. While one is being reassembled it carries nothing but that
  message's next FRAG: not empty, no larger than a fragment, no more than
  the message still lacks, and naming the same message. Anything else, and
  a FRAG_START for a message that would have fitted a fragment, closes the
  connection. Every daemon of a DVM runs the same build, so no sender makes
  any of these.
- **A connection that goes takes its partial message with it.**
  `prte_oob_tcp_recv_reset()` drops the message being read and the one
  being reassembled, for a closed connection and for one replaced by a
  crossing connection. On the sending side a fragmented message is still
  one send: if its connection closes it is completed as a failure, whole,
  like any other queued send - nothing here replays, see `peer_close`. If a
  crossing connection takes over, `prte_oob_tcp_send_restart()` starts it
  again from its FRAG_START, since the far end has dropped what it had.

## Message-size bound

The messages a daemon sends and takes are bounded by **PMIx's
`bfrops_base_max_unpack_size`** - the one size limit, which PMIx also holds
its own messages, compressed blobs and unpacks to - and by nothing when that
is 0, its default. `prte_oob_tcp_msg_limit()` gives the bound in bytes.
`prte_max_msg_size` (MBytes) is **deprecated**: it is still applied when
set, a value too large to state in bytes being no limit, and a daemon that
reads it says once that it is deprecated (`max-msg-size-deprecated`).

**Whatever those allow, the limit is no more than `prte_msg_size_ceiling`**
(`prte_oob_base.msg_ceiling`; 4 GiB by default, 0 for none). Without it, a
default DVM bounded nothing: a FRAG_START may announce up to `SIZE_MAX`,
and reassembly grows toward what it announces. The ceiling is PRRTE's own,
not PMIx's: PMIx's unpack ceiling bounds every unpack in every PMIx
process, and is not PRRTE's to default. Being part of
`prte_oob_tcp_msg_limit()`, it is held wherever the limit is - by the
sender, by the receiver at the FRAG_START, at a broadcast's origin, and
when a broadcast's piece list is decompressed. It does not take part in
`prte_oob_tcp_coordinate_limits()`: a ceiling above PMIx's unpack ceiling
simply has no effect.

**It agrees with PMIx's unpack ceiling.** A daemon unpacks a whole
broadcast - a fence release carries the gathered modex - in one
`PMIx_Data_unpack`, so a message the transport took but PMIx's
`bfrops_base_max_unpack_size` refused would fail only after it had
arrived, and end the DVM. So `prte_oob_tcp_coordinate_limits()`, called by
`pmix_server_init()` once `PMIx_server_init` has registered PMIx's
parameters, reads the ceiling:

- **No ceiling** (0, PMIx's default): the deprecated `prte_max_msg_size`
  stands alone, or there is no limit.
- **A ceiling, and `prte_max_msg_size` unset** - the normal case: the
  ceiling is the limit (`prte_oob_base.unpack_ceiling`), so an oversize
  message is refused by the transport, with its help text, rather than by
  PMIx's unpack.
- **Both set, and `prte_max_msg_size` larger**: the daemon refuses to start
  (`limits-conflict`). Set no larger, it stands.

The limit is a message's bytes and the ceiling an unpack's allocations,
which for a message that is one byte object come to the message and a few
bytes more - so a message right at the ceiling may still be refused by the
unpack. That is the edge of a limit nobody should be near.

- **The receiver checks it before allocating**: a whole message's length,
  or a fragmented one's at its FRAG_START. Over it, the message is refused
  with the `msg-too-big` help text and the connection is closed.
- **The sender checks it first of all** in `prte_oob_base_send_nb`: a
  message over it is completed through the send callback with
  `PRTE_ERR_VALUE_OUT_OF_BOUNDS`, and the same help text, rather than sent
  to be refused.
- **A broadcast is checked at its origin**, in `prte_grpcomm_xcast_topo()`,
  before anything is sent. The originator delivers its own copy without
  the transport, so only PMIx's unpack would refuse that copy - after the
  fact, as a forced exit. Refused at the origin, the broadcast returns
  `PRTE_ERR_VALUE_OUT_OF_BOUNDS` to its caller, and a fence's controller
  turns that into an aborted fence its participants see fail.
- **No limit is not an unbounded allocation from the wire.** One read is
  bounded by a fragment, and the one allocation a header can ask for is a
  fragmented message's length - checked against the limit when there is one,
  and asked only of a peer that has proved it holds the DVM key. The length
  is taken on trust rather than grown into because such a message is rare,
  and allocating it once costs no copies and no more memory than it holds.

The handshake has its own, much smaller, fixed bound (see above).

Note when trying to *test* this: PMIx compresses the launch buffer, so a large
payload of repeated bytes shrinks to nothing on the wire and sails under any
cap. Driving the cap to its smallest value, 1 MByte, is the unambiguous probe -
0 is now no limit.

## Connection retry and backoff

`prte_oob_tcp_peer_try_connect` (`oob_tcp_connection.c`) drives retries. The
base case is a fixed `retry_delay`-second wait, bounded by `max_recon_attempts`.
Two knobs modify this (both default to preserving the original behavior):

- **`prte_retry_max_delay`** (`prte_oob_base.retry_max_delay`): when larger than
  `retry_delay`, the delay backs off exponentially — `retry_delay`, 2×, 4×, …,
  capped at `retry_max_delay`. The exponent is clamped before the shift so an
  unbounded `num_retries` cannot overflow.
- **`prte_connect_max_time`** (`prte_oob_base.connect_max_time`): caps how long
  a **non-lifeline** peer is chased (measured from the peer's `first_attempt`
  timestamp) before giving up so the routing tree can heal to an ancestor. `0`
  means retry forever. The HNP is never subject to this — it is retried forever.

## When a peer cannot be reached, say which kind of failure it is

`try_connect` giving up produces the message the user actually reads about a
lost daemon, and there are **two failures behind it that want opposite
advice**:

- A peer we have **never** reached may not have started yet, may have failed
  to start, or may be behind a firewall. Suspecting the configuration is fair.
- A peer we **have** reached is a different story. The connection worked once,
  which exonerates the network and the firewall by that fact alone; the daemon
  has gone away since. On a managed cluster the usual reason is that the
  resource manager reclaimed the allocation it was living in — a job cancelled,
  or one that hit its time limit. Telling *that* user to check `iptables`
  points them away from the answer.

`peer->ever_connected` is what separates them, and it is not the same question
as `peer->established`: that one is cleared by `prte_oob_tcp_peer_close` so it
always describes *the connection being closed*, which at the failure site is a
connection that never came up — false in both cases. `ever_connected` is set
wherever a connection reaches `CONNECTED` and is never cleared.

Note also which layer the user hears first. `errmgr/dvm` reports the loss
properly (`node-died`, "PRTE has lost communication with a remote daemon"), but
`show_help` aggregates by topic and this message usually arrives ahead of it,
so this is the text that gets read. Keep it accurate.

### Reaching that path on purpose: `prte_oob_silent_loss_vpid`

The second case is nearly impossible to arrange by timing. Losing a daemon
normally goes the other way entirely: this process sees the socket close,
reports the loss, the node is marked down, and every later message for it is
refused (`PRTE_ERR_NODE_DOWN`) before it reaches the oob at all. The connect
attempt only happens when a daemon has gone away while we still believe in it.

`prte_oob_silent_loss_vpid` names a daemon vpid whose departure this process
must pretend not to have noticed — `peer_close` skips the `lost_connection`
notification for it. The node stays up, the next message opens a fresh
connection, and the failure lands where the message lives. It is fault
injection, not a tuning knob, and like `odls_base_fork_publish_delay` it is
**deliberately not restricted to a debug build**: the behavior it exists to
reach is in the build that ships. `contrib/dockerswarm`'s `test_rml` uses it.

## Bootstrap specifics

In a launcher-less (bootstrapped) DVM daemons boot independently, so:

- **Peer URIs are synthesized on demand.** With `prte_bootstrap_setup` set and
  no peer object present, `prte_oob_base_send_nb` derives the next hop's URI
  from configuration rather than the (absent) nidmap. See
  `prte_ess_base_bootstrap_peer_uri`.
- **Missing interface masks are tolerated.** A synthesized URI cannot know the
  peer's interface mask, so `set_addr` treats a missing/empty mask as `/0`
  (universally reachable) instead of rejecting the address.
- **A not-yet-present parent is not fatal.** In bootstrap mode,
  `prte_mca_oob_tcp_component_failed_to_connect` heals the tree via
  `prte_rml_route_lost` (promoting to the next ancestor, a `COMM_FAILED`
  recovery) rather than raising `FAILED_TO_CONNECT`.

## Which thread services a peer's socket

`peer_cons` asks the **process-wide worker pool**
([`src/runtime/prte_worker_pool.h`](../../runtime/prte_worker_pool.h)) for a
base at construction (`peer->evbase`); the pool holds
`prte_num_worker_threads` bases (default **8**) on a ring and hands them out in
rotation. The OOB does not own that pool — it is shared with the odls fork
path, and it is built by `prte_init` and torn down by `prte_finalize`. Setting
`prte_num_worker_threads` to 0 makes every assignment `prte_event_base`, which
is exactly how the transport ran before any of this existed.

The point is not extra bandwidth — one thread's `writev` copy rate is several
times a 10-25 GbE link — it is **occupancy**: while the main thread is
deflating an xcast, registering a namespace, or running the odls fork path,
nothing services a socket at all.

The split is deliberate and narrow:

| Runs on `prte_event_base`, always | Runs on `peer->evbase` |
|---|---|
| the connection state machine (`try_connect`, `complete_connect`, the IDENT handshake, `accept`) | the send handler and the recv handler, once **CONNECTED** |
| routing (`prte_rml_get_route`), the peer table, `prte_oob_base_send_nb` | `MCA_OOB_TCP_QUEUE_MSG`: queueing onto a **CONNECTED** peer |
| every send **completion** callback, and the `lost_connection` notice | the `writev`/`read` themselves |

Five rules keep that safe, and all five are load-bearing:

- **Events start on the main base and move at CONNECTED.** `tcp_peer_event_init`
  binds to `prte_event_base`; `tcp_peer_connected` calls `tcp_peer_rebind_events`,
  which deletes both events and re-`event_set`s them on `peer->evbase`. libevent
  will not re-target a *pending* event, so the delete is not optional — and it
  clears the `*_ev_active` flags, which is why every caller re-adds afterwards.
- **`peer->lock` guards `send_msg`/`send_queue`/`send_ev_active`**, and the
  once-only state transition at the top of `prte_oob_tcp_peer_close`. It is held
  across queue manipulation only — **never** across a `writev` and never across a
  callback. The lock is always the *outer* lock: a holder may take a libevent
  base lock (`event_add`/`event_del`), never the reverse.
- **`prte_event_del` is the synchronization with a running handler.** Deleting an
  event whose callback is executing on another thread blocks until that callback
  returns. That is what makes the rest of `peer_close` safe — once both socket
  events are gone, no handler for that peer can be in flight, so `recv_msg` and
  the socket are the closer's alone. It is also why `peer_close` must release
  `peer->lock` *before* those deletes: the handler it is waiting for may be
  waiting for the lock.
- **A worker never writes the peer's connection state.** `prte_oob_tcp_queue_msg`
  finding the peer unconnected posts `prte_oob_tcp_peer_start_connect` to the
  main base rather than setting `MCA_OOB_TCP_CONNECTING` itself.
- **Whoever observes CONNECTED last arms the send event.** Both
  `prte_oob_tcp_queue_msg` and `tcp_peer_connected` end by checking "peer is
  CONNECTED and has a message on deck with no send event running — arm it",
  and *both* checks are required because they race: a message sent while the
  peer was connected is queued on the peer's base, by which time the connection
  may have dropped and come up again. If `tcp_peer_connected` got there first it
  found an empty queue and armed nothing, and if `queue_msg` then arms nothing
  either, the message sits on a live connection behind a dead event forever.
  That wedged an 8-node radix-2 launch roughly one run in three, with every
  thread idle in `epoll_wait` and a single peer showing `send_msg != NULL,
  send_ev_active == false`. If you add a third place that queues onto a peer, it
  needs the same tail.
- **A message for a peer that is not connected is queued on the main base, at
  once** (`MCA_OOB_TCP_QUEUE_PENDING`), not posted to `peer->evbase`. The
  attempt to connect is made on the main base, and `tcp_peer_give_up()` takes
  back what is queued. A connection refused at once, as when there is no route,
  is given up before a worker has run: the message then arrived on a peer
  already given up on, with nothing left to send it or fail it. A fence release
  lost that way left the ranks behind it waiting for good.

Three more rules came out of races between a worker closing a peer and the
main thread reconnecting it:

- **A working connection is taken apart before it is published CLOSED.**
  `CLOSED` is what the main thread acts on - the next message for the peer
  starts a new connection, which reuses `peer->sd` and both event structures -
  so `prte_oob_tcp_peer_close`'s established branch deletes the events, closes
  the socket and drops the partial recv *under the peer lock*, and sets
  `CLOSED` last. Published first, a worker preempted mid-teardown let the main
  thread re-set events the worker was still deleting, and let the worker's
  `close` land on the new attempt's descriptor. Holding the lock across those
  deletes is safe in that branch alone: a connection that reached `CONNECTED`
  is closed only by the thread servicing its socket, where its events live, so
  there is no other thread's handler to wait on. The branch for a connection
  still being established must keep dropping the lock first, as it does.
  Anything that decides on `CONNECTED` without the lock - `start_connect` -
  looks again once it holds it.
- **Only `tcp_peer_connected` publishes `CONNECTED`, and it arms both socket
  events while it holds the lock.** From that instant a worker may own the
  socket and may already have failed a send and closed the peer, so a caller
  that arms the read event afterwards, or writes `CONNECTED` again, can arm an
  event on a dead descriptor or bring a closed peer back to life with no
  socket at all.
- **The routing tree is not the worker's to read.** Sends stranded by a lost
  connection are failed with `NODE_DOWN` or `UNREACH` according to
  `prte_rml_is_node_up()`, which reads a bitmap a DVM resize reallocates. So
  `tcp_peer_fail_lost_sends` lifts them on the closing thread and asks that
  question on `prte_event_base`. The loss report that would mark the node down
  is posted after it, to the same queue, so the answer is the same one the
  close would have got. When the node is not down, the status also says
  whether that report is coming: `COMM_FAILURE` if it is, `UNREACH` if the
  loss is not reported (a peer that was never up, or the one named by
  `prte_oob_silent_loss_vpid`). A connection `adopt()` is replacing fails
  nothing: `peer_close` leaves the queue for the new one.
  grpcomm's `forward_lost()` leaves the first to the repair and acts on the
  second itself, so a path that reports a loss must not call it `UNREACH`, nor
  the reverse.
- **A connection that was up is reported lost however it closes.** The far
  end sees its socket close and reports us, so an end that says nothing goes
  on counting the other as a neighbour that no longer counts it. A handler
  that refuses a message just calls `prte_oob_tcp_peer_close()`: do not set
  `FAILED` first. That write is made without the lock, and could replace the
  `UNCONNECTED` by which `adopt()` keeps a close of the connection it is
  replacing quiet.
- **Giving up on a connection means two different things**
  (`tcp_peer_give_up()`). For a routing-tree neighbour the tree is repaired
  around it, so its sends fail with `COMM_FAILURE` as for a dropped link. A
  peer that is only a lateral link is not thereby dead, and nothing is
  reported: its `direct` sends are queued again as routed ones, and
  `peer->no_direct` sends later ones straight to the tree, until a connection
  to it comes up. The same is done with what a lateral link that *drops* had
  queued (`tcp_peer_complete_lost_sends()`): failing it would reach the errmgr
  as `UNABLE_TO_SEND_MSG`, which the HNP takes for the daemon's death and a
  daemon, when the peer is the HNP, for its own lost lifeline.
- **No write may raise SIGPIPE.** A write to a connection the far end has
  closed fails with `EPIPE`, which is what the caller acts on; the signal
  names no connection and is handled as a process-wide error. Pass
  `PRTE_OOB_TCP_SEND_FLAGS` to `send`/`sendmsg` - `write`/`writev` take no
  flags - and set up every socket with `prte_oob_tcp_set_socket_options()`,
  which does the same where only the socket can be asked.

**A working connection is replaced only when it is of no further use.** When
a daemon we hold `CONNECTED` dials us again, that is not the
simultaneous-connect race `retry()` settles - neither end of a working
connection has reason to dial - and the new connection is refused and
logged, the old one left as it was, unless `connection_replaceable()` says
otherwise: the handshake gives a later boot epoch than the one the working
connection was made with (`peer->epoch`, set where the keys are installed),
so it is a new instance of that daemon; or the old socket has already failed
(`socket_failed()`: closed or reset by the far end, or an error pending -
looked at with `poll` and a `MSG_PEEK`, never read). A socket that merely
went quiet does not count: keepalive is what retires a half-open one. Taking
every such dial, as this once did, let any connection that authenticated as
a rank displace that rank's. The version check runs **before** any of this,
and before a peer is looked up or created, so a connection that is going to
be refused for its version neither disturbs a connection the rank has nor
leaves a peer behind for a rank that had none.

`adopt()`, which `retry()` and that replacement both use to take an inbound
socket for a peer that may still read `CONNECTED`, follows the first rule's
order too: out of `CONNECTED` under the
lock, then the deletes (which wait out a handler in flight). It also throws
away the old stream's half-read message and restarts its half-sent one from
the header - the far end discarded both with its end of that connection, and
carried across they would splice two streams together. The restarted one
is tagged again (`sent` and `tagged` cleared): the new connection has new
keys and its sequence starts at 0, so the old tag would fail there.

With an empty pool, `peer->evbase` **is** `prte_event_base`:
`PRTE_OOB_COMPLETE_SEND` completes inline instead of posting, the rebind is a
delete/re-set onto the base the events were already on, and the mutex is
uncontended. `prte_worker_pool_assign()` never returns NULL, precisely so
`peer_cons` needs no special case — and a peer built before the pool is up, or
after it is gone, still gets a usable base.

The one piece of state outside this directory that a worker touches directly is
the RML's incarnation table (`prte_rml_epoch_ok`, bootstrap only), which
reallocates; it carries its own mutex in `src/rml/rml.c`. The rank it is
indexed by is the header's `origin`, so the table grows no further than
`PRTE_RML_EPOCH_MAX_RANKS` (a rank past it is accepted untracked, as on a
failed realloc), and a stamped message whose origin is a sentinel rank is
refused. Anything else you make
a socket handler call has to be safe off the main thread or has to be shifted.

## Interface selection and the listeners

`prte_oob_open` picks the interfaces; `prte_oob_tcp_start_listening` opens a
socket on each. Two rules here are easy to break by "simplifying":

- **Loopback is decided after the include list, not before.** `interface_selected()`
  applies the address-family, `vir*`, and include/exclude filters. The master
  keeps loopback only when no non-loopback interface survived them *and*
  either an include list was given or the host has no non-loopback interface
  at all. Deciding over every interface on the host - as the code once did -
  silently discarded a loopback the user had explicitly included whenever the
  host had any other interface, so `prte_if_include=lo0` for a single-node job
  failed with "no usable network interfaces". Do not extend it to exclude
  lists: an exclude that removes every real interface must fail at startup
  (the `test_rml` swarm phase asserts that diagnostic). Falling back to
  loopback there started the DVM and handed every remote daemon an address it
  could not use. A daemon never keeps loopback: its peers are on other nodes.
- **Listeners bind the selected addresses, never the wildcard.** One socket
  per selected address (deduplicated - `pmix_if_list` can list an address
  twice), all of a family on **one port**. One port because `set_addr` pairs
  every address in a URI with the *first* port listed (`atoi` of the whole
  port field), and because a static port - and the bootstrap's synthesized
  URIs - assume the same port everywhere; per-address ports would advertise
  ports nobody dials. With a kernel-chosen port the first address picks it and
  the rest are bound to match, retrying a few times if another address has it
  taken. Binding the wildcard would accept connections on excluded interfaces,
  which is what made a loopback-confined macOS DVM still need the firewall's
  permission for incoming connections. A family that cannot be listened on is
  removed from the contact URI (`unadvertise()`), so no peer dials a dead port.
- **Each family carries its own mask list** (`ipv4masks`, `ipv6masks`),
  indexed like its address list. A single shared list gave an IPv6-enabled
  build's URIs the other family's prefix lengths.
- **`pmix_ifmatches` answers in PMIx status codes.** Anything other than
  `PMIX_SUCCESS` or `PMIX_ERR_NOT_FOUND` is a specification it could not parse;
  comparing its result against a `PRTE_ERR_*` code never matches.
- **An accept error is usually about the connection, not the listener.**
  `accept_error_is_transient()` lists the per-connection failures
  (`ECONNABORTED` for a client that reset first, and the pending network errors
  Linux passes back); only something else gives up on the listener, and the
  event path must `prte_event_del` the persistent event before closing its
  socket and mark `sd = -1` so the destructor does not close it again.
- **The listen thread marks an accepted socket close-on-exec itself**, right
  after `accept()`. The progress thread takes the connection up some time
  later, and may fork a launcher (`srun`, the PALS launcher, `ssh`) in
  between; a socket still inheritable then stays open in that launcher for
  as long as it runs. `prte_oob_accept_connection()` sets the flag too, which
  covers the event-driven path, where accept and take-up are one step.

## Gotchas before you edit

- **Peer/socket state belongs to one thread at a time.** Cross-thread entry into
  the OOB goes through `PRTE_OOB_SEND` (a caddy + `PRTE_PMIX_THREADSHIFT`), which
  always lands on `prte_event_base`. Never touch peer state from an arbitrary
  thread, and never block on any of these threads. See the section above for
  what the worker bases are allowed to touch.
- **The header is not an ABI.** See above; do not add versioning, but do keep
  every daemon in a build in sync.
- **Finish a send, never just free it.** A `prte_rml_send_t` that is abandoned
  — no route, no peer, the connection torn down — must go through
  `PRTE_RML_SEND_COMPLETE` so the caller's callback runs with a status.
  `PMIX_RELEASE` frees the buffer and tells nobody, which is invisible for the
  default callback and a lost message for RELM. From inside the transport, use
  `PRTE_OOB_COMPLETE_SEND(peer, msg)` instead: it completes inline when the peer
  is on the main base and posts the completion there when it is not.
- **Every path that gives up on a peer drains its queue**, through
  `tcp_peer_lift_queued_sends()` — the one place that collects it, shared by
  `tcp_peer_fail_queued_sends()` and, for a lost connection,
  `tcp_peer_fail_lost_sends()` — so the rule above cannot be honored in one
  arm and forgotten in the next. It is not only `prte_oob_tcp_peer_close()`:
  `prte_oob_tcp_peer_try_connect()` gives up in four places of its own (out of
  memory, `socket()` or an unrecoverable `bind()` failing, no address
  succeeding), and all but one of those used to return without touching the
  queue. (A failed IDENT send is not one of them: that fails only the address,
  and `peer_close` moves on to the next with the queue intact.) They are
  reconnect paths as well as first-connect ones, so what is queued there can
  be real work rather than a handshake. Collect the on-deck `peer->send_msg`
  as well as `peer->send_queue` — it is not on the list and is the one most
  easily missed — lift both under `peer->lock`, and complete them outside it,
  since completion runs the originator's callback.
- **`CLOSE_THE_SOCKET` is PMIx's, and it clears the variable.** Every file
  here reaches PMIx's `src/mca/ptl/ptl_types.h` before
  `oob_tcp_connection.h`, whose own definition is `#ifndef`-guarded and so
  never used: the macro in effect skips a negative descriptor, closes, and
  sets its argument to `-1`. So `CLOSE_THE_SOCKET(peer->sd)` does leave
  `peer->sd` at `-1` - a review once took the dead definition at its word and
  "fixed" a stale descriptor that was never stale - and its argument must be
  an lvalue, which is why `prte_oob_accept_connection` closes its `const`
  descriptor with plain `shutdown`/`close`.
- **The recv object owns its payload.** `prte_oob_tcp_recv_t`'s destructor
  frees `data`; the paths that hand the payload on (`PMIx_Data_load` for local
  delivery, the relay) null the pointer first. Add a third path and it has to
  do the same, or free it.
- **A `direct` send is the one case where the hop is the destination.** It
  exists so a bandwidth-efficient collective is not funnelled through the root;
  see [`../AGENTS.md`](../AGENTS.md), *Lateral links*. Losing such a connection
  must not be reported as a routing-tree fault.
- **`prte_oob_base_send_nb` runs on a *hop*, and the hop can be
  `PMIX_RANK_INVALID`** when the target sits behind a hole the tree cannot
  reach past. Handle that before it reaches the peer lookup.
- **`PRTE_MODEX_RECV_VALUE_OPTIONAL` yields a `pmix_status_t`.** The URI
  lookup in `prte_oob_base_send_nb` is the only use of it in this directory.
  Comparing its result against `PRTE_SUCCESS` works — both spaces call
  success 0 — but it is comparing against the wrong space, and anything
  beyond the success test needs `prte_pmix_convert_status()` first. See
  [`../../pmix/AGENTS.md`](../../pmix/AGENTS.md).
- **Don't tear down a peer over one bad address.** `set_addr` parses a URI that
  may name several addresses, and the peer object it is filling in may be an
  existing one with a live socket and queued sends. A malformed address is a
  reason to skip that address, not to remove the peer from `prte_oob_base.peers`.
- **`prte_reachable.reachable()` returns a refcounted object**, and the
  `pmix_list_t` of remote interfaces you build for it holds objects the list
  destructor will not touch. `PMIX_RELEASE` the former, `PMIX_LIST_RELEASE` the
  latter.
- **`prte_oob_open` has real failure modes.** No usable interface (an
  if_include/if_exclude that leaves nothing) and no bindable port both return an
  error with a `show_help` explaining it. Callers must not walk on.
- **Warnings are errors.** Debug builds enable `--enable-devel-check`; keep the
  tree warning-free.

## Testing

`prte_oob_split_and_resolve` — the interface-selection parser — is covered by
`test/unit/rml/test_rml`, which runs under `make check` with no DVM. So is
`prte_oob_open` itself, with real sockets (`test_listeners_bound_to_selection`:
no wildcard listener, every listener advertised, one port per family;
`test_loopback_include_honored`: a loopback-only include opens on the master,
binds only loopback, and is refused on a daemon; an exclude list that leaves
only loopback is refused on the master too). Those two must run before
`test_payload_outlives_sends`, whose `PMIx_server_finalize` takes PMIx's
interface list down for the rest of the binary. Also covered: the
handshake reader (`test_handshake_never_waits`, over a `socketpair`: a valid
IDENT one byte at a time, a lone byte, a foreign namespace, a payload too
short for its ack flag), authentication (`test_handshake_authenticates`: an
IDENT with no proof, a wrong proof, a reflected proof, an IDENT for a rank
other than the one proved, sentinel and self ranks, a mis-sized message, a
listener with the wrong key; `test_dialer_checks_listener`: an honest
challenge gets the proof and the IDENT, a listener without the key gets
nothing), the
pending-handshake bounds and deadline (`test_pending_handshakes_bounded`, over
real loopback TCP), the dial guard (`test_stale_attempt_does_not_dial`),
the outbound deadline (`test_outbound_handshake_deadline`) and the same clock
after a nack (`test_nacked_dial_deadline`), message tagging
(`test_msg_key_derivation`; `test_msg_keys_installed`: each end's keys, and a
handshake refused when the two ends' settings differ;
`test_send_tags_messages`: tags in sequence, an empty message, a write
resumed from every boundary, a message over many writes;
`test_adopted_connection_retags`; `test_recv_checks_tags`: a tag read in
pieces, and a changed byte, a repeat, a gap and a reflected message each
closing the connection), the rules for a rank that is already connected
(`test_live_connection_kept`: the same or an earlier instance refused and the
connection kept, a later instance or a closed far end taking over, a version
mismatch refused before either is decided and leaving no peer), exact names
(`test_peer_names_strict`: a wildcard lookup, a URI naming another rank or a
wildcard) and sentinel ranks in a data header
(`test_recv_refuses_sentinel_ranks`), and the
queued-send drain above (`test_queued_sends_complete_on_close`), driven through
`prte_oob_tcp_peer_close()` because that is the one give-up path reachable
without sockets; the arms in `prte_oob_tcp_peer_try_connect()` share the same
drain but cannot be provoked from a unit test, since they need `socket()` or
`bind()` to fail. Everything
else in this directory needs sockets between real daemons and lives in the
`test_rml` phase of `contrib/dockerswarm/run-tests.sh`: relaying through an
intermediate hop (which needs `--prtemca rml_base_radix 2`, since a ten-node
DVM at the default radix 64 is flat), a payload large enough to force partial
writes and reads, the message-size guard, interface include/exclude actually
binding (and binding *only* the selected interface, on both the HNP and a
prted, checked with `ss`), a loopback-only single-node job, and the teardown
path when a daemon dies under a live DVM. `test_rml_auth`, at the end of that
phase, connects to the HNP with `contrib/dockerswarm/oobpoke.py` from a node
outside the DVM, using what `ps` shows on one inside it: an IDENT with the
right namespace and version but no key is turned away, 500 idle connections
do not keep a growing daemon out, and an HNP run out of descriptors takes a
new daemon once they come back. Against the code before authentication, the
first and last of those fail.
