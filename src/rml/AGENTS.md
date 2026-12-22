# `src/rml` — the Runtime Messaging Layer

This directory implements all daemon-to-daemon messaging in PRRTE: how a
`prte`/`prted` process sends a buffer to another daemon, how that buffer is
routed across the DVM, and how it is delivered to the code that posted a
receive for it.

This document is an orientation map for anyone (human or agent) about to modify
the code. For a narrative walkthrough of *how it works*, see
[`docs/how-things-work/rml/index.rst`](../../docs/how-things-work/rml/index.rst).

## History: three frameworks collapsed into one

`src/rml` used to be **three** separate MCA frameworks:

- **rml** — the messaging API (`send`/`recv`).
- **routed** — pluggable routing-tree algorithms.
- **oob** ("out of band") — pluggable transports, each with swappable modules.

In practice PRRTE only ever shipped one RML, one routing algorithm (a radix
tree), and one transport (TCP). The three frameworks were collapsed into this
single directory. When reading the code, keep this in mind: language about
"looping across components," "trying another module," or "some other
transport" is **historical**. There is exactly one path: RML → radix routing →
TCP. If you find such comments, they are cruft — fix them.

## File map

**Core RML (API, matching, dispatch):**

| File | Responsibility |
|------|----------------|
| `rml.h`, `rml_types.h` | Public interface: `PRTE_RML_SEND`/`RECV` macros, RML tags, the `prte_rml_base` global, and the send/recv/posted-recv object types. |
| `rml.c` | `prte_rml_open`/`close`/`register`; defines the `prte_rml_base` global and all RML class instances; `prte_rml_send_callback`; `prte_rml_is_node_up`. |
| `rml_send.c` | `prte_rml_send_buffer_nb` (plus the `_reliable_nb` and `_direct_nb` variants). Short-circuits sends to self; otherwise hands the message to the OOB. |
| `rml_recv.c` | `prte_rml_recv_buffer_nb` / `prte_rml_recv_cancel`. Thread-shifts the request onto the progress thread. |
| `rml_base_msg_handlers.c` | The heart of matching: `prte_rml_base_post_recv` (add/cancel a posted recv), `prte_rml_base_process_msg` (deliver an arrived message to a posted recv, or hold it in `unmatched_msgs`). |
| `rml_base_contact.c`, `rml_contact.h` | `prte_rml_parse_uris` — split a contact URI into name + address list. |
| `rml_purge.c` | `prte_rml_purge` — drop posted recvs and held messages for a departed peer. |

**Routing (the radix tree):**

| File | Responsibility |
|------|----------------|
| `routed_radix.c` | `prte_rml_get_route` (next hop toward a target), subtree indexing, and the tree (re)computation used on startup and after faults: `compute_routing_tree`, `repair_routing_tree`, `update_ancestors`, `build_tree_from_base`, `route_lost`, and the release tree (`prte_rml_release_tree`). Also maintains `prte_rml_base.dead_dmns` — the *permanent* departed-daemon set that survives the recomputes an elastic grow triggers. |
| `radix.h` | Header-only radix-tree math over daemon ranks: parent/child/sibling navigation, `subtree_contains`/`subtree_index`, depth motion, and "next living" traversal that skips failed ranks. Pure functions on rank numbers, no I/O. |

**Fault tolerance / reliability (newer; not collapse cruft):**

| File | Responsibility |
|------|----------------|
| `rml_fault_handler.c` | The RML's own reaction to a recomputed tree: sets process states and drives death/adoption notices. |
| `relm/` | RELM — reliable messaging that survives daemon failures by re-driving messages over the repaired tree. Has its own small state machine (`relm/state_machine.c`, `relm/state_updates.c`, `relm/link_updates.c`). See [`relm/AGENTS.md`](relm/AGENTS.md). |

The transport lives in [`oob/`](oob/AGENTS.md), which has its own editing map.

**Transport (TCP — the `oob/` subdirectory):**

| File | Responsibility |
|------|----------------|
| `oob/oob.h` | `prte_oob_base` global + the `PRTE_OOB_SEND` entry macro. |
| `oob/oob_base_stubs.c` | `prte_oob_base_send_nb` — resolve the next hop, find/create its TCP peer, queue the message (connecting first if needed). Plus URI build (`get_addr`) and parse (`prte_oob_base_process_uri`/`set_addr`). |
| `oob/oob_tcp.c` | OOB open/close/register: MCA params, interface discovery, listener startup; `recv_handler` (connection handshake); `simulate_node_failure` (test hook). |
| `oob/oob_tcp_component.c` | Class instances; the `lost_connection` / `failed_to_connect` event handlers. |
| `oob/oob_tcp_listener.c` | Listening sockets and the accept path. |
| `oob/oob_tcp_connection.c` | Per-peer connection state machine: connect, IDENT ack/nack handshake, accept, close. |
| `oob/oob_tcp_sendrecv.c`, `.h` | The socket send/recv event handlers and their queueing macros. The recv-completion path decides **deliver locally vs. relay onward**. |
| `oob/oob_tcp_hdr.h` | The on-wire message header (`prte_oob_tcp_hdr_t`). |
| `oob/oob_tcp_peer.h`, `oob/oob_tcp_common.[ch]` | Peer/address objects; socket options and state-name helpers. |

## The two paths, in one paragraph each

**Send.** `PRTE_RML_SEND(rc, dst, buf, tag)` calls `prte_rml_send_buffer_nb`
(`rml_send.c`). A message to *self* is wrapped and re-posted locally without
touching the network. Otherwise it becomes a `prte_rml_send_t` and goes to
`PRTE_OOB_SEND`, which thread-shifts to `prte_oob_base_send_nb`
(`oob_base_stubs.c`). That routine asks `prte_rml_get_route` for the next hop,
looks up (or creates and connects) the TCP peer for that hop, and queues the
message. The connection state machine (`oob_tcp_connection.c`) and send handler
(`oob_tcp_sendrecv.c`) do the rest.

**Receive / relay.** When a peer's socket has a complete message, the recv
handler (`oob_tcp_sendrecv.c`) checks `hdr.dst`. If it is us, it calls
`PRTE_RML_POST_MESSAGE`, which thread-shifts to `prte_rml_base_process_msg`
(`rml_base_msg_handlers.c`): match the message against `posted_recvs` (peer +
tag, wildcards allowed) and fire the callback, or hold it in `unmatched_msgs`
until a matching recv is posted. If `hdr.dst` is *not* us, we are an
intermediate hop: the handler re-enters `PRTE_OOB_SEND` so the message is
routed on toward its destination.

## Routing in one paragraph

Daemons are ranks `0..N-1` (rank 0 is the HNP) arranged in a radix tree
(default radix 64; `--prtemca rml_base_radix`, with `routed_radix` as a
deprecated synonym — note it is **not** `prte_rml_radix`, which is silently
ignored). `prte_rml_get_route(target)` returns: `target` if it is me; my parent
(lifeline) if `target` is outside my subtree; otherwise the child whose subtree
contains `target`. After a daemon fault, `prte_rml_repair_routing_tree`
rebuilds ancestors, children, and possible self-promotion from the base
positions (`build_tree_from_base`), packages the delta
into a `prte_rml_recovery_status_t`, and notifies the RML, grpcomm, filem, and
relm fault handlers.

### Who tells the errmgr a daemon died — and why depth changes the answer

`PRTE_PROC_STATE_COMM_FAILED` is what makes the HNP act on a departure: mark the
daemon not-alive, decrement `num_daemons`, print `node-died`, and fail the jobs
that had procs on it. It is raised from **two kinds of place**, and both are
needed:

- `prte_mca_oob_tcp_component_lost_connection` — the daemon that actually lost
  the socket. This is also what drives the HNP's countdown to
  `DAEMONS_TERMINATED` during a *normal* teardown (the errmgr's
  `prte_prteds_term_ordered` branch), so it cannot be removed.
- `report_new_departures()` in `rml_fault_handler.c` — a daemon that only
  *learned* of the death, for the ranks it had not already recorded. Three
  paths call it: the failure notice (`prte_rml_recv_failures_notice`) and the
  two lineage inferences, from a child's report and from an adoption notice.

The second kind is easy to think unnecessary, and its absence was a real hang.
At the default radix a ten-node DVM is **flat**, so the HNP is every daemon's
parent and is always the one that loses the socket; the first path alone looks
sufficient. Give the tree any depth and an interior daemon becomes the detector:
the notice walks up, every daemon (HNP included) correctly marks the rank
failed — and the HNP, never having lost a socket, never runs the errmgr. The
dead node's procs are never marked terminated, the job never completes, and its
tool waits forever. `prun` against a radix-2 DVM hung indefinitely where the
same DVM at radix 64 released instantly.

Two properties keep these from double-reporting: a report names only ranks not
already in `failed_dmns` (so the detector's own rank, echoed back by the HNP's
global broadcast, is skipped), and the errmgr independently ignores a comm
failure for a daemon it has already torn out.

That dedup is also why the three learning paths have to stay behind one
function. `failed_dmns` is the *only* record of what this daemon already knows,
and `prte_rml_repair_routing_tree` sets it — so a path that repairs without
reporting does not merely stay quiet, it makes every later report for that rank
look like a duplicate and suppresses it permanently. The two inference paths
were exactly that: they repaired the tree on a deduced death and told nobody, so
whichever of them won the race against the real notice silently ate the
`COMM_FAILED`. Hence the ordering rule in `report_new_departures` — report
*before* the repair, which is safe because the state activation is
thread-shifted and cannot outrun it.

Do **not** be tempted to move the raise into `prte_rml_repair_routing_tree`
itself, next to the fault-handler fan-out. Repairing the tree and reporting a
departure are different questions and the code needs each without the other: a
DVM shrink repairs for every target and must not report (the campaign tears them
out itself), an ordered teardown reports without repairing at all (and that
report is what terminates the daemons), and `errmgr/prted` repairs from inside
its own error handler, where a report would re-enter it. `docs/todo.rst`,
"Decided against", carries the full reasoning.

### Both recovery notices carry a lineage, and both reconcile it the same way

A repair emits two notices, and until recently only one of them said anything
about the *shape* of the tree:

| | tag | payload | sent when |
|---|---|---|---|
| parent → child | `DAEMON_ADOPTED` | the child's new ancestor list (`[my ancestors…, me]`) | our children changed, or we were promoted |
| child → parent | `DAEMON_DIED` | the failed ranks **in the sender's own subtree**, plus (now) the sender's ancestor list | every repair, to the current lifeline |

The HNP does not send that second one upward — it has nowhere to send it — but
it reuses the same tag and the same packing routine to broadcast the confirmed
set downward, which is why the first field on the wire is the `global` flag and
why the ancestor list rides only the upward leg. A lineage means nothing to a
daemon receiving a broadcast.

The downward leg carries one more field the upward leg does not: the
**collective recovery epoch** this failure moves the DVM to, packed straight
after the `global` flag and delivered to the fault handlers on
`prte_rml_recovery_status_t::epoch`. Only the HNP issues one
(`prte_grpcomm_issue_epoch()`), because the point of the value is that every
daemon adopts the *same* number rather than counting the notices it happened
to receive — a daemon that missed one would otherwise be a step behind
forever, which is precisely the state a daemon launched into an already
recovered DVM is in. The RML carries it and does not read it; what it means is
in [`src/grpcomm/AGENTS.md`](../grpcomm/AGENTS.md), under "The epoch".

The upward notice's rank array cannot describe a re-home. It is filtered by
`radix_subtree_contains(&cur_node, …)`, and the ancestor whose death moved the
sender is by definition *not* in the sender's subtree — so the notice a
re-homing daemon sends its new parent is, in the ordinary case, **empty**. A
parent that had not yet detected that death learned nothing from it and went on
routing the child's traffic through a dead ancestor until one of its own sends
timed out. That gap is what the ancestor list closes: its last entry is the
parent it was sent to, so stripping that entry leaves the sender's view of the
*receiver's* lineage, directly comparable with the receiver's own.

`prte_rml_reconcile_ancestry()` is the single implementation both directions
use. It applies our own failure knowledge to the report (`update_ancestors`,
which can only shorten a list), and then walks our list toward the report one
hypothesised death at a time. Its verdict is one of four:

- **`AGREED`** — nothing to do; the common case, and the only one a test can
  force (see below).
- **`INFERRED`** — the peer knows of ancestor deaths we do not, and the array
  names them. The caller drives `prte_rml_repair_routing_tree()`.
- **`STALE`** — reconciling would require declaring a **returned** rank dead;
  see below.
- **`INCONSISTENT`** — no set of deaths reconciles the two views.

The two directions deliberately differ on that last one. An adoption notice is
how a daemon learns *its own* lineage, so a report it cannot place means it no
longer knows where it is: `FORCED_EXIT`. A failure notice is an accelerant —
everything it can tell us also arrives by a path that does not depend on a
peer's honesty (our own lost socket, or the HNP's arbitrated broadcast) — so an
unplaceable report going *up* is logged and dropped. Both directions also
require the report to name us before any of this runs.

Before that, every rank list a notice carries — the failed ranks, the upward
report, the adoption notice's lineage — must pass `prte_rml_ranks_ok()`: a
`PMIX_PROC_RANK` array with storage for its size, no longer than the DVM has
daemons, every entry below `n_dmns` or the `PMIX_RANK_INVALID` padding. Every
consumer indexes the array as `pmix_rank_t[]` and `update_ancestors` writes
through it, so an array of another element type is refused before any of them
sees it; a list that fails is handled as one that failed to unpack.

Several things here are load-bearing, and two of them were bugs:

- **Do not pad the report out to our own length.** A report of `[0]` is all the
  HNP sends when it adopts a grandchild after losing the daemon between, and it
  says that every ancestor the receiver counts past its end is gone — which is
  what the tail loop reads from it. The reconciliation used to pad, the
  invented slot was filled with a daemon that was no ancestor of the receiver
  at any point in the DVM's life, and an unplaceable adoption notice is a
  `FORCED_EXIT`. The trigger was not exotic: a dead interior daemon whose parent
  noticed before its grandchild did.

- **A report that is not a lineage is left as it came.** `update_ancestors`
  applies our failures only to a list that has the form of one — rank 0, then a
  rank from the subtree of each slot on our own path in turn, always
  increasing, all below our own. Moving the entries of any other list up to the
  next living rank of our own slots could turn it into a lineage it never
  described, and reconciling with that buries a living daemon.

- **A rank that has RETURNED may not be inferred dead.** `revived_dmns` records
  them (set by `prte_rml_revive_routing_tree`, cleared when a death is actually
  recorded). A report is a snapshot of the sender's view when it *sent*, and a
  revival travels as its own xcast: a notice that crossed with one carries a
  lineage from before the return, and it reconciles perfectly — by burying a
  daemon that is alive and talking to us. That is the `STALE` verdict, and it
  abandons the whole reconciliation rather than skipping the one rank.

- **Nothing may be left marked.** The walk sets bits in `failed_dmns` as it
  hypothesises, because that is what makes `update_ancestors` pass over a rank;
  every one of them is cleared again before returning, since deciding whether any
  of it is real is the *caller's* job.

- **`record_inference` is what makes the walk terminate**, and both of its
  remaining refusals matter. It will not infer a rank that is *already* failed —
  nothing can be inferred about one, so seeing it means the walk is not
  converging — which bounds the walk at one accepted inference per daemon. And
  it will not infer **rank 0**: the root is every ancestor list's first entry
  and has no inheritor to route around, which is why `update_ancestors` starts
  at index 1 — so a hypothesised root death is never revisited and the loop
  spins forever. The unit test for that one *hangs* rather than failing, which
  is worth knowing before you go looking for it.

`test/unit/rml/test_rml_routing.c::test_reconcile_ancestry` pins all of it,
including both bugs above, by standing the two views up directly — each report
is the ancestor list the peer's own `compute_routing_tree()` produces from the
failures that peer knows about, so a change to the radix math moves both sides.
`test_reconcile_all_views` then asks it of every pair of failure sets eight
daemons can hold: honest views always reconcile, and only a daemon the sender
knew to be gone is inferred to be.

**What the container harness cannot force.** The swarm case
(`contrib/dockerswarm/run-tests.sh`, "a re-homed daemon reports the lineage
that explains the re-home") kills two interior daemons at once, which is the
shape that separates a daemon's new parent from the death that gave it one. It
pins the wire path and the recovery — the lineage travels, every parent checks
it, and the DVM tears down instead of a daemon deciding the tree is
unreconcilable — but not the *inference*. The new parent discovers the death by
trying to send to it, and in a container the dead daemon's host is still up, so
that connect is refused immediately rather than hanging the way a vanished
node's would; the parent wins its own race and finds nothing left to learn. The
window this closes is a real cluster's, where a node that goes away sends no RST.

### The tree layout, precisely

`radix.h` is the whole of the math, and it is worth writing down because the
layout is **not** the contiguous one you might assume. Rank 0 is the root at
depth 0. A node of rank `r` at depth `d` has

```
width W = radix^d          count = 1 + radix + ... + radix^d
```

its children are `r+W, r+2W, ..., r+(radix)W`, and its subtree is every rank
`>= r` congruent to `r` modulo `W`. So at radix 2 the tree is
`0 -> {1,2}`, `1 -> {3,5}`, `2 -> {4,6}` — siblings are *strided*, not adjacent.
`radix_subtree_contains` is exactly that congruence test, which is why it is a
single modulo rather than a walk.

### Who holds a slot

One rule, in one function, for every slot of both trees: **a slot is held by the
lowest living rank of its subtree that stands nowhere higher up**
(`radix_slot_holder`). A living daemon holds its own slot unless it has climbed
out of it; a dead one's goes to the lowest living rank below it, whose own slot
goes to the lowest living rank below *that*. A parent holds the lowest living
rank of a subtree its children's are part of, so everybody standing above a
slot has a lower rank than whoever holds it — comparing with the parent's
holder alone is enough to pass over all of them, and **a parent always has a
lower rank than its children**.

- **A grow moves nobody.** Its daemons take the highest ranks there are — vpids
  are never reused — so none of them can be the lowest living rank of a subtree
  that has another, and they stand only in slots nobody held. That is why the
  rule is the *lowest* rank and not, say, the first one a walk of the tree
  meets: the walk used to be depth-first from the right, where the highest
  ranks are, so a grown daemon took over a slot an existing one was holding. It
  became the parent of daemons that had not heard of it and learned of the grow
  through it; the round numbers it did not know split their fences, and the
  reliable-messaging links it broke were not recovered, a grow not being a
  fault. `test_grow_keeps_existing_daemons` holds it over random departures.
- **Every daemon applies it from the same three things** — the daemon count, the
  radix and the failed set — so nothing is agreed or negotiated. A daemon finds
  its own slot by walking its path from the root until the answer is itself.
  Its ancestors are the holders it passed, and its children the holders of the
  slots below. Parent and children come from one rule, so they cannot name
  different trees.
- Ranks are dense in `[0, n_dmns)`. Any candidate rank equal to `n_dmns` is one
  past the end, not the last one.

`test/unit/rml/test_rml_routing.c` holds both trees, and the route from every
daemon to every other, to a layout made from the rule alone
(`test_slot_rule`), and the bare tree to its shape (every rank has exactly one
parent).

### Radix values below 2 are not valid

The math divides by `radix - 1` and takes a logarithm to base `radix`, so a
radix of 1 (or 0) is a division by zero the moment a second daemon exists, not
a degenerate-but-workable tree. `prte_rml_register` is the single point where a
user value enters, and it clamps there with a warning. Do not "support" radix 1
by special-casing the math.

### Every change to the tree is a rebuild from base

`prte_rml_compute_routing_tree` runs at open **and again on every DVM grow**,
and `prte_rml_repair_routing_tree` and `prte_rml_revive_routing_tree` share its
helper (`build_tree_from_base`). All three rebuild from the fault-free radix
positions and then route around whatever is currently failed. It costs under
two microseconds and does not grow with the DVM: a daemon lays out only its own
ancestors and child slots. Things to keep in mind when editing that helper:

- Do not go back to repairing the arrays as they stand. The child array says who
  holds a slot, not which slot it is; a repair that looked for a dead child's
  replacement below the rank it found there was right only while that rank was
  the slot's own. Once a replacement had been written in, its own death was
  searched for below *it*, and the slot was dropped with living daemons still
  in it. `test_repair_matches_rebuild` (`test/unit/rml`) holds a sequence of
  losses to the tree a fresh compute gives.
- It must **fully overwrite** the children array, not just write as many slots
  as there are children. `prte_rml_resize_ranks` fills only the slots it newly creates
  and is a no-op when the array is already `radix` long, so a partially-written
  array keeps the previous computation's children in its tail.
- It is the only place a returned (revived) rank can reappear.
  `prte_rml_update_ancestors` only ever moves an entry on to a higher rank or
  drops it, so it can shorten an ancestor list but never grow one — rebuilding
  from base is what makes a revival possible at all.

## Lateral links — sends that deliberately bypass the tree

Everything above describes routed traffic: `prte_rml_get_route` picks the next
hop and the message walks the tree. That is right for control traffic and
wrong for a bandwidth-efficient collective, whose exchange partners are chosen
for their position in the *algorithm* rather than in the tree. At the default
radix a DVM of ≤65 daemons is flat, so daemon `p` sending to `p+1` would go
**through the HNP** — funnelling every byte through the one node such an
algorithm exists to keep out of the path.

`prte_rml_send_buffer_direct_nb()` (macro `PRTE_RML_SEND_DIRECT`) sets a
`direct` flag on the `prte_rml_send_t`; `prte_oob_base_send_nb` then uses
`msg->dst` as the hop instead of calling `prte_rml_get_route`. Nothing else
changes — the peer lookup finds or builds a connection from the target's
`PMIX_PROC_URI` exactly as it does for a tree neighbour, because the wireup
xcast gave every daemon every other daemon's URI. If the target's contact info
is not available the send **falls back to the routed path** rather than
failing, so a caller never has to handle "no direct route".

Three things about this are load-bearing:

- **A relayed message is never direct.** The relay in
  `oob_tcp_sendrecv.c` rebuilds the `prte_rml_send_t` field by field, so
  `direct` stays at its constructor default of `false`. Keep it that way: a
  message being forwarded by an intermediate hop is by definition being routed.
- **`send_cons()` must initialise `direct`.** `PMIX_NEW` mallocs, it does not
  zero, so a field the constructor forgets is heap garbage — here that would be
  a random subset of messages bypassing the tree.
- **The fallback clears the flag before retrying**, so it cannot loop, and so
  the relay bookkeeping stays honest if the message is forwarded later.
- **A direct send is not held to the tree's bound.** `send_buffer()` and
  `prte_oob_base_send_nb()` both ask `prte_rml_send_refused()`, which refuses a
  routed send to a rank `prte_rml_is_node_up()` calls down - outside
  `[0, n_dmns)` or marked failed - but a direct one only when it is marked
  failed. Both must ask the same question: the OOB repeats the check, and a
  bound kept there alone refuses the message one layer later. A daemon a grow has started reports in, with its URI, before the
  WIREUP brings it into the tree (the HNP's `n_dmns` moves only then), and
  `grow_rollback` must be able to tell such a daemon to leave. Held to the
  bound, every such message was refused and the daemon stayed up.
  A sentinel rank - anything above `PMIX_RANK_VALID` - is refused either
  way: it names no daemon, a rank read from a message's header can be one,
  and a non-strict peer lookup would match WILDCARD to whichever peer it
  found first.

### Losing a lateral link is not a routing-tree fault

This is the part that is expensive to get wrong, and it has a single
choke point. `prte_rml_route_lost` is reached from both
`prte_mca_oob_tcp_component_lost_connection` and `..._failed_to_connect`, and
its default action is `prte_rml_repair_routing_tree()` — which marks the peer
failed, reshapes the tree, and notifies the grpcomm, filem and relm fault
handlers, ending every in-flight collective in the DVM. Doing that because a
*lateral* link dropped would be badly wrong: the connection that just died is
one some collective opened for bandwidth, not a lifeline.

So `prte_rml_base.lateral_links` records the ranks we hold a non-tree link to,
and `prte_rml_is_lateral_only()` is the single test the fault path uses:

- **Being in the tree wins over being registered.** A collective's exchange
  partner may happen to *be* our parent or one of our children; losing that
  connection is a genuine tree fault and must take the repair path. So the
  predicate answers false for any tree neighbour, registered or not.
- **A lateral loss is not a death diagnosis.** The gate deregisters the link
  and tells the registrant (`prte_rml_lateral_set_lost_callback`) so the
  collective can end or re-plan — and does nothing else. If the peer really
  died, the daemons for which it *is* a tree neighbour will detect that and the
  global fault notice arrives the usual way. Declaring it from here would be
  duplicative, and on a merely dropped socket simply wrong. That binds the
  caller as well: `route_lost` answers `PRTE_SUCCESS` for a lateral loss, and
  `prte_mca_oob_tcp_component_lost_connection` must not raise `COMM_FAILED` on
  the strength of it - on the HNP that marks the node down and ends its jobs.
  The one exception is a rank already in `failed_dmns` in an elastic DVM: a
  completed shrink records its targets there while they are still leaving, and
  waits for that event to learn that one has left.
- **Both ends register the link**, the receiver when a message arrives along it
  (`note_direct_sender()` in `grpcomm_xcast.c`). Registered only on its first
  send, a daemon yet to ack took the drop for a tree fault - for the loss of
  its lifeline, if the sender was the HNP.
- **`lateral_links` is not re-initialised by `compute_routing_tree`**, for the
  same reason `dead_dmns` is not: a grow reshapes the tree but does not
  dissolve the exchange partners a collective is midway through talking to.

`test/unit/rml/test_rml_routing.c::test_lateral_links` pins all of that,
including the overlap case and survival across a recompute.

## Elastic DVM and launcher-less bootstrap

The tree is no longer fixed for the life of the DVM. In elastic mode it can
**grow** and **shrink**, and in a **bootstrapped** DVM the daemons come up
independently rather than being fanned out by a launcher. Both push new
behavior into the RML/OOB; keep these in mind when touching routing or the
connection path.

- **`dead_dmns` — a departure set that outlives a recompute.** `prte_rml_base`
  now carries three failure bitmaps, not two: `failed_dmns` and
  `global_failed_dmns` (both re-initialized on every `compute_routing_tree`)
  plus `dead_dmns`, which is constructed **once** in `prte_rml_open` and never
  re-initialized. `repair_routing_tree` records every departed rank in it, and
  `compute_routing_tree` restores those marks into the freshly-wiped
  `failed_dmns` before rebuilding ancestors/children. Without it, a grow would
  wipe the failure marks and route to the dead vpid of a shrunk-out daemon
  (#2491). The DVM never reuses a daemon vpid, so a hole in `[0, num_daemons)`
  is permanent.

- **What a recompute may and may not throw away.** `compute_routing_tree` is
  the whole of a resize's effect on the tree, and the rule it follows is that
  it re-derives everything it can and preserves only what it cannot. Ancestors,
  lifeline, children and `cur_node` are rebuilt from the fault-free radix
  positions (`build_tree_from_base`) rather than mutated, and `failed_dmns` is
  rebuilt too — every path that sets a bit in it also records the rank in
  `dead_dmns` or `absent_dmns` (`repair_routing_tree`; `reconcile_ancestry`'s
  provisional marks are undone before it returns), so restoring those two
  reproduces it exactly, at the new width.
  `global_failed_dmns` is the one thing that is **not** derivable: nothing else
  in the daemon records that a departure has already been broadcast, so it is
  re-initialized to the new span and its marks are copied back across the wipe.
  Both halves of that are load-bearing. The set exists so a re-homed daemon can
  subtract it from `failed_dmns` and report to a new parent only what that
  parent may not know (`send_failures_notice`); dropping the marks made every
  parent change after a grow re-report every departure in the subtree. And the
  subtraction is `pmix_bitmap_bitwise_xor_inplace`, which returns
  `PMIX_ERR_BAD_PARAM` and modifies **nothing** when the two bitmaps hold
  different numbers of words — so simply carrying the set forward unwidened,
  the obvious alternative, would silently defeat the very subtraction it was
  preserved for. `test_global_failures_survive_recompute` pins both.
  The remaining `prte_rml_base` sets — `absent_dmns`, `revived_dmns`,
  `lateral_links`, `peer_epochs` — are never touched by the recompute at all,
  each for its own reason given where it is declared.

- **A daemon we LAUNCH is told the departure set on its command line**, by
  `prte_plm_base_prted_append_basic_args` (`rml_base_dead_dmns`, a
  range-collapsed list such as `2,7:9` — colon-separated, because every
  released PMIx refuses an MCA value whose second character is a dash), and
  adopts it in `prte_rml_open` **before** the first
  `compute_routing_tree`. That ordering is the whole point and is not a
  convenience: a newcomer with an empty set computes its lifeline from raw
  radix math, and if that lands on a retired vpid then everything it sends
  upward — including the warm-up that requests the nidmap that would correct
  the set — is addressed to a rank nothing can contact. It never learns, never
  reports in, and every job placed on it hangs. **So do not "simplify" this
  into a message.** There is no message early enough; the correction would have
  to travel over the tree it is meant to correct. `ess_base_num_procs` travels
  the same way for the same reason — the span and the holes in it are both
  needed to build the first tree, and both can only arrive at launch.

  Only the daemon whose fault-free parent *is* a retired vpid is stranded, so
  at the default radix (every daemon's parent is rank 0) nothing goes wrong and
  the whole class of bug is invisible. The swarm case that covers it therefore
  forces `rml_base_radix 2` explicitly; a suite run at the default radix does
  not exercise this at all.

- **A leaving daemon exits on the first lost route.** `prte_rml_route_lost`
  checks `prte_dvm_leaving` first: if this daemon has been named as a shrink
  target, it activates `PRTE_JOB_STATE_DAEMONS_TERMINATED` on *any* dropped
  connection rather than trying to recover. This prevents a departing daemon's
  normal disconnects from being misread as faults and propagated as adoption
  notices. It is only a fast path — a bounded timer in `prted_comm.c`
  guarantees departure even if no connection ever drops.

- **Bootstrap synthesizes peer URIs on demand.** Normally a peer's contact URI
  comes from the nidmap or the PMIx store. In a bootstrapped DVM no nidmap
  distributed URIs during formation, and a healed lifeline's new parent (a
  former grandparent) was never pre-synthesized. When `prte_bootstrap_setup` is
  set and no peer object exists, `prte_oob_base_send_nb` derives the next hop's
  URI from configuration via `prte_ess_base_bootstrap_peer_uri` and connects to
  it. A synthesized URI cannot know the peer's interface mask, so `set_addr`
  treats a missing/empty mask as `/0` (universally reachable) rather than
  rejecting the address.

- **Bootstrap tolerates a not-yet-present parent.** Because daemons boot
  independently, a parent may simply not be up when a child times out on it.
  In bootstrap mode, `prte_mca_oob_tcp_component_failed_to_connect` heals the
  tree the same way a lost live parent would — `prte_rml_route_lost` promotes
  to the next ancestor (a `COMM_FAILED` recovery) — instead of raising a fatal
  `FAILED_TO_CONNECT`. The HNP is the exception: it is retried forever and
  never allowed to time out.

- **Two new connection-retry knobs.** `prte_oob_base` gained `retry_max_delay`
  and `connect_max_time` (MCA params `prte_retry_max_delay`,
  `prte_connect_max_time`), and each peer gained a `first_attempt` timestamp.
  When `retry_max_delay > retry_delay`, the retry delay backs off exponentially
  (retry_delay, 2×, 4×, …) capped at `retry_max_delay`, so a daemon waiting on
  an absent peer polls fast at first and then settles onto a steady rate.
  `connect_max_time` bounds how long a **non-lifeline** peer is chased before
  giving up so the tree can heal to an ancestor; `0` (the default) means retry
  forever, preserving the original behavior. The HNP is never subject to
  `connect_max_time`.

## Who owns what — the memory rules

Nearly every defect this code has had is an ownership mistake, so the rules are
worth stating rather than re-deriving:

- **A send is completed, not released.** `PRTE_RML_SEND_COMPLETE(msg)` is the
  only correct way to finish a `prte_rml_send_t`: it clears the buffer pointer,
  fires the caller's callback with it, and then releases the send. A bare
  `PMIX_RELEASE(msg)` frees the buffer *without* telling the caller — fine for
  the default callback, silently wrong for anything that tracks completion (all
  of RELM). Every failure path in `prte_oob_base_send_nb` and
  `prte_oob_tcp_peer_close` must complete, not release.
- **The receive side owns its payload until someone takes it.** A
  `prte_oob_tcp_recv_t` frees `data` in its destructor. The two paths that hand
  the payload on — local delivery via `PMIx_Data_load`, and the relay — set
  `data = NULL` first. Anything else (a message dropped as a stale incarnation,
  a partial recv abandoned when the peer closed) is freed by the destructor.
- **A `prte_rml_recv_t` owns its buffer object even when it is empty.** The
  recv callback may unload the payload; the (now empty) `pmix_data_buffer_t`
  itself is still ours.
- **A stack `prte_rml_recovery_status_t` still needs destructing.** Its
  constructor heap-copies the current ancestor and child arrays, so *every*
  path out of `repair_routing_tree` — including the "no new information, just
  return" one, which is the common case under duplicate failure notices — has
  to `PMIX_DESTRUCT` it.
- **`PMIX_RELEASE` on a `pmix_list_t` does not touch its items.** Use
  `PMIX_LIST_RELEASE`/`PMIX_LIST_DESTRUCT` for a list whose items you built.
- **`prte_reachable_t` is a refcounted object**, not a plain struct — dispose
  of it with `PMIX_RELEASE`. `free()`ing it leaks the single block backing the
  whole weight matrix.
- **Rank arrays have one resize and one trim: `prte_rml_resize_ranks` and
  `prte_rml_shrink_ranks`.** Every notice's rank list is built by filling
  slots of a pre-sized array and trimmed before it is packed, so a trim that
  stops early puts `PMIX_RANK_INVALID` on the wire. `rml_fault_handler.c` once
  carried its own copy of both helpers, and the copy's trim bounded its loop on
  the count it was decrementing: two failures reported to a daemon below
  neither sent its parent `[PMIX_RANK_INVALID]`, which the parent - never
  having recorded that "rank" - repaired around, bumping its tree version and
  re-driving every in-flight release-tree broadcast. Do not copy them again.
  (What stopped it being worse is worth knowing too: `radix_subtree_contains`
  refuses any rank `>= n_dmns`, so the parent never forwarded the bogus rank
  on, and `pmix_bitmap_set_bit` takes an `int`, so `PMIX_RANK_INVALID` arrives
  there negative and is refused rather than growing the bitmap.)
- **Compare `pmix_proc_t` nspaces with `PMIx_Check_nspace`.** `nspace` is a
  `char[]`; `a.nspace != b.nspace` compiles fine and compares two array
  *addresses*, which is always true.

## Gotchas before you edit

- **RML state is owned by the progress thread.** Cross-thread work uses a
  *caddy* + `PRTE_PMIX_THREADSHIFT` (see `PRTE_OOB_SEND`,
  `prte_rml_recv_buffer_nb`). Never read or write shared RML state off that
  thread, and never block on it. The one exception is deliberate and bounded:
  a peer's *socket* send/recv handlers run on a worker progress thread drawn
  from the process-wide pool (`prte_worker_pool_assign()`, sized by
  `prte_num_worker_threads`, default 8 — set it to 0 to put them back on the
  main thread), so that the wire keeps moving while the main thread computes.
  That pool is shared with the odls fork path, so a thread carrying your
  sockets may also be forking a child. Everything those handlers hand upward —
  message delivery, relaying, send completions, the connection state machine —
  still comes back to `prte_event_base`. See [`oob/AGENTS.md`](oob/AGENTS.md),
  *Which thread services a peer's socket*, before adding anything to those
  handlers' reach.
- **`prte_rml_epoch_ok` runs off the progress thread.** It is called straight
  from the OOB recv handler, so it takes a mutex around the `peer_epochs`
  table it reallocates - as everything that reads or writes that table must. Anything else a socket handler
  is made to call has to be safe the same way, or has to be thread-shifted.
- **The wire header is not an ABI.** `prte_oob_tcp_hdr_t` is exchanged only
  among daemons of the *same* DVM, which all run the same build. You may change
  its layout, but every daemon must agree — there is no versioning. It *is*
  byte-order converted, though, so keep `MCA_OOB_TCP_HDR_HTON`/`_NTOH` covering
  every multi-byte field you add, and zero a header before filling it — the
  fixed part goes on the wire whole, padding included. Note that the struct is
  **not** the message: it ends in an nspace that only the connect handshake
  sends, so a send or a read is sized by
  `PRTE_OOB_TCP_HDR_FIXED`/`PRTE_OOB_TCP_HDR_LEN()` and never by `sizeof`
  (288 bytes of struct, 30 on the wire for a data message). See
  [`oob/AGENTS.md`](oob/AGENTS.md), *The wire header*.
- **The RML cannot address another DVM, and is not meant to.** Every send
  entry point takes a `pmix_rank_t`, and `send_buffer()` builds the
  destination as that rank in `PRTE_PROC_MY_NAME->nspace`; `prte_oob_base_send_nb`
  resolves the next hop the same way. So a `pmix_proc_t` naming a foreign
  daemon loses its namespace here, silently, and the message goes to the local
  daemon of that rank. The one feature that wanted to cross — a data server
  hosted by another DVM (`prte_pmix_server_uri`) — reaches it over a PMIx
  **tool** connection instead; see
  [`../runtime/data_server/AGENTS.md`](../runtime/data_server/AGENTS.md). Do
  not add a foreign-namespace send without dealing with the rest: the routing
  tree, `prte_rml_is_node_up()` and the boot-epoch table are all indexed by
  rank within *this* DVM, so a foreign rank collides with a local one at every
  layer.
- **One transport, one router.** Do not reintroduce component/module
  abstraction to "make it pluggable" unless there is a real second
  implementation; that abstraction is exactly what was removed.
- **Do not re-initialize `dead_dmns`.** It is deliberately the one failure
  bitmap that is *not* reset by `compute_routing_tree`; resetting it reopens the
  #2491 grow bug. `pmix_bitmap` auto-expands as ranks are set, so it needs no
  resizing when the DVM grows.
- **A tag nobody receives is a leak, not a no-op.** An arriving message with no
  matching posted recv is parked on `unmatched_msgs` *forever*. That is correct
  for a message whose recv is merely late, and wrong for a message that is only
  ever consumed inline — `PRTE_RML_TAG_WARMUP_CONNECTION` is the one such tag,
  and `prte_rml_base_process_msg` must dispose of it on every path rather than
  fall through to the matching loop.
- **`prte_oob_open` can fail for reasons a user causes** — an if_include or
  if_exclude that leaves no interface, a static port range nothing can bind.
  Check its return: the next thing `prte_rml_open` does is build a contact URI,
  and with no interface there is none to build.
- **Warnings are errors.** Debug builds enable `--enable-devel-check`; keep the
  tree warning-free.

## Testing

There are two layers, and the split is dictated by what needs a live DVM.

**Unit tests — `test/unit/rml/`, run by `make check`.**

| Binary | Covers |
|--------|--------|
| `test_rml` | `prte_oob_split_and_resolve`: turning an if_include/if_exclude string into the interface list the transport binds to; and `prte_oob_open` with real sockets - the loopback rule, and listeners bound to the selected addresses rather than the wildcard. |
| `test_rml_routing` | The radix math (`radix.h`), the routing tree (`compute_routing_tree`, `get_route`, `get_subtree_index`, `get_num_contributors`), the dead/absent-rank restoration across a recompute, the lateral-link registry and its overlap-with-the-tree rule, the boot-epoch incarnation guard, `prte_rml_purge`, and `prte_rml_parse_uris`. |

`test_rml_routing` stands `prte_rml_base` up by hand rather than calling
`prte_rml_open` (which would also start listeners), so adding a case is just a
matter of setting `radix`/`num_daemons`/`PRTE_PROC_MY_NAME->rank` and calling
`prte_rml_compute_routing_tree`. What it deliberately does **not** cover is
`repair_routing_tree` and `revive_routing_tree`: both end by calling the
grpcomm, filem, and relm fault handlers and by emitting notices over the RML,
none of which exist in a unit-test process.

**Multi-node — `contrib/dockerswarm`, the `test_rml` phase.** Everything the
unit tests cannot reach, because it needs real daemons on real sockets: a
message actually being *relayed* by an intermediate daemon (which needs a small
radix — at the default 64 a ten-node DVM is flat and nothing is ever relayed),
every daemon independently agreeing on the tree shape, a payload big enough to
drive the partial-write/partial-read bookkeeping, the max-message-size guard,
interface selection actually binding and connecting, and a daemon dying under a
live DVM so `prte_rml_route_lost` and the peer teardown run for real.
