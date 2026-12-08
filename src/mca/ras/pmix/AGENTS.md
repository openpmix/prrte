# AGENTS.md — `ras/pmix` (PMIx scheduler allocator)

Component guide for `src/mca/ras/pmix/`. Read the
[framework guide](../AGENTS.md) first for the module contract and the
`modify()` protocol.

---

## Role and priority

`ras/pmix` connects the DVM to a **host PMIx server acting as a system
scheduler** and forwards allocation requests to it. It answers the query
at priority **20**, but only when it has actually been pointed at a
scheduler — a `uri`, an nspace, a `server_pid`, a `server_host`, an
explicit `connection_order`, or `system_scheduler`. With none of those
set it declines, which matters because selection keeps exactly one
module: answering on spec would shadow `ras/hosts` (priority 1) in every
unmanaged environment and nothing would read a hostfile.

This component exists for **runtime allocation requests** (`modify`)
that a scheduler must satisfy, and ordinarily its `allocate` discovers
nothing. Under single-owner selection that means pointing a DVM at a PMIx
scheduler makes this the allocator, and the base falls through to the
one-slot local-node fabrication (or to `ras-base:no-allocation` under
`prte_allocation_required`). That is recorded in
[`docs/todo.rst`](../../../../docs/todo.rst) along with the rest of what
this component does not yet do.

**`ras_pmix_seed_pool`** is the exception, for testing and development:
with it set, `allocate` reads `--host`, `--hostfile` or the default
hostfile through `prte_ras_base_allocate_from_hosts()`, the same reader
`ras/hosts` uses. The nodes form the default session, which the
scheduler takes as its pool when it asks for the DVM's allocation
(`PMIX_QUERY_ALLOCATION`). Neither the attach nor that query happens in
this component, so the order the two are started in does not matter: the
master attaches during `PMIx_server_init` when the scheduler is already
up, the scheduler attaches as a tool when it comes later, and a query
made before the DVM is ready is held until it is. Without the parameter,
a rankfile, `--host` or `--hostfile` the DVM was given would be dropped
silently, so `allocate` says so (`ras-base:hosts-not-seeded`); the default
hostfile is site configuration and is not warned about.

Files:

| File | Contents |
|------|----------|
| `ras_pmix_component.c` | Registration; `open`/`register`; `query` returns the module at priority 20; scheduler-connection MCA params and `seed_pool`. |
| `ras_pmix.c` | `init` (publish the scheduler's whereabouts), `allocate` (nothing, or the seeded pool), `modify`, `finalize`, and the async passthrough callbacks. |
| `ras_pmix.h` | `prte_ras_pmix_component_t` (server procid, uri, connection order, retries, …). |

---

## How it works

- **`allocate()`** returns `PRTE_ERR_TAKE_NEXT_OPTION`, contributing no
  nodes, unless `ras_pmix_seed_pool` is set (see above).
- **`modify()`** first calls `prte_pmix_set_scheduler()` to attach to a
  scheduler; if none is reachable it answers `PMIX_ERR_UNREACH`. When a
  scheduler *is* attached, it appends the requester's id
  (`PMIX_REQUESTOR`) to the info array, and the session the requester runs
  in (`PMIX_SESSION_ID`, from `prte_pmix_server_requestor_session` - none
  for the general pool or a tool). That is where the scheduler finds the
  resource blocks the requester defined there. A NEW's own
  `PMIX_SESSION_ID` is replaced, since it would claim another session's
  blocks; any other request may name the session it acts on, and keeps
  it. It then builds the answer's caddy, and
  forwards the request with `PMIx_Allocation_request_nb`. The async
  answer arrives in `infocbfunc`, which thread-shifts to `passthru`
  (touching the global request array must happen on the progress
  thread), and relays the result to the original caller once it has been
  applied:
  - **A NEW is granted by session control, not by the answer.** The
    scheduler instantiates the session (`PMIX_SESSION_INSTANTIATE`, under
    its own session id and the allocation's `PMIX_ALLOC_ID`) and answers
    only once that has succeeded, so the session always exists when the
    answer arrives. `new_answered()` finds it by the answer's
    `PMIX_ALLOC_ID` and finishes it from the request with
    `prte_ras_base_adopt_session()`: owner namespace (`PMIX_ALLOC_TARGET`
    or the requester), the disposition, the owner job, the requester.
    The session stays DETACHED - the allocation stands until released,
    timed out or ended by the scheduler - unless the request asked to
    follow its owner (`PMIX_ALLOC_INHERITANCE`, or `PMIX_SESSION_SEP`
    false) or is the allocation a spawn carries, which follows the job. The scheduler's
    answer is then passed on as it is - it tells the requester what was
    granted. A session made to run a job may already be over when the
    answer arrives, since the job can finish first: an answer that names
    the job (`PMIX_NSPACE`) and a session that no longer exists is passed
    on without adopting anything, its disposition having come with the
    instantiation. An answer naming no session the scheduler made is
    refused (`ras-base:grant-not-instantiated`); a session that is not the
    request's (made for another user) is given back by tearing it down,
    which reports it complete to the scheduler. A request carrying
    `PMIX_ALLOC_NOT_WAITING` has only been acknowledged: its answer is
    passed on, and its grant later arrives by directive alone.
  - **A NEW asking for `PMIX_ALLOC_SHARE` is refused before it is passed
    on** (`ras-base:share-under-scheduler`): the scheduler grants from the
    general pool, so a grant to it is not one it can make yet.
  - **An EXTEND is granted by session control too.** The scheduler
    extends the session (`PMIX_SESSION_EXTEND`) and answers once that has
    succeeded, so `extend_answered()` does not apply the answer, which
    would add the nodes twice. It checks that every node the answer
    names is now in the session its `PMIX_ALLOC_ID` names, and passes the
    answer on. An answer naming a node the session doesn't hold is
    refused (`ras-base:extend-not-applied`). An answer to an extension
    of time alone names no nodes, but must name a session that exists.
  - **Anything else** - RELEASE, REQ_CANCEL - is merged into the request
    and completed via `prte_ras_base_complete_request`, as below. A
    cancel needs no completion: the scheduler's answer is the outcome.

- **Whom the allocation is for.** A NEW or EXTEND arrives carrying
  `PMIX_ALLOC_UID`/`GID` (`prte_ras_base_alloc_owner`), and they go to the
  scheduler with the rest of the request. Before merging, `passthru` checks
  with `owner_answered()` that a successful answer carries the same pair.
  It must look at the answer alone: `merge_answer()` keeps every request
  key the answer does not mention, so after the merge an answer that left
  them out looks like one that agreed. An answer naming another user or
  group, or none, fails the request (`ras-base:alloc-owner-mismatch`) and
  `giveback()` returns the grant to the scheduler with a
  `PMIX_ALLOC_RELEASE` - naming the allocation id for a NEW, and the id with
  the granted nodes for an EXTEND, so as not to release what was held
  before the request. Its completion is thread-shifted like every other.

- **`init()`** is where the MCA parameters become real. Every
  `ras_pmix_*` connection parameter is the name of a PMIx attach
  attribute:

  | parameter | attribute |
  |-----------|-----------|
  | `uri` | `PMIX_SERVER_URI` |
  | `nspace` | `PMIX_SERVER_NSPACE` |
  | `server_pid` | `PMIX_SERVER_PIDINFO` |
  | `server_host` | `PMIX_SERVER_HOSTNAME` (declared; no PTL reads it yet, so it is forwarded rather than acted on) |
  | `connection_order` | `PMIX_CONNECTION_ORDER` |
  | `max_retries` | `PMIX_CONNECT_MAX_RETRIES` |
  | `retry_delay` | `PMIX_CONNECT_RETRY_DELAY` |
  | `system_scheduler` | `PMIX_CONNECT_TO_SCHEDULER` (always sent) |

  `init()` builds that array and hands it to
  `prte_pmix_set_scheduler_directives()`, which parks it in
  `prte_pmix_server_globals` for `prte_pmix_set_scheduler()` to use when
  it attaches. A parameter left at its default contributes nothing, so a
  DVM that has been told nothing gets the same bare rendezvous scan the
  attach has always done.

  **`rank` is the one with no attribute**, and deliberately sends
  nothing: `PMIX_SERVER_RANK` is a `PMIx_server_init` attribute — the
  rank a server takes for *itself* — and PMIx identifies an attach target
  by nspace and rendezvous, not by rank. Sent here it would select
  nothing and be forwarded to the server as an assertion PRRTE has no
  business making. See [`docs/todo.rst`](../../../../docs/todo.rst).

---

## Things to watch when editing

- **There is no "schedulerless fallback" any more, and the old
  `PMIX_ERR_TAKE_NEXT_OPTION` return was its last trace.** It existed so
  that `ras/hosts`, further down the module list, could serve a grow or
  shrink locally in a DVM with no scheduler. Selection now keeps exactly
  one module and this one declines the query unless it has been pointed
  at a scheduler, so a schedulerless DVM never reaches `modify()` here at
  all — `ras/hosts` is asked directly — and where this component *is*
  selected there is nothing to defer to. All the old return bought was
  leaving `req->pstatus` holding the `PMIX_ERR_NOT_SUPPORTED` that
  `prte_ras_base_modify` seeds, which told the requester to give up when
  the truth was "the scheduler is out of touch, try again".
- **`infocbfunc` must stay trivial, and must not allocate.** It runs on
  the *PMIx* progress thread, so per the top-level
  [`AGENTS.md`](../../../../AGENTS.md) golden rule it does nothing but
  fill a `prte_ras_pmix_caddy_t` and `PRTE_PMIX_THREADSHIFT` it; every
  mutation of the `prte_pmix_server_req_t` happens in `passthru`, on the
  PRRTE progress thread. Do not "simplify" by writing the answer straight
  onto the request — that is a cross-thread write to state the PRRTE
  progress thread owns. The caddy is built by `modify()` *before* the
  request goes out for the same reason: there is nowhere to report a
  failure from inside that callback, so an allocation that came up short
  there left the request in `local_reqs` and the client waiting on a
  callback that would never arrive.
- **The caddy holds a reference on the request** (taken by `modify()`,
  released by the caddy's destructor) so the request cannot be reclaimed
  underneath the shift. `PMIx_Allocation_request_nb` answers anything
  other than `PMIX_SUCCESS` without ever calling back, so that is the one
  return on which `modify()` must release the caddy itself.
- **The scheduler's answer is merged into the request, not substituted
  for it.** `prte_ras_base_complete_request` routes the grow or the
  teardown using directives that belong to the *original* request:
  `PMIX_ALLOC_ID`/`PMIX_ALLOC_REQ_ID` name which reservation an EXTEND or
  a RELEASE is for, and `PMIX_ALLOC_TARGET`/`PMIX_ALLOC_SHARE`/
  `PMIX_ALLOC_INHERITANCE` decide which session a `PMIX_ALLOC_NEW`'s
  nodes join and what becomes of them afterwards. A scheduler has no
  reason to echo any of those — they are PRRTE-local routing, not
  anything it was asked to decide — so replacing `req->info` outright
  threw them away and then failed the request *locally* after the
  scheduler had already committed the change: an EXTEND with nothing left
  to name its target is refused `PMIX_ERR_BAD_PARAM`, and a RELEASE by
  allocation id falls through to a node list that is no longer there and
  is refused `PMIX_ERR_NOT_FOUND`. `merge_answer()` keeps every request
  key the answer does not mention, lets the answer win where they
  collide, and drops the `PMIX_REQUESTOR` this component added.
- **`passthru` records the answer in `pstatus`, not just `status`.**
  `pstatus` is what drives `prte_ras_base_complete_request` and what the
  requester is told; `prte_ras_base_modify` seeds it with
  `PMIX_ERR_NOT_SUPPORTED`, so writing only `status` meant a granted
  allocation was never applied and the requester was told the operation
  was unsupported.
- **`passthru` hands the requester `prte_pmix_server_req_release` and
  returns without releasing the request**, mirroring
  `prte_ras_base_modify`'s tail. The info the requester is looking at is
  owned by the request (or by PMIx, released through it), so dropping
  the request there would pull it out from under a callback that has not
  finished with it.
- **Anything that repoints `req->info` must free a previously *owned*
  array first.** Both `modify()` here and the base's
  `ras_base_set_alloc_response` do. A request relayed from a remote peer
  arrives with `copy == true` (see `pmix_server.c`), so this is a live
  path, not a theoretical one.

- **What the scheduler made is given back by ending the session.** Every
  session a NEW is granted was instantiated by the scheduler, and the
  base's teardown reports such a session complete
  (`PMIX_SESSION_COMPLETE`) once its nodes have gone - whether a release
  by allocation id, the owner's namespace ending, or a failed adoption
  ended it. Nodes a shrink takes out of such a session while it goes on -
  a release by node list - are reported with `PMIX_SESSION_RETURNED`
  once the shrink completes (`prte_pmix_server_session_returned`, where
  the PMIx defines it). Both reports are made by the base, not by this
  module, which implements neither `release_allocation` nor
  `shrink_complete`. See [`docs/todo.rst`](../../../../docs/todo.rst).

- **The parameters have to be *pushed*, because the boundary only crosses
  one way.** The knowledge of where the scheduler is belongs to this
  component, which may be a run-time loadable plugin — so nothing in
  `libprrte` may name `prte_mca_ras_pmix_component` (a unit test tried,
  and failed the `--enable-mca-dso` link). The attach belongs to
  `prte_pmix_set_scheduler()`, is made **once** for the whole daemon, and
  is triggered by whichever of allocation, session control or tool
  connection wants a scheduler first. So `init()` — which runs at
  selection, ahead of all of them — pushes, rather than the shim pulling.
  Doing it any later would let one of those consumers burn the one look
  with nothing to aim it. The other half of that ordering is that
  `pmix_server_init()` — which zeroes the pair of globals the directives
  live in — runs at `ess_hnp_module.c:249`, well ahead of
  `prte_ras_base_select()` at :338. Reverse them and the store is wiped
  the moment it is made.
- **An MCA variable writes an `int` through whatever storage it is
  given**, so `rank`, `server_pid` and the retry pair are registered
  against file-static `int` proxies and copied into their real types
  afterwards, the way `nspace` already was. Handing the base a
  `pmix_rank_t *` or a `pid_t *` had it write four bytes of `int` through
  a pointer of another type.
- **An over-long `ras_pmix_nspace` is refused, not truncated.**
  `PMIx_Load_nspace` silently cuts at `PMIX_MAX_NSLEN`, and a truncated
  name is a different scheduler — most likely one that does not exist.
