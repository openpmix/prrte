# AGENTS.md — The `ras` Framework (Resource Allocation Subsystem)

Orientation for AI agents and human contributors working in
`src/mca/ras/`. This is a map, not the rulebook: the authoritative
project guidance lives in the top-level [`AGENTS.md`](../../../AGENTS.md)
and under [`docs/`](../../../docs/). When this file and those disagree,
**the docs win** — and please fix this file.

---

## What this framework does

`ras` (Resource Allocation Subsystem) answers one question at DVM/job
startup: **which nodes, and how many slots on each, has this DVM been
given to work with?** It runs only on the HNP (DVM master) — non-HNP
procs are never allowed to allocate resources, which is why the
framework needs no proxy (see the note in `base/ras_base_frame.c`). It
is the first substantive step of the job-launch state machine:

```
PRTE_JOB_STATE_INIT → ALLOCATE → MAP → LAUNCH_DAEMONS → RUNNING → TERMINATED
                        ▲
                        └── ras runs here
```

The `state` framework fires `prte_ras_base_allocate()` when a job enters
`PRTE_JOB_STATE_ALLOCATE`. On success the job advances to
`PRTE_JOB_STATE_ALLOCATION_COMPLETE`; every failure path advances it to
`PRTE_JOB_STATE_ALLOC_FAILED`. The product of a successful allocation is
a populated **global node pool** (`prte_node_pool`, a
`pmix_pointer_array` of `prte_node_t`) — one entry per allocated node,
each carrying `slots`, `slots_max`, `slots_inuse`, a `state`, and flags
such as `PRTE_NODE_FLAG_SLOTS_GIVEN`. `prte_ras_base.total_slots_alloc`
holds the sum, and it is copied into `jdata->total_slots_alloc`. The
mapper (`rmaps`) consumes this pool at the next state.

Two situations the framework must serve (see the block comment atop
`ras.h`):

1. **Managed allocation** — the user already asked a scheduler (SLURM,
   PBS, LSF, …) for nodes before running `prte`/`prun`; the allocation
   arrives via environment variables. The right component recognizes its
   RM's env and reads the nodelist.
2. **Unmanaged allocation** — no scheduler; nodes come from
   `--host`/`--hostfile`/default-hostfile, or from nothing (fall back to
   the local host as a 1-slot node).

The framework also owns **dynamic allocation changes** at runtime
(reservations, add-host, elastic grow/shrink) via the `modify` path —
see below.

---

## Directory layout

```
ras/
  ras.h                    # module/component vtable + PRTE_MCA_BASE_VERSION(ras)
  base/
    base.h                 # framework-global struct (prte_ras_base) + all base API prototypes
    ras_base_frame.c       # framework open/close/register; ras_base MCA params; globals
    ras_base_select.c      # priority-ordered component selection (keeps ALL, like rmaps)
    ras_base_allocate.c    # THE driver + node-pool display + modify/reservation machinery
    ras_base_node.c        # prte_ras_base_node_insert: dedup nodes into the global pool
    help-ras-base.txt      # user-facing error text
  slurm/                   # SLURM (SLURM_NODELIST) — pri 50; full elastic modify support
  pbs/                     # PBS/Torque/Cobalt (PBS_NODEFILE) — pri 100 (param)
  lsf/                     # LSF (lsb_getalloc) — pri 75
  gridengine/              # SGE/Grid Engine (PE_HOSTFILE) — pri 100 (param)
  flux/                    # Flux (resource.R via KVS) — pri 100 (param); optional build
  pmix/                    # query allocation from a host PMIx scheduler — pri 20
  hosts/                   # dash-host / hostfile / default localhost — pri 1 (catch-all)
  bootstrap/               # launcher-less bootstrap DVM node set — pri 20 (gated)
  simulator/               # fabricate a synthetic allocation for testing — pri 1000 (gated)
  testrm/                  # fake RM: read a fixed hostfile — pri 1000 (gated)
```

Read `ras.h` for the vtable, then `base/ras_base_allocate.c` (the
driver) and `base/ras_base_node.c` (where nodes actually land in the
pool). Then read `hosts/` (the default) and one RM component (`slurm/`).

---

## The module contract

Every component exposes a `prte_ras_base_module_t`
(`struct prte_ras_base_module_2_0_0_t` in `ras.h`) with up to six entry
points; only `allocate` is universally implemented:

```c
typedef int (*prte_ras_base_module_init_fn_t)(void);
typedef int (*prte_ras_base_module_allocate_fn_t)(prte_job_t *jdata, pmix_list_t *nodes);
typedef pmix_status_t (*prte_ras_base_module_modify_fn_t)(prte_pmix_server_req_t *req);
typedef void (*prte_ras_base_module_shrink_complete_fn_t)(prte_shrink_campaign_t *campaign);
typedef int (*prte_ras_base_module_release_fn_t)(prte_session_t *session);
typedef int (*prte_ras_base_module_finalize_fn_t)(void);
```

| vtable slot | Meaning |
|-------------|---------|
| `init` | Optional one-time setup at selection (SLURM allocates its session stack here; most components leave it NULL). |
| `allocate` | Discover nodes and **append `prte_node_t` objects to `nodes`** (a `pmix_list_t`). Does *not* touch the global pool — the base does that. |
| `modify` | Serve a runtime allocation change (`PMIX_ALLOC_NEW`/`EXTEND`/`RELEASE`/`REQ_CANCEL`) carried in a `prte_pmix_server_req_t`. |
| `shrink_complete` | Called once an elastic shrink campaign has drained, so the RM can hand freed nodes back to the scheduler. |
| `release_allocation` | Called when a `prte_session_t` is destructed, so the RM can release that session's allocation. |
| `finalize` | Teardown at framework close. |

### The `allocate()` return protocol

The driver (`prte_ras_base_allocate`) walks the selected modules in
priority order and interprets the return code — it is a protocol, not
just success/failure:

| Return | Meaning in the driver |
|--------|----------------------|
| `PRTE_SUCCESS` | Got an allocation; **stop** cycling modules and insert the nodes. |
| `PRTE_ERR_TAKE_NEXT_OPTION` | "Not my environment / nothing to contribute" — try the next module. **Not an error.** |
| `PRTE_ERR_ALLOCATION_PENDING` | An async allocation request is underway; do nothing and return (a later event resumes). |
| `PRTE_EXISTS` | A fixed allocation was already discovered (e.g. SLURM sees the jobid's session already exists); skip insertion, jump to display. |
| anything else | A real error: `PRTE_ERROR_LOG` it and activate `PRTE_JOB_STATE_ALLOC_FAILED`. |

Because of `TAKE_NEXT_OPTION`, **the first thing a component does is
decide whether the job is for it**. RM components gate on their env var
and bail with `TAKE_NEXT_OPTION` (or a hard error) when absent.

Before any module sees a request, `prte_ras_base_modify()` checks it
(`ras_base_check_request()`): each directive of the type the PMIx standard
gives it and a value it can take (`num_nodes=2`, not `num_nodes=foo`); a
job (`PMIX_SESSION_APP`/`JOB`) only with the apps of a NEW;
`PMIX_ALLOC_TIME_LIMIT` not on a NEW and not with `PMIX_ALLOC_TIME`; and a
NEW asking for some resource (a node list, add-host/hostfile, a count of
nodes or cpus, cpus, memory, or blocks). A request that fails is answered
`PMIX_ERR_BAD_PARAM` with `ras-base:bad-request`. It judges the pieces of
the request, never whether they can be served: that is the module's - and
the scheduler's - to say (Ralph, 2026-12-20), so blocks with nodes, or a
count of blocks naming none, pass. DynaSched's intake
(`dsched_req_received()`) applies the same rules; keep the two in step.
`test_request_check` in `test/unit/ras` covers it.

The `modify()` path has its own protocol (`prte_ras_base_modify`):
`PMIX_SUCCESS`/`OPERATION_IN_PROGRESS` → module owns the callback;
`PMIX_OPERATION_SUCCEEDED` → done atomically, base completes it;
`PMIX_ERR_TAKE_NEXT_OPTION`/`PMIX_ERR_NOT_SUPPORTED` → try next module.
`modify` requests can be keyed to a single component via `req->key`
(matched case-insensitively against the component name).

A module that grows the DVM answers `OPERATION_IN_PROGRESS` and lets the grow
campaign's `PMIX_DVM_IS_READY` be the result, since the nodes are unusable until
daemons are up on them. `setup_virtual_machine` resolves that event's recipients
**from the new nodes** — `node->session`, else the session named by the node's
`PRTE_NODE_ALLOC_ID` — so a module whose nodes join the general pool must record
`session->requestor` on whatever session tracks the allocation, or neither the
completion nor a launch failure reaches anyone. A campaign collects every
distinct requester among its targets: one campaign can cover several grows.

---

## An allocation has exactly one owner

`prte_ras_base_select()` (in `ras_base_select.c`) queries every component and
builds a **priority-ordered candidate list**, then takes the first candidate
whose `init()` succeeds. That one module is stored in
`prte_ras_base.selected_modules` — still a `pmix_list_t` of
`prte_ras_base_selected_module_t`, holding exactly one entry, so that every
consumer (allocate, modify, release, shrink-complete, finalize) iterates
unchanged. Only the winner is initialized, which is why `ras/slurm` no longer
stands up its elastic bookkeeping in a DVM it is not allocating for. With
`ras_base_verbose > 4` the selector prints the candidates and names the winner.

Query priorities (higher wins):

```
simulator 1000  =  testrm 1000  >  pbs 100  =  gridengine 100  =  flux 100
   >  lsf 75  >  slurm 50  >  bootstrap 20  =  pmix 20  >  hosts 1
```

`hosts` is the catch-all at priority **1**: always available, it handles
`--host`/`--hostfile`/the default hostfile and (via the base) the ultimate
fall-back to a 1-slot local node. The RM components make themselves available
only when their environment is detected (e.g. `slurm` requires a Slurm job id
— see [`common/slurm`](../common/slurm/AGENTS.md)), so at most one RM answers
on a given machine. `pmix` answers only when it has actually been pointed at a
scheduler (a URI, nspace, pid, host, connection order, or the
system-scheduler switch); it used to answer unconditionally, which was
harmless only while every module was kept, and would now shadow `hosts` in
every unmanaged environment — its `allocate()` always returns
`TAKE_NEXT_OPTION`, so nothing would read a hostfile.
`simulator`/`testrm` sit at 1000 so that when explicitly configured they
pre-empt everything.

**This was multi-select until recently, and it never delivered what it was
for.** The idea was a mixed allocator — a scheduler allocation plus extra
hosts from a hostfile — but `prte_ras_base_allocate()` breaks at the first
module that succeeds, so there is no union step and the second allocator never
contributed a node. (Under a scheduler a hostfile is a *filter*; one naming a
node outside the allocation is refused outright.) What the extra modules did
do was serve `prte_ras_base_modify()`: a request the real allocator declined
fell through to a module with no authority over the allocation. `ras/slurm`
answers `PMIX_ERR_NOT_SUPPORTED` to anything that is not EXTEND/RELEASE/CANCEL
and the driver reads that as "ask the next module", so a `PMIX_ALLOC_NEW`
naming hostnames inside a Slurm allocation was served by `ras/hosts` — answered
`PMIX_SUCCESS` with an allocation id minted, while Slurm was never asked and
had granted nothing. The daemon launch on the un-allocated node then failed,
and the DVM terminated. `docs/todo.rst` records what supporting mixed
allocators would actually take.

## Who may add a node

**Only an elastic DVM changes size.** Outside `prte_elastic_mode` the DVM's
daemons are fixed for its lifetime, and none of the grow or shrink bookkeeping
exists - no campaign, no launch fence, no rollback of a daemon that fails to
start. `ras_base_resize_allowed()` refuses (`ras-base:dvm-not-elastic`)
every request that would change the daemon set, and each check sits where it
can still be refused cleanly:

- `--add-host`/`--add-hostfile` in `ras_base_add_hosts_allowed()` and
  `--activate` in `prte_ras_base_activate_hosts()` - synchronously, before
  the DVM is held and the job parked (see the placement rule below);
- `PMIX_ALLOC_EXTEND` and `PMIX_ALLOC_ACTIVATE` at the top of
  `prte_ras_base_modify()`, and `PMIX_ALLOC_NEW`/`PMIX_ALLOC_RELEASE` there too
  when the allocation is `scheduler_owned` (a NEW is served by asking the
  scheduler for nodes, a release gives them back) or a NEW names nodes. This
  is before any module runs, because the scheduler-owned modules ask their
  scheduler first and an allocation granted to a request refused afterwards
  would be stranded;
- without a scheduler, a release by node list in
  `ras_base_complete_release_request()` only when it has shrink targets -
  nodes of the general pool, since a node a reservation holds is not shrunk
  there (see below). A release by allocation id shrinks nothing without a
  scheduler, so it is not refused. A NEW that names no nodes reserves none,
  and a release of daemon-less nodes shrinks nothing; both stay legal.
- a session's nodes (`PMIX_SESSION_INSTANTIATE`, `PMIX_SESSION_EXTEND`) in
  `prte_ras_base_insert_node_string()`, per node, before any is inserted:
  a node with no daemon of ours is refused on a non-elastic DVM, while a node
  it already runs on can still be reserved. The same check refuses a node
  another session holds (`ras-base:node-in-session`) - a node belongs to one
  session at a time - and serves the allocation path through the same
  function.

**And only some requesters may.** Bringing hosts into the DVM - or starting
daemons on hosts it holds - changes what it consists of, and the daemons
started there are given the DVM's key, so it is held to
`prte_pmix_server_grow_permitted()` (`src/prted/pmix/pmix_server_access.c`),
the rule creating a session follows: root, the DVM's own user, and the users
and groups `--rtos users=`/`groups=` named when it started. A file of hosts
(`PMIX_ADD_HOSTFILE`, an activation's `PMIX_HOSTFILE`) is held to the same
rule as the hosts it names, since it is read as whoever named it - a job's
owner (`prte_pmix_server_job_user()`) or the request's requester
(`prte_pmix_server_request_user()`) - through `prte_textfile_open()`. It
is judged in three places, with the same rule:

- `prte_ras_base_modify()`, for an allocation request: a NEW or EXTEND that
  names nodes (`ras_base_names_hosts()`), and every ACTIVATE. A grow is not judged there when `ras/pmix` is the
  selected module: its scheduler decides, and is told who asked
  (`PMIX_REQUESTOR`). Every other module acts on the names itself. Under
  any other scheduler-owned module (`ras/slurm`, `ras/lsf`, `ras/flux`,
  `ras/gridengine`, `ras/pbs`) every NEW and EXTEND is judged, named nodes
  or not, and an EXTEND for time alone too: the resource manager grants it
  in the DVM's own name - `ras/slurm` runs `salloc` as the DVM's user and
  records the session as that user's - and any nodes it brings join the
  DVM.
  An allocation a spawn carries (`PMIX_SPAWN_ALLOC`) comes here too, built
  by `prte_ras_base_spawn_alloc()`, and is judged as the job's owner: that
  function drops every identity key from the client's array
  (`prte_pmix_server_is_identity_key()`) and puts in the owner's
  `PMIX_USERID`, since the array is the client's own and only PMIx or the
  spawn's admission may say who asked.
- session control (`pmix_server_session.c`, `grant_permitted()`):
  `PMIX_SESSION_INSTANTIATE` and `PMIX_SESSION_EXTEND`. These are the
  scheduler's directives to the DVM, not requests for resources - a user
  asks for those through `prte_ras_base_modify()` - so with no scheduler
  both are for whoever may change the DVM, the session's owner included.
  These requests reach `prte_ras_base_insert_node_string()` directly and
  never pass through `prte_ras_base_modify()`.
- spawn admission (`plm_base_receive.c`): `--add-host`, `--add-hostfile`
  and `--activate` (`grow_directive()`). The request
  `prte_ras_base_add_hosts()` then builds names the master as its
  requester, since the job was judged already, and carries the job, so
  `ras/hosts` reads its hostfile as the job's owner.

**Taking nodes out is judged the same way.** `prte_ras_base_modify()`
judges every `PMIX_ALLOC_RELEASE` before any module acts on it - the base's
own release and ras/slurm's alike - unless `ras/pmix`'s scheduler is to
decide (`ras_base_release_permitted()`). A release naming an allocation is
for whoever `prte_pmix_server_session_permitted()` admits to it. One naming
nodes is judged node by node: a node of a reservation by the same rule
against that reservation, and a node of the general pool - or one we cannot
find - by `prte_pmix_server_dvm_permitted()`, since every user's jobs run
on the general pool. A release naming neither (ras/slurm's by-count) lets
the DVM choose which nodes go, so it is held to
`prte_pmix_server_dvm_permitted()` as well. A refusal shows
`ras-base:release-not-permitted`.

**No host may name an account to reach it as.** `user@host`, and a
hostfile's `username=`, used to set `PRTE_NODE_USERNAME`, which `plm/ssh`
put on the launch agent's command line - so the daemon on that node ran as
some other user than the DVM's, with the DVM's key like any other. Nothing
in the DVM is built for that, and the attribute is gone: every parser
refuses such an entry, from anyone - `prte_util_add_dash_host_nodes()`
(`dash-host:user-host`, which covers `--host`, `PMIX_HOST`/`PMIX_ADD_HOST`
and every allocation and session node list), the hostfile parser
(`user-host`), the rankfile parser, and `ras/hosts`' add-hostfile reader.
Refused, not dropped: reaching the host as our own user instead is not what
was asked for. An allocation request naming one is refused in
`prte_ras_base_modify()` (`ras-base:user-host`, `PMIX_ERR_BAD_PARAM`) before
a scheduler is asked, and a session directive in `parse_directives()`, so
neither is granted and then refused. A name with any other character than
letters, digits, `.`, `-` and `_` is refused (`dash-host:invalid-name`),
since it goes on the launch agent's command line.

A non-elastic DVM used to serve these. An `--add-host` launched its daemon,
and when that daemon failed to start the requester waited forever on a daemon
count nothing would complete - and so did every later launch that needed a
new daemon.

Each module states, in `prte_ras_base_module_t::scheduler_owned`, whether an
external resource manager owns what it allocated. Slurm, PBS, LSF, Flux,
gridengine and the PMIx scheduler say yes; hosts, bootstrap, simulator and
testrm say no. The base copies the selected module's answer into
`prte_ras_base.scheduler_owned`.

Where it is yes, **PRRTE may select from the allocation but must never add to
it.** `prte_ras_base_add_hosts()` refuses `--add-host`/`--add-hostfile`
outright (`ras-base:add-host-managed`), and refuses when no active component
can serve the directive at all (`ras-base:add-host-unsupported`, which a
bootstrapped DVM reaches). The refusal is issued **before** the request is
posted, and that placement is load-bearing: serving it is asynchronous, the
DVM is marked not-ready and the job parked in the cache, and only the grow's
`VM_READY` re-entry releases it — so a request nothing answers leaves the job
waiting on a DVM that never becomes ready again.

Note what already handles the other direction: a node a scheduler has taken
back is marked `PRTE_NODE_STATE_NOT_INCLUDED` by
`prte_ras_slurm_exclude_shrunk_nodes()`, and both `setup_virtual_machine`
branches and the mapper skip that state. Its pool entry deliberately survives
— the pool index is `PMIX_NODEID` and must never be reused. The only thing
that ever brought such a node back was `--add-host`, because
`prte_ras_base_node_insert()` carries `PRTE_NODE_STATE_ADDED` onto an existing
pool entry; refusing add-host under a scheduler closes that.

**What the refusal took away, and `--activate` gives back.** Refusing
add-host under a scheduler also closed the *legitimate* case it had been
serving by accident: a node the scheduler **did** grant, sitting in the pool
with `node->daemon` NULL because a `--host`/`--hostfile` given at DVM startup
narrowed which pool entries got daemons, or because a released reservation
handed it back without one. `prte_ras_base_activate_hosts()` (the
`--activate` cmd line option, `PRTE_APP_ACTIVATE_HOSTS`) is that operation
and nothing more: it resolves a `--host`-syntax specification against the
node pool, marks the resolved entries `PRTE_NODE_STATE_ADDED` and calls
`prte_ras_base_activate_dvm_grow()`. It inserts no node, changes no slot
count, and calls no module — so `scheduler_owned` does not gate it, and it
cannot name anything the allocation does not already contain. A `:N` slot
extension is **refused** rather than ignored for the same reason: activate
has no authority to set slot counts.

**The same operation, asked for programmatically.** `PMIX_ALLOC_ACTIVATE`
is the allocation directive that says exactly this, naming its nodes with
`PMIX_HOST` and/or `PMIX_HOSTFILE`. `prte_ras_base_modify()` serves it
**itself**, before the module loop, for the same reason `scheduler_owned`
does not gate the command line: there is nothing for a module to do, and
routing it to whichever component owns the allocation would make the answer
depend on the RM in play — refusing under a scheduler the one size change
that is always safe under one. Both forms resolve through
`prte_ras_base_activate_nodes()`, so the syntax, the refusals and the
treatment of an already-joined node are one implementation and cannot drift
apart. The two differ only in how the hostfile arrives: the command line
folds it into the host list as `file=<path>`, the PMIx form carries it as
its own attribute, which is why the shared entry point takes a host
specification and a hostfile path as two arguments.

The programmatic form answers in **two phases**, as an extend does, because
there is no job behind it to make completion observable: the grant is
returned at once and the daemons are reported by the directed
`PMIX_DVM_IS_READY` (or `PMIX_ERR_DVM_MOD`) when the grow campaign drains.
The requester is recorded with `prte_plm_base_add_grow_requester()` rather
than on a session — an activation creates none — and the campaign adopts it
when it is recorded. Where no campaign will exist (outside elastic mode, or
when every named node is already in the DVM) the grant stays the answer and
`PMIX_SUCCESS` is returned at phase one, so nothing waits on an event no one
will send.

Two things about it are load-bearing:

- It runs **after** `prte_ras_base_add_hosts()` in `plm_base_receive.c`, and
  when the same request carries both it deliberately does **not** activate a
  grow of its own. Add-host's grow is asynchronous — the request has to be
  served before the nodes exist — and it launches on every node marked
  `ADDED`, so it sweeps up activate's too. A second grow posted here would
  race ahead of the insertion.
- Resolution is separated from commitment. A specification that fails
  anywhere marks nothing, so a bad token in a later app segment cannot leave
  pool entries marked `ADDED` for a grow that never runs — which is how a
  node gets relaunched later by some entirely unrelated request.

`+e` is **refused** here, with its own message rather than the generic
"invalid relative node syntax" — it is valid `--host` syntax, so a user has
every reason to try it. For `--host` it means "no application process running
on this node", which says nothing about DVM membership: most of what it picks
is already in the DVM, so honoring it would start no daemon and report
success.

The "every one of them" form is `+all` (the `+` prefix is what already marks
a token as *not* a hostname in this grammar). It selects every allocated node
that is not in the DVM, and finding none is success, not an error — the same
rule that makes naming an already-joined node a no-op.

The other indirect form is `file=<hostfile>`, read by
`prte_util_add_hostfile_nodes()` — the real parser, so `^host` exclusions,
aliases and its refusal of relative syntax inside a file all come along. Only
the **names** are used; a `slots=` in the file is not applied, which is both
consistent with the `:N` refusal and with what a hostfile handed to a tool
already does (it selects, it does not resize). Note the tool side matters:
`create_app()` in `prte_app_parse.c` absolutizes a relative `file=` path
against the *tool's* cwd, because the HNP is the process that opens it.

---

## An allocation a spawn brings with it

`PMIX_SPAWN_ALLOC` puts an entire allocation request **on** a spawn: the
value is an array of `pmix_info_t` beginning with the request's directive
(`PMIX_ALLOC_REQ_DIRECTIVE`) and continuing with exactly the info a
standalone `PMIx_Allocation_request` would have carried. The host obtains the
allocation, waits for it, and only then launches — what a launcher does for
itself when invoked outside an allocation, and what a caller otherwise has to
write by hand as "request, wait, read the id, spawn with
`PMIX_SPAWN_TARGET`".

The request itself is nothing new: `prte_ras_base_spawn_alloc()` splits the
array into its directive and its info and hands it to `prte_ras_base_modify`
like any other, so it reaches the same modules with the same semantics. Four
things about the *surroundings* are worth knowing.

- **Who asks, and who owns.** The requester is the process that asked for
  the spawn (`PRTE_JOB_LAUNCH_PROXY`): it is the one asking, the job has no
  processes yet, and who may use or release the reservation is decided by
  user, so the same user can target and release it. But a reservation made
  for the request is *owned* by the job being spawned
  (`ras_base_give_to_spawned_job()`, flagged by the request's `spawn_alloc`),
  so it lives as long as the job does. Left with the requester it would end
  when the requester did — a tool that spawns and leaves while its job runs
  would take the job's nodes with it, and a parent would keep a finished
  child's nodes until the parent ended. The job can own it from the start
  because the DVM names a job as soon as it receives it, before its
  allocation is asked for. An EXTEND, or a request naming its owner with
  `PMIX_ALLOC_TARGET`, keeps the ordinary owner.
- **Where the job waits.** The job is held by the *request* — not parked in
  `prte_cache`, which is drained by whatever DVM-ready event comes next and
  would launch it while its own allocation was still being obtained. Only
  once the answer is in does `prte_plm_base_spawn_alloc_granted()` decide:
  cache it if a grow is now in flight (`prte_ras_base_dvm_is_growing()`), or
  launch it at once if nothing is coming to make the DVM ready again.
- **Where the job runs.** A grant that names a session is resolved through
  the same `resolve_spawn_targets()` a `PMIX_SPAWN_TARGET` goes through, so
  the job maps onto what it was just given. Without that it would map onto
  everything *except* those nodes — a reservation is withheld from general
  use. A grant that names no session (ras/slurm's extend puts its nodes in
  the general pool) needs no target and gets none.
- **The two failures, kept apart.** A refused allocation fails the spawn with
  `PMIX_ERR_JOB_ALLOC_FAILED` and launches nothing; a *malformed* request —
  no directive, a value that is not an info array — is `PMIX_ERR_BAD_PARAM`,
  because nothing was asked of any allocator. And a spawn that fails *after*
  the grant hands the allocation back before its own error is delivered
  (`prte_ras_base_release_spawn_alloc()`, driven from
  `prte_plm_base_spawn_response`): a caller told its spawn failed is entitled
  to conclude it is not holding resources for it, and nothing else would ever
  release them — the job they were obtained for does not exist and never
  will. `PRTE_JOB_SPAWN_ALLOC_ID` is what records that debt; it is dropped
  once the job is running, from which point the allocation ends with the job
  that owns it, by the ordinary disposition for a reservation.

---

## `prte_ras_base_allocate()` — the driver

This state callback in `ras_base_allocate.c` is the heart of the
framework. Its phases:

1. **Reuse guard.** The DVM's initial (daemon-job) discovery is the
   fixed base allocation for the whole session, whoever provided it. If
   `prte_ras_base.allocation_established` is set and this is **not** the
   DVM's own daemon job, the base *reuses* the existing pool and jumps to
   display. Re-running discovery would re-read a hostfile, overwrite
   established per-node slot counts and clear
   `PRTE_NODE_FLAG_SLOTS_GIVEN`, hiding genuine oversubscription from the
   mapper — and re-reading an RM is no better, since a component that has
   already recorded its allocation must spend a return code saying so
   (`ras/slurm` answers `PRTE_EXISTS`) and one that does not would insert
   it twice. (The sanctioned way to grow an allocation is
   add-host/add-hostfile or an allocation request →
   `prte_ras_base_modify`.)
2. **Ask the allocator.** Walk `selected_modules` — one entry — calling
   `mod->module->allocate(jdata, &nodes)`, honoring the return protocol
   above.
3. **Empty-list handling.** If no module contributed and
   `prte_allocation_required` is set → fatal (`ras-base:no-allocation`).
   Otherwise fabricate a single node from `prte_process_info.nodename`
   with `slots = 1`, `state = PRTE_NODE_STATE_UP`, and set
   `prte_hnp_is_allocated`.
4. **Insert.** `prte_ras_base_node_insert(&nodes, jdata)` drains the
   list into the global pool (see below).
5. **Establish + display.** Set `allocation_established = true`; if
   `ras_base_verbose > 4`, dump the allocation
   (`prte_ras_base_display_alloc`). Honor `PRTE_JOB_DISPLAY_TOPO`.
6. **Report + advance.** Copy `total_slots_alloc` into the job, fire the
   `PMIX_NOTIFY_ALLOC_COMPLETE` event if `prte_report_events`, then
   activate `PRTE_JOB_STATE_ALLOCATION_COMPLETE`.

---

## `prte_ras_base_node_insert()` — nodes into the global pool

`ras_base_node.c` is where a component's working list becomes the
authoritative `prte_node_pool`. **NOTE: it removes every item from the
input list.** Walk it carefully before touching allocation code:

- **Multiplier.** `ras_base_multiplier` (default 1) fabricates N copies
  of every node via `prte_node_copy`, to simulate a large cluster from a
  small one; it also stamps `PRTE_JOB_MULTI_DAEMON_SIM` on the job.
- **HNP dedup.** The HNP's own node is already at pool index 0. Any
  incoming node that `prte_check_host_is_local()` matches updates that
  entry in place (slots, `slots_max`, aliases, `rawname`, attributes)
  instead of adding a duplicate, and sets `prte_hnp_is_allocated`. The
  slots, `slots_max` and `PRTE_NODE_FLAG_SLOTS_GIVEN` are taken only from
  the first allocation that holds the node: once `allocation_established`
  and `prte_hnp_is_allocated` are both set, naming it again (a session, an
  add-host) leaves them as they are, as for any other pool node, and only
  `PRTE_NODE_ADD_SLOTS` changes the count.
  `launch_orted_on_hn` + `NO_USE_LOCAL` handling can instead rename the
  HNP node to `"prte"`, flag it `PRTE_NODE_NON_USABLE`, and skip the
  dedup so the head node is left out of mapping.
- **General dedup.** For every other node, the first pool entry
  `prte_nptr_match` accepts decides add-vs-update - found in a
  `prte_node_index_t` of the pool built for the insert (`insert_list()`),
  not by walking the pool per node, which made inserting a large allocation
  quadratic. The index is built after the HNP rename below and grows with
  every node inserted, copies included. `PRTE_NODE_ADD_SLOTS` means
  "adjust the existing slot count" (clamped to `[0, slots_max]`) rather
  than replace it. **On a match the incoming object is released and the
  loop moves on**: the pool entry is authoritative, so the duplicate must
  not be added, must not have its slots counted into
  `total_slots_alloc` a second time, and must not be multiplied. This is
  the hot path on every elastic **re-grow** — a shrink removes the
  daemon but leaves the pool entry, so the regrant always arrives as a
  duplicate. Only `PRTE_NODE_STATE_ADDED` is carried across, because the
  DVM extension keys off it to decide where to launch.
- **Pre-assigned pool slots.** A component may choose a node's pool slot
  by setting `node->index` before handing it over; `node_insert` places
  it there rather than appending to the lowest free slot (falling back
  to an append if the slot is occupied). `ras/bootstrap` is the only
  component that does this, and it needs it — see its guide.
- **`PRTE_NODE_FLAG_SLOTS_GIVEN` is the slot authority, and it is
  per node.** The component that supplies a node says whether its count
  is a given — every RM component sets the flag, the hostfile/dash-host
  parsers set it for an explicit `slots=`/`:N`, and nobody sets it on
  the bare local-host fallback. `node_insert` carries the flag into the
  pool untouched; at launch `plm_base_launch_support` re-sizes only the
  nodes that lack it (from the topology, as `prte_set_slots` directs)
  and sums the job's session nodes into `jdata->total_slots_alloc`,
  which the PMIx server hands out as `PMIX_UNIV_SIZE` and
  `PMIX_MAX_PROCS`. A component that forgets the flag silently hands the
  job its nodes' core counts instead of its allocation.
  `prte_set_slots_override` is the deliberate escape hatch: it re-sizes
  even the given ones.
- **FQDN normalization, first.** `normalize_node()` truncates an FQDN to
  the short name with `prte_hostname_strip_domain()`, keeping the full
  name as `rawname` (which `plm/ssh` launches to) and an alias, unless
  `prte_keep_fqdn_hostnames` is set or the name is an IP. It runs over
  the whole list **before anything compares a name** - the
  `launch_orted_on_hn` check, the HNP dedup, the pool lookup. An
  allocation is where a resource manager's names enter the system, and
  the rule is that a name takes its final form where it enters, so that
  nothing downstream deals with domains. Normalizing after the lookup
  instead is how a PBS node file naming the HNP's node
  `n01.cluster.org`, on a host that calls itself `n01`, got that node
  into the pool twice and a second daemon started beside the HNP.
- **Name check, before that.** Every node on the list is held to
  `prte_util_node_name_ok()` (`util/dash_host`) - not empty, at most 255
  bytes, no space or control character, not beginning with `-` - and one
  that fails refuses the whole list with `ras-base:bad-node-name` before
  any node goes in, so the pool is left as it was. This is the one check
  for every resource manager's names (Slurm's environment and JSON, the
  PBS node file, `PE_HOSTFILE`, LSF, Flux) and for any component added
  later; do not add per-component copies. It is deliberately looser than
  `prte_util_host_name_ok()`, which `--host` and hostfiles are held to: what
  a resource manager calls a node is not PRRTE's to narrow. So a name may
  carry `& < > " '`, and the `--display ...:parseable` writers escape it
  with `prte_xml_escape()` (`util/name_fns`). The HNP applies the same rule
  to the name and aliases a daemon reports for its node
  (`prte_plm_base_daemon_callback`).
- **`DO_NOT_LAUNCH` daemons.** When the daemon job carries
  `PRTE_JOB_DO_NOT_LAUNCH` (offline mapper tests), a synthetic
  `prte_proc_t` daemon is attached to each node so the mapper sees a
  daemon without a live launch.
- Bumps `prte_ras_base.total_slots_alloc` by each node's slots — but only
  for a node it actually adds. A node the pool already held is skipped, so a
  `PRTE_NODE_ADD_SLOTS` adjust applied in place does not reach the total.
  That matters less than it looks, and it is worth knowing why before
  "fixing" it: **the framework total is not what a job reports.**
  `prte_ras_base_allocate` copies it into `jdata->total_slots_alloc` at
  `ALLOCATION_COMPLETE`, and `prte_plm_base_daemons_reported` then
  *recomputes* that field from the job's own session nodes at
  `DAEMONS_REPORTED` — which is before anything reads it, so
  `PMIX_UNIV_SIZE` / `PMIX_MAX_PROCS` and the packed launch message all
  carry the recomputed figure. `prte_ras_base.total_slots_alloc` is the
  framework's running description of the pool and nothing else.
- **An error return does not drain the list.** The contract is "removes all
  items", and it holds only on success: an error leaves what it had not
  reached still on the list, so a caller must `PMIX_LIST_DESTRUCT` rather
  than `PMIX_DESTRUCT`. The node in hand is released by `node_insert`
  itself, since by then it is off the list and not yet in the pool and no
  one else could.

---

## `--display-allocation` and cpus

- `prte_ras_base_display_alloc(jdata)` prints the whole `prte_node_pool`
  (name, `slots`, `max_slots`, `slots_inuse`, `state`, flags, aliases),
  in plain or `<allocation>` XML form (`PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT`).
  Guarded by `PRTE_JOB_ALLOC_DISPLAYED` so it prints once.
- `prte_ras_base_flag_string(node)` renders the node flag bitmask
  (`DAEMON_LAUNCHED`, `LOCATION_VERIFIED`, `OVERSUBSCRIBED`, `MAPPED`,
  `SLOTS_GIVEN`, `NONUSABLE`) for that display.
- `prte_ras_base_display_cpus(jdata, nodelist)` prints available
  processors per package for the requested nodes (`--display-cpus`).
  It resolves each requested name with `prte_node_match()`, which is the one
  place that knows how a name reaches a pool entry — the local-host aliases,
  the per-node alias list, and the fact that an entry may carry no name at
  all. It used to spell that walk out for itself and had already drifted:
  it compared `node->name` with no NULL check.
  **Its parseable form has to parse.** It used to emit
  `<processors node=x>` — an unquoted attribute value — wrapping
  `<pkg=0 cpus=0-7>`, which is not an element at all, while
  `--display map:parseable` writes the identical fact as
  `<package id="0" cpus="0-7"/>` in `prte_node_print()`. Two spellings of
  one fact, and the one here could not be read by any XML parser. Keep the
  two in step; the cpu list itself comes from
  `prte_hwloc_base_cpuset2ranges()` for the reason given in
  [`src/hwloc/AGENTS.md`](../../hwloc/AGENTS.md).

---

## Dynamic allocation: modify, reservations, elastic grow/shrink

The bulk of `ras_base_allocate.c` beyond the driver serves runtime
allocation changes. Understand these entry points before touching
elastic-DVM or PMIx_Allocation code:

| Base function | Role |
|---------------|------|
| `prte_ras_base_modify()` | The `modify` driver (also a state callback). Cycles modules (keyed by `req->key`) to serve a `prte_pmix_server_req_t`; on `PMIX_SUCCESS` calls `prte_ras_base_complete_request`, then invokes the requester's `infocbfunc`. |
| `prte_ras_base_alloc_owner()` | Called by `prte_ras_base_modify()` before any module: settle whom a `PMIX_ALLOC_NEW`/`EXTEND` is for (`PMIX_ALLOC_UID`/`GID`). See "Whom an allocation is for" below. |
| `prte_ras_base_add_hosts()` | Collect `PRTE_APP_ADD_HOSTFILE`/`PRTE_APP_ADD_HOST` directives across apps into a `PMIX_ALLOC_EXTEND` request and hand it to `prte_ras_base_modify`. Sets `prte_dvm_ready = false` until processed. |
| `prte_ras_base_activate_hosts()` | Collect `PRTE_APP_ACTIVATE_HOSTS` directives across apps, resolve them against the node pool, mark the resolved entries `PRTE_NODE_STATE_ADDED` and activate a grow. Adds nothing to the allocation, so it is permitted under a scheduler; must run after `prte_ras_base_add_hosts()`. Sets `prte_dvm_ready = false` when it activates a grow of its own. |
| `prte_ras_base_spawn_alloc()` | Serve the allocation request carried by a spawn (`PMIX_SPAWN_ALLOC`), in the name of the spawn's requester but owned by the job being spawned, so it ends with the job. Sets `*posted` when one is in flight - the request then holds the job, and the outcome arrives at `prte_plm_base_spawn_alloc_granted()`/`_failed()`. |
| `prte_ras_base_release_spawn_alloc()` | Give back an allocation obtained for a job that then failed to launch, calling `prte_plm_base_spawn_alloc_released()` when it resolves so the spawn's own error can follow. |
| `prte_ras_base_activate_nodes()` | Resolve one activation — a host specification, a hostfile, or both — against the node pool and mark the resolved entries `PRTE_NODE_STATE_ADDED`, reporting how many entries that changed. Shared by `--activate` and `PMIX_ALLOC_ACTIVATE`. Resolves and marks only: activating the grow is the caller's. |
| `prte_ras_base_complete_request()` | The heavy reservation router. For `PMIX_ALLOC_NEW`/`EXTEND` it resolves the destination `prte_session_t` (honoring `PMIX_ALLOC_TARGET`/`SHARE`/`INHERITANCE`/`ID`/`REQ_ID`), parses `PMIX_ALLOC_NODE_LIST`, inserts the nodes, and attaches them to the reservation (`add_nodes_to_session`). For `PMIX_ALLOC_RELEASE` it tears down a reservation named by its id alone, or shrinks out the nodes a release names - those of the named reservation, where it names one too - leaving the master's own node and any without a daemon in the general pool rather than shrinking them. Marks `PRTE_JOB_EXTEND_DVM` and re-launches daemons for grows. A NEW granted by a scheduler that directs by session control does not come here: see `prte_ras_base_adopt_session()`. |
| `prte_ras_base_adopt_session()` | Finish the session a scheduler instantiated for a NEW from the request its answer is for: owner namespace (the spawned job's, for the allocation a spawn carries), disposition, owner job, requester. It stays DETACHED, standing until released or timed out, unless the request asked to follow its owner (`PMIX_ALLOC_INHERITANCE`, `PMIX_SESSION_SEP` false) or is a spawn's, which follows the job. Gives the session back (teardown) if the request cannot have it. |
| `prte_ras_base_release_allocation()` | Session-destruct hook: cycles modules whose `release_allocation` matches `session->alloc_module`. |
| `prte_ras_base_shrink_complete()` | Offers a drained `prte_shrink_campaign_t` to every module's `shrink_complete`. |
| `prte_ras_base_teardown_reservation()` | Drop a reservation's hold on its nodes (clear `node->session` back to the default pool), deregister it, release the registry's reference on it, and — if `return_to_scheduler`, and there is a scheduler holding the allocation (`prte_ras_base.scheduler_owned`) and the DVM is elastic — shrink its daemon-carrying nodes out of the DVM. Otherwise the nodes stay, in the general pool. |
| `prte_ras_base_check_reservations_on_term()` | On namespace termination, fire each reservation's inheritance disposition (`PMIX_ALLOC_INHERIT_NONE`/`CHILD`/`CHILD_DEFAULT`/`DEFAULT`). |

### Whom an allocation is for

Every `PMIX_ALLOC_NEW` or `PMIX_ALLOC_EXTEND` a module is handed carries
`PMIX_ALLOC_UID` and `PMIX_ALLOC_GID`, the user and group the allocation is
for. `prte_ras_base_alloc_owner()` puts them there before any module is
called:

- a requester may name its own uid, and root any uid - no one else may name
  another user, the DVM's own user included, since none of them could act
  as one;
- a requester may name any group it belongs to
  (`prte_pmix_server_in_group()`, which looks the membership up afresh);
- anything else is refused with `PMIX_ERR_NO_PERMISSIONS`, and a uid other
  than the requester's named without a group with `PMIX_ERR_BAD_PARAM`;
- a requester that names neither gets its own, as PMIx stamped them on the
  request (`prte_pmix_server_requester_uid`/`_gid`). A spawn's allocation
  request carries the spawn owner's `PMIX_USERID` and `PMIX_GRPID` for this.
  A group filled in this way is still the group charged, but the
  reservation does not share with it: only a group the request named
  (`req->alloc_gid_named`, which `create_reservation()` turns into
  `PRTE_SESSION_FLAG_GROUP_ACCESS`) lets its members use the reservation.

Requests that grow the general pool by `--add-host`/`--add-hostfile` ask
for no allocation and are left alone.

**The module that serves the request owns the rest**, because only it knows
what it actually asked its scheduler for. It passes the uid/gid on, checks
that the scheduler's answer names the same ones - an answer naming another
user or group, or none, is the scheduler's error: fail the request and hand
back what was granted - and returns them in its answer. The base does not
repeat that check. What it does do, in `ras_base_complete_grow_request()`,
is refuse an answer that carries no `PMIX_ALLOC_UID`/`GID` at all
(`ras-base:alloc-owner-missing`), and record them as a new reservation's
`owner_uid`/`owner_gid` - never assumed from the requesting job. An
EXTEND's reservation keeps the owner it has.

- `ras/hosts` asks no one, so the allocation is for exactly what the
  request carries, and its answer is the request.
- `ras/pmix` sends them in the request. A NEW's session was made by the
  scheduler's directive before the answer came, for the owner the
  directive named, and `prte_ras_base_adopt_session()` checks that owner
  against the request's: a session made for anyone else is given back by
  tearing it down, which tells the scheduler it is over. For an EXTEND it
  compares the scheduler's answer in `owner_answered()`, **before**
  `merge_answer()` - which would fill the keys in from the request and
  hide an answer that left them out. On a mismatch it returns the grant
  with a `PMIX_ALLOC_RELEASE` (`giveback()`) naming the id and the granted
  nodes, which releases those nodes of the allocation and not what was
  held before. An answer whose `PMIX_ALLOC_NODE_RESOURCES` grants part of a
  node (a `PMIX_ALLOC_CPUSET` or `PMIX_ALLOC_DEVICES` for it) is returned
  the same way (`whole_nodes_answered()`, `ras-base:partial-node-grant`):
  a session holds whole nodes, and the grant is never widened to the whole
  node. Session control applies the same check
  (`prte_ras_base_check_node_resources()`) to `PMIX_SESSION_RESOURCES`.
- `ras/slurm` completes its requests itself. It answers with the DVM's
  own uid and gid, since `salloc` runs as that user and the job Slurm
  creates is that user's, and records them as the session's owner. Asking
  Slurm for the requested user and group is not done; the note on
  `prte_ras_slurm_serve_extend_req()` says what it would take.

### Who assigns an allocation's id

An allocation's `PMIX_ALLOC_ID` is assigned by whatever grants it, and is
how the allocation is named from then on. A requester names its request
with `PMIX_ALLOC_REQ_ID`, which need not be unique and is returned to it
alongside the `PMIX_ALLOC_ID`. So:

- `prte_ras_base_modify()` refuses a `PMIX_ALLOC_NEW` that carries a
  `PMIX_ALLOC_ID` (`ras-base:alloc-id-requested`, `PMIX_ERR_BAD_PARAM`)
  before any module sees it. An EXTEND or RELEASE may carry one: it names
  the allocation the request is for.
- The scheduler's answer carries the id (`ras/pmix` folds it into the
  request in `merge_answer()`); with no scheduler, `ras/hosts` assigns one
  (`assign_alloc_id()`); `ras/slurm` uses the SLURM job id.
- `ras_base_prepare_grow()` refuses a NEW that creates a reservation with no
  id (`ras-base:alloc-id-missing`) or with one that already names a
  reservation (`ras-base:alloc-id-in-use`, `PMIX_ERR_EXISTS`).
  `create_reservation()` never makes one up. Keeping the ids unique is the
  scheduler's job; the check stops a duplicate from making two
  reservations answer to one name.
- A session control `PMIX_SESSION_INSTANTIATE` must carry the scheduler's
  `PMIX_ALLOC_ID` too (`session_instantiate()` in
  `src/prted/pmix/pmix_server_session.c`), with the same two refusals.

**A `PMIX_ALLOC_REQ_ID` is turned into the `PMIX_ALLOC_ID` where it comes
in, and everything past that point works by `PMIX_ALLOC_ID`.** A req_id need
not be unique, so it names an allocation only to the job that requested it
(`session->requested_by`, set by `prte_session_set_requested_by()` and,
unlike `session->requestor`, never refreshed), and only if that job made
one request under it: `prte_get_session_object_from_refid()` takes the
requesting namespace and refuses more than one match with
`PRTE_ERR_BAD_PARAM` (`ras-base:req-id-ambiguous`). The places that take
one:

- an EXTEND naming only a req_id has the `PMIX_ALLOC_ID` added in
  `prte_ras_base_modify()` (`ras_base_resolve_req_id()`), before any module
  or scheduler sees it. A req_id that names none of the requester's
  allocations is left alone - `ras/slurm` reads an EXTEND's req_id as the
  name of the new request - and the base then refuses it as not found;
- a spawn's `PMIX_ALLOC_REQ_ID` (`PRTE_JOB_REF_ID`) is
  resolved against the spawn's requester in `plm_base_receive.c`;
- `ras/slurm`'s pending requests are named by the requesting namespace
  together with the req_id, and also by their `PMIX_ALLOC_ID`.

Any other job, or a later command, names the allocation by its
`PMIX_ALLOC_ID`, which every response returns and `PMIX_QUERY_ALLOC_IDS`
lists.

**An allocation a scheduler has queued but not granted has an id too.**
`ras/slurm`'s id is the Slurm job id, which exists from the moment the job
is queued, so a queued extend is answered with it at once and is registered
as a session flagged `PRTE_SESSION_FLAG_PENDING` - no nodes, but listed by
`PMIX_QUERY_ALLOC_IDS`, reported by `PMIX_QUERY_ALLOC_PROPERTIES` with a
`PMIX_ALLOC_STATUS` of `PMIX_OPERATION_IN_PROGRESS`, and named by a
`PMIX_ALLOC_REQ_CANCEL` that carries the id; once granted, such a cancel gets
`PMIX_ERR_EXISTS` with the id, if the requester may release it. Every other
lookup skips it
(`src/runtime/AGENTS.md`), so a spawn, extend, release or session directive
naming it is "not found" until it is granted; the checks that an id is free
count it (`prte_session_id_in_use()`, `prte_session_alloc_id_in_use()`).
The early answer goes only to a request from a PMIx client
(`prte_pmix_server_req_t.answer_when_queued`): `PMIX_SPAWN_ALLOC` reads
`PMIX_OPERATION_IN_PROGRESS` as the grant (`spawn_alloc_complete()`), so a
spawn's allocation is still answered when it is granted. See
[`slurm/AGENTS.md`](slurm/AGENTS.md).

### The time an allocation is for

With no scheduler (`!prte_ras_base.scheduler_owned`), the DVM serves a
request's `PMIX_ALLOC_TIME` itself: `ras_base_complete_grow_request()` sets
a NEW's limit to that long from now (`prte_pmix_server_session_set_limit()`,
the same timer session control uses), and adds an EXTEND's to what the
limit has left (`prte_pmix_server_session_extend_limit()`): an extension
extends the limit, it does not replace it, and an allocation with no limit
keeps none. A RELEASE's `PMIX_ALLOC_TIME` is taken off what the limit has
left (`ras_base_release_time()`), and `PMIX_ALLOC_TIME_LIMIT`, with an
EXTEND or a RELEASE, sets the limit from now. A release of time names its
allocation, and is never a release of the whole of it: one naming no nodes
changes the time alone. `PMIX_SESSION_EXTEND` and `PMIX_SESSION_REDUCE`
change the time the same ways. The session is terminated when the limit
expires, or at once when time is taken or set down to nothing. Nothing on this path read the key before, so an EXTEND asking only
for time found no node list, grew nothing and answered success.

Who may change a limit depends on who set it. One set by the scheduler, by
session control, or by a requester who may change the DVM
(`prte_pmix_server_dvm_permitted()`) carries `PRTE_SESSION_FLAG_LIMIT_HELD`,
and an owner's EXTEND naming a time is then refused
(`ras-base:limit-not-permitted`); a limit the owner set on its own request it
may change. That is judged in `ras_base_prepare_grow()`, before anything
about the session is changed. A time on a request for the general pool
(`PMIX_ALLOC_SHARE`) is refused - the pool has no lifetime to limit - and an
EXTEND that names no nodes, no time and no disposition extends nothing and
is refused with `PMIX_ERR_BAD_PARAM`, as session control refuses one.

Such an EXTEND is also not a resize: outside elastic mode,
`prte_ras_base_modify()` refuses an EXTEND only when it names nodes or a
scheduler serves it, as it does a NEW.

Under a scheduler none of this applies. The scheduler decided the time, and
tells the DVM with session control; the value in the request is not the
DVM's to apply.

### A request's directives arrive from a client and are typed by a client

`req->info` is the requester's own array: `pmix_server_alloc_fn` hands the
client's `pmix_info_t[]` straight through, and nothing between there and here
inspects it. So **never read `value.data.<member>` without first establishing
the type**. A `PMIX_ALLOC_ID` sent as an integer, taken as `.string`, is a
wild pointer, and the first `strdup`/`strcmp`/`PMIX_LOAD_NSPACE` of it faults
the **HNP**. `ras_base_get_string()` is the string reader every directive in
`ras_base_allocate.c` goes through, and it answers `PMIX_ERR_BAD_PARAM`
rather than ignoring a mistyped key, because a caller that mistyped one
needs to be told and not quietly handed a reservation it cannot name.
`prte_ras_base_parse_node_list()` does the same for `PMIX_ALLOC_NODE_LIST`.

`PMIX_ALLOC_INHERITANCE` has **two** legitimate spellings and both must be
accepted: `PMIX_ALLOC_INHERIT`, the attribute's own type and the one the PMIx
documentation's example uses, and a plain integer of some width.
`PMIx_Value_get_number()` takes either — name `PMIX_ALLOC_INHERIT` as the
destination type and it writes the `uint8_t` the disposition is. Read it that
way and never off a fixed union member: the disposition decides whether a
reservation's nodes go back to the scheduler, so it must be the one the caller
sent and not one a type confusion produced. PRRTE carried its own reader for
this until openpmix#4198 taught `PMIx_Value_get_number` the named integer
types; a PMIx older than that refuses the documented spelling.

### What a failed request must leave behind

- **A `PMIX_ALLOC_NEW` that fails after `ras_base_prepare_grow()` created its
  reservation unwinds it** (`prte_ras_base_teardown_reservation`, exactly as
  `pmix_server_session.c` unwinds a half-built session — teardown drops the
  registry's reference, which for a reservation that never launched anything
  is the only one it has). Otherwise the requester is told the request failed,
  never learns the allocation id, and can therefore never release a
  reservation that is still registered and still holding a reference on the
  owner job. Nodes an earlier `PMIX_ALLOC_NODE_LIST` already contributed stay
  in the pool — a pool index is a `PMIX_NODEID` and is never reused — and
  revert to the general pool still marked `PRTE_NODE_STATE_ADDED`, so the
  next grow adopts them, which is the right answer for nodes the allocator
  did grant.
- **A request that parked the DVM must give it back.**
  `prte_ras_base_add_hosts()` clears `prte_dvm_ready` and its caller parks the
  requesting job in `prte_cache`; only the grow's `VM_READY` re-entry
  (`state_dvm.c`) sets the flag again and drains the cache. A request that
  fails before it ever reaches a grow therefore left that job — and every job
  cached behind it — waiting on a DVM that would never be ready again, and
  nothing times that out. A mistyped `--add-hostfile` path was enough. Such a
  request is marked `dvm_held`, and `prte_ras_base_modify()`'s respond tail
  fails the requesting job and restores the flag. The marker lives on the
  request rather than being inferred from `prte_dvm_ready`, because that flag
  is also false while somebody *else's* grow is in flight and this must not
  cut that short. This is the same invariant the add-host refusal above is
  placed to protect, on the other side of the decision: refusing before
  posting keeps a request nothing will answer out of the machinery, and
  `dvm_held` covers the one that was posted and then failed.
- **A shrink that names no daemon is never broadcast.** A release may
  legitimately name only nodes that carry none — one a previous shrink handed
  back, one the DVM was never extended onto. Sending the command anyway is
  not harmless: the receiver sizes its target array from the packed count and
  PMIx refuses an unpack of zero values, so *every* daemon in the DVM logs
  `PMIX_ERR_UNPACK_INADEQUATE_SPACE` for a command that asked nothing of it.
  The guard lives in `ras_base_send_dvm_shrink`, which is the one place every
  caller passes through.

### Returning a reservation's nodes needs someone to return them to

"Return the nodes to the scheduler" - `PMIX_ALLOC_INHERIT_NONE`/`_CHILD`,
an explicit release - means shrinking their daemons out of the DVM. That
takes a scheduler or resource manager holding the allocation, to have them
back, and an elastic DVM, which can shed a daemon. Without either,
`prte_ras_base_teardown_reservation()` sends the nodes to the general pool
instead, whatever it was asked: with no scheduler the nodes are the DVM's
own, and a reservation's owner is not one who may take nodes out of the
DVM; a fixed-size DVM cannot, and used to broadcast the shrink anyway. A
release by node list follows the same rule (`ras_base_find_shrink_targets()`
takes a node a reservation holds back into the general pool). Taking a node
out of a DVM with no scheduler is a release of a general-pool node, which
`ras_base_release_permitted()` holds to `prte_pmix_server_dvm_permitted()`.

### Nothing shrinks the DVM while it is growing

A shrink is broadcast to every daemon, and a daemon that has not reported
home yet cannot be reached: its campaign would neither complete nor abort,
and every later job would park at the `LAUNCH_APPS` hold (#2617).
`prte_ras_base_dvm_is_growing()` says whether any daemon is still joining.

- **A release asked of us** waits for the grow before it does anything:
  `prte_ras_base_modify()` parks the whole request on
  `prte_ras_base.deferred_releases`.
- **Every shrink waits too, whatever decided it**: a scheduler's reduction
  of a session (`PMIX_SESSION_REDUCE`), a session that ended and gives its
  nodes back, a release. `ras_base_send_dvm_shrink()` holds one that would
  go out mid-grow on `prte_ras_base.deferred_shrinks`, campaign and all.
  Without that, a scheduler that granted a node and at once directed its
  release - before the daemon the grant called up had started - sent a
  shrink the new daemon never got. The daemon joined and stayed, and the
  campaign reported the shrink done after its departure wait.
- **Both are replayed when the grow drains**
  (`prte_ras_base_replay_deferred_releases()`, from
  `prte_plm_base_grow_drain()` on either outcome): held shrinks first, then
  parked releases. A shrink replayed while another grow has started is held
  again. On teardown, `prte_ras_base_flush_deferred_releases()` answers the
  releases and aborts the shrinks.
- **A held campaign's departure wait has not started**: that begins when
  the broadcast completes (`shrink_campaign_complete`).

### Tearing a reservation down releases it — which is why the job side counts

`prte_ras_base_teardown_reservation()` gives the nodes back, drops the owners
and the retained owner job, disarms the session's time limit, removes the
session from `prte_sessions`, **and releases it**. The release has to happen
here: deregistering puts the object beyond `prte_finalize`'s sweep over
`prte_sessions`, so nothing later would ever reclaim it.

That is only safe because the job-side pointers into a session —
`prte_job_t::session` and every entry of `::target_sessions` — are **counted**
references (`prte_set_job_session()` takes them; `prte_job_destruct` gives
them back). A reservation is routinely torn down while jobs are still running
in it: `prte_ras_base_check_reservations_on_term()` fires the disposition when
the *owning* namespace terminates, and jobs spawned into the reservation by
someone else can still be alive. Those jobs keep the object valid for as long
as they can read it, and the last one to go is what frees it. Both halves are
pinned by `test_teardown_reservation()` in `test/unit/ras/test_ras.c`.

Two consequences worth knowing. The release is conditioned on the session
still being registered, which makes teardown idempotent — a second teardown
drops no second reference. And a caller that reads the session *after*
teardown must hold its own reference across the call: `reclaim_session()` does
exactly that, because it still has to report completion to the scheduler.

Disarming the timer is load-bearing for the same lifetime reason: the limit is
on a lifetime that has just ended, and a timer left armed fires
`session_timeout_cb()` on a reservation that no longer exists and terminates
whatever jobs are still recorded in `session->jobs`.

**A reservation requested by a tool lives and dies with that tool**, and
that hangs on the daemon being told when the tool goes. It is not a child,
so no waitpid fires for it; the connection drop that follows a clean
`PMIx_tool_finalize` raises no lost-connection event either, because PMIx
has already marked the peer finalized. The only notice is PMIx's
`client_finalized` upcall, which reaches tools from
`PMIX_CAP_TOOL_FINALIZED` onwards — `_client_finalized()`
([`src/prted/pmix/pmix_server_gen.c`](../../prted/pmix/pmix_server_gen.c))
turns it into `PRTE_PROC_STATE_TERMINATED` for a job flagged
`PRTE_JOB_FLAG_TOOL`, which is what eventually walks the table above.
Without that the disposition never runs at all, and a grow driven from a
command line strands its nodes for the life of the DVM: out of the general
pool, and held by a reservation its owner's later commands can use but
nothing returns.

Elastic shrink is a two-phase collective: `PMIX_ALLOC_RELEASE` records a
`prte_shrink_campaign_t`, xcasts the shrink command with a completion
callback (`shrink_xcast_complete` → thread-shifted
`shrink_campaign_complete`), which does a single batch routing-tree
repair and per-target HNP teardown.

**The teardown accounts the node out of every job that used it.**
`release_node_procs()` kills the procs still running there, and then takes
*every* application proc off the node - the ones that had already finished
too - through `prte_state_base_recover_resources()`, which also drops the
node from a job's map once that job has nothing left on it. A finished proc
normally stays on its node until its whole job ends, because its daemon
reports the job's procs together; once the node has left the DVM that is
wrong. The job's map is what a daemon joining later is told about the job
(the catch-up in `src/util/nidmap.c`), so a daemon started on the same node
again took the finished proc for its own and registered it as a local client
of a job with no local procs there - its PMIx server then never answered a
`PMIx_Get` about that job (#2980) - and the proc's slot stayed counted
against the node. The ranks stay in their jobs; `prte_job_pack` carries a job
with an unplaced rank (see `src/runtime/data_type_support/AGENTS.md`). Outside `prte_elastic_mode` a release
that would remove a daemon is refused (see "Only an elastic DVM changes
size" above).

**The broadcast completing is not the shrink being done.** It means every
daemon has *received* the shrink. A target lingers after that - until its
part of the broadcast's acknowledgement is through, and up to the bounded
departure timer in `prted_comm.c` - and until it exits it still holds its
node, its PMIx session rendezvous included. A daemon started on the node in
that window cannot take the rendezvous, and exits ("failed to report
back"). So `shrink_campaign_complete` does the internal teardown at once,
but what the campaign *reports* waits in a `ras_base_departure_t` on
`prte_ras_base.departures`:
- the modules' `shrink_complete` hook;
- a torn-down session's `PMIX_SESSION_COMPLETE`, and a reduced one's
  `PMIX_SESSION_RETURNED`;
- the requester's phase-two event.

Each target's later comm failure - the "already-departed" echo `errmgr/dvm`
used only to ignore - calls `prte_ras_base_daemon_departed()`. The reports
go out when the last target has gone, or after `ras_base_departure_timeout`
seconds (default 5) for a departure we are never told of. Without this, a
scheduler re-granting a returned node at once - which a waiting request
makes it do - always lost the race (openpmix/prrte#2491).

---

## Sessions, pools, and the SLURM node→session deviation

A `prte_node_t` carries a `session` backpointer. **`session == NULL`
means the node belongs to the default (unreserved) pool**; a non-NULL,
non-default session means the node is *reserved* and withheld from
general use. The mapper filters nodes by session, so this is how
reservation and elastic-DVM node pools keep jobs on their intended
nodes.

A subtle but deliberate deviation lives in `slurm/ras_slurm_module.c`
(`prte_ras_slurm_assign_new_session`): the SLURM RAS migration creates a
`prte_session_t` per SLURM jobid **to track the allocation group**, and
retains a reference to each real (pool-bound, daemon-carrying) node in
that session — but it **intentionally leaves `node->session == NULL`**.
Those nodes form the DVM's *startup/default* session and must stay in the
general pool; the session object is only a tracking handle for later
identification/release, not a reservation. Do not "fix" this by setting
`node->session` — it would withhold the whole base allocation from
mapping. (This is captured in repo memory: *Node-reservation SLURM
deviation*.)

---

## Globals and MCA params

`prte_ras_base` (`base.h`, defined in `ras_base_frame.c`):

| Field | Meaning |
|-------|---------|
| `selected_modules` | The selected component. A one-entry list so every consumer can iterate it. |
| `scheduler_owned` | Does an external RM own our allocation? Copied from the selected module. |
| `total_slots_alloc` | Sum of `slots` across the pool. |
| `multiplier` | `ras_base_multiplier` — fabricate N daemons/node to simulate scale (default 1). |
| `launch_orted_on_hn` | `ras_base_launch_orted_on_hn` — run a daemon on the head node, which hosts the procs there. Registered in `prte_register_params()`, not here: the HNP reads it at `pmix_server_init()`, before `ras` opens, to leave that daemon the node's PMIx rendezvous names (see `src/prted/pmix/AGENTS.md`). |
| `allocation_established` | Latched true once the first allocation completes; drives the reuse guard. |

MCA params: `prte_ras_base_multiplier`,
`prte_ras_base_launch_orted_on_hn` (framework, registered with the runtime's
own parameters - see above), plus per-component params
documented in each component's guide.

---

## Conventions and gotchas

- **`allocate` appends to the list; the base owns the pool.** Never add
  to `prte_node_pool` from a component — build `prte_node_t`s and append
  to the `nodes` list; `node_insert` places them.
- **Slot conventions.** `slots` = usable slots; `slots = -1` (in the
  `hosts` hostfile parser) is a marker for "not specified, compute from
  topology later". Set `PRTE_NODE_FLAG_SLOTS_GIVEN` only when the count
  is authoritative. `slots_max = 0` means "no max".
- **Return `TAKE_NEXT_OPTION`, not an error, when the env is absent** —
  it is what lets `hosts` (and the local-node fallback) run.
- **The reuse guard is load-bearing** for spawn/child jobs — don't
  bypass it.
- **The framework's `close` hook lives in `ras_base_frame.c`.**
  `prte_ras_base_close` is defined there and wired into the framework
  DECLARE; there is no separate close file. (An orphaned
  `ras_base_close.c` — never in `base/Makefile.am`, referencing
  long-gone `active_module`/`ras_opened` fields — was removed.)
- **`ess/hnp` opens the framework; `prte_finalize` closes it.** That
  split is deliberate and is the one thing to know before moving either
  call. `session_des` → `prte_ras_base_release_allocation` walks
  `selected_modules`, and the sessions are torn down *after*
  `prte_ess.finalize()` has returned, so the close has to wait for them;
  `prte_finalize` does it immediately after that teardown, guarded by
  `PRTE_PROC_IS_MASTER` (a daemon never opens `ras` — only the HNP may
  allocate — so a daemon must never close it either). Closing it is what
  gives every selected module its `finalize`: `ras/slurm` frees its
  session stack, its shrink trackers and its pending extend requests
  there, and until the close existed none of that ever ran. Get the
  order backwards and nothing crashes — `PMIX_LIST_DESTRUCT` leaves the
  list empty but walkable — the allocation is just silently never
  released.
- **A `prte_node_t` only acquires a `topology` when its daemon reports
  in.** Any pool walk that dereferences `node->topology` must NULL-check
  first — the pool routinely holds allocated-but-not-yet-launched nodes
  (a node just added by a grow, or the whole allocation before
  `LAUNCH_DAEMONS`). Both `--display-topo` and `--display-cpus` are pool
  walks.
- **`PMIx_Argv_split()` answers "nothing" with NULL, not with an empty
  array.** A string that is empty or all delimiters — `""`, `";;"` — splits
  to a NULL `char**`, so every caller must check before indexing it. This is
  reachable from user input: `--display topo=';'` used to fault the HNP in
  `prte_ras_base_allocate`'s topology dump.
- **A parser reading an RM's file or env must tolerate malformed input.**
  These run on the HNP, so a NULL deref on a blank line faults the HNP.
  `strtok_r` returns NULL for a short line; `fgets` does not guarantee a
  trailing newline; and every `ctype.h` call needs its argument cast to
  `unsigned char` (a plain `char` is UB for any byte with the high bit
  set).
- Standard PRRTE rules apply: `prte_config.h` first, braces on every
  block, `NULL ==`/constant-on-left, no new warnings,
  `PRTE_ERROR_LOG`/`PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOC_FAILED)`
  on failure.

---

## `--enable-testbuild-launchers` — compile-only, and it requires a DSO

Several ras components are gated on third-party headers that most
machines do not have, so they are silently skipped by nearly every
developer build and every CI job — which is exactly where an edit can sit
broken indefinitely. `ras/flux` needs Flux *and* jansson; `ras/slurm`
compiles a `scontrol --json` parser only when jansson is
found, and **jansson defaults to `--with-jansson=no`**, so the stub is
what almost everyone builds.

`--enable-testbuild-launchers` builds them anyway, against
declaration-only stand-ins:

| Header | Stands in for | Used by |
|--------|---------------|---------|
| [`base/testbuild_jansson.h`](base/testbuild_jansson.h) | `<jansson.h>` | `ras/slurm` (the `ras_slurm_jansson*.c` files), `ras/flux` |
| [`flux/testbuild_flux.h`](flux/testbuild_flux.h) | `<flux/core.h>`, `<flux/hostlist.h>`, `<flux/idset.h>` | `ras/flux` |
| [`lsf/testbuild_lsf.h`](lsf/testbuild_lsf.h) | `<lsf/lsbatch.h>` | `ras/lsf` |

### A stubbed component MUST be a DSO

Nothing behind those declarations is implemented, so the object files
come out with unresolved `lsb_*`/`flux_*`/`json_*`/`hostlist_*`/`idset_*`
references. Where they land decides whether the tree even builds:

- **As a run-time loadable plugin** the unresolved references are fine.
  Creating a shared object does not require them to resolve; the loader
  refuses the `dlopen` later and the framework simply never sees the
  component.
- **Linked statically into `libprrte`** they are fatal. Every PRRTE tool
  links that library, and the link fails on the first one:

  ```
  /usr/bin/ld: ../../../src/.libs/libprrte.so: undefined reference to `flux_open_ex'
  ```

So **every component with a testbuild stub must be in the default
`--enable-mca-dso` list** in [`config/prte_mca.m4`](../../../config/prte_mca.m4)
— today `plm-lsf`, `ras-lsf`, `ras-flux` and `ras-slurm`
(`ras/slurm` is on the list because it compiles the jansson parser). That
is also the right layout regardless of the stubs: it keeps a third-party
dependency out of `libprrte` and therefore out of every PRRTE tool.
Adding a stub without adding the component to that list breaks the build
for everyone.

### It must also not *call* a stub

`dlopen` failing is a Linux-and-friends guarantee, not a universal one.
On macOS a plugin is a bundle built with a flat namespace: it loads
happily and the unresolved call becomes a jump to address 0 the moment
someone makes it. So a stubbed component's `query` must decide whether
this machine is even its environment **before** it touches the library —
`getenv("LSB_JOBID")` for `ras/lsf`, `getenv("FLUX_URI")` for `ras/flux`.
That is the framework convention anyway (see the `allocate()` return
protocol above); with a stub it is also what keeps `prte_init` from
segfaulting.

Given both, a tree configured this way builds, links and runs — CI
depends on that, since every build job configures
`--enable-testbuild-launchers` and then runs `make check`, `make install`
and a live `prterun`. What it cannot do is any actual work: nothing is
parsed and no broker is contacted, so re-check such a tree after touching
`ras/flux`, `ras/lsf` or the `ras_slurm_jansson*.c` files (a normal build will not
tell you that you broke them), and do not install one over a good
installation.

Adding a stub is deliberate work, not boilerplate: declare only what the
component actually calls, and keep the signatures faithful. A wrong
prototype here compiles and then mismatches the real library.

---

## Testing

| Layer | What it covers |
|-------|----------------|
| [`test/unit/ras/test_ras.c`](../../../test/unit/ras/) (`make check`) | `prte_ras_base_node_insert` (dedup, drain, slot accounting, `ADD_SLOTS` clamping, FQDN normalization, HNP dedup, pre-assigned pool slots), the module vtable contract for every static component, `prte_ras_base_select` priority ordering, `prte_ras_base_flag_string`, and `ras/slurm`'s detect-and-report half — query gating on `SLURM_JOBID` at priority 50, then `allocate()` expanding a compressed `SLURM_NODELIST` and refusing a tainted jobid or an over-length nodelist. That last part is driven **through the framework** (find the component, query it, call the module it returns) rather than by naming its symbols, because `ras-slurm` is a plugin and has none in `libprrte`; keep it that way. It skips with a printed reason when the component is not there to be found. |
| [`contrib/dockerswarm/run-tests.sh`](../../../contrib/dockerswarm/) (`linux`) | The multi-node paths: grow/shrink/re-grow leaving exactly one daemon per node (a duplicated pool entry launches two), `--add-hostfile` growing a live DVM through `add_hosts → ras/hosts` (there is no scheduler in the swarm, so `ras/hosts` is the selected module and is asked directly) including the `slots=+N` in-place adjust, `--activate` bringing an allocated-but-idle node into the DVM (one left out by `prte_max_vm_size`, and two a shrink handed back, named through `file=`) while refusing a host the allocation does not contain and refusing to apply the hostfile's `slots=`, the same operation asked for through `PMIX_ALLOC_ACTIVATE` (`elastic activate`, both the `PMIX_HOST` and the `PMIX_HOSTFILE` form, including its two-phase completion), and **`ras/slurm`'s whole modify surface** against a faked scheduler (below). |
| Live RM | PBS/LSF/Flux discovery still needs a real scheduler; there is no substitute. |

**`ras/slurm`'s `modify` surface is covered in `contrib/dockerswarm`, not
in the unit test.
** Extend, release and cancel run
`salloc`/`scontrol`/`scancel` and only mean anything across several nodes, and each
of them returns `PRTE_ERR_NOT_AVAILABLE` outright unless the component's
**extensions** were built — which needs jansson *and* SLURM 24.05 or later
at configure time (`PRTE_HAVE_SLURM_EXTENSIONS`, see
[`slurm/configure.m4`](slurm/configure.m4) and
[`slurm/AGENTS.md`](slurm/AGENTS.md)). A `make check` build, which by
default has no jansson, cannot reach a line of it. Both container
harnesses pass `--with-jansson` deliberately and are the only automated
builds anywhere that even compile the `ras_slurm_jansson*.c` files — but only
[`contrib/slurmswarm`](../../../contrib/slurmswarm/) *runs* it, against ten
containers holding a real `slurmctld`. `validate_hostname`,
the commands it runs and the JSON parser live on that path only
and are exercised there, as are the paths that exist purely to survive a
misbehaving scheduler (a failing `scancel`, unparsable JSON, a request
cancelled while its job is still `PENDING`) — the last of which a live
scheduler produces by itself when asked for more nodes than exist, while the
first two are armed by the wrapper described in
[slurmswarm AGENTS.md §14](../../../contrib/slurmswarm/AGENTS.md).

The unit test builds the global job/node/session arrays by hand (the
real ones come from `prte_init()`, which wants a live ESS) — follow that
pattern rather than trying to bring up a DVM in `make check`.

---

## Debugging

```sh
prte --prtemca ras_base_verbose 5 ...     # trace selection + allocation + node_insert
prun --display allocation ...             # print the job's node list
prte --prtemca ras_base_multiplier 8 ...   # fake an 8x-larger cluster
```

Verbosity ≥5 prints the final component priority list, each module's
allocate attempt, and every node inserted with its slot count — start
there.

Note that `prun --display allocation` renders the **job's** node list
(`rmaps_base_support_fns.c`), not the global pool: nodes held in a
reservation created by an elastic grow are withheld from a general job
and will not appear. The pool dump proper
(`prte_ras_base_display_alloc`) only fires on the daemon job under
`ras_base_verbose > 4`.

---

## Where to go next

Each component directory has its own `AGENTS.md`:

- [`hosts/AGENTS.md`](hosts/AGENTS.md) — the default; read this second.
- [`slurm/AGENTS.md`](slurm/AGENTS.md) — SLURM, with full elastic modify.
- [`pbs/AGENTS.md`](pbs/AGENTS.md) — PBS/Torque/Cobalt nodefile.
- [`lsf/AGENTS.md`](lsf/AGENTS.md) — LSF `lsb_getalloc`.
- [`gridengine/AGENTS.md`](gridengine/AGENTS.md) — SGE `PE_HOSTFILE`.
- [`flux/AGENTS.md`](flux/AGENTS.md) — Flux `resource.R`.
- [`pmix/AGENTS.md`](pmix/AGENTS.md) — query a host PMIx scheduler.
- [`bootstrap/AGENTS.md`](bootstrap/AGENTS.md) — launcher-less bootstrap DVM.
- [`simulator/AGENTS.md`](simulator/AGENTS.md) — synthetic allocation for testing.
- [`testrm/AGENTS.md`](testrm/AGENTS.md) — fixed-hostfile fake RM.
</invoke>
