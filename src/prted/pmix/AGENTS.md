# AGENTS.md — `src/prted/pmix` (the PMIx server host module)

Orientation for AI agents and human contributors working in
`src/prted/pmix/`. This is a map, not the rulebook: the authoritative
project guidance lives in the top-level [`AGENTS.md`](../../../AGENTS.md)
and under [`docs/`](../../../docs/). When this file and those disagree,
**the docs win** — and please fix this file. Read
[`../AGENTS.md`](../AGENTS.md) first for how this code fits into the
daemon.

---

## What this is

Every PRRTE daemon — the HNP and every `prted` — embeds a PMIx server.
Application processes and tools connect to it and issue PMIx calls. For
anything the PMIx library cannot answer out of its own cache, it calls
*up* into the host, and **this directory is that host**. The whole
directory is one implementation of `pmix_server_module_t`.

```
   app / tool                 PMIx server library            PRRTE
   ──────────                 ───────────────────            ─────
   PMIx_Spawn()      ──►      spawn upcall          ──►  pmix_server_spawn_fn()
                                                              │ thread-shift
                                                              ▼
                                                         interim() → PLM
   PMIx_Get(remote)  ──►      direct_modex upcall    ──►  pmix_server_dmodex_req_fn()
   PMIx_Fence()      ──►      fence_nb upcall        ──►  pmix_server_fencenb_fn() → grpcomm
   PMIx_Notify_event ──►      notify_event upcall    ──►  pmix_server_notify_event() → xcast
```

The module table is at the top of `pmix_server.c`. Each entry is an
upcall; each file below implements a related group of them.

| File | Upcalls / role |
|------|----------------|
| `pmix_server.c` | Init/finalize, MCA params, the module table, the request trackers, direct-modex RML plumbing (`dmdx_recv`/`dmdx_resp`), logging relay, the scheduler relay (`pmix_server_sched`). The biggest file. |
| `pmix_server_internal.h` | `prte_pmix_server_req_t` (the universal request tracker), `prte_pmix_server_op_caddy_t`, the globals struct, and the thread-shift macros. **Read this first.** |
| `pmix_server_register_fns.c` | Turning a `prte_job_t` into the info arrays PMIx needs (`PMIx_server_register_nspace`, `register_client`), and a tool's job object. |
| `pmix_server_dyn.c` | `spawn` — plus `prte_pmix_xfer_job_info()`/`prte_pmix_xfer_app()`, the translators from PMIx directives to PRRTE job/app attributes. Also `connect`/`disconnect`. |
| `pmix_server_queries.c` | `query` — namespaces, proc tables, psets, groups, allocations. |
| `pmix_server_gen.c` | `abort`, `client_finalized`, `client_connected2`, `tool_connected`, `iof_pull`, `push_stdin`, `log`. `client_finalized` is how a **tool**'s departure is learned as well — see below. |
| `pmix_server_fence.c` | `fence_nb` and `direct_modex`. |
| `pmix_server_pub.c` | `publish`/`lookup`/`unpublish` (relayed to the data server; `init_server()` attaches the master to an **external** one). |
| `pmix_server_notify.c` | `notify_event` (up), and the RML receive that fans a peer's event out to local clients (down). |
| `pmix_server_group.c` | `group` — a thin pass-through to grpcomm. |
| `pmix_server_job_ctrl.c` | `job_control` — kill/terminate/signal, as daemon commands; define-pset/delete-pset, decided by the master — see "Process sets" below. |
| `pmix_server_monitor.c` | `monitor` — resource usage of other nodes and their processes: sent to the daemons that own them, collected, and ended there on a cancel or when the asker leaves. |
| `pmix_server_alloc*.c` | `allocate`, relayed to the DVM master and on to a scheduler. |
| `pmix_server_session.c` | `session_control` — see its own section below. |

---

## THE rule for this directory

> **Every function in here that PMIx calls executes on the PMIx progress
> thread. It must capture its arguments and post an event to
> `prte_event_base`, and do nothing else.**

This is the top-level golden rule, and this directory is where it
applies to essentially every function. A `prte_job_t`, a `prte_node_t`, a
`prte_pmix_server_req_t`, `prte_pmix_server_globals.local_reqs` — all of
these belong to the PRRTE progress thread. Touching them from a PMIx
callback is a data race, and freeing something from one is worse.

The canonical shape (from `pmix_server_job_ctrl.c`):

```c
pmix_status_t pmix_server_job_ctrl_fn(const pmix_proc_t *requestor, ...)
{
    prte_pmix_server_op_caddy_t *cd;

    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    memcpy(&cd->proc, requestor, sizeof(pmix_proc_t));
    cd->procs = (pmix_proc_t *) targets;      /* borrowed, see below */
    cd->nprocs = ntargets;
    cd->infocbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _job_ctrl, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}
```

Three things about that:

- **Arrays are borrowed, not copied.** PMIx keeps the `info`/`procs`/`apps`
  arrays alive until the host invokes the completion callback. That is
  why the caddy stores pointers. It is also why the shifted handler must
  not return without eventually calling `cbfunc`.
- **`PMIX_POST_OBJECT` / `PMIX_ACQUIRE_OBJECT` bracket the hand-off.**
  They are the memory barriers that make the caddy's contents visible to
  the other thread. Every shifted handler starts with `PMIX_ACQUIRE_OBJECT`.
- **The same rule applies in the other direction.** A callback *PMIx*
  invokes on us to deliver a result — `send_alloc_resp`, the session
  `infocbfunc`, `modex_resp` — also runs on the PMIx thread and must
  capture into its own caddy rather than writing the request. Both of
  those use a dedicated response caddy (`prte_alloc_resp_caddy_t`,
  `prte_sessctrl_resp_caddy_t`, `prte_dmdx_resp_caddy_t`) that holds a
  reference on the request so it cannot be reclaimed underneath the
  shift. Copy that pattern; do not write the request from the PMIx
  thread "just this once".

**One upcall in here does not post an event, and it is not an oversight.**
`pmix_server_group_fn()` validates its group id and calls
`prte_grpcomm_group()` straight through, because *that* function is the one
that builds a caddy and posts to `prte_event_base` — the shift happens one
call deeper, so doing it here as well would shift twice. What makes the
pass-through legal is that nothing above the hand-off reads PRRTE state: the
only globals it touches are `prte_pmix_server_globals.output` (an `int`
written once during init) and `PRTE_NAME_PRINT`, whose scratch buffers are
thread-specific storage. Add anything to that function that reads a
`prte_job_t`, a node, or a request array and it stops being legal — move the
work into `prte_grpcomm_group()`'s handler rather than shifting here.

The daemon-command side follows the same discipline: `prted_comm.c`'s
`HALT_VM`/`SHRINK`/`DVM_CLEANUP_JOB` cases issue their PMIx call and
return, and pick up in `_daemon_continue()` once PMIx is done. Nothing on
a running daemon's command path blocks its own event loop waiting on
PMIx.

The two `PRTE_PMIX_WAIT_THREAD` calls left in this directory are both in
`pmix_server_init()`, which runs inside `prte_init()` — before the event
loop exists. There is no loop to park there, so blocking is correct. Any
*new* one outside that function is almost certainly a bug.

The *wakeup* side of those two calls is the mirror image of the golden
rule, and deliberately so: `regcbfunc()` fires on the PMIx progress thread
and calls `PRTE_PMIX_WAKEUP_THREAD` directly rather than thread-shifting.
It has to. The waiter is `pmix_server_init()` itself, blocked in
`PRTE_PMIX_WAIT_THREAD` on the lock's condition variable with nothing
driving `prte_event_base` yet, so a shifted wakeup would never be
dispatched and the daemon would never finish starting. The shifted form
(`prte_pmix_shifted_wakeup()`) is for waiters that are driving the event
loop — which is everybody else.

The narrow exception is a callback that PMIx guarantees to invoke
synchronously on our own thread — `prte_pmix_server_register_nspace`'s
completion when we called it from a shifted handler. Those are marked
with a comment saying so at each site.

---

## The rendezvous ID of a DVM's session server

`prte` (and `prterun`) always runs as a session-level PMIx server
(`prte.c` sets `PRTE_MCA_pmix_session_server`), and so does each of its
daemons. PMIx names a session server's rendezvous file by an ID -
`<host>/session/<id>` in its user's `pmix-user` directory - given as
`PMIX_SESSION_RNDZ_ID`, else
`PMIX_SESSION_ID`, and refuses `PMIX_SERVER_SESSION_SUPPORT` without
either. `pmix_server_init()` always passes `PMIX_SESSION_RNDZ_ID` (when
the PMIx defines it), never its own value as `PMIX_SESSION_ID`: that is
the scheduler's ID of the session, which clients and tools read.

- **The controller computes it**, `prte_pmix_server_compute_rndz_id()`:
  OMPI's job-family hash (`opal_pmix_convert_nspace`) of its namespace
  less the trailing `-<pid>` - `prte-<host>` - with the pid XORed in, kept
  to all 32 bits, and never 0 or `UINT32_MAX`. Not the pid alone (not
  unique across nodes) and not a scheduler's allocation ID (several DVMs
  can run in one allocation).
- **Each daemon is handed it** with `pmix_session_server` on its command
  line (`plm_base_launch_support.c`, which keeps `pmix_session_*` out of
  the forwarded environment so they are passed once), as
  `pmix_session_rndz_id`. A daemon told to be a session server without an
  ID fails (`session-server-no-id`).
- **A bootstrapped DVM has no launch to hand it down**, so every daemon
  computes it in `ess_base_bootstrap.c` from what they all read - the
  same hash over `<cluster>-<controller host>`, XOR the DVM port - and
  sets `pmix_session_server` and `pmix_session_rndz_id` itself. Two
  bootstrapped DVMs of one configuration are the same DVM.
- **A collision fails.** Two DVMs of one user whose IDs coincide on a node
  find the name held, and the second's `PMIx_server_init` fails - the
  only answer to a hash collision.
- **It is not the DVM's `prte_default_session`**, which is session 0;
  the ID names the rendezvous file and nothing else, so what jobs see as
  `PMIX_SESSION_ID` is unchanged.

A tool told no target takes its user's only session server on the node,
and fails listing them when there are several (PMIx's `too-many-sessions`);
`--dvm-uri`, `--pid` or `--namespace` pick one.

**Two daemons of one DVM on one node share these names, so one of them
must not claim them.** PMIx's files by session ID and by namespace
(`<host>/session/<id>`, `<host>/ns/<nspace>`) name the DVM on
a node, not a daemon, and every daemon has the same ID and namespace. The
one configuration that puts two on a node is `ras_base_launch_orted_on_hn`:
a daemon (rank 1) runs beside the HNP and hosts every application proc
there, since the HNP is then `NO_USE_LOCAL`. That daemon is the one a tool
on that node must find, so `pmix_server_init()` gives the HNP
`PMIX_SERVER_RNDZ_DEFER`, and the HNP writes only its file by pid - plus
`pmix.sys.<host>` when it is the system server, a role only the HNP holds.
The HNP is still reachable there by `--pid`, and a tool reaching rank 1
is relayed to it like any tool attached to a non-master daemon.

- The decision has to be made at `PMIx_server_init`, which in the HNP runs
  well before the `ras` framework is opened, which is why
  `ras_base_launch_orted_on_hn` is registered in `prte_register_params()`
  rather than by `ras`.
- Until rank 1 has started, nothing on the HNP's node answers to the
  namespace or the session.
- Without a PMIx that has `PMIX_CAP_RNDZ_DEFER` (`PRTE_PMIX_RNDZ_DEFER` 0),
  the HNP claims the names as before and rank 1 fails its
  `PMIx_server_init` on them (`rndz-name-held`). Declining tool or session
  support on the daemons instead is no fix: tools connect to non-master
  daemons as a matter of course.

## `prte_pmix_server_req_t` — the universal tracker

Almost every asynchronous operation in this directory is tracked by one
of these (`pmix_server_internal.h`). It is deliberately a union of every
field any operation might need, which makes it flexible and makes
ownership bugs easy. The parts that matter:

| Field | Meaning |
|-------|---------|
| `tproc` | The **target** of the operation — for a dmodex, the proc whose data was asked for. |
| `target` | Only the monitor and tool-connection paths set this. It is `{"", PMIX_RANK_INVALID}` everywhere else. |
| `proxy` | The peer daemon on the other end of a relayed request. |
| `kind` | What the request is waiting for (`prte_pmix_server_req_kind_t`). Set only by `prte_pmix_server_req_track()`, which is the one way into `local_reqs`. |
| `local_index` | Our index into `prte_pmix_server_globals.local_reqs`. Sent on the wire; the peer echoes it back so we can find the request again. |
| `remote_index` | *Their* index, to echo back to them. |
| `copy` / `dircopy` / `moncopy` | Does the destructor own `info` / `directives` / `monitor`? Set it when you allocate into those fields, or the array leaks. |
| `event_active` / `cycle_active` | Is `ev` / `cycle` armed as a timer? |
| `inprogress` | Someone else (host or PMIx library) currently holds this request; do not release it. |

**`tproc` versus `target` is a live trap.** `PMIx_Check_nspace()` treats
an *empty* nspace as matching anything, and `PMIx_Check_rank()` treats
`PMIX_RANK_WILDCARD` as matching anything. So
`PMIX_CHECK_PROCID(&r->target, &something_wildcard)` returns **true** for
every request that never set `target` — which is all of them outside
monitor/tool-connect. The dmodex de-duplication loop in
`pmix_server_fence.c` had exactly this bug: a `PMIX_RANK_WILDCARD`
job-level fetch matched the first unrelated entry in the array, got
parked as "already requested", and was never answered. Compare `tproc`
against `tproc`, and with `prte_pmix_server_same_target()`, which takes a
wildcard rank for the target it is - the job's data - and not for a match with
every rank of the job.

**...and then screen the entries that name no target at all.** Comparing
`tproc` against `tproc` is only half of it, because a great many requests
never name a target proc — monitor, publish/lookup, spawn, tool connection
— and they sit in the same two arrays as the ones that do. Their `tproc` is
the `{"", PMIX_RANK_INVALID}` sentinel, whose empty nspace matches *every*
namespace, so a job-level fetch (`rank=WILDCARD`) pairs with the first one
of them in the array. **Three** loops match on `tproc` and each must skip
`PMIX_NSPACE_INVALID(r->tproc.nspace)` first: the de-duplication loop in
`pmix_server_fence.c`, the "anyone else waiting for this target" sweep at
the end of `pmix_server_dmdx_resp()`, and `prte_pmix_server_clear()`.
Without the guard the first parks a request that is never answered, and the
other two *release* a request somebody is still waiting on.

**...and the sentinel screen is still not enough, because some requests that
are not modexes name a real proc.** The three scheduler relays — allocate,
session control, and the group context id — deliberately record the
*requesting* process in `tproc`, at both ends of the relay
(`assign_group_ctxid()` in `pmix_server_job_ctrl.c`, and the branches of
`pmix_server_sched()`). That is a genuine identity, so it sails past a
`PMIX_NSPACE_INVALID` check, and it sits in `local_reqs` alongside the
modex requests. A job-level fetch names `nspace/WILDCARD`, and
`PMIX_CHECK_PROCID` covers every rank of that namespace — so the "anyone
else waiting for this target" sweep in `pmix_server_dmdx_resp()` matched a
relayed request from any proc of the job being fetched, cleared its slot and
released it. Nobody was answered: the daemon that relayed it, and the client
behind it, waited for the life of the DVM, and for allocate and session
control that was also a *third* release on an object built to take two.

The discriminator is `mdxcbfunc`, not `tproc`: `PRTE_DMX_REQ` is the only
thing that builds a direct-modex request and it always sets one, and no other
operation sets it at all. Both halves of `pmix_server_dmdx_resp()` test it —
the sweep, and the indexed lookup above it, where the index arrived on the
wire and names a slot that is reused the moment its occupant retires. The
de-duplication loop in `dmodex_req()` tests it too: a modex request parked
behind a scheduler relay was never answered, since that relay's answer
completes nothing but itself (`dmdx_beside_sched` in `test_prted.c`). **So
if you add an operation to `local_reqs`, do not set `mdxcbfunc`**, and if you
ever need to clear it, remember that `rqcon()` NULLing it is the only reason
a recycled block does not carry the previous occupant's — which this code
now *calls* rather than merely compares. `test_request_tracker` pins both.

**The sentinel exists only because the constructor writes it.** `PMIX_NEW`
mallocs and does not zero, so `rqcon()` leaving `tproc` alone did not mean
"empty" — it meant whatever the previous occupant of that block left there,
which for a recycled request is a real proc identity. That is the same
field the three loops above key on, so the matching was not merely
unguarded, it was nondeterministic. `test_request_tracker` in
[`test/unit/prted/test_prted.c`](../../../test/unit/prted/test_prted.c)
pins it down, and does it by recycling a released request rather than by
inspecting a fresh one, because a fresh one usually comes off a zeroed
page and looks fine.

**A job object outlives its map, and finding one proves nothing.** The map
is built when the job is mapped and released the moment the job completes
(`check_complete_resume`, `state/dvm`), while the job object itself lives
until `cleanup_job` runs — a *later* event, and the only one that records
the departure `prte_pmix_server_job_has_departed()` tests. A dmodex request
landing in between finds a job that is present, is not yet "departed", and
has a NULL `map`. The `PMIX_RANK_WILDCARD` arm handed that job straight to
`prte_pmix_server_register_nspace()`, which assembles the job-level data by
walking `map->nodes` — a NULL dereference that faulted the daemon after
the job had run correctly, so it read as a clean run with a segfault at the
end. The proc-level arm immediately below already refused the equivalent
case (a proc the mapper has not placed) with `PMIX_ERR_NOT_FOUND`; the
wildcard arm now refuses it the same way. The window is small and entirely
ordinary — a parent asking about a short-lived child it just spawned
(`examples/dynamic.c`) hit it in roughly 1% of runs on the container
harness, in both spellings of `report-child-jobs-separately` and on master
before this change.

**A request waits here for a key only while its proc is there to post it.**
When a daemon asks for a key of a proc we host and our PMIx server does not
have it, `dmdx_check()` looks again every two seconds until it does. PMIx
gives another node nothing that a terminated proc posted, though it holds it,
and answers a client on the proc's own node, until the namespace is
deregistered. So for a proc that had left, that wait lasted until the job
ended. `prte_pmix_server_proc_has_left()` ends it,
both when the request arrives and at each look, by going on to
`PMIx_server_dmodex_request2()`. Do not answer
`PRTE_ERR_NOT_FOUND` for every such proc instead: a proc may initialize again
after it finalizes, `PRTE_PROC_FLAG_HAS_DEREG` stays set when it does, and
only the PMIx server knows which of the two it is. It can say so for as long
as it knows the namespace, which is until the master says the job is over: a
daemon does not deregister a job because the procs it hosts have ended (see
[`src/mca/state/prted/AGENTS.md`](../../mca/state/prted/AGENTS.md)).
`test_prted` in the container suite covers it.

**The same goes for a request from one of our own clients**, which comes
through `dmodex_req()`. Our PMIx server answers for a local proc itself and
asks us only when it does not have that proc connected, so there is no other
daemon to ask and nothing to send. For a proc that has left, `dmodex_req()`
answers `PMIX_ERR_NOT_FOUND`; it used to park the request in `local_reqs`,
where nothing answered it and no timeout applied. Here `NOT_FOUND` is safe for
a proc that has only finalized: one that has initialized again is connected,
and is not asked about. For one that has not left - its connection dropped, and
its exit not seen yet - the request is still parked, and the PMIx server
answers the client when we deregister the proc, or its namespace where
`PRTE_PMIX_DEREG_DEPARTS` is 0. We never answer that one ourselves, so a later
request for a proc of our own is not parked behind it.

**A job not yet known gets a bounded wait, and nothing else answers it.**
`dmodex_req()` cannot tell a namespace whose launch message is still on its
way from one that will never exist, so it waits, but nothing wakes it when
the job arrives. PMIx has already handed us the target and will not ask
again (`pmix_pending_nspace_requests()` skips a target it has already sent
up). Such a request used to sit in `local_reqs` for the life of the daemon,
and `dmodex_req()`'s de-duplication scan parked every later request for the
same proc behind it. So now it waits on its own `cycle` timer, on its own
list, `dmdx_wait_list` - not in `local_reqs`, since it asked nobody and no
answer will look for it there, and a later request for the same proc must not
be parked behind it. Each second it leaves the list and runs `dmodex_req()`
again from the top. It is answered `PMIX_ERR_NOT_FOUND` after
`prte_pmix_dmodex_job_wait` seconds (default 60). No more than
`prte_dmodex_wait_max` (default 1024) wait at once for any one namespace -
counted in `dmdx_waiting`, a hash of namespace to count, by `dmdx_waiting()`
- and no more than `PRTE_PMIX_DMDX_MAX_NSPACES` (10,000, fixed, no MCA
parameter) namespaces are waited for at once, which is the size of that hash.
Past either, a new request is answered `NOT_FOUND` immediately; a request
coming back round its recheck is held to neither, since it was counted when
it began. The per-namespace count replaced `prte_pmix_dmodex_job_wait_max`, a
count across every namespace, on 2026-12-20: requests naming namespaces that
never existed filled it, and a request for a job whose launch message was
merely late was refused with them. The namespace limit gives the total a
bound without reaching anything a DVM runs. `test_dmodex_job_wait` pins both
limits, the timeout, the list, and two requests for one proc both being
answered once the job appears.

**An answer finds its request by kind, not by room alone.** Every kind of
request shares `local_reqs`, and a room is reused the moment its occupant
retires, so a room number that came off the wire can name a live request of
another kind - one that crossed a retirement, or one that is simply wrong. A
request goes into `local_reqs` only through `prte_pmix_server_req_track()`,
which files it under its `kind`, and the spawn, log, data-server and
scheduler answers look it up with `prte_pmix_server_req_find()`, which
returns it only under the kind they answer. (The dmodex, monitor, query and
tool-connection answers already screened on a field only their own kind
sets.) A request this process answers itself - the HNP's side of a relay,
and the ones ras files for an allocation it makes - is filed `LOCAL`, which
no answer from the wire may complete. If you add an operation, give it a kind
and look it up by that kind. `test_request_kinds` sends each answer to a room
holding another kind of request.

**A request waiting on another daemon has to survive that daemon.** A dmodex
request records the daemon it was sent to in `proxy`, and one parked behind an
identical request takes that one's. When daemons fail,
`prte_pmix_server_fault_handler()` has `prte_pmix_server_dmdx_daemons_lost()`
answer those that were waiting on one of them with `PMIX_ERR_UNREACH`; nothing
else ever would. For the same reason an answer or a report that somebody waits
for goes by `PRTE_RML_RELIABLE_SEND`: a message sent with `PRTE_RML_SEND` is
gone if a daemon that relays it dies.

**A slot is cleared only by the request that is in it.** `local_index` is -1
until a request is tracked and again once its slot has been given up, and
`_req_release()` leaves the array alone then. Rooms are reused at once, so
clearing one twice took out whichever request had it next.

**Two request arrays, two meanings.** `local_reqs` holds requests *we*
originated and are waiting on; `remote_reqs` holds requests *a peer*
asked us to service. `prte_pmix_server_clear()` sweeps only
`remote_reqs`, because the local ones belong to callbacks that will still
fire.

Two things about that sweep, both of which it got wrong:

- **Discarding a request is not answering it.** Every entry it drops is a
  peer daemon waiting for a reply, and dropping it in silence leaves that
  peer waiting for the life of the DVM. The sweep runs when a job is done,
  so the honest reply is `PRTE_ERR_NOT_FOUND` — the proc it asked about is
  gone and its data with it, which is a question that no longer has an
  answer rather than a failure. Only for requests not marked `inprogress`:
  those are held by somebody who will answer them.
- **It has to skip the entries that name no target.** The match is on
  `req->tproc`, and a *monitor* request never sets one — so its nspace is
  empty, which is PMIx's wildcard and matches every job. Every job that
  ended was quietly taking the outstanding monitor requests with it. Guard
  with `PMIX_NSPACE_INVALID()` first; this is the same trap described above
  for `tproc` versus `target`, in a second place.
- **A request it leaves alive must forget its index.** The slot is free the
  instant it is cleared and the array hands out the lowest free one, so an
  `inprogress` request that keeps its old `local_index` will, when its
  holder finally answers, clear the slot that by then belongs to an
  unrelated request — and leave *that* peer waiting. Setting `local_index`
  back to `-1` is the whole fix; `pmix_pointer_array_set_item()` refuses a
  negative index, so every later use is inert rather than wrong. The same
  rule appears again in the session-control path, for the same reason.

---

## The relay pattern

Anything a non-master daemon cannot answer itself is packed and sent to
the DVM master over an RML tag, and the answer comes back on a partner
tag. All of them follow the same shape, and all of them carry the
requester's index so the reply can find its way home:

| Operation | Request tag | Response tag |
|-----------|-------------|--------------|
| direct modex | `PRTE_RML_TAG_DIRECT_MODEX` | `..._DIRECT_MODEX_RESP` |
| spawn | `PRTE_RML_TAG_PLM` | `..._LAUNCH_RESP` |
| tool connection | `PRTE_RML_TAG_PLM` | `..._TCONN_RESP` |
| allocate / session ctrl | `PRTE_RML_TAG_SCHED` | `..._SCHED_RESP` |
| monitor | `..._MONITOR_REQUEST` | `..._MONITOR_RESP` |
| log | `PRTE_RML_TAG_LOGGING` | `..._LOGGING_RESP` |

When adding to a relay, remember that the index arriving on the wire has
not been checked. `pmix_pointer_array_get_item()` bounds-checks and
returns NULL, so check for NULL — but do not then `return` without
completing the request, because the requester is still waiting.

**And a *count* arriving on the wire sizes an allocation, so check it with
`prte_pmix_count_fits()` first.** The `PMIX_*_CREATE` macros allocate the
count's worth of elements and construct every one of them, ahead of the
unpack that would refuse a buffer too short to hold them. They do not wrap:
in every PMIx PRRTE supports (7.0.0 on) they allocate with
`calloc(n, size)`, which refuses a product that overflows. But a count that
does not wrap can still be far larger than the message - one just under
`INT32_MAX` asks for a terabyte of `pmix_info_t` - and a screen on the
count's *range* says nothing about that. `prte_pmix_count_fits(buf, n)`
(in `src/pmix/pmix-internal.h`) refuses a count larger than the bytes `buf`
has left to unpack, since every element takes at least one, and one the
unpack's `int32_t` count cannot hold. Call it with the buffer the elements
come from, after unpacking the count and before the allocation; every
receive in this directory that sizes an array from the wire does. It also
makes `n + 1` and `n + 2` safe for the handlers that reserve extra slots.

**A relay must answer even a request it cannot parse.** Every `goto reply`
in `pmix_server_sched()` happens after the requestor's index has been
unpacked, so there is always somebody addressable on the other end holding
a tracker for it — and until recently the "we could not build a request"
arm printed a line and returned, which left that daemon's client blocked
for the life of the DVM. `send_sched_error()` packs the two fields
`pmix_server_alloc_request_resp()` reads when the status is not success
(the status and the index) and sends them; that is the minimum a relay
owes a peer it cannot serve.

**A timed-out request is finished, and its index belongs to the peer
again.** `timeout_cbfunc()` answers the peer with `PRTE_ERR_TIMEOUT` and
must then retire the request outright: delete the retry cycle, clear the
array slot, and release it unless somebody else holds it. Leaving it armed
does two bad things — the daemon retries a request nobody is waiting for
until the DVM ends, and a retry that eventually succeeds sends a *second*
reply under an index the peer has long since reused, so an unrelated
request of theirs is completed with data it never asked for. The
`timed_out` flag is what stops the same thing happening from the other
direction, when the answer we were waiting on arrives after we gave up:
`_mdxresp()` drops a late payload rather than putting it on the wire.

**...and a relay that cannot *build* its request must fail it, not ship
what it managed.** The tool-connection relay in `_toolconn()`
(`pmix_server_gen.c`) logged each pack failure and packed on, so the master
received a buffer it could not read - and with no index unpacked from it,
nobody to answer. The tool then waited for the life of the DVM. A pack
failure there now releases the buffer, gives the array slot back, and
answers the tool.

**The info array on a tool connection is the tool's own, straight off the
wire.** `ptl_base_connection_hdlr.c` unpacks whatever the connecting
process sent and hands it to the `tool_connected` upcall with only the
uid/gid/version appended, so `_toolconn()` is parsing unchecked input in
exactly the way `prte_pmix_xfer_job_info()` is - see the NULL-value rule
under "Directive translation" below, which is the same rule. It bit here
too: `PMIX_HOSTNAME` and `PMIX_CMD_LINE` were `strdup`ed unchecked, and a
`PMIX_STRING` carrying no string survives the wire as a NULL (the packer
writes a zero length, the unpacker hands back NULL), so the daemon passed
that NULL to `strdup` and faulted.

**A directive's value cannot be read until its type has been checked, and
`job_control` is the second place that bit.** The directives reach
`process_job_ctrl()` exactly as the client sent them - PMIx's job-control
path forwards the array to the host without inspecting what any entry holds
- so reading a fixed member of the value union is reading whatever eight
bytes the caller chose to put there. `PMIX_JOB_CTRL_DEFINE_PSET` took the
pset name straight from `value.data.string` and handed it to the packer,
which calls `strlen` on it: a `PMIX_SIZE` value under that key had its
number passed to `strlen` as a pointer, and the daemon faulted. Check the
type, and check the string is there - and while you are about it check
the parts of the request the *receiving* daemon will need, because a
directive that is merely useless rather than fatal still gets
broadcast to the whole DVM and answered with success. A pset with no members
is the case: `PMIx_Proc_create(0)` returns NULL and PMIx refuses a set with
no name or no members, so every daemon logged an error and the requestor was
told it had worked. Its members are also held to the rule `KILL` and
`SIGNAL` already follow: every job a set names must be one the requester may
act on (`targets_permitted()`), or the request is refused with
`PMIX_ERR_NO_PERMISSIONS`.

**A query's qualifiers are the same array under another name.** `_query()`
(`pmix_server_queries.c`) reads six of them - `PMIX_NSPACE`, `PMIX_GROUP_ID`,
`PMIX_HOSTNAME`, `PMIX_PSET_NAME`, `PMIX_ALLOC_ID`, `PMIX_ALLOC_PROPERTY` -
and every one is a string it goes on to hand to `strlen`, `strcmp`,
`PMIx_Check_nspace` or a session lookup, so this is the fault version of the
rule rather than the quiet one. Refuse a mistyped qualifier with
`PMIX_ERR_BAD_PARAM`; do **not** fall back to treating it as absent, because
"absent" has a meaning for all six of them and it is a different answer, not
an error — a mistyped `PMIX_HOSTNAME` treated as unset makes the server-URI
query answer about *this* node. The two numeric qualifiers were already read
through `PMIx_Value_get_number()`, which refuses a non-number; check what it
says, or a bad value silently leaves the sentinel in place and is ignored.

**The same rule in publish/lookup/unpublish costs a mis-route rather than a
fault, which is why it survived longer.** `scan_directives()`
(`pmix_server_pub.c`) reads `PMIX_RANGE` and `PMIX_TIMEOUT` out of the
client's own info array, and neither is a pointer — so reading the wrong
member of the union produces a plausible value instead of a crash. The range
is what decides where the request goes: SESSION and GLOBAL are relayed to the
master and on to the data server, LOCAL is answered here. Read it out of the
wrong member and a publish the application meant to be visible across the
session is quietly kept on this daemon, and the lookup that was supposed to
find it does not. The timeout is the width half of the same rule — read with
`PMIx_Value_get_number()`, never off `value.data.integer`, because a caller may
legally have sent a `PMIX_SIZE`.

**And the RML gives a refused buffer back.** `PRTE_RML_RELIABLE_SEND` takes
ownership of what it is handed *only by succeeding*; on an error return the
buffer is still the caller's, emptied of its payload or not. See
[`../../rml/relm/AGENTS.md`](../../rml/relm/AGENTS.md). Every relay in this
directory that reaches its callback tail through a failed send has to release
its buffer on the way.

**A monitor request goes only to the daemons it concerns.** PMIx samples
the node it is told to sample, and the relayed request carries
`PMIX_MONITOR_LOCAL_ONLY`, so a daemon that is sent a request answers it,
whatever nodes it names. `prte_pmix_server_monitor_targets()` therefore
resolves the `PMIX_MONITOR_TARGET_*` directives to daemons before anything is
sent. It falls back to an xcast (`req->everyone`) where the request concerns
every node, or names a job this daemon has not heard of. Something named that
does not exist, or whose daemon is gone, is accounted as one more daemon that
failed, so the answer is `PMIX_ERR_PARTIAL_SUCCESS`, or the reason if there was
nothing else to ask.

Our own node is PMIx's to sample, before it up-calls - but only if it
recognized the node: by the one hostname we gave it, or by a process we
registered. Named by an alias or a nodeid, our node is ours to ask, and we
send ourselves the request. That is why the receiver ignores its own message
only when it was broadcast.

**A node's usage is told to those who may use the node.** One reserved for
another user is refused with `PMIX_ERR_NO_PERMISSIONS` if it was named, and
left out if every node was asked for: `prte_pmix_server_monitor_screen()`, the
rule the queries apply (see "Allocations are told to those who may operate on
them"). Only the master knows the reservations, so a daemon first sends it the
daemons it means to ask and the caller's uid (`PRTE_RML_TAG_MONITOR_CHECK`),
and goes on in `pmix_server_monitor_check_resp()`. `ndaemons` is zero until
then, which keeps the fault handler from completing the request; a daemon lost
meanwhile is taken out when the answer comes. The monitor is recorded before
the check, so a cancel or a departure in between finds it, and
`monitor_confirm()` then keeps it from being started. The usage of a process
is not checked here: PMIx judges it by the process's job, where it samples it.

**A repeating monitor has to be ended where it runs.** PMIx ends one on the
node where it is told to, and on the asker's node when the asker leaves, and
knows nothing of the others. `prte_pmix_server_globals.monitors` records who
was sent each one, on the asker's daemon. A `PMIX_MONITOR_CANCEL` goes to those
daemons only, and `prte_pmix_server_monitor_departed()`, called from both
`_client_finalized()` and `_lost_conn()`, cancels on behalf of an asker that
left. It carries the uid and gid PMIx stamped on the original request, as a
PMIx server refuses a relayed request that does not say whom it is for.

**A collecting relay must complete on *every* path.** `monitor`
fans out to daemons and counts responses (`ndaemons` vs `nreported`).
It increments `nreported` as soon as a response arrives, so a response
that then fails to unpack must still fall through to the "have all
daemons reported?" check. Returning early there means that if the *last*
daemon's response is malformed, the request never completes and the
client hangs forever.

The same obligation runs the other way, on the daemon *serving* the
request: `mycbfn()` used to abandon a reply it could not pack, and a
daemon that goes quiet is one the requestor counts forever.
`send_monitor_error()` is the minimum owed there — our vpid, the room
number in the requestor's tracker, and why.

**A daemon that dies mid-collective is accounted, not waited on.** Nothing
in this rollup is keyed on the routing tree — it sends the request and then
counts direct replies — so the tree can be repaired around a dead daemon
while the request goes on counting a DVM that no longer exists. It is wired
into the same dispatch every other in-flight collective uses:
`prte_pmix_server_fault_handler()`, called from `src/rml/routed_radix.c`
beside `prte_grpcomm_fault_handler()`.

What it does there is *not* what fence and group do. Their recovery is a
restart — discard, recompute what the repaired tree owes, re-offer the
contribution kept for the purpose — which works because a fence contribution
is idempotent and re-derivable. A monitor reply is a sample of live state on
a node that has just ceased to exist; there is nothing to re-offer. So
recovery here is to stop waiting and say the sample is short. It needs no
epoch, and deliberately does not have one.

That is why the request records **which** daemons it is waiting on
(`expected_dmns`) and which have been accounted for (`reported_dmns`), rather
than the bare count it used to keep. A count cannot answer the only question
a death poses — had that daemon already reported? — and both readings of it
are wrong: decrement when it had reported and `nreported` sails past the
target, decrement when it had not and you are correct only by luck. The
identities also make the accounting idempotent, which it must be, because the
routing tree reports every death **twice**, once at LOCAL scope and again at
GLOBAL, and a rank can be named again later by an adoption notice to a new
parent. Screening against `expected_dmns` is the other half: a death this
request was never waiting on must not be counted at all, or it completes
early — before the daemons it *is* waiting on have answered.

The same two sets are what make a duplicate response harmless, which the
bare count did not: counting one daemon twice completed the request before
the daemon whose slot it took was heard from.

**The status says how much of the DVM answered.** All expected daemons
reported success — `PMIX_SUCCESS`. Some answered and some could not —
`PMIX_ERR_PARTIAL_SUCCESS`, because the caller is holding a sample of part of
the DVM and cannot otherwise tell. None answered — the reason, not a claim of
partiality. Note that `pstatus` carries the *caller's* monitor code until
`mfn()` packs it into the fan-out, and is cleared there before it starts
accumulating the collective's own result; and that it keeps the **first**
non-success rather than the last, which used to mean one daemon's failure was
erased by the next daemon's success.

**And a count of zero completes too.** On a DVM of one, or for a cancel of
a monitor that never left this node, there is no daemon to ask, and the
completion test would wait for a response handler that nothing will ever
run. PMIx has already taken this node's own contribution before up-calling
(it asks the host only about participation it judges remote, and merges the
local half itself), so an empty success is the whole of the honest answer.
`mfn()` gives it before it builds anything.

**The monitor tracker carries two indices and they name different
arrays.** `local_index` is our own room — in `local_reqs` on the daemon
that originated the request, in `remote_reqs` on the daemon serving it.
`remote_index` is the *requestor's* room in *its* `local_reqs`, and it
means nothing as a subscript on any array of ours. `mycbfn()` cleared
`remote_reqs[remote_index]` when it finished: that left the served
request's real slot holding a pointer to the object it then freed — which
`prte_pmix_server_clear()` walks — and unlinked whatever unrelated peer
request happened to occupy the slot it did name. The two coincide while
one request is in flight, which is why it survived: both are zero.

**A response's index does not prove what kind of request it found.**
`pmix_server_monitor_resp()` bounds-checks the index it unpacks and
NULL-checks the slot, but a slot is handed out again the instant its
occupant retires, so a response that crossed with a retirement lands on a
live request of some other kind — where it counts a report, overwrites the
status, and merges monitor results into an `info` array that request never
allocated. `req->monitor` is the discriminator (this file sets it and
nothing else does), exactly as `req->mdxcbfunc` is for the direct-modex
response. Any new operation sharing these arrays needs the same
treatment.

---

## What a daemon publishes, and what it derives

`prte_pmix_server_register_nspace()` hands its local PMIx server a
`PMIX_PROC_INFO_ARRAY` for **every** proc of a job — rank, global rank,
app rank, appnum, local and node rank, node id, hostname, parent id and,
for the procs it hosts, cpuset, the locality string generated from it, and
the device distances. Every daemon, for the whole job. That is a table
proportional to the job on a node that will only ever run its own slice of
it, and `prte_hostname_cutoff` — which drops one field of it above a
thousand nodes — is the record of that wall having been met once already.

**What is withheld is withheld because this daemon does not have it, never
to make the table smaller.** Three keys, on two grounds. The cpuset and the
locality string come from the binding, which the launch message *scatters*,
so a daemon holds one only for the procs it forks (below). The device
distances are measured against the node's topology, and a daemon has only
its own — `prte_util_decode_nidmap()` hands every node in its pool that one,
"always default to homogeneous" — so computing them for a proc it does not
host would measure its own hardware and label it as somebody else's.

That last one is the same hazard *A daemon must not answer out of state it
does not have* describes for the query arms, and it is worth knowing why the
remedy differs. There, a key the daemon cannot answer is **relayed** to the
master, which does hold the state. Here it is **refused**, even though the
master likewise holds every node's real topology — because this is a
`direct_modex` for one proc's data rather than a query, and an answer
available only through the master would make the same `PMIx_Get` succeed or
fail depending on which daemon the asker happens to be running under. A
uniform `PMIX_ERR_NOT_SUPPORTED` is a better contract than one that is right
on one node in the DVM.

Everything else in the array is published for every proc on every daemon,
and **that is deliberate**. Narrowing it — publishing only the procs a
daemon hosts and deriving the rest — was tried, measured and closed; see
[`docs/todo.rst`](../../../docs/todo.rst), which carries the reasoning and
the numbers. The short version is that PMIx rebuilds most of the per-rank
table from the node and proc maps whether PRRTE publishes the arrays or
not, so the withholding removes a handful of keys and not the table. Do not
read the paragraphs below as a description of a daemon that publishes only
its own procs.

The *deriving* half is unconditional and is what makes the three withheld
keys answerable: when PMIx asks for a placement key through the
`direct_modex` upcall, `dmodex_req()` answers out of `jdata->procs[rank]`
rather than going to the hosting daemon. There is no MCA parameter for it
— there was, and it controlled only the requesting side, which made "off"
mean "ask the wire for the same answer". Four things about the derivation
are load bearing:

- **The key set is what PRRTE is the authority for, not what an app wants.**
  `derivable_key()` lists the placement and binding this DVM computed —
  a closed set. Everything else on a proc was put there by the application,
  and PRRTE knows nothing about it, so those requests go out on the wire
  exactly as before. Do not extend the list by guessing at what some MPI
  asks for.
- **`derive_proc_data()` mirrors the per-proc section of
  `register_nspace()`.** A key added to one and not the other is a key
  that becomes a wire round trip (harmless, but a silent loss of the
  point), or worse, one whose two spellings disagree. The two keys not in
  the set are not in it for opposite reasons. `PMIX_PARENT_ID` needs no
  derivation: every daemon publishes it for every proc, so a get for it is
  answered locally and never reaches this path at all.
  `PMIX_DEVICE_DISTANCES` *cannot* be derived — only the hosting daemon has
  the topology to measure — so `dmodex_req()` refuses a request for a
  remote proc's with `PMIX_ERR_NOT_SUPPORTED` rather than sending it on.
  **Do not "fix" that by letting it fall through to the hosting daemon.**
  That daemon publishes the key to its own PMIx server but cannot hand it
  back: a direct modex reply carries only what the process itself PUT
  (`PMIX_REMOTE` scope), so the asker pays a round trip to be told
  `NOT_FOUND` — or parks until the proc commits something it may never
  commit. `contrib/dockerswarm`'s `peerinfo` asks each of its peers for
  the key and prints the status it got, so the refusal is asserted from
  both ends: every off-node peer must come back `PMIX_ERR_NOT_SUPPORTED`,
  and the daemon must be seen saying it refused.
- **The answer is a packed blob of `pmix_kval_t`, not a bare success.**
  PMIx stores a modex reply itself, and for a specific rank it stores it
  under `PMIX_REMOTE` — which is where the re-satisfy after a reply then
  looks. Storing the values here with `PMIx_Data_store_internal` would put
  them in `PMIX_INTERNAL`, which that lookup does not reach, and the
  request would fail with the data sitting in memory. (The empty-blob
  answer is correct only for `PMIX_RANK_WILDCARD`, where PMIx assumes
  `register_nspace` supplied it.)
- **A refresh must not be answered from here.** `PMIX_GET_REFRESH_CACHE` is
  the caller saying our copy may be stale, which is exactly when we must
  go and ask.
- **`dmodex_req()` calls `PMIx_Get` on the PRRTE progress thread, and that
  is safe for one reason only.** It is the blocking form, and it blocks the
  caller until the *PMIx* progress thread answers — so the question is
  whether that answer can require anything of the thread now waiting.  It
  cannot, because `get_data()` refuses outright for a peer that is a server
  and not a tool (`PMIx_ERR_NOT_FOUND` rather than a request parked pending
  a commit), and a daemon's `pmix_globals.mypeer` stays server-only:
  `PMIx_tool_attach_to_server()` builds a peer for the server it attached to
  and never restamps ours, so even the master with a scheduler attached does
  not take the tool branch.  What is left is a local datastore lookup on the
  other thread.  Two things would break that: making our own peer a tool,
  and letting a `PMIX_GET_REFRESH_CACHE` through — the refresh runs *ahead*
  of the server check inside `PMIx_Get`, which is why the call here is
  guarded by `!refresh_cache` and not merely skipped as an optimization.
- **`PMIX_REQUIRED_KEY` never arrives with a NULL string**, so the `strdup`
  of it is not the crash it looks like: PMIx loads that key under
  `if (NULL != key)`, and the only other producer
  (`pmix_pending_nspace_requests`) hands up the array the first one built.
  A NULL key reaches us as no `PMIX_REQUIRED_KEY` at all, which is why
  `prte_pmix_server_derivable_key()` takes NULL and answers false.
- **A `PMIx_Get`'s `PMIX_TIMEOUT` reaches us, and we are the only one who
  honors it.** PMIx arms no timer on a host request — deliberately, so as
  not to race a host that also supports one — but it does hand the caller's
  directives up to `direct_modex`, they are packed on to the servicing
  daemon, and `pmix_server_dmdx_recv()` arms the timer. That is why the
  attribute table registers `PMIX_TIMEOUT` under `PMIx_Get`.

**The adds are answerable at the conversions, not one by one.**
`register_nspace()` makes sixty-eight `PMIX_INFO_LIST_ADD` calls and tests
three of them, and that is deliberate. An info list carries the first
failure any add onto it hit, and `PMIX_INFO_LIST_CONVERT` reports it — so
the four conversions in this function are where all sixty-eight are
checked, and they are all checked. Adding a per-add test buys nothing;
**leaving a conversion untested loses an entire array**, because the
converter initializes the caller's `pmix_data_array_t` before anything can
fail, so what an unchecked failure puts in the payload is an empty
`PMIX_NODE_INFO_ARRAY` / `PMIX_APP_INFO_ARRAY` / `PMIX_PROC_INFO_ARRAY`
under a registration that reports success. The three sub-list
`PMIX_INFO_LIST_START` handles are screened for the same reason: a NULL one
makes every add onto it fail, and the conversion is what says so.

**`register_nspace()` is not called once per job.** The wildcard arm of
`dmodex_req()` calls it again whenever a client asks a daemon that hosts none
of the job's procs for job-level data the local server does not hold — once
per such get. Rebuilding the info arrays is what that caller wants; anything
in there with a *side effect* has to be idempotent, or it repeats at that
rate. The process sets are the case: appending the registry entry again
duplicated the pset in every query answer and took a reference on the job
object that nothing would give back, so that append is now guarded by a
lookup. The entry, and its reference, go when the job does:
`prte_pmix_server_psets_drop()`, called by the master as the job ends and
by every other daemon as the DVM declares it complete
(`prte_daemon_job_done()`; see `src/prted/AGENTS.md`).

### A daemon registers a namespace exactly once

That is the invariant, and `dmodex_req()`'s wildcard arm is what enforces
it. **Do not assume the caller that gets there hosts none of the job's
procs.** PMIx sends the host a `PMIX_RANK_WILDCARD` `direct_modex` on two
quite different grounds (`pmix_server_get.c`): it holds nothing at all for
the namespace, *or* it holds the namespace but the **reserved** key asked
for came back empty from its own store. Only the first is ours to fix. The
second reaches the daemon that forked the asking client as readily as any
other, because PRRTE does not publish every reserved job-level key — a
`PMIx_Get` of `PMIX_NUM_SLOTS` from an ordinary app is enough, and on a
one-node `prterun -n 2` it produced a *second* `register_nspace()` on the
HNP with both of its own ranks coming back `PMIX_ERR_DUPLICATE_KEY`.

Re-registering cannot help: it assembles and stores the identical data from
the same job object, so a key that was not in it the first time is not in
it now, and the client waits through the whole thing to be told
`NOT_FOUND` anyway. So the arm answers `PMIX_ERR_NOT_FOUND` directly when
the job is already registered, which is what `PRTE_JOB_NSPACE_REGISTERED`
is for — the attribute that until now was written and never read.

**It is set when the registration *completes*, not when we finish
assembling it** (`_nspace_reg_done`, which is why the registration caddy
holds a reference on the job). "Registered" has to mean *PMIx has our
answer*; a request arriving mid-flight would otherwise be told `NOT_FOUND`
about data that was seconds from landing. That window is instead the one
place a namespace can still be registered twice, which is why the client
loop tolerates a rank already registered. PMIx never adds a second entry
for a rank (a duplicate in its rank list puts that list permanently past
`nlocalprocs`, so `all_registered` is never set and every collective
involving the namespace hangs). An older PMIx refuses the second
registration as `PMIX_ERR_DUPLICATE_KEY`; one with `PMIX_UPDATED` updates
the rank in place and returns that instead. Both are success here.

**None of this is the lazy-procdata derivation.** That answers a request for
a *per-proc* placement key (`prte_pmix_server_derivable_key()` — rank,
appnum, nodeid, hostname, cpuset, locality) out of the job object, and it is
asked for with a *specific* rank, so it arrives at the proc-level arm below.
It never comes through the wildcard arm, and the wildcard arm has nothing to
derive.

**A client we cannot register is a launch failure, not a log line.** Every
status from `PMIx_server_register_client` other than those aborts the
registration and
returns an error. Forking a proc our own PMIx server will refuse at
`PMIx_Init` only moves the failure to where nobody can read it — the
application sees an obscure error some way downstream of a launch that
appeared to succeed. Returning the error puts it where it belongs:
`job_reg_join()` in `odls` fails this daemon's procs and activates
`PRTE_JOB_STATE_NEVER_LAUNCHED`, and the tool's `PMIx_Spawn` returns
`PMIX_ERR_JOB_FAILED_TO_LAUNCH`.

### A binding we were not sent is not a binding of "none"

`prte_proc_t.cpuset` is NULL in two completely different situations, and
since the launch message started **scattering** the cpusets — each daemon
is sent only the bindings of the procs it will fork, see
[`src/mca/odls/AGENTS.md`](../../mca/odls/AGENTS.md) — both are ordinary:

| NULL cpuset on | means |
|----------------|-------|
| a proc we host | the mapper bound nothing (`--bind-to none`, or it could not) |
| any other proc | we were never told, and are not the authority |

Everything that reads a cpuset therefore has to ask *whose proc it is*
first, because the answer to "where is it bound" differs and neither
answer is an error:

- **`register_nspace()`** publishes `PMIX_CPUSET` and the locality string
  when it has a cpuset, publishes a **NULL** `PMIX_LOCALITY_STRING` — which
  positively asserts "unbound" — only for a proc *it hosts*, and publishes
  nothing at all for any other. Silence is what makes a get fall through to
  somebody who knows; a NULL locality is an answer, and the wrong one.
- **`derive_proc_data()`** does the same, and `dmodex_req()` goes further:
  when the key asked for is `PMIX_CPUSET` or `PMIX_LOCALITY_STRING` and we
  hold neither the cpuset nor the proc, it declines to derive at all and
  sends the request to the daemon that forks the proc.

The failure this prevents is silent — a peer told that a bound process is
unbound, on a path where nothing returns an error.

### The hosting daemon answers a placement key from the job, not from the process

That referral only works because of the other half, in
`pmix_server_dmdx_recv()` (`pmix_server.c`): a direct modex whose
`PMIX_REQUIRED_KEY` is one of the `derivable_key()` set is answered
**straight out of `jdata->procs[rank]`**, by the same
`prte_pmix_server_derive_proc_data()`, before the handler goes anywhere near
its own PMIx server.

That ordering is load bearing, and getting it wrong is a hang rather than a
wrong answer. The ordinary path below it asks the local server for the key
and, not finding it, parks the request on a two-second retry until the
process publishes something. For application data that is exactly right —
the asker wants a value the process has not produced yet. For **PRRTE's own**
placement and binding it is a deadlock: those keys have never required a
`PMIx_Put` from the proc being asked about, and a process that only ever
*gets* never commits anything, so the request is never satisfied. Seen
outright with `contrib/dockerswarm/peerinfo.c`, which does nothing but get:
every rank hung.

So the rule for anything added to `derivable_key()`: **this daemon must be
able to answer it from what PRRTE knows, on both sides.** The asking daemon
derives it when it holds the facts; the hosting daemon derives it when asked;
neither waits on the process.

**This depends on a PMIx that surfaces the request at all**, which is why
it could not have been written earlier: a client's get for a reserved key
its server did not hold used to have `PMIX_IMMEDIATE` forced onto it,
confining the search to that server and answering `PMIX_ERR_NOT_FOUND`
without ever up-calling. Not a live concern — PRRTE requires PMIx 7.0 at
configure *and* at runtime (`pmix_server.c`, `PRTE_PMIX_MINIMUM_VERSION`),
and every PMIx that clears that bar surfaces the request.

**What a peer may ask for is not knowable from this tree.** PRRTE is not
one MPI's runtime; several programming libraries build on it, and any of
them may read a reserved key of a proc on another node. That is the whole
reason the split is drawn at *what PRRTE is the authority for* rather than
at what anything has been observed to want, and it is why the wire path
below the derivation has to stay correct rather than becoming vestigial.
In particular, do not read the test coverage below as evidence that these
keys are rarely wanted — it says what the harness does, and nothing about
what an application does.

Nothing on one node exercises any of this — every proc is local and there
is nothing to derive. `contrib/dockerswarm`'s `peerinfo` client is what
does: each rank asks every other rank in its job where it is, and the
harness asserts that what a rank was told about a peer is what that peer
says about itself. That comparison *is* the A/B, because a proc's own
daemon publishes its data either way.

---

## Answering a query

`_query()` is one very long `if`/`else if` chain over the keys of each
`pmix_query_t`, in the shape of `prte_pmix_xfer_job_info()` and with the same
hazards. Four things about it that are not local to any one arm:

- **It walks every job object in the array, and meets them at every stage of
  their lives.** So a pointer that is populated at some point in a job's
  lifecycle is not populated for every job it will see: `jdata->session` is
  optional (the launch path falls back to `prte_default_session` where it
  finds none) and `proct->node` is NULL until the mapper places the proc.
  Both faulted here, and the proc table two arms further down had already had
  the check the namespace-info arm was missing.
- **An arm that builds an info list owns it on every way out.** The nesting
  goes three deep in places — a per-proc list inside a per-job list inside the
  arm's own — and an early exit has to release all of the ones it is inside,
  not just the innermost. Nine exits released the inner list and left the
  outer one holding every job gathered so far.
- **`dry` is shared by every arm** and is reused, converted and destructed
  over and over. It is initialized at its declaration because the `done:`
  label is reachable from qualifier failures that run before any arm has
  touched it.
- **The status the caller gets is decided at `done:` — but only if no arm
  decided it first.** Nothing at all is `PMIX_ERR_NOT_FOUND`, fewer results
  than keys asked for is `PMIX_QUERY_PARTIAL_SUCCESS`, and an arm that could
  not answer sets `ret` and jumps. That last case is why the decision has to
  be gated on `ret` still being success: an arm that gives up leaves the
  result list empty, which is indistinguishable at `done:` from having looked
  and found nothing — so an ungated substitution replaces every real error
  with `PMIX_ERR_NOT_FOUND` and the caller cannot tell "there is no such
  thing" from "you asked wrongly". An arm that adds no result has to set
  `ret`: otherwise the query answers "looked and found nothing" where the
  default arm would have said `PMIX_ERR_NOT_SUPPORTED`.
- **A qualifier belongs to the query that carried it, and only to that
  one.** `_query()` walks an *array* of `pmix_query_t`, each with its own
  qualifiers, and the scratch variables they are parsed into are declared
  once for the whole function — so every one of them has to be reset at the
  top of the query loop. `sessionid` was the one that was not: initialized
  at its declaration and never again, a session id given on the first query
  went on filtering the namespace-info answer for every query behind it.
  Nothing catches this; the second query returns a plausible subset.

### A qualifier's value is the client's, in type and in presence

`qual_string()` is the screen, and it refuses two things rather than one.
The wrong *type* is the loud case — six of these qualifiers are strings the
arms hand to `strlen`, `strcmp`, `PMIx_Check_nspace` or a session lookup,
so a `PMIX_SIZE` in that union faults the daemon. The **absent** case is
the quiet one: a `PMIX_STRING` carrying no string survives the wire as a
NULL (the packer writes a zero length, the unpacker hands back NULL), and
accepting it leaves the arm's variable holding exactly the value that means
"not given" — which for all of these is a *different answer*, not an error.
A NULL `PMIX_HOSTNAME` makes the server-URI arm answer about this node; a
NULL `PMIX_ALLOC_ID` makes the allocation arms answer about the whole DVM.
`PMIX_NSPACE` is the sole exception, where no string legitimately means
"any", and it passes `nullok` at its call to say so.

**The same rule runs in the other direction**, on a value coming back out of
the job store, and that is the half it is easy to miss. `PMIX_MEM_ALLOC_KIND`
is not a key `prte_pmix_xfer_job_info()` recognizes, so its default arm
caches the spawn directive **verbatim** and PMIx registers it with whatever
type the spawning client chose. `PMIx_Get` hands it straight back, so
reading `data.string` off it is reading the client's eight bytes again, and
the daemon answering the query faulted on them. What this file fetches out
of the job store is requestor data wearing a server's clothes; check its
type on the way out as carefully as on the way in.

### Allocations are told to those who may operate on them

Every node in the pool came either with the DVM's own allocation (or with
nodes added to the general pool), which anyone may use, or with a
reservation granted to a user, which no one else may. So a query tells its
caller about a reservation, and about the nodes in it, only if
`prte_pmix_server_session_usable()` lets the caller use it -
whether or not the query names it. `session_visible()` is that rule, and
`visible_alloc_nodes()` applies it for the arms that report nodes:

- `PMIX_QUERY_ALLOCATION` lists the general pool's nodes and those of the
  caller's reservations;
- `PMIX_NUM_SLOTS` counts the same nodes, and `PMIX_QUERY_AVAILABLE_SLOTS`
  the free slots on them;
- `PMIX_QUERY_ALLOC_IDS` lists, besides the general pool, only the
  caller's reservations.

Naming another's reservation (`PMIX_ALLOC_ID`) or a node in it
(`PMIX_HOSTNAME`, `PMIX_NODEID`) is `PMIX_ERR_NO_PERMISSIONS`, as is asking
for its properties. Whether a caller may operate on a session can take a
group lookup, so `visible_build()` decides it once per session for the
query rather than once per node.

Process sets and groups are told the same way: `set_visible()` lets a caller
see one - its name, its place in the count, its members - if
`query_permitted()` lets it access the job of any member. Members are not
filtered one by one, since a shortened list would read as the whole of it.
Asking for the members of one it may not see is `PMIX_ERR_NO_PERMISSIONS`
(`test_query_visible_sets` in `test_prted.c`).

**Process sets.** `prte_pmix_server_globals.psets` holds every set, on every
daemon. One named at launch has the job it is part of in `jdata`; one defined
at run time with `PMIX_JOB_CTRL_DEFINE_PSET` has none, only its members.
- **The master decides.** Only it holds every name in use, so `change_pset()`
  relays the request there (`PRTE_PMIX_PSET`), as a daemon does an allocation
  request, and `prte_pmix_server_pset_request()` judges it. A definition is
  held to `targets_permitted()` and to a free name; a deletion to the same
  access to the jobs of all the members, whoever defined the set and however.
- **The master changes its own record first, then the rest follow.** It does
  so in the event that judged the request, so the next one finds the name
  taken or free. The broadcast is delivered to the master as well, where the
  handler does nothing.
- **The answer waits for every daemon.** It goes out from
  `pset_announced()`, the completion callback of `prte_grpcomm_xcast_nb()`.
  A caller that deletes a set and defines it again relies on that: once the
  call returns, each member's own daemon has the new members.
- **Deleting a set named at launch takes `PRTE_APP_PSET_NAME` off the app**,
  on every daemon. The sets of a job are registered from that attribute, and
  a daemon that joins later is sent the job with it: left there, the set
  would come back.
- **A run-time set ends with the jobs of its members**, the last of them:
  `sets_purge()`, from `prte_pmix_server_job_departed()`, which does the same
  for groups. Until then a daemon that joins the DVM is sent it with the
  running jobs (`prte_util_pack_job_catchup()`).

`test_pset_requests` in `test_prted.c` covers the decisions, and
`test_pset_changes` in `contrib/dockerswarm/run-tests.sh` what the daemons
are told.

`PMIX_QUERY_ALLOCATION` describes each node it lists beyond its name and
slots:
- **`PMIX_TOPOLOGY_INDEX`:** its topology's slot in `prte_node_topologies`.
- **`PMIX_AVAIL_CPUSET`:** the PUs it offers, worked out afresh from that
  topology (`prte_hwloc_base_filter_cpus()`). It is deliberately not
  `node->available`, which the mappers shrink as they bind and so says what
  is free at the moment.
- **`PMIX_TOPOLOGY_DIFF`:** where the node has a `node->topodiff`, that diff
  as hwloc diff XML. Nodes of the same structure share one topology, and the
  diff is what tells them apart.

Each topology a listed node has goes once, as a `PMIX_TOPOLOGY_INFO` array
holding the topology (`PMIX_TOPOLOGY2`) and its `PMIX_TOPOLOGY_INDEX`. A
reader therefore matches topologies to nodes by the index, not by their
order, and a topology that no listed node has is not sent. They used to go
as bare `PMIX_HWLOC_XML_V2` strings in slot order, where leaving one out
would have shifted every later one onto the wrong nodes.

`PMIx_Resource_block()` reaches us through the `resource_block` upcall
(`pmix_server_resource_block_fn()` in `pmix_server_allocate.c`). A block is
the scheduler's to keep, so:
- a daemon relays the call to the master (`PRTE_PMIX_RESBLK`);
- the master passes it to the scheduler with `PMIx_Resource_block_nb()`,
  adding `PMIX_REQUESTOR` and, for a process in one of our sessions,
  `PMIX_SESSION_ID` and `PMIX_ALLOC_ID`. Those two are ours to say: the
  requester's own are dropped, since a block's name is scoped to its
  definer's session;
- without a scheduler the call is refused `PMIX_ERR_NOT_SUPPORTED`. It is
  never handed back to PMIx, which would only bring it here again.

A query naming `PMIX_QUERY_ALLOCATION` that reaches the master before the
DVM has first started (`prte_dvm_started`) is held, not answered: until
then the nodes are not all known. A system controller attaches to its
scheduler inside `pmix_server_init()`, well before the allocation is
read, and a scheduler asking at once would be told of nodes without their
slots. The held queries are answered when the DVM is first ready
(`prte_pmix_server_release_early_queries()`, from `state_dvm.c`), or
refused with `PMIX_ERR_UNREACH` if the server finalizes first.

That startup attach (`PMIX_CONNECT_TO_SCHEDULER` on `PMIx_server_init()`)
is made by PMIx, which makes the scheduler its primary server and tells us
nothing. So `pmix_server_init()` asks `PMIx_tool_get_servers()` for the
primary server right after, and records it as the scheduler, as the
tool-connected upcall does for a scheduler that attaches to us later.
Without that, the first request bound for the scheduler tried to attach
again and was refused `PMIX_ERR_EXISTS`.

`PMIX_QUERY_ALLOC_PROPERTIES` answers about one of the caller's
reservations only. Its properties are what lets a user
tell its allocations apart and clean them up: besides
`PMIX_ALLOC_RELEASABLE`, `PMIX_ALLOC_SEQUENCE` and `PMIX_ALLOC_STATUS` -
`PMIX_OPERATION_IN_PROGRESS` for an allocation a scheduler has queued and
not granted (`PRTE_SESSION_FLAG_PENDING`, which `PMIX_QUERY_ALLOC_IDS`
lists too and which is not releasable), `PMIX_SUCCESS` once granted -
`PMIX_ALLOC_GRANT_TIME` where known (`session->granted`, set by `ras/slurm`
for an extend) and `PMIX_ALLOC_SUBMIT_TIME` beside it (`session->submitted`,
when the master received the request), the
`PMIX_ALLOC_REQ_ID` it was requested under, the process that requested it
(`PMIX_REQUESTOR`, from `session->requested_by`) and that process's
`PMIX_CMD_LINE` (`session->requested_cmd`, recorded at the request since
the requester's job may since have ended), and its owner's `PMIX_USERID`
and `PMIX_GRPID`. Each is returned only where it is known: a tool's command
line is whatever it sent when it connected, and may be absent.

### Resource usage is asked of the monitor path

`PMIX_QUERY_NODE_RESOURCE_USAGE` and `PMIX_QUERY_PROC_RESOURCE_USAGE` are the
only keys whose answer is not in this process: PMIx samples usage, on the node
in question. The arms work out the nodes or processes meant, and
`usage_request()` has `PMIx_Process_monitor_nb()` ask for them with
`PMIX_MONITOR_PROXY` naming the caller, so PMIx and `pmix_server_monitor.c`
judge the request as the caller's own.

- **The master answers them all.** Both arms start with
  `visible_alloc_nodes()`, which defers on a daemon.
- **`_query()` returns before the answer is in.** It leaves the caddy and the
  results with a `prte_usage_query_t`, and the last request to be answered
  calls `query_complete()`. If another key fails meanwhile the query completes
  at once, `cd` stays NULL there, and the late answers are dropped.
- **The usage of one named node or process is the value of the key itself.** A
  query that names none gets an array with an entry for each.
- **Some of the nodes or processes missing is `PMIX_QUERY_PARTIAL_SUCCESS`**,
  which `pmix_server_query_resp()` therefore passes on: every key has a
  result, so counting them would call it a success.
- A process is named by `PMIX_PROCID`, or `PMIX_NSPACE` and `PMIX_RANK`; no
  rank is all of them, and a node then limits it to those on that node. A node
  is named by `PMIX_HOSTNAME` or `PMIX_NODEID`; none is the nodes of the job.

### An unknown namespace is not always a client error

The `PMIX_NSPACE` qualifier is validated by walking `prte_job_data`, and off
the master that table holds only the jobs this daemon hosts part of. So "I
have never heard of this namespace" from a prted is a statement about the
daemon, not about the DVM — the same fact the proc-table arm is built on.
Refusing it there with `PMIX_ERR_BAD_PARAM` made the answer to a query
depend on which node the client happened to land on, and did it *before*
any key could reach the deferral that exists for exactly this: the query is
instead marked to defer wholesale, every key goes to the master, and the
master — which has heard of every job — decides. On the master the refusal
is the truth and stands.

**`PMIX_GROUP_ID` deliberately does not do the same**, and that is worth
knowing before someone makes them symmetrical. A group is appended to
`prte_pmix_server_globals.groups` by `grp_release_complete()` on each daemon
that took part in constructing it, so a daemon hosting no member never
learns of it — **including the master**. There is no authority to defer to,
and the local list is the whole of the answer available. (The master does
keep a record of every group it forms, `prte_grpcomm_globals.live_groups`,
but only to refuse a construct of a taken ID - see `src/grpcomm/AGENTS.md`;
it is not the registry queries read.)

A record goes with a destruct, or when the last job with a member in the group
ends: nothing obliges a job to destruct its groups, so
`prte_pmix_server_job_departed()` drops every group with no member job left -
the rule by which the master frees the group's ID. Until then the group stays,
however many of its other jobs have gone.

### A proc table is sized by a span, not by a count

`jdata->num_procs` is the vpid **span**: `plm_base_setup_virtual_machine()`
grows it to cover the highest vpid handed out, and a bootstrap DVM takes
each daemon's vpid from its node's pool index, which is not consecutive. A
job caught part-way through mapping has holes for the same reason. So the
`PMIX_PROC_INFO` array both proc-table arms allocate at that size is filled
only at the indices that hold a proc, and the entries left over are
zero-constructed — an empty nspace at rank 0, pid 0, state 0 — which a
client cannot tell from a real proc. Report the count actually filled.

Shrinking `dry.size` to that count is also the only thing that has to be
watched on the way out: PMIx will not copy a zero-length array, and
`PMIx_Data_array_destruct()` frees nothing at all when it is told the size
is zero — so "none were filled" has to answer, and free, on its own rather
than fall through as an empty array.

### hwloc's buffers are hwloc's to free

Three arms export this node's or a cached topology with
`hwloc_topology_export_xmlbuffer()`. Where hwloc was built against libxml2
and nolibxml export is not forced, that buffer comes from libxml2's
allocator — which an application may replace through `xmlMemSetup()` — and
only hwloc knows which of its two exporters produced it. Release it with
`hwloc_free_xmlbuffer()`, never `free()`.

### Two things here that look like rule violations and are not

- **`qrel()` does not thread-shift**, although it is a release callback
  handed to PMIx. PMIx invokes a `pmix_release_cbfunc_t` synchronously from
  the completion callback it was passed alongside — `finalstep()` in
  `src/common/pmix_query.c` — so it runs on whichever thread called
  `cd->infocbfunc`, and both callers of `query_complete()` are already on
  the PRRTE progress thread. Contrast `prte_pmix_server_req_release()`,
  which *does* shift, because it touches `local_reqs`.
- **The server-URI arm blocks in `PMIx_Get` on the progress thread**, and
  says in a comment that it may. The reason it may is not that the key is
  local: it is that a PMIx *server's* own get never leaves the process at
  all (`pmix_client_get.c` answers `PMIX_ERR_NOT_FOUND` rather than going up
  to a host or over a socket once it has missed in both hash tables). So the
  PMIx progress thread completes it without ever needing this one, and there
  is no cycle to deadlock on. A get that could reach a host upcall would
  deadlock, because that upcall thread-shifts onto the base we are parked on.

---

## Info-array expansion

### A daemon must not answer out of state it does not have

A prted holds the *identity* half of the DVM's node table and nothing
else. The nidmap ships node names, aliases, daemon vpids and pool slots
(see [`src/util/nidmap.c`](../../util/nidmap.c)) — never `slots`,
`slots_max`, `slots_inuse` or node `state`, because every writer of those
runs only on the master: the `ras` components, the hostfile and
`dash_host` parsers, `plm_base_setup_virtual_machine()`. `prte_sessions`
on a prted likewise holds the default session and nothing more. An arm
that reads either on a daemon gets a default-constructed **zero, returned
as `PMIX_SUCCESS`** — a wrong answer no caller can tell from a right one.
The rank that happens to land on the master gets the truth; every other
rank gets nothing, silently.

The **job** table is stale in the same way, in one place. A daemon does
hold a `prte_proc_t` for every proc of every job it hosts part of — the
launch message ships the whole array — but it advances `pid`, `state` and
`exit_code` for its own local children and for nothing else. No message
carries a peer daemon's proc states back down the tree, because no daemon
needs them: the hosting daemon reports them *up*, to the master, in
`PRTE_PLM_UPDATE_PROC_STATE`. So an entry for a proc on another node
keeps the state the launch message shipped for the life of the DVM.
`PMIX_QUERY_PROC_TABLE` answered locally therefore reported every
off-node rank as `PMIX_PROC_STATE_LAUNCH_UNDERWAY` — the conversion of
`PRTE_PROC_STATE_INIT` — including ranks that had exited long ago, and
that is the only signal PRRTE offers for "has this proc gone away"
(`PMIX_EVENT_PROC_TERMINATED` is not implemented). A client co-located
with the master saw the truth; every other client did not.

So such an arm does not read that state directly. It goes through
`prte_get_allocated_nodes()`, `prte_get_allocation_session()`,
`prte_get_allocation_sessions()` or `prte_get_proc_runtime_state()`
([`src/runtime/prte_globals.c`](../../runtime/prte_globals.c)), which
succeed where the answer is authoritative — on the master, and for
`prte_get_proc_runtime_state()` also on the daemon hosting that
particular proc — and return `PRTE_ERR_NOT_AUTHORITATIVE` where it is
not. An arm that gets that back jumps to the `defer:` label at the foot
of the key loop; at `done:` the deferred keys go to the master on
`PRTE_RML_TAG_QUERY`, and its reply is merged into the results gathered
locally, so the client sees one answer covering every key it asked for.

The proc-table arm defers on the *first* proc it does not host, having
destructed the array it had begun to fill: the table is one answer, and
half of it from here and half from the master would be a table whose
entries disagree about what "now" means. `PMIX_QUERY_LOCAL_PROC_TABLE`
reads the same fields and never defers, because it visits only procs
flagged `PRTE_PROC_FLAG_LOCAL` — which is exactly the condition under
which the accessor succeeds. It must not defer: relaying it would answer
about the *master's* local procs.

That arm also defers when it has never heard of the job at all. The launch
message reaches every daemon, and each keeps the job until the DVM says it
is over - but a tool's job lives only on the master and the daemon the tool
attached to, and a daemon may not have processed a launch yet, or joined
after it. So "no such job" from a prted is a statement about that daemon,
not about the DVM — the master has heard of all of them. The local arm keeps answering
`PMIX_ERR_NOT_FOUND` there, because for it that is the truth.

**The decision is made by the read, never by a list of keys.** Which keys
need the master is not knowable in advance, and a written-down list goes
stale the first time someone adds one — silently, because the stale case
returns a plausible zero rather than failing. Which *reads* cannot be
satisfied locally is exactly the four accessors above, and that is
enforced where it is used. A key added tomorrow that reads capacity, or
that reports whether a proc is still alive, is relayed with no edit here;
one that reads only what the nidmap and the launch message already
deliver stays local with no edit either.
[`test/unit/check_query_authority.py`](../../../test/unit/check_query_authority.py)
fails `make check` if this file reaches that state any other way — it
keys off `->pid`, `->exit_code` and `prte_pmix_convert_state()` for the
proc half, because `->state` alone cannot be told from a node's.

Deferral is per **key**, not per query and not per request, because the
things a daemon must answer for *itself* can arrive in the same
`PMIx_Query_info` as a key only the master can answer: `PMIX_HWLOC_XML_V1`
and `_V2` export this node's topology, `PMIX_SERVER_URI` is this daemon's
own URI (for all of them another node's is refused with
`PMIX_ERR_NOT_SUPPORTED`), and `PMIX_QUERY_LOCAL_PROC_TABLE` means the procs
this daemon is hosting. Relaying a whole query would answer those about
the master.

The master answers with the same `_query()`: `pmix_server_query_request()`
rebuilds a caddy and posts it, and there nothing defers, so it completes
locally. The relay uses the tracker pattern described under
[The relay pattern](#the-relay-pattern), and carries the *original*
requestor so the master defaults the query to the right job rather than to
the asking daemon. `contrib/dockerswarm`'s `slotinfo` client is the
regression test: on one node every rank is on the master, and the bug
cannot be seen at all. Its `proctable departed` mode is the same test for
the proc half — some of the job leaves, and the querier is placed once on
a non-master node and once on the master, because the master's answer was
right all along and a case that asks only one of them cannot tell a fix
from a daemon that stopped answering.


Several relays add an entry (usually `PMIX_REQUESTOR`) to an info array
before passing it on. The idiom is three steps and all three are
required:

```c
PMIX_INFO_CREATE(xfer, ninfo + 1);          /* 1. allocate one extra    */
for (n = 0; n < ninfo; n++) {
    PMIX_INFO_XFER(&xfer[n], &info[n]);
}
PMIX_INFO_LOAD(&xfer[ninfo], PMIX_REQUESTOR, &proc, PMIX_PROC);
++ninfo;                                     /* 2. count the new entry  */
req->copy = true;                            /* 3. record who frees it  */
```

Skipping (2) is the classic failure: the added entry is never sent
downstream (defeating the point of adding it) and the destructor frees
one element short. Worse, if the "empty" case sets `ninfo = 1` *and*
allocates one element, the `PMIX_INFO_LOAD` writes past the end of the
array. `pmix_server_sched()` in `pmix_server.c` shipped that
out-of-bounds write; `pass_request()` in `pmix_server_session.c` has
always had it right and is the model.

---

## Directive translation (`pmix_server_dyn.c`)

`prte_pmix_xfer_job_info()` and `prte_pmix_xfer_app()` are the two
biggest `if`/`else if` chains in the tree: they map PMIx spawn directives
onto PRRTE job and app attributes. Notes for extending them:

- **Both return PRRTE codes**, not PMIx status. Their callers convert.
- **The final `else` is not an error.** An unrecognized job-level key is
  cached via `pmix_server_cache_job_info()` for delivery at nspace
  registration, so that an attribute PRRTE knows nothing about still
  reaches the application. Keep that fallback.
- **A conflicting policy is an error, never an overwrite.** `PMIX_MAPBY`
  and `PMIX_PPR` are two spellings of the same thing, so giving both is
  refused; likewise a second `RANKBY`/`BINDTO`.
- **`prte_pmix_xfer_app()` does not own `jdata`.** Its caller constructed
  the job and will dispose of it on an error return; releasing it here
  hands the caller a dangling pointer. (It used to do this on a `getcwd`
  failure.)
- **A directive the mapper must read has to be `PRTE_ATTR_GLOBAL`.** The
  mapper sees an unpacked *copy* of the job, and only global attributes
  survive the pack. This is why every `prte_set_attribute` in these
  functions passes `PRTE_ATTR_GLOBAL`.
- **Watch for shadowed branches.** The chain is long enough that a key
  handled early makes a later `else if` on the same key dead code —
  `PMIX_TIMEOUT` was matched by the `SPAWN_TIMEOUT` branch and its own
  branch was unreachable.
- **A value the branch *parses* has to be checked; one it merely passes on
  does not.** `PMIX_INFO_LOAD(&i, KEY, NULL, PMIX_STRING)` is ordinary,
  legal PMIx — `pmix_bfrops_base_value_load()` zeroes the union for a NULL
  `data`, so the info arrives as a `PMIX_STRING` whose `data.string` is
  NULL, and PMIx's own `PMIX_INFO_TRUE` handles that case deliberately.
  The many branches that hand the pointer straight to `prte_set_attribute`
  or to a policy setter are safe, because those all test for NULL. The
  branches that read it are not, and four of them faulted: `PMIX_STDIN_TGT`
  (`strcmp`), `PMIX_PARENT_ID` (`PMIX_XFER_PROCID` on a NULL proc),
  `PMIX_WDIR` (`pmix_path_is_absolute` dereferences its argument
  immediately), and both timeout keys — `PMIX_CONVERT_TIME` indexes
  `tmp[sz-1]` without checking that the split produced anything, so a NULL
  string faults *inside PMIx*. Each of these faulted the daemon the spawn
  request arrived at, which is why `test_xfer_job_info` now pins each of
  them.
- **...and one that cannot be read is refused, not read as something else.**
  `strtoul()` makes rank 0 of any word, and `PMIX_CONVERT_TIME` makes no limit
  at all of a time that is not a number. `PMIX_STDIN_TGT` must be "all",
  "none" or a whole rank; a time string must pass
  `prte_pmix_server_time_readable()`; a per-app `PMIX_PPR` must hold a count
  and an object, with or without the leading "ppr". Each reports
  `spawn-value-unreadable`.
- **Read a number with `PMIx_Value_get_number()`, never off a fixed union
  member.** `u16 = info->value.data.uint32` reads four bytes of a union the
  caller may have filled with two, which the truncation back to `uint16_t`
  rescues on a little-endian machine and does not on a big-endian one. The
  function converts from whatever integer type the caller actually used,
  refuses a value the destination cannot hold without changing sign or
  losing precision, and says so in its status — which is also the only way
  a non-numeric value
  gets refused rather than silently becoming a count.
- **`pmix_getcwd()` answers in PMIx statuses.** It looks like one more
  PRRTE-shaped `int` helper and it is not — it returns `PMIX_ERR_BAD_PARAM`
  and `PMIX_ERR_IN_ERRNO`. `prte_pmix_xfer_app()` returned one of those to
  a caller reading PRRTE codes, which then ran it through
  `prte_pmix_convert_rc()` — the PRRTE→PMIx direction — and the client got
  a bare `PMIX_ERROR`. The same trap is in `spawn()`, where `rc` carried a
  `PMIx_Data_pack` status on one path and a `prte_job_pack`/RML code on the
  others while one `goto callback` converted them all the same way; the two
  spaces live in separate variables there now.

---

### A directive's value has the type its key implies only once it is checked

PMIx carries a `pmix_value_t` with whatever type the caller gave it and
does not check that type against the key. A branch that reads
`value.data.string`, `.proc`, `.envar` or `.darray` out of a value of some
other type takes an integer as an address. So `prte_pmix_xfer_job_info()`
and `prte_pmix_xfer_app()` check each directive against
`job_directive_types[]` / `app_directive_types[]` before any branch runs
(`directive_check()`), refusing the spawn with `spawn-directive-type` when the
type is wrong - and, for an array, its element type.

- **A branch that reads a pointer member belongs in the table.** Numbers
  read through `PMIx_Value_get_number()` and flags read through
  `PMIX_INFO_TRUE()` check the type themselves and need no entry; a branch
  that accepts more than one type (`PMIX_SPAWN_TARGET`, `PMIX_SPAWN_ALLOC`,
  the timeouts) checks it in the branch, and must not be listed.
- **An empty value is the branch's to judge.** The table checks the type,
  not presence: a NULL string or proc is what a value loaded with nothing
  arrives as, and a branch that only hands the value onward
  (`PMIX_ALLOC_ID`) accepts it, while one that reads it refuses it itself.
- The same rule applies everywhere a client's or tool's value is read:
  `PMIX_PERSONALITY` in `interim()`, `PMIX_NSPACE`/`PMIX_HOSTNAME`/
  `PMIX_CMD_LINE` at tool connection, `PMIX_REQUIRED_KEY` in the direct
  modex, and the allocation-timeout event's keys all check the type before
  reading.

## Connected assemblages (`pmix_server_connect.c`)

**The endpoint entries are checked both where they enter and where they
are used.** A connect's fence carries every `PMIX_PROC_INFO_ARRAY` and
`PMIX_JOB_INFO_ARRAY` entry of its info (`pmix_server_connect_fn()` in
`pmix_server_dyn.c`), and when the connect asks for data to be collected
(`PMIX_COLLECT_DATA`, which is the caller's own directive) every
participating daemon hands each entry to `PMIx_server_register_nspace()` as
an update to the namespace its first element names (`connect_release()`).
The update is marked with `PMIX_NSPACE_UPDATE` when PMIx has
`PMIX_CAP_NSPACE_UPDATE` (`PRTE_PMIX_NSPACE_UPDATE`), and with a negative
`nlocalprocs` when it does not. Either way the count is negative: with the
attribute a count of zero or more is this node's new number of the job's
processes, and a connect moves none, so `0` would take the job's
unregistered ranks out of the count.
The PMIx server builds those entries, and drops any a client passed under
those keys among its connect directives - but the blob every daemon
registers is every daemon's contribution. Both ends therefore go through
`prte_pmix_server_connect_endpt_check()`: a data array of info, at least one
element, the first a `PMIX_PROCID` naming a real process (or a
`PMIX_NSPACE`) that is a participant of this connect, and no other
identifier in it that disagrees - no `PMIX_RANK`, `PMIX_PROCID` or
`PMIX_NSPACE` naming anything else. That last part matters because PMIx
files a process entry under a `PMIX_RANK` found anywhere in it, ahead of
its `PMIX_PROCID` (`pmix_gds_base_proc_array_id()`), so the element judged
must be the only one that counts. The contributing daemon refuses the
connect on an entry that fails; the releasing daemon drops it, since by
then the connect has completed. Without the check, the first element was
dereferenced as whatever type was expected, and an entry naming a
non-participant was registered against that namespace.

`PMIx_Connect` is not a communication operation — the fence it runs is a
means, not the point. What it asks for is that the host **treat the
participants as one application for fault purposes**, and the concrete
obligation that creates is one event: a member that terminates, or calls
`PMIx_Finalize`, without first calling `PMIx_Disconnect` owes the rest of
the assemblage a `PMIX_ERR_PROC_TERM_WO_SYNC`. A connect never followed by a
disconnect is therefore not an untidy loose end; it is the case the event
exists for.

Keeping that promise needs the membership, and where it is held is the whole
design:

- **The DVM master holds it, alone.** It is the one process that learns of
  every proc termination in the DVM — including the procs of a node whose
  daemon has died, which is exactly when an assemblage most wants telling,
  and exactly when a record kept on that daemon would have died with it.
- **The master records it where the connect's fence converges**
  (`tree_gather_answer()` in `grpcomm`, for a fence whose purpose is
  `PRTE_GRPCOMM_FENCE_FOR_CONNECT`), and drops it where a disconnect's does.
  That point sees each operation complete exactly once, whichever daemons
  host its participants, and only on success - so a connect that failed is
  never recorded, and the record exists before any participant is released.
  Each participating daemon used to report the outcome instead, and the
  master took the first report; that could not tell N daemons reporting one
  connect from one set of procs connecting N times.
- **A record counts the connects that made it** (`refs`). Two connects over
  the same membership - two `MPI_Comm_connect`/`accept` pairs between the
  same jobs - are two intercommunicators the application disconnects one at
  a time, so the first disconnect must not end the second. A disconnect
  covering a record ends one of its connects.
- **Termination is noticed in one place**: the `PRTE_PROC_STATE_TERMINATED`
  arm of `prte_state_base_track_procs()`, behind the `PRTE_PROC_FLAG_RECORDED`
  guard that makes it exactly once per proc. Every death reaches it, whether
  the proc exited, failed, or was force-marked terminated by the errmgr
  because its daemon is gone.
- **A member entry may be a wildcard rank**, and usually is — a connect
  between two jobs is written `{A/WILDCARD, B/WILDCARD}`. It stands for
  every proc of that namespace both when matching a departure and when
  addressing the event, where `PMIX_EVENT_CUSTOM_RANGE` carries the member
  array as-is and PMIx's own `PMIX_CHECK_PROCID` does the covering.
- **Matching a *set* is literal, though.** Two assemblages are the same one
  if they name the same participants, order disregarded; but `A/0` and
  `A/WILDCARD` are different participants, because PMIx will not pair a
  connect expressed one way with a connect expressed the other. A disconnect
  naming a set that was never recorded must fail to find it rather than drop
  somebody else's.
- **A departure or a failure reads a collapsed copy.** Each record also keeps
  `collapsed`: its members with every wholly listed job rewritten to
  `A/WILDCARD` (`collapse_whole_jobs()`). Each departure merges and
  broadcasts the memberships covering it, and a client may name a job by
  listing its ranks (Open MPI does, from any communicator but
  `MPI_COMM_WORLD`), so reading the collapsed copy keeps that to a handful of
  entries per record instead of every rank.
  Matching a connect or a disconnect still reads the members as named.
  PRRTE grows an allocation, never a job, so a job's table is complete
  once it is mapped, and a terminated proc is never relaunched, so "wholly
  listed" means every proc whose termination is not yet recorded
  (`PRTE_PROC_FLAG_RECORDED`, not the state, which the errmgr writes first):
  the survivors of a job some procs have left collapse too. The two kinds of namespace that do gain
  ranks later -
  a tool's, as further tool processes attach, and the daemons', on a grow -
  are never collapsed: their wildcard would cover ranks the list never
  named.
- **A record outlives one member's job, but not the last but one.** While
  two or more of its jobs remain they are still connected to each other and
  still owed an event apiece. Once a record that named several jobs is down
  to one, it is dropped (`prte_pmix_server_connection_purge()`, from
  `prte_pmix_server_job_departed()`): kept, it would announce each of that
  job's procs to the rest of its own job, which is how a spawning parent's
  ranks went on broadcasting their exits after the children had gone. A
  record that only ever named one job lasts until that job has gone.
  Otherwise a record is dropped only by a disconnect.

Two things follow from that record, and they are the rest of the definition:

- **A spawn connects the child to the parent process** (`connection_spawned()`,
  from `prte_plm_base_spawn_response()`), because the PMIx definition makes
  that the default for `PMIx_Spawn`. Which launches have a parent process at
  all is the delicate part: `jdata->originator` does *not* answer it, since
  `plm_base_receive` overwrites it with the daemon that relayed the request.
  `PRTE_JOB_LAUNCH_PROXY` survives from the requestor's own daemon and is the
  process that actually asked — screened against our own namespace (a
  prterun-style launch records the daemon) and against `PRTE_JOB_FLAG_TOOL`
  (a `prun` records its own tool procID, and a tool is not a member of a job).
  `PMIX_SPAWN_CHILD_SEP` opts out.

  **The same screen governs `PMIX_PARENT_ID`** (`register_nspace()`), and for
  the same reason: an app reads that key to ask "was I spawned by another
  application process?". Publishing the launch proxy unscreened answers *yes*
  to every ordinary `prun ./app`, so a program that branches on it — a spawned
  child doing one thing and its parent another, which is what the key is for —
  runs the wrong half of itself. That was live: the daemon screen was there
  and the tool screen was not, and the swarm's `connect:` cases (whose client
  detects its role exactly that way) all failed on it, every one of them with
  the parent calling itself the child.
- **A failure that terminates one member's job terminates the assemblage**
  (`connection_job_failed()`, from `_terminate_job()` in `errmgr/dvm` — the
  one place every failure-driven teardown goes through), each such job
  announced with `PMIX_ERR_JOB_TERM_WO_SYNC` and explained to the user with
  the `connected-term` help topic. `pmix_terminate_connected=0` turns it off.
  The assemblage is marked `terminating` as it goes, so the failures its own
  teardown produces do not drive it again.

  **A recoverable or continuous member is spared.** PMIx terminates an
  assemblage as one application only "in the absence of any application
  directives", and `PRTE_JOB_RECOVERABLE`/`PRTE_JOB_CONTINUOUS` are such
  directives: the job said it survives the loss of a process. The sweep does
  not kill it, does not condemn anything through it, and leaves its
  assemblage unmarked so it still hears the departures. Each job the sweep
  does condemn has its departures held (`connection_teardown()`), so a spared
  member hears of it once, as `<nspace>:WILDCARD`, when it ends.

  **A spawned job takes its parent's error handling** (`inherit_error_handling()`
  in `pmix_server_dyn.c`): recoverable, continuous and notify-errors, ahead of
  the site defaults - as one choice, so a spawn that sets any of the three
  gets none of the parent's (mixing them made notify-errors without
  recoverable, which `prte_state_base_set_runtime_options()` refuses). Without it, a parent
  started with `--with-ft ulfm` spawned a child that was not recoverable; the
  child's first failure terminated the child job, and through the sweep above,
  the parent. "Has a parent" is `prte_pmix_server_spawn_parent()`, the same
  screen `connection_spawned()` uses. The site defaults are therefore filled in
  (`set_default_rto`) *after* the spawn's job info is read and its parent
  settled, not before - an explicit spawn directive wins, then the parent, then
  the default.

  **That termination is transitive, and has to be.** Killing a job because a
  job it was connected to failed is itself the loss of that job, so whatever
  *it* was connected to has lost a member too. The case is ordinary rather
  than exotic, because a spawn connects the child to the parent **process**: a
  parent that spawns two children sits in `{parent, A}` and `{parent, B}`, and
  neither assemblage names the other. Sweeping only the assemblages that name
  A takes the parent down and stops — leaving B running with nothing left to
  talk to, and the DVM waiting forever on a job that will never end. The
  symptom is not an untidy exit but a **hang**: `prterun` does not return
  while a job it launched is alive, which is how an `MPI_Comm_spawn` test
  whose child aborts wedges an entire CI run instead of merely failing it.
  So the sweep runs to a fixed point over the `condemned` set, each pass
  seeing the jobs the pass before it condemned; `terminating` is what bounds
  it, since an assemblage is marked as it is swept and never revisited.

  The closure extends **only through jobs the sweep is itself taking down**.
  A member that is already gone, or already flagged `PRTE_JOB_FLAG_ABORTED`,
  is skipped and deliberately not added to `condemned`: a job that ended on
  its own terms notified its assemblages when it went and killed nobody, and
  reading it as a failure now would reach through a job that is no longer
  there to take down peers that survived it.

  `connector --siblings` in [`contrib/dockerswarm`](../../../contrib/dockerswarm/)
  is the multi-node case, and `test_connection_fate_sharing()` in
  [`test/unit/prted/`](../../../test/unit/prted/) the offline one; both fail
  against a one-step sweep.

**Dissolving is more generous than recording, deliberately.** Recording
compares memberships exactly; a disconnect dissolves any assemblage all of
whose members it *names*, wildcards covering ranks. That asymmetry is what
lets an application out of the assemblage a spawn created for it: the spawn
connects the child to the parent **process**, while an application that wants
out disconnects the two **jobs** — the shape `MPI_Comm_disconnect` has — and
under an exact-set rule that request would match nothing and the implicit
assemblage could never be left. It cannot dissolve anything by accident: a
request only covers a member it names, and a wildcard member is covered only
by a wildcard.

A proc in more than one assemblage — a spawned child that also connects
explicitly — produces **one** announcement, addressed to the union of the
memberships, not one per assemblage. And departures are **not announced one
proc at a time**: each event is a DVM-wide xcast (`notify_assemblage()`
broadcasts to every daemon and lets PMIx's custom range decide who hears it),
and an `MPI_Comm_spawn`ed job of N ranks ends without disconnecting — a child
is connected to its parent by default, and running to completion is *not* a
disconnect — so one event per departure was N broadcasts per job.
`prte_pmix_server_connection_terminated()` therefore gathers departures into
**sets** (`prte_pmix_server_departure_t`), one per job *and* audience, and
announces each set as one event:

- **The key is the audience as well as the job.** Two ranks of one job can
  belong to different assemblages, and an event goes to everyone in its
  range, so folding them together would tell a member about a proc it was
  never connected to. A spurious `PROC_TERM_WO_SYNC` is not harmless: an Open
  MPI process built without fault tolerance aborts on one.
- **A set is sent when the current pass of the event loop ends**
  (`schedule_flush()`), not on a timer. A daemon reports the normal ends of
  its procs in one `UPDATE_PROC_STATE` per job, and the master activates a
  termination for each proc in it back to back, so an event activated by the
  first runs after the last: one report becomes one event per audience, with
  no added delay. Abnormal ends are reported one message each and gain
  nothing here, which is what the next point is for.
- **A job the master has ordered down is held for its end.** Once
  `_terminate_job()` (through `connection_job_failed()`) or a whole-job
  `PMIx_Job_control` kill has sent the kill, every remaining departure from
  that job is known to be coming. They are held
  (`prte_pmix_server_connection_teardown()`) until the job's last proc is
  gone (`prte_pmix_server_connection_job_ended()`, from `track_procs`), and go
  as one event.
- **A set holding every proc of its job names the job**, as
  `PMIX_EVENT_AFFECTED_PROC = <nspace>/WILDCARD`. A partial set goes as a
  `PMIX_EVENT_AFFECTED_PROCS` array; repeating `PMIX_EVENT_AFFECTED_PROC`
  would not do, because PMIx keeps only the last of them. A lone departure
  looks exactly as it always has. The exit code travels only when every proc
  in the set shares it.
- **The proc whose failure brings a job down is announced by the failure,
  not by its own termination**, from `connection_job_failed()`
  (`find_culprit()`, reading `PRTE_JOB_ABORTED_PROC`). Its termination
  arrives after the teardown has begun, when it would be held or silenced
  with the rest, and the sweep's `JOB_TERM_WO_SYNC` events name the jobs it
  kills, never the one the failure began in. Who is owed it is found before
  the sweep, since the sweep marks what it condemns `terminating`.
- **Every kill is ordered before anybody hears why.** `_terminate_job()`
  kills the failed job first and calls `connection_job_failed()` after;
  the sweep orders each condemned job killed and only then sends the
  culprit and its `JOB_TERM_WO_SYNC` events. Kill and news travel down the
  same daemon tree, so news sent first can arrive first - and a process
  told its peer failed can act on it and finish the run it was to be
  stopped from finishing (the swarm's `test_connect` "a failure in one
  member terminates the assemblage" is the case that caught it).
- **A condemned assemblage is told nothing more about its procs.** Once the
  sweep has marked it `terminating`, every live member is being killed and
  has been told why; `departure_targets()` leaves it out, so the procs coming
  down with it announce themselves to nobody.

The consumer has to read the batched forms: Open MPI's fault-tolerance
handler did not, and needs the matching change to expand a wildcard and walk
the array. `test_connection_departures()` in
[`test/unit/prted/`](../../../test/unit/prted/) reads each case off the wire
through `prte_pmix_server_connection_xcast`. The registry check comes first,
so a DVM with no assemblages pays nothing at all; see
[`docs/todo.rst`](../../../docs/todo.rst) for what is left of the cost.

Note what this depends on: PMIx used to execute a connect or disconnect whose
participants were **all local** without calling the host at all, which left
PRRTE unable to see a single-node assemblage — and, worse, unable to see the
disconnect that would dissolve one it had created itself at spawn. That is
fixed in the PMIx server library (openpmix: the host is called whenever it
offers the entry point; locality alone is no longer a reason to skip it).
Against a PMIx without that fix, a single-node spawn assemblage cannot be
dissolved.

---

## Session control (`pmix_server_session.c`)

`PMIx_Session_control` is the scheduler's API for creating, operating on and
reclaiming a `prte_session_t` — PRRTE's allocation object. The whole surface
is implemented here; the user-facing description of what each directive does
(and where PRRTE deliberately deviates) is
[`docs/how-things-work/schedulers/session_control.rst`](../../../docs/how-things-work/schedulers/session_control.rst).
The parts that matter when editing this file:

- **Who decides.** A request from the scheduler is a directive *to* this DVM
  and is executed here. One from anybody else is forwarded to the scheduler —
  **unless there is no scheduler**, in which case the DVM master is the
  authority and answers for itself, gated on
  `prte_pmix_server_session_permitted`. That
  decision is made in **two** places, `pass_request()` here and
  `pmix_server_sched()` in `pmix_server.c` (the relay from a peer daemon), and
  they must agree: otherwise the same request is served or refused depending
  on which daemon the caller happened to attach to. Both forward it with
  `prte_pmix_server_session_to_scheduler()`, so the scheduler is told the same
  about the requester either way (`test_relayed_session_ctrl`).
- **Parse first, act second.** `parse_directives()` walks the whole array and
  records; nothing acts during the walk. An info array has no defined order,
  and the previous single-pass version mis-handled an `INSTANTIATE` that
  arrived *before* its `SESSION_JOB` — the job was built but never attached to
  the session. Operations are alternatives, not a program: more than one is
  `PMIX_ERR_BAD_PARAM`.
- **An unrecognized directive is not an error.** A request may be addressed at
  more than one kind of RTE. Refuse only what PRRTE is being asked to do and
  cannot (`PROVISION_*`, anything asking it to *choose* machines).
- **Every value in the request is the caller's own, and this upcall is
  reachable by any application process or tool attached to any daemon.** It is
  the same unchecked-input rule as `_toolconn()` and `process_job_ctrl()` under
  "The relay pattern", in another place, and the strings are the fault version
  of it: `PMIX_SESSION_CTRL_ID`, `PMIX_ALLOC_ID`, `PMIX_ALLOC_REQ_ID`,
  `PMIX_ALLOC_TIME`, `PMIX_PERSONALITY` and `PMIX_NSPACE` all go on to a
  `strdup`, a `strlen` or a parser, so a mistyped one faulted the daemon
  while the request was being parsed. `get_string_directive()` is the one
  place they are read; keep it that way. `PMIX_ALLOC_INHERITANCE` is the quiet
  half of the same rule — it decides whether the session's nodes are handed
  *away* to the scheduler, so it is read with `PMIx_Value_get_number()`,
  naming `PMIX_ALLOC_INHERIT`, rather than off a fixed union member. PMIx
  accepts that value under the attribute's own type and as a plain integer
  of any width that can hold it, so a host need not care which spelling the
  caller chose. And a `PMIX_NSPACE` must name something: an
  empty one is PMIx's wildcard, so it selects every job in the session instead
  of none.
- **`set_response()` may run only ONCE per parsed request.** It frees the info
  array the request arrived with, and every string the parsed `prte_sessctrl_t`
  holds points into that array — so a second call reads the copy the first
  released. `apply_to_all()` used to call it once per session and did exactly
  that; it now builds the answer once, after the loop, naming no session
  (a request addressed to all of them has no one session to report). For the
  same reason `set_response()` replaces the request's array even when it has
  nothing to say: leaving the old one there answers the caller with its own
  directives echoed back as results.
- **`answer_request()` owns the completion for both callers**, because they
  answer through different callbacks: a local client's answer goes to PMIx's
  own callback (synchronous), a relayed one to `send_alloc_resp` (which
  thread-shifts and packs later). A response array this file built is
  therefore **detached** from the request and handed over with its own release
  callback — tying it to the request instead would free it under the deferred
  half. The same detach is why `local_index` is invalidated after the slot is
  cleared: `_send_alloc_resp` clears it again from the other side, by which
  time the index may belong to somebody else.
- **A deferred answer returns `PMIX_OPERATION_IN_PROGRESS`.** Only an
  instantiation that launches apps does this — the answer carries the launched
  nspace, so it waits for the launch. Everything else answers inline.
- **The relayed path must be thread-shifted, and must arrive holding an extra
  reference.** `pmix_server_sched()` is an RML *receive* callback, and serving
  a session control drives the PLM and xcasts daemon commands — re-entering
  the RML from inside its own dispatch. Post an event (the allocation branch
  of that same handler already does). And `_send_alloc_resp` releases the
  request **twice** — explicitly, and again through its caddy's destructor —
  so the request has to be handed over with the `PMIX_RETAIN` the allocation
  branch takes. Without it the last release runs the destructor while the
  object lock is held and the master deadlocks against itself
  (`futex_wait_queue` in `pmix_obj_update`, from `ardes`).
- **Who a session belongs to** is set once, at instantiation, as a user and
  group together. The scheduler names them with `PMIX_ALLOC_UID`/`_GID`, and
  must: an instantiation from the scheduler without them is
  `PMIX_ERR_BAD_PARAM`. Only the scheduler (`from_scheduler()`) may name
  them - from anyone else they are `PMIX_ERR_NO_PERMISSIONS`, since they
  would be a request to own a session as someone else. A session made with
  no scheduler attached is the requester's, as PMIx identified it
  (`prte_pmix_server_requester_uid()`/`_gid()`). `PMIX_USERID` cannot carry
  the scheduler's choice: PMIx stamps it with the caller's own identity. Nor
  can `PMIX_REQUESTOR`, which names whom to notify, not whom the session is
  for. The session's apps are the owner's too: `build_session_job()` puts
  the owner on the job as `PRTE_JOB_OWNER_UID`/`_GID`, which the launch
  path takes from a job the master built (see `src/mca/plm/base/AGENTS.md`).
- **An allocation request says whom it is for** with the same two
  attributes, and there the requester may name them: its own uid (root:
  any), and any group it is in. The RAS base settles that before a module
  sees the request (`prte_ras_base_alloc_owner()`, `src/mca/ras/AGENTS.md`).
  Group membership is `prte_pmix_server_in_group()`, which looks the
  user's groups up afresh - including our own user's, for which no record
  is kept.
- **A session created here is DETACHED by default**, unlike a reservation
  the DVM makes for itself without a scheduler, which dies with the tool
  that took it. A session is named and addressable and must outlive the
  request that created it, or its own jobs would be reclaimed the moment
  the requesting tool exited. That holds when it was made for a request
  PRRTE passed on, too (`prte_ras_base_adopt_session()`): it follows its
  owner only if the request asked for that.
- **Reclaiming a session is `reclaim_session()`, and it is not a terminate.**
  It runs when the last job of an auto-completing or terminating session
  retires (`prte_pmix_server_session_job_terminated()`, called from
  `state_dvm.c`'s `check_complete`). Whether the nodes go back to the
  *scheduler* or back to the DVM's general pool is the session's
  `PMIX_ALLOC_INHERITANCE` disposition, and the default is the general pool:
  handing them away is destructive and must be asked for. Note that
  `prte_ras_base_teardown_reservation` never shrinks the master's own daemon
  out of the DVM — a single-node DVM whose whole allocation is one session
  would otherwise terminate itself when that session ended.
- **Until the scheduler has its answer, the session is not reclaimed.** A
  session instantiated with a job is `PRTE_SESSION_FLAG_LAUNCHING` from the
  launch until `instantiate_spawn_cb()` answers the instantiation. Meanwhile
  `prte_pmix_server_session_job_terminated()` records the job's end but does
  not reclaim the session, since the scheduler would hear the session was
  complete before it heard the session existed. `instantiate_spawn_cb()`
  reclaims the session itself, after answering, if the job has gone by then.
  If the launch failed, the answer *is* the report: the scheduler takes the
  resources back on hearing it. So no `PMIX_SESSION_COMPLETE` follows the
  refusal, and with `PRTE_SESSION_FLAG_AUTO_COMPLETE` cleared the failed
  job's later retirement does not reclaim the session again. Where the
  disposition gives the nodes back to the scheduler, the refusal also has to
  wait for them: the scheduler may grant them again the moment it is
  refused, while they are still being shrunk out. So the request is parked on
  `pending_refusals`, `PRTE_SESSION_FLAG_SCHEDULER` is left set, and the
  teardown's completion report - made once the shrink campaign is done, as
  for any session - finds it there (`answer_refusal()` in
  `prte_pmix_server_session_complete()`) and gives the refusal in its place.
  Otherwise the flag is cleared and the refusal given at once. A failure
  before the launch is answered at once, at the end of
  `session_instantiate()`: nothing has grown, so nothing is shrunk.
- **The disposition is in force from the instantiation.** A scheduler that
  was asked for one passes `PMIX_ALLOC_INHERITANCE` on the
  `PMIX_SESSION_INSTANTIATE` directive, and `session_instantiate()` sets it
  then. It has to: a session made to run a job may end - by the job
  finishing, or failing to start - before the request PRRTE passed on is
  answered, and so before `prte_ras_base_adopt_session()` would set it.
- **A session's job whose requester is not connected here is a batch job.**
  A scheduler may be asked for an allocation and its job directly, by a tool
  that never connected to this DVM. `build_session_job()` tells by looking the
  requester up: every job of ours and every tool connected to any of our
  daemons has a job object on the master, where instantiation runs, and
  the scheduler's own connection does not. A batch job gets no stdin
  (`stdin_target` is `PMIX_RANK_INVALID`, so a process reading it sees end
  of file rather than waiting forever on a pipe nobody writes to), and its
  output goes to files: where the request's `PMIX_SESSION_JOB` said
  (`PMIX_OUTPUT_TO_FILE`/`_DIRECTORY`), or else to the stem
  `prte_pmix_batch_output` names (default `prte`), giving PMIx's usual
  `<stem>.<nspace>.<rank>.out`/`.err`. A relative name is taken against the
  job's working directory, or its owner's home if it has none, because the
  daemons that open the files have working directories of their own. Not
  copied to the terminal unless the request asked (`OUTPUT_NOCOPY`).
  `PRTE_JOB_FLAG_FORWARD_OUTPUT` stays set: it is what collects the output
  at all, for files as for a tool; without it the apps' output goes to
  `/dev/null`. An empty `prte_pmix_batch_output` turns the default off.
- **The completion report is accumulated, not gathered.** `PMIX_SESSION_COMPLETE`
  must carry every job's termination status, and the job objects do not survive
  to the end of the session — so each one is recorded on `session->results` as
  it retires.

---

## Servers we are a client OF, and which one is primary

A daemon is a PMIx server, but the master is also a PMIx **tool** of anything
it has to reach outside this DVM. There are two such things, and they are
reached the same way — `PMIx_tool_attach_to_server()`:

- a **scheduler**, in `prte_pmix_set_scheduler()` (`pmix_server_alloc*.c`).
  *Where* to look for it is not knowable here: the parameters that say so
  belong to `ras/pmix`, which may be a plugin, so nothing in `libprrte`
  may name its symbols. That component pushes them in at selection with
  `prte_pmix_set_scheduler_directives()` and they are held in
  `prte_pmix_server_globals` until the attach — which happens **once**,
  triggered by whichever of allocation, session control or tool connection
  needs a scheduler first, which is why they have to be recorded ahead of
  all three rather than supplied by the caller that happens to get there;
- an **external data server**, in `init_server()` (`pmix_server_pub.c`) — a
  data server living in another DVM, which the RML cannot address at all
  because it names a peer by rank in the sender's own namespace. See
  [`../../runtime/data_server/AGENTS.md`](../../runtime/data_server/AGENTS.md).

**PMIx sends a client-side call to whichever attached server is currently
primary, and only one may be primary at a time.** So *every* operation that
uses one of these connections must name its own server first:
`prte_pmix_set_primary_server()` is the single point that does it, it is a
no-op when the named server is already primary, and it must not be treated as
a once-at-startup step. This is race-free because the PMIx client calls pack
and send synchronously before returning, on the thread that just designated
the primary — so nothing can switch it out from under an in-flight request.
`PMIx_tool_set_server()` blocks until the PMIx progress thread completes it,
which is fine from the PRRTE progress thread and fatal from the PMIx one.
For the scheduler it passes the users one may run as (`PMIX_SERVER_UID`,
from `prte_pmix_server_scheduler_uid_list()`): PMIx makes a tool that
attached to us our server only if it runs as our own user or one it is told
to accept.

The flag this replaced (`scheduler_set_as_server`) recorded "the scheduler has
been made primary" once and never reconsidered — correct only for as long as
the scheduler was the sole connection.

**A failed attach to the external data server is not a state the DVM can
carry on from, and it looks exactly like one.** `init_server()` sets
`pubsub_init` before it does any work, so it runs once whatever happens, and
only the request that provoked it learns that it failed. What the *next*
request then does is the trap: the target for anything the master cannot
relay outward is the master itself, which is this daemon's own data server.
So after a failed attach the DVM went on publishing successfully into a store
no other DVM will ever look in, and answering lookups out of it — one error
message at the first request, and then a peer DVM blocked in
`MPI_Lookup_name` with nothing to connect the two. `server_init_rc` remembers
the outcome and every later request is refused with it. Anything else added
here that can fail once and be skipped forever needs the same treatment.

---

## Who may act on a job, or a session

**The rule in one place.** A request's identity is the `PMIX_USERID` and
`PMIX_GRPID` - and `PMIX_REQUESTOR_PID`, where the kernel reported one -
that PMIx put in the up-call's info: those its psec layer established for
the requester's connection, replacing anything the requester supplied, or,
from a peer running as root or as our own user, the ones that peer relays
for the process that made the request, as the server it connected to
established them. PRRTE takes that as given and judges with it; nothing
the requester writes (`PMIX_REQUESTOR`, a uid of its own) is identity. A
daemon that passes a request to the master packs the info array as PMIx
gave it, so the master reads the same values, and the RML header already
says which daemon sent it. A request naming no user is one the DVM made of
itself. Where PRRTE is itself a tool of another PMIx server (the scheduler,
an external data server), it passes the identity PMIx gave it on unchanged
(`prte_pmix_server_relay_copy()`, and `prte_ds_relay_directives()` for
the data server); the far server's PMIx keeps it if the DVM runs as root
or as the far server's own user, and stamps the DVM's otherwise. Both
relays drop `PMIX_REQUESTOR_IS_TOOL`/`_IS_CLIENT`: PMIx stamps the
requester's type only on a spawn, and neither relay carries one, so on
what they pass on the flags would be the sender's own.

Every up-call, and what it is judged by:

| Up-call | What is judged | Where |
|---|---|---|
| `spawn` | a parent named at all (refused but from ourselves), and one outside the requester's job; placing the job on a reservation, for its owner; directives naming hosts, and preloading; files it names are read and written as its owner, in a bounded child (`prte_pmix_server_work_as`) | `prte_pmix_xfer_job_info()`, `interim()` (`prte_pmix_server_parent_permitted`); `plm_base_receive.c` (`session_usable`, `grow_directive`, `foreign_directive`) |
| `allocate` | naming hosts to grow onto or activate; a release, by allocation, node or count; extending a reservation; cancelling a pending request | `prte_ras_base_modify()`, `ras_base_prepare_grow()`, `prte_ras_slurm_pending_req_permitted()` |
| `session_control` | instantiation and extension (`prte_pmix_server_dvm_permitted`); a `user@host` in a node list, refused from anyone; naming a session's owner, which only the scheduler may do; every other directive (`prte_pmix_server_session_permitted`) | `pmix_server_session.c` (`grant_permitted`) |
| `job_control` | each target, by its job's rule; untargeted signal and kill reach only permitted jobs; a DVM halt is root's and our user's | `pmix_server_job_ctrl.c` |
| `query` | a job it names; job listings, resolve and allocation ids leave out what the requester may not access | `pmix_server_queries.c` |
| `iof_pull`, `push_stdin` | the job whose output or input it is | `pmix_server_gen.c` |
| `abort` | processes outside the caller's own job, by the owner of the caller's job | `_client_abort()` |
| `notify_event` | the jobs an event is carried on to; a debugger release must reach only jobs the raiser may access | `pmix_server_notify.c` (`narrow_event`, `release_permitted`) |
| `publish`, `lookup`, `unpublish` | the item's recorded publisher, its access list, and any relay's claim; an unpublish of everything takes only the requester's own items | `src/runtime/data_server/` (`prte_data_server_owns`, `prte_ds_check_requestor`) |
| `tool_connected2` | that a user is named at all; foreign tools; the scheduler role; joining a namespace held here | `_toolconn()`, `prte_pmix_server_tool_may_join()` |
| `direct_modex` | judged by PMIx where the process is, with the requester's info relayed; what PRRTE answers itself, by the job's rule | `dmodex_req()`, `answer_from_job()` (`prte_pmix_server_data_permitted`); "Who may have a job's data", below |
| `monitor` | judged by PMIx where the process is, with the requester's info relayed | "Who may have a job's data", below |
| `fence_nb`, `connect`, `disconnect`, `group` | collectives each participant joins itself | - |
| `log`, `register_events`, `deregister_events`, `client_connected2`, `client_finalized` | concern only the caller | - |

The judgements themselves are PMIx's access rule - root, the DVM's own
user, the owner, or a member of the owner's group or access list - applied
on our side by the functions below. An up-call added to the module needs a
row here.

A job belongs to its owner, who may allow further users and groups; root and
the user this DVM runs as may act on any job. That rule is PMIx's
(`docs/security-plan.rst` in PMIx), and PRRTE applies exactly it: PMIx's
`pmix_server_access_check(user, access)` touches nothing but its arguments,
so `pmix_server_access.c` calls it on our own progress thread with **our own
copies** of what it needs. PMIx keeps its own, on its own thread - no lock,
no thread-shift, and no pointer from one side into the other.

- **Both PMIx capabilities are required.** `configure` refuses a PMIx
  without `PMIX_CAP_REQUESTER_ID` or `PMIX_CAP_ACCESS_CHECK`, so everything
  below always has the requester's identity and PMIx's rule to work with.
  Every PMIx release at the minimum version has both.
- **A job's rule** is `jdata->access` (a `pmix_access_t`, held as `void *`
  in the job object), loaded with
  `pmix_server_access_load()` from exactly the info
  `prte_pmix_server_register_nspace` hands PMIx. Every daemon registers
  every job - the launch message is xcast to all - so every daemon has it.
  Until the job is registered here, only its owner is known.
- **A user** is a `pmix_user_t` on `prte_pmix_server_globals.users`, made
  when we first meet it - a job it owns is registered, a tool of its
  connects, or it makes a request - with its groups looked up then, and
  registered with PMIx at the same moment (`PMIx_server_register_resources`
  with `PMIX_USERID`). The check looks the groups up again whenever it would
  otherwise refuse - there is no timeout. Root and our own user never get a
  record: they pass before anything is looked up, which keeps a DVM of one
  user, and prterun, exactly as before.
  The groups go to PMIx with the uid (`PMIX_GRPID` as an array), so PMIx
  looks nothing up itself.
- **Letting a user go.** Where a job ends (the three
  `PMIx_server_deregister_nspace` sites), `prte_pmix_server_access_job_done()`
  drops our record of its owner if no other job or tool of theirs is left,
  and deregisters the uid from PMIx (`PMIx_server_deregister_resources`
  with `PMIX_USERID`) so both copies stay in step.
- **Who is asking.** PMIx puts the requester's `PMIX_USERID` in the info of
  every up-call a client or tool makes (`PMIX_CAP_REQUESTER_ID`), replacing
  any it supplied. A request naming none is one we made of our own PMIx
  server - prterun forwarding its stdin or a signal - and is allowed when its
  requesting process is our own name. The up-call's `PMIX_GRPID` is
  identity too, as PMIx stamped or kept it; the group a requester chose to
  charge the work to is `PMIX_REQUESTED_GRPID`, unverified. Never use that,
  nor a `PMIX_REQUESTOR` the request carries (PMIx passes a client's own
  through), as an identity.
- **The access list** comes from `--rtos users=a:b,groups=c:d` (names
  resolved on the HNP, into a `PMIX_ACCESS_PERMISSIONS` in the job's info
  cache) and from a spawn's `PMIX_ACCESS_PERMISSIONS`, which is cached as it
  is. Both reach every daemon with the job. A spawn's own `PMIX_USERID` /
  `PMIX_GRPID` are the requester's identity and are dropped, not cached -
  cached, they reached the registration after the owner's. A job prterun
  launches itself is our user's (`plm_base_receive.c`).
- **Where it is applied:** IOF pull (a stop is always honored), stdin,
  job control (a halt of the DVM is for root and our user alone; SIGNAL and
  KILL with no targets reach only the jobs the requester may access, and do
  nothing if it has none; named targets it may not access refuse the request,
  and a KILL none of whose named targets exists is `PMIX_ERR_NOT_FOUND`),
  abort (by the owner of the calling process's job - the up-call names no
  identity - and always allowed within its own job), and queries (naming
  another job is checked; job listings and resolve leave out jobs the
  requester may not access).
  Monitoring needs nothing here: the relayed directives carry the
  requester's `PMIX_USERID`, and each node's PMIx applies the rule to it.
- **Session operations** - pause, signal, shrink, release, terminate
  (`pmix_server_session.c`, and extending a reservation in
  `ras_base_allocate.c`) - are decided by who is asking and nothing else
  (`prte_pmix_server_session_permitted`): the scheduler (which identified
  itself when it connected - matched against the requester PMIx names,
  `req->tproc`, never a `PMIX_REQUESTOR` in the request's info), root, our
  own user, or the session's owner (`session->owner_uid` - see "Session
  control" below for where it comes from). The owner's group may not: its
  members may *use* the session when the group was named for it
  (`PRTE_SESSION_FLAG_GROUP_ACCESS`; a group filled in from the requester's
  own grants nothing - see `src/runtime/AGENTS.md`), but what it holds is
  the owner's to give back or change. Placing a job on a session's nodes,
  and seeing it in a query, are using it: `prte_pmix_server_session_usable`
  and, for the job's owner, `prte_pmix_server_session_usable_uid`.
- **Creating a session** (`PMIX_SESSION_INSTANTIATE`) is a different kind of
  request: there is no session yet to be the owner of, and the new one takes
  nodes - out of the pool, or new ones the DVM grows onto - so it changes
  what the DVM consists of. That is for the scheduler, ourselves, root, our
  own user, and the users and groups the DVM was started with
  (`prte --rtos users=a:b,groups=c:d`) - `prte_pmix_server_dvm_permitted`.
  Those come from the DVM job's info cache, where `--rtos` leaves them, via
  `prte_pmix_server_access_record_dvm()` into a rule of their own
  (`prte_pmix_server_globals.dvm_access`). That rule is deliberately **not**
  the DVM job's `jdata->access`: job control judges its targets by their
  job's rule, so a user who may change the DVM would otherwise also be one
  who may signal or kill its daemons. With a scheduler attached, anyone
  else's request goes up to the scheduler and never reaches this check; the
  scheduler's answer comes back down as its own request.
- **Extending or reducing a session** (`PMIX_SESSION_EXTEND`,
  `PMIX_SESSION_REDUCE`) is held to the same rule as creating one, and that
  includes the session's owner. Extend adds nodes or time, or sets the
  limit (`PMIX_ALLOC_TIME_LIMIT`); reduce releases the nodes its
  `PMIX_SESSION_RESOURCES` names - shrunk out of the DVM and reported
  `PMIX_SESSION_RETURNED`, through `prte_ras_base_release_session_nodes()` -
  takes time off, or sets the limit. Time is changed by
  `prte_pmix_server_session_change_limit()`: added to or taken from what the
  limit has left, or set from now, and a limit taken or set to nothing ends
  the session on a fresh event. The two APIs do
  different jobs: `PMIx_Allocation_request` is how a user *asks* for
  resources - including more nodes or time for its own session - and the
  scheduler decides; `PMIx_Session_control` instantiate and extend are how
  the scheduler *tells* the DVM what it decided. They exist separately
  because the DVM may never see an allocation request's answer (it goes to
  the requester, which may be a tool the DVM knows nothing of), and because
  a scheduler may change a session for reasons no request asked for. So an
  extend is the scheduler's directive, or - with no scheduler - that of
  whoever may change the DVM. The owner's own directives (pause, resume,
  signal, terminate) are judged by `prte_pmix_server_session_permitted`.
  Both are judged in `grant_permitted()`, before the session is looked up.
- **A `user@host`** in a session's node list (`PMIX_ALLOC_NODE_LIST`, on the
  request or in `PMIX_SESSION_RESOURCES`) names an account to reach the host
  as. The DVM reaches every node as its own user and runs no daemon as
  another, so `parse_directives()` refuses it from anyone, root included
  (`ras-base:user-host`, `PMIX_ERR_BAD_PARAM`), as every host parser does.
  It is seen in the list as it will be read, after
  `prte_ras_base_parse_node_list()`, so one inside a regex counts.
- **A job's parent is the process that asked for it**, and the DVM records
  it: `interim()` makes the requester the job's originator. The parent
  decides the session the job lands in, whose allocation it draws on, the job
  it is connected to, and - through the launch proxy - the user it runs as.
  So a spawn that names one (`PMIX_PARENT_ID`) is refused with
  `PMIX_ERR_BAD_PARAM` (`spawn-parent-given`, in `prte_pmix_xfer_job_info()`)
  from every requester but the DVM's own process, which names the parent
  that spawned prterun in another DVM (`prte.c`). PRRTE does not list it
  among the spawn attributes it supports, and PMIx's `PMIx_Spawn(3)` does not
  document it as one. `prte_pmix_server_parent_permitted()` still holds a
  parent outside the requester's own job to the owner rule: ourselves, or a
  user that may act as the parent job's owner
  (`prte_pmix_server_job_owner_permitted()` - the owner, root and our own
  user, never a user the job's access list admits). A parent whose job this
  daemon does not know - a tool's job lives only on the HNP - is accepted
  only from root, our own user and ourselves.
- **The scheduler role** is claimed at tool connection
  (`PMIX_SERVER_SCHEDULER`), and is accepted only from root, our own user, or
  a user the `prte_pmix_scheduler_uids` MCA parameter names
  (`prte_pmix_server_scheduler_permitted`) - judged by the uid PMIx
  authenticated for the connection. Schedulers commonly run as a dedicated
  service user rather than root, which is what the list is for. It is a
  comma-separated list of names or numbers, looked up once when the master's
  server starts (a lookup can block, which accepting a connection on the
  progress thread must not), and a name nobody has stops the DVM starting
  (`scheduler-uid-unknown`). A tool connection whose info names no user is
  refused before this, and the caddy's `uid` starts as `PRTE_INVALID_UID`,
  never root. A scheduler that departs is forgotten
  (`prte_pmix_server_tool_departed`), so the DVM stops deferring session
  requests to it and tools may spawn into the default session again.
- **The scheduler is known by its name, so the name is its alone.** It
  attaches to the master only - `_toolconn()` refuses the role at any other
  daemon - and everything after that recognizes it by name
  (`prte_pmix_server_is_scheduler()`, compared strictly, and
  `prte_pmix_server_scheduler_nspace()`). So nothing else may hold its
  namespace: `prte_pmix_server_tool_may_join()` refuses any tool that names
  itself into it, at any rank, with `PMIX_ERR_EXISTS` - whether it attaches
  to the master or to a daemon that relays the attach, which has never seen
  the scheduler; the master names no job or tool into it
  (`prte_plm_base_next_jobid()`); and a scheduler whose namespace a job or
  tool already holds is refused. A request relayed by another daemon is never
  the scheduler's, since the scheduler attaches to the master alone, and
  `pmix_server_sched()` refuses one made in its namespace. A tool attached to
  another daemon is served nothing until the master accepts it: PMIx reads
  nothing from the tool until `_toolconn()` answers, and that daemon answers
  only when the master's reply arrives (`pmix_server_tconn_return()`, which
  takes a reply only from the master).

## Who may have a job's data

PMIx decides that itself, by the job's owner and access list, and for data
held on another node the PMIx server holding it decides (PMIx's
`docs/security-plan.rst`). PRRTE's part is to tell it who is involved:

- **The owner, at registration.** `plm_base_receive.c` puts a launched job's
  `jdata->uid`/`gid` (inherited from the tool that started it) into the
  global attributes `PRTE_JOB_OWNER_UID`/`_GID`, so every daemon has them,
  and `prte_pmix_server_register_nspace` passes them as `PMIX_USERID` and
  `PMIX_GRPID`. A job with no recorded owner registers without them, and
  PMIx falls back to the user its local clients were registered with -
  which, for a DVM run as a service account, is not the job's user.
- **The requester, on a direct modex.** PMIx names it in the `direct_modex`
  up-call's info; `dmodex_req` already relays that info to the hosting
  daemon, which passes it to `PMIx_server_dmodex_request2`
  (`PRTE_PMIX_HAVE_DMODEX_REQUEST2`) so its PMIx server can refuse a
  requester the owner has not allowed. The refusal travels back through
  `modex_resp` like any other status. Keep the info alive on the request
  until `modex_resp` fires - PMIx holds the pointer.
- **An answer PRRTE gives itself is checked by PRRTE.** PMIx checks the
  requester of a job registered with it before it asks us. For a job it does
  not hold - its registration has yet to reach it, or the job has just been
  deregistered - it sends every request up, and takes any success as leave
  for that requester to have the job's data. So
  `dmodex_req()` asks `prte_pmix_server_data_permitted()` before its
  `PMIx_Get` and before deriving a placement key, and `answer_from_job()`
  asks it on the hosting daemon. That has three answers:
  `PMIX_ERR_NOT_AVAILABLE` means the job is not registered here yet, so its
  access list is not known. The asking daemon then answers nothing itself
  and lets the hosting daemon decide; the hosting daemon holds the request
  on its retry timer until it is registered.
- **One answer serves one requester.** A request waits behind an outstanding
  one for the same process, and is completed by its answer, only when both
  name the same user, group and namespace
  (`prte_pmix_server_same_requester()`) - PMIx's own rule for sharing one.
  `pmix_server_dmdx_resp()` completes those waiting *before* the request
  that was answered, whose info names the requester and is PMIx's to free
  once it has its answer.

## A tool's departure

`_client_finalized()` is the **only** notice a daemon gets that a tool has
gone. A tool is not a child, so no waitpid fires for it, and the connection
it drops afterwards raises no `PMIX_ERR_LOST_CONNECTION` either — PMIx
suppresses that event for a peer it has already marked finalized. So the
handler retires the tool's job object itself
(`PRTE_ACTIVATE_PROC_STATE(..., PRTE_PROC_STATE_TERMINATED)` when the job
carries `PRTE_JOB_FLAG_TOOL`), which is what drives the tool's namespace
through the state machine and, with it, the inheritance disposition of any
allocation the tool reserved (see
[`../../mca/ras/AGENTS.md`](../../mca/ras/AGENTS.md)). PMIx delivers this
upcall for a tool only from `PMIX_CAP_TOOL_FINALIZED` onwards; before that
the tool's job object, and anything it held, simply accumulated for the
life of the DVM.

**A tool's rank is its own to choose, and the job object has to be built at
it.** `prte_pmix_server_register_tool()` files the tool's `prte_proc_t` in
`jdata->procs` at that rank, because that is how everything downstream finds
it — `prte_state_base_track_procs()` above all, which is what drives the
namespace through the state machine. Filed at zero instead, a tool that
self-assigned any other rank was simply never found there and its job never
retired, taking with it the allocation disposition this section is about.
The rank arrives from the connecting process, so screen it first: the
sentinel ranks are not subscripts, and `PMIX_RANK_UNDEF` handed to
`pmix_pointer_array_set_item()` asks the array to grow to four billion
entries. The same applies to everything else `_toolconn()` recorded off the
wire — an empty `PMIX_NSPACE` is one `prte_set_job_data_object()` refuses,
and a `PMIX_CMD_LINE` that never arrived leaves a NULL that
`PMIx_Argv_split()` turns into a NULL `argv`. `test_tool_registration` pins
all of it.

**A tool's namespace may hold several tools, and lasts until the last
departs.** Tools of one user may share a name under different ranks, each
connected through any daemon. The job retires when `num_terminated` reaches
`num_procs`, so every one has to be counted: `prte_pmix_server_tool_joined()`
files a new rank in the job, and counts one that left and is back as present
again. Both the master's own registration and its relay call it, so the
daemon a tool connects through makes no difference.

**A tool's namespace is not registered with PMIx.** PRRTE knows nothing of
a tool's job beyond what the tool sends, and the tool library sets the
well-known values (job size, local rank, hostname) for itself. PMIx treats
a namespace the host registers while it decides on a tool that named
itself as a job of the host's, and refuses the tool with
`PMIX_ERR_EXISTS`: registering the tool's own namespace there would get
the tool refused.

**A tool may not add a rank to an application job.** A tool started by one
of a job's processes inherits the job's identity, and PMIx lets it claim a
rank of that job, existing or not. Taking an existing rank is how a `prun`
in a job script works and must keep working. Adding one would leave a rank
that never retires, since a tool's departure is acted on only in a tool's
namespace, and the job could never complete. So such an attach is refused
with `PMIX_ERR_EXISTS` (see `src/mca/plm/AGENTS.md`, `TOOL_ATTACHED_CMD`).
`prte_pmix_server_tool_may_join()` is the one place that decides it, together
with the sentinel-rank screen, and both the master's own registration
(`prte_pmix_server_register_tool()`) and its relay for a tool attached
elsewhere call it, so both refuse the same attaches.

**The rank it takes must be its job script's.** A job is made of tools or of
clients, never both. A script that starts a `prun` is no PMIx client, so the
`prun` may stand in for it, and that is what keeps its step in the job's
allocation. `prte_pmix_server_tool_may_join()` therefore takes a tool on a
rank of an application job only through the daemon hosting that process, and
only as the user the process runs as (`prte_pmix_server_job_run_as()`, which
is the job's owner except for root's job on another user's DVM). Root and our
own user are not excepted.

**A job is of one type for good.** PMIx says which a connection is by the
upcall it makes, and the first to connect settles it for the job
(`prte_job_note_conn()`, `prte_job_t.conn_type`). The hosting daemon refuses
one of the other type: a client with `PMIX_ERR_NOT_SUPPORTED`, a tool with
`PMIX_ERR_EXISTS`, which sends a `prun` back under a namespace of its own. A
daemon sees only its own node, so the type goes to the master with each
report on a proc (`REGISTERED_CMD`, `UPDATE_PROC_STATE`) and with a tool's
attach; if two nodes accepted different types, the master ends the job
(`note_conn()` in `plm_base_receive.c`).

**A connection comes from the process we started.** The pid the kernel
reports for a client or tool on a rank must be that of the process started
for it, or of a descendant (`prte_pid_descends_from()`), since a script runs
the client or `prun` as its child. There is no option to turn this off. It is
asked where the process is, so `_toolconn()` asks before it relays to the
master. A process whose own parent has exited descends from nothing of ours
and is refused. Where PMIx reports no pid - the kernel gave none - there is
nothing to compare. A client is marked `PRTE_PROC_FLAG_REG` only once it has
passed every check: the mark holds a proc to finalizing, so a refused
connection that set it would fail its job. The proc is counted toward its
job's having registered as the mark is set, so once, although a proc that
finalizes and initializes again connects again.

**A tool joins another tool's namespace only as a user that may act as its
owner.** Whatever later asks who a request came from by namespace - the
owner a spawn inherits from its requester's job, the process a data-server
request names - takes a tool that joined a job for that job, and what it
does is done as the job's owner. So `prte_pmix_server_tool_may_join()` also
takes the uid the tool's PMIx server established for its connection, and
refuses one that `prte_pmix_server_job_owner_permitted()` does not admit -
the owner, root and our own user; being on the job's access list is not
enough - with
`PMIX_ERR_EXISTS` as for a rank it may not add: a tool that took the name
from its environment is then connected again under a namespace of its own.
The relay on the master reads the tool's uid from the reporting daemon's
message before deciding. A tool connection the PMIx server named no user
for is refused outright, and `prte_pmix_server_req_t` starts with no user
(`PRTE_INVALID_UID`) rather than root.

**A tool's rank is a subscript, so it is bounded.** The proc is filed in
`jdata->procs` at the tool's rank. That array is indexed by `int`, so a rank
above `INT_MAX` is refused outright: `pmix_pointer_array_set_item()` would
not take it, and a proc that was never filed is one
`prte_state_base_track_procs()` never finds, so the tool's job never
retired. In a tool's own namespace the rank is also how large the array
grows, so it must be below `prte_pmix_tool_rank_limit` (default 1048576).
In an application job the rank must already exist, which bounds it anyway.
Both registration paths check what `set_item` returns.

`lost_connection_hdlr()` in `pmix_server.c` is the other half — the
*abnormal* departure — and it is registered at the end of
`pmix_server_init()`. Watch what precedes that registration: an early
`return` anywhere above it silently costs the daemon this handler and the
allocation-timeout relay. That happened, and was invisible from both ends,
because the blocking form of `PMIx_server_register_resources()` reports
success as `PMIX_OPERATION_SUCCEEDED` and `prte_pmix_convert_status()` maps
that onto `PRTE_SUCCESS`. **Any PMIx call in this file whose completion
callback is `NULL` can return `PMIX_OPERATION_SUCCEEDED`; test for both.**

---

## Locally-originated notifications

The top-level `AGENTS.md` has the full rule; the short version, because
it is enforced here:

- Any event **we** originate with `PMIx_Notify_event` must carry
  `PMIX_INFO_LOAD(&info[i], "prte.notify.donotloop", NULL, PMIX_BOOL)`.
- `pmix_server_notify_event()` checks for that marker **first** and
  returns `PMIX_OPERATION_SUCCEEDED` synchronously without
  thread-shifting. Without it, a *blocking* `PMIx_Notify_event` issued
  from the progress thread deadlocks against its own deferred upcall.
- An event for the process that asked for a job is raised with
  `prte_pmix_server_notify_requester()`. `PMIx_Notify_event` with the marker
  reaches only our own PMIx server's clients, and the requester may be
  another daemon's: the helper then sends the event to that daemon
  (`jdata->originator`) on `PRTE_RML_TAG_NOTIFICATION`. It goes ahead of the
  spawn response, which takes the same route, so the requester has the event
  before its `PMIx_Spawn` returns.
- An event for a process known only by name - whoever asked for an allocation,
  told that the DVM has grown or shrunk or that its time is running out - is
  raised with `prte_pmix_server_notify_any_node()`. No job says which daemon
  has the process, so every daemon is sent the event; its custom range is what
  keeps it to the one process.
- The marker also breaks the xcast echo: `pmix_server_notify()` (the RML receive)
  broadcasts to every daemon including the originator, and the originator
  must update its group registry but must not re-notify its own clients.

**An event's info array is the generating client's own, and it reaches every
daemon in the DVM.** PMIx hands what a process passed to `PMIx_Notify_event`
straight to the host without inspecting what any entry holds — the same
unchecked-input rule as `_toolconn()` and `process_job_ctrl()` under "The
relay pattern", in a third place, and here the host's answer to the event
is to broadcast it, so the same entries are read on every daemon. So
anything in here that *reads* an entry must check `value.type` first:
`prte_pmix_server_group_member_left()` took the `PMIX_GROUP_ID` off
`value.data.string` and the departing proc off `value.data.proc` without
checking the type, so a `PMIX_GROUP_LEFT` event carrying either key with a
non-pointer value had that value dereferenced on each daemon, on the
`strcmp` or on the `PMIX_CHECK_PROCID`. The registry is non-empty on every
daemon from the first successful `PMIx_Group_construct` onwards, because
`grpcomm_group.c` appends the group everywhere, so the lookup always ran.

The identity has to be concrete as well as well-typed. `PMIX_CHECK_PROCID`
counts an empty nspace and a wildcard rank as matching anything, so a
departure naming neither removed whichever member happened to sit first in
the array — the wildcard trap that runs through this whole directory, here
in a place where the wildcard arrived from outside rather than from an
uninitialized field. A proc leaves a group one at a time; insist on being
told which one.

And it leaves only for itself. A departure that names a proc other than
the event's source is ignored - the rule the PMIx server applies before it
hands the event to us, applied here as well, because every daemon acts on
the broadcast copy.

The helper is not static only so that `test_group_left` can pin all of that
without a DVM.

**The xcast's failure is a PRRTE code and the caller reads PMIx ones.**
`_notify_event()` used to flatten every `prte_grpcomm_xcast()` failure to a
bare `PMIX_ERROR` before handing it to the client's completion callback,
which is the convert-direction mistake described under "Conventions" wearing
its other face — not converting at all.

**The two event-registration hooks are deliberately empty**, and
[`docs/todo.rst`](../../../docs/todo.rst) carries the reasoning: a
notification is broadcast to every daemon and filtered against each local
PMIx server's own registrations there, so the host has nothing to record.
Acting on them would trade that broadcast for a DVM-wide replicated set of
codes that has to survive grow, shrink and daemon loss.

---

## Conventions specific to this directory

- **PMIx status vs. PRRTE status.** Functions reachable from an upcall
  must return `pmix_status_t`; functions in the PRRTE half return `int`
  PRRTE codes. They are *different numbering schemes* that happen to
  agree on 0 — and, worse, that **overlap** everywhere else, so a code
  used in the wrong space is not obviously foreign, it is some other
  real code. Convert with `prte_pmix_convert_rc()` /
  `prte_pmix_convert_status()` at the boundary, and log with
  `PMIX_ERROR_LOG` or `PRTE_ERROR_LOG` to match. Mixing them silently
  reports the wrong error to the application. See
  [`../../pmix/AGENTS.md`](../../pmix/AGENTS.md) for the table of what
  collides with what.
  - **Converting the wrong *direction* is the easy version of this
    mistake**, because it type-checks and the success case still works
    (both spaces call success 0). `pmix_server_queries.c` ran the result
    of `PRTE_MODEX_RECV_VALUE_OPTIONAL` — which yields a **PMIx**
    status — through `prte_pmix_convert_rc()`, the PRRTE→PMIx direction,
    so every failure of the `PMIX_SERVER_URI` query reached the tool as a
    bare `PMIX_ERROR`. Before converting, ask which space the value is
    already in. An unpack status is the commonest case of a value
    that is *already* a PMIx status — `pmix_server_alloc_request_resp()`
    converted three of them — and `send_error()` in `pmix_server.c` is the
    commonest case of the opposite, a function whose parameter is a PRRTE
    code and which converts on the way out.
  - **A function that returns `pmix_status_t` must return one on every
    path.** `prte_server_send_request()` answers with the packers' PMIx
    statuses and, on a send failure, answered with the RML's PRRTE code —
    and each of its three callers hands what it returns straight to a
    client's completion callback. Keep the two in separate variables, as
    that function now does, so the compiler shows which is which.
- **A helper must not answer for its caller.** `process_directive()` in
  `pmix_server_session.c` used to invoke `req->infocbfunc` itself on an
  error and then return to a caller that also invokes it — a double
  callback and a double release. If the caller has a `callback:` tail,
  the helper returns a status and nothing else.
- **Widths on the wire.** Pack what the receiver unpacks. Handing PMIx
  the address of a `size_t` with `PMIX_INT32` reads the wrong four bytes
  on a big-endian machine.
- **The tool listener does not follow the OOB's interface selection.**
  The PMIx server takes connections from its own node only, on loopback.
  Never pass `prte_if_include`/`prte_if_exclude` to it as
  `PMIX_TCP_IF_INCLUDE`/`PMIX_TCP_IF_EXCLUDE`: PMIx insists the list leave
  it a loopback interface, so an include list naming only real interfaces
  (the ordinary way to pick the DVM's network) would fail the server's
  init.
- **Accepting other users' tools has to open a path to the socket.** A
  PMIx that takes local connections on a unix socket makes the socket,
  and its directory beneath the session directory, for this user alone,
  and `mkdtemp()` made the session directory the same way - so
  `prte_pmix_no_foreign_tools 0` on its own lets nobody in.
  `open_to_foreign_tools()` widens exactly that path when the parameter is
  off: `PMIX_SOCKET_MODE` lets anyone connect (PMIx then opens the
  socket's directory to match), and the session directory gains search
  permission but not read, so it can be passed through but not listed.
  Every directory PRRTE makes inside it stays `0700`. Every daemon of such
  a DVM does this, not only the master, and every daemon also tells PMIx
  `PMIX_SERVER_ALLOW_FOREIGN_TOOLS` - without that PMIx refuses another
  user's tool before `_toolconn()` is asked, which made a multi-user DVM
  take other users' tools at the master alone: a `prun` in a job script,
  attached to its own node's daemon, was refused there. A daemon running
  as root also needs the path for the processes it starts as other users
  (`prte_pmix_server_job_run_as`). What an attached tool may do is still
  the master's decision, from the user PMIx established for it here. The
  swarm's `test_requesters` and `test_run_as` are the cases that reach
  it.
- **A client connects as the user its job runs as, not as ours.**
  `_client_conn()` (`pmix_server_gen.c`) compares the uid and gid PMIx
  authenticated for a connecting client against
  `prte_pmix_server_job_run_as()` for its job - the same answer that named
  the user in its registration (`prte_pmix_server_register_nspace`, and
  the restart path in odls). It used to compare against our own euid, which
  was the same thing only while every process ran as the daemon.
- **PMIx is told how large our module is.** `pmix_server_init()` calls
  `PMIx_server_init2()` with `sizeof(pmix_server)`, and `configure`
  requires `PMIX_CAP_SERVER_MODULE_SIZE`. The library takes that many
  bytes of the module and treats every member past them as NULL, so a
  PMIx built from newer headers than ours never reads beyond the end of
  the structure we compiled. Add an upcall by adding it to the
  initializer at the top of `pmix_server.c`; the size follows.
- **Verbose output is free.** Everything here is behind
  `pmix_output_verbose(N, prte_pmix_server_globals.output, ...)`; add
  traces liberally at level 2.
- Standard PRRTE rules apply: `prte_config.h` first, braces everywhere,
  constant-on-the-left comparisons, `PMIX_NEW`/`PMIX_RELEASE` for class
  objects, no new compiler warnings.

---

## Testing

**Unit — `test/unit/prted/`.** The directive translators
(`prte_pmix_xfer_job_info`, `prte_pmix_xfer_app`), the job-info cache, the
session time-limit parser (`prte_pmix_server_parse_session_time`), the
group-departure validator (`test_group_left`), the query qualifier
validation and status decision (`test_query_qualifiers`, driven through the
real `pmix_server_query_fn` upcall with the test thread turning the event
base), the departed-jobs list, and the connected-assemblage registry
(`test_connections` — set matching, wildcard coverage, and when a record is
purged) are pure data transforms and are covered there. Most of the rest of
this directory needs a live PMIx server and at least one peer daemon.

**Live smoke test.** `prte --daemonize && prun -n 4 hostname && pterm`
exercises register_nspace, register_client, fence, and the spawn path on
one node.

**Multi-node — `contrib/dockerswarm/`, `test_prted()`.** The things that
only exist with more than one daemon:

- a **wildcard direct modex** — `PMIx_Get` of job-level data on a daemon
  that hosts none of that job's procs, which is the path the `tproc`/
  `target` bug hung;
- a **tool connecting through a non-master daemon**, which exercises the
  `TCONN` relay rather than the HNP's local shortcut;
- **job-scoped signal delivery** in a DVM running more than one job;
- **session control** (`test_session`) — a reservation actually withholding
  its nodes from a general job, a request relayed from a non-master daemon,
  and a session signal reaching the jobs on every node they occupy. It is
  driven by `examples/sessionctrl.c`, which `build.sh` installs;
- **connect/disconnect** (`test_connect`, driven by
  `contrib/dockerswarm/connector.c`) — a spawned child connected to its
  parent on another node, leaving with and without disconnecting first, and
  failing with and without having disconnected first. The single-node run of
  the same client covers the same ground once the PMIx fix above is in place;
  what only the swarm shows is an assemblage that genuinely spans daemons.

---

## Debugging

```sh
prte --prtemca pmix_server_verbose 5 ...   # every upcall, relay and reply
prte --prtemca grpcomm_base_verbose 5 ...  # what fence/group hand off to
prte --prtemca state_base_verbose 5 ...    # the states these upcalls activate
```

If a client is hung in a PMIx call, the first question is always "which
request array is it sitting in, and what was supposed to take it out?" —
verbosity 2 prints the local/remote index of every request as it is
created and retired.
