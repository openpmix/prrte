# AGENTS.md — `src/runtime`

Orientation for AI agents and human contributors working in `src/runtime/`.
This is a map, not the rulebook: the authoritative project guidance lives in
the top-level [`AGENTS.md`](../../AGENTS.md) and under [`docs/`](../../docs/).
When this file and those disagree, **the docs win** — and please fix this
file.

---

## What lives here

`src/runtime` is the foundation the rest of PRRTE is built on. It is not a
framework and has no components: it is the process lifecycle, the global
state, and the object model. Practically everything else in the tree
includes [`prte_globals.h`](prte_globals.h).

Five separable things share the directory:

| Area | Files | What it is |
|------|-------|------------|
| **Object model & globals** | `prte_globals.[ch]` | The three central data structures (`prte_job_t`, `prte_node_t`, `prte_proc_t`), plus `prte_session_t`, `prte_app_context_t`, `prte_topology_t`, the launch-fence campaign objects — their class instances, and the global registries (`prte_job_data`, `prte_node_pool`, `prte_sessions`, ...) with the lookup functions over them. |
| **Lifecycle** | `prte_init.c`, `prte_finalize.c`, `prte_quit.[ch]`, `prte_locks.[ch]` | The three-stage startup (`prte_init_minimum` → `prte_init_util` → `prte_init`), teardown, the "stop looping the event base" path, and the one-shot mutexes that keep re-entrant shutdown from bouncing. |
| **MCA parameters** | `prte_mca_params.c` | `prte_register_paramfile_params()` — the parameters naming the MCA parameter files, registered ahead of those files being read — and `prte_register_params()`, every other `prte_*` MCA variable, registered once afterwards. |
| **Threads & timers** | `prte_progress_threads.[ch]`, `prte_worker_pool.[ch]`, `prte_wait.[ch]` | Named progress threads (event base + engine thread + refcount), the process-wide pool of worker threads built on top of them, the SIGCHLD/waitpid plumbing, and the `PRTE_DETECT_TIMEOUT`/`PRTE_TIMER_EVENT` macros. |
| **Sub-directories** | [`data_server/`](data_server/AGENTS.md), [`data_type_support/`](data_type_support/AGENTS.md) | The PMIx publish/lookup service, and the pack/unpack/copy/print functions for the objects above. Each has its own AGENTS.md. |

---

## The three-stage init, and why it is three

Tools do not all need the same amount of runtime, and some of them need a
*part* of it before they can decide what else to do. Hence:

```
prte_init_minimum()   PMIx version check, installdirs, MCA var system,
                      prte_register_paramfile_params(), MCA param files
                      preloaded, bootstrap params, prte_register_params().
                      No event base, no frameworks, no globals.
        │
        ▼
prte_init_util(flags) + malloc/output init, hostname, stack handlers,
                      system limits, prtebacktrace.  Records proc_type.
        │
        ▼
prte_init(argc,argv,flags)
                      + event base, locks, proc_info, hwloc, the global
                        arrays, prte_default_session, schizo + ess
                        selection, prte_ess.init(), the cache and the
                        launch-fence arrays.
```

Each stage is idempotent behind its own `static bool` (`min_initialized`,
`util_initialized`, `prte_initialized`). `prte_register_params()` has its
own `passed_thru` guard because `mpirun` reaches it twice.

**A parameter given a value it cannot have stops us.** PMIx reports it when
the parameter is registered, and keeps the default. Few registrations look at
what they are returned, so each tool asks
`pmix_mca_base_var_check_settings("prte")` once every framework it opens has
registered: the HNP and the daemons at the end of `prte_ess.init()`, `prun`,
`pterm` and `prte_info` in their `main()`. Open another framework after that,
and its parameters need another check. Covered by
`test/unit/tools/check_bad_setting.py`.

**Consequences for anything you add here:**

- Something registered in `prte_register_params()` is available to *tools*
  that never call `prte_init()`. Something set up in `prte_init()` is not.
- MCA variables read their environment exactly once, on first registration.
  That is why the bootstrap daemon has to publish the DVM-wide parameters it
  reads out of `prte.conf` (`prte_ess_base_bootstrap_params()`) *before*
  `prte_register_params()` runs, and why that call sits where it does.
- **Registration is in two phases, and the order is load-bearing.** The MCA
  parameter files are applied by publishing their contents into the
  environment (`prte_preload_default_mca_params()` — it never touches the
  variable system directly), so by the rule above, anything registered
  *before* the preload reads an environment that does not yet hold the files'
  values and ignores the file entirely. Every `prte_*` parameter used to do
  exactly that, along with all of RML, OOB and grpcomm — the same file could
  set `plm_ssh_num_concurrent` (registered later, at framework open) and be
  obeyed, and set `rml_base_radix` and be ignored. Swapping the two calls is
  not the fix, because `prte_param_files` and `prte_override_param_file` are
  themselves MCA parameters and say which files to read. So
  `prte_register_paramfile_params()` registers just those (plus
  `prte_suppress_override_warning` and `prte_bootstrap`, which
  `prte_init_minimum` acts on before phase two), the files are preloaded, and
  `prte_register_params()` registers everything else afterwards. **Register a
  new parameter in phase two** unless it is needed to find the files — a
  parameter registered in phase one cannot be set from a parameter file.
- The global arrays (`prte_job_data`, `prte_node_pool`, `prte_sessions`,
  `prte_node_topologies`) are **NULL** until `prte_init()`. Any function
  reachable from a tool or a parser has to tolerate that.

---

## The object model

### Class hierarchy — get the declared parent right

Every object here is a PMIx reference-counted object. The parent named in
`PMIX_CLASS_INSTANCE` **must be the type actually embedded as the struct's
first member**. The class system runs the whole ancestor chain's
constructors and destructors, so naming a wider parent than the struct
embeds makes those run over the object's own leading fields.

`prte_session_t` embeds `pmix_object_t` and was registered against
`pmix_list_item_t`. The constructor damage was invisible (`session_con` runs
afterwards and rewrites the same bytes), but `pmix_list_item_destruct`
asserts that the item is not still on a list, and under a debug PMIx it read
that "refcount" out of the middle of the session's own data and aborted the
process. It survived for as long as it did only because
`prte_default_session` — the one session that always exists — is never
released.

Current parents: `prte_job_t`, `prte_node_t`, `prte_proc_t`,
`prte_attribute_t`, and the two campaign objects are `pmix_list_item_t`
(they really do go on lists); `prte_app_context_t`, `prte_job_map_t`,
`prte_topology_t`, `prte_timer_t`, and `prte_session_t` are `pmix_object_t`.

### Who owns whom

This is the part that bites. The rules, and the reason for each:

| Reference | Counted? | Why |
|-----------|----------|-----|
| `job->procs[]`, `job->apps[]` | yes | the job owns them |
| `node->procs[]`, `node->daemon` | yes | the node owns them |
| `proc->node` | **no** — borrowed | retaining it would close a cycle with `node->procs`/`node->daemon`; neither side could ever reach zero, so nothing would be freed. `prte_node_destruct` clears the backpointer on every proc it knows about, so a proc that outlives its node points at NULL rather than at freed memory. |
| `node->session` | **no** — borrowed | same reason, against `session->nodes`. `prte_ras_base_teardown_reservation` clears it when a reservation is torn down, and `session_des` clears it on every node it still holds. |
| `session->nodes[]` | yes | a reservation withholds its nodes |
| `session->jobs[]` | **no** — borrowed | a job's lifetime is governed by the global job pool, not by the session it ran in |
| `session->owner_job` | yes | |
| `job->session`, `job->target_sessions[]` | yes | a reservation is torn down while the jobs that ran in it may still be alive, and teardown deregisters the session — putting it out of reach of every later sweep. So the registry cannot be the last owner, and the job side has to keep the object valid for as long as it can read it. Set with `prte_set_job_session()`; `prte_job_destruct` releases the primary and every target. No cycle: `session->jobs[]` borrows. |
| `node->topology` | yes | a topology outlives any one node pointing at it |
| `map->nodes[]` | yes | `prte_job_map_destruct` releases every node it holds — so anything that *puts* a node in a map must retain it |

`prte_job_destruct` also has to reach into the job's attributes and release
the pointers hiding in them (`PRTE_JOB_TIMEOUT_EVENT`,
`PRTE_SPAWN_TIMEOUT_EVENT`, `PRTE_JOB_ABORTED_PROC`, `PRTE_JOB_INFO_CACHE`):
an attribute holding `PMIX_POINTER` is invisible to the generic attribute
teardown.

### The global registries

`prte_job_data` and `prte_sessions` are **slot maps, not append-only logs**:
`prte_set_job_data_object` / `prte_set_session_object` scan for the first
free slot and reuse it, and the destructors NULL their own slot out. Two
things follow — a destroyed object silently vacates its index, and the index
you were handed can be handed to somebody else later.

The lookups are linear scans over the whole array. That is fine at DVM
scale, but do not put one inside a per-proc loop on a launch path.

The same goes for finding a node by name. `prte_node_match()` and
`prte_nptr_match()` walk a list or the pool, which is right for one lookup
and quadratic for one lookup per line of input - a hostfile of 40000 lines
took 27 s to read when each line was looked up against the lines before
it. A pass that looks up many names builds a **`prte_node_index_t`**
(`prte_node_index.[ch]`) instead: a hash from every name and alias to the
nodes carrying it, with each node's position (its place on the list, or its
pool index), so `prte_node_index_match_name()` and
`prte_node_index_match_node()` return exactly the node the walks would
have reached first. The index borrows its nodes and is built for one pass;
a caller that appends, renames or removes a node while it holds one says so
(`_append`, `_add_alias`, `_remove`), and nothing keeps a global index in
step with the pool. The hostfile parser and filter, `ras/hosts`'
add-hostfile reader and `prte_ras_base_node_insert()` use one.
`test_runtime`'s `test_node_index` checks it against the walks over
randomized lists and pools, aliases, our own nodename and `localhost`.

### What a registry holds is not what it is authoritative for

A `prted` has all three registries, and parts of all three are stale on it
by design. Its node pool carries a node's *identity* — the nidmap ships
names, aliases, daemon vpids and pool slots and nothing else — so `slots`,
`slots_max`, `slots_inuse` and node `state` read back default-constructed.
Its `prte_sessions` holds the default session and no other. And its copy
of a job carries a `prte_proc_t` for every proc, but it advances `pid`,
`state` and `exit_code` only for the procs it hosts: proc states travel
*up* to the master in `PRTE_PLM_UPDATE_PROC_STATE` and are never sent back
down, because no daemon needs a peer's. So an entry for a proc on another
node reports what the launch message shipped, for the life of the DVM.

None of that fails loudly. A stale read hands back a plausible zero — a
node with no slots, a rank still `PRTE_PROC_STATE_INIT` — that no caller
can tell from a real answer, and the rank that happens to land on the
master gets the truth while every other rank silently does not. So the
four reads that cannot be satisfied everywhere are behind accessors that
say so:

| Accessor | Authoritative on |
|----------|------------------|
| `prte_get_allocated_nodes()` | the master |
| `prte_get_allocation_session()` | the master |
| `prte_get_allocation_sessions()` | the master |
| `prte_get_proc_runtime_state()` | the master, and the daemon hosting that proc |

Anywhere else each returns `PRTE_ERR_NOT_AUTHORITATIVE` having touched
nothing — the caller's cue to ask the master instead, which is what
[`src/prted/pmix/pmix_server_queries.c`](../prted/pmix/pmix_server_queries.c)
does with its `defer:` label. Reach past them for that state and the bug
you write is invisible at the point of failure;
[`test/unit/check_query_authority.py`](../../test/unit/check_query_authority.py)
fails `make check` if the query file does.

---

## Sessions (reservations)

A `prte_session_t` is an allocation. `prte_default_session` is the general,
unreserved pool; it is special-cased everywhere:

- its `nodes` array **is** `prte_node_pool` (`prte_init` releases the array
  the constructor made and substitutes the global one);
- it is usable by everyone — spawning onto it needs no permission;
- `prte_ras_base_release_allocation` returns immediately for it.

**A reservation belongs to a user, not to a namespace.** It records
`owner_uid` and `owner_gid`, and every question about it is answered by
user. Two rules answer them. May it be extended, released, cancelled or
terminated - managed - is `prte_pmix_server_session_permitted_uid()`: root,
the DVM's own user, or the owner. May a job be placed on its nodes, or may
it be seen in a query - used - is `prte_pmix_server_session_usable_uid()`:
those, and a member of the owner's group. The scheduler, when one is
attached, may do either with any. The group counts only when it was **named** for
the session - `PMIX_ALLOC_GID` on the allocation request, or the
scheduler's on an instantiate - which `PRTE_SESSION_FLAG_GROUP_ACCESS`
records. One filled in from the requester's own primary group
(`prte_ras_base_alloc_owner()`, which notes it in
`prte_pmix_server_req_t.alloc_gid_named`) is kept as `owner_gid` and sent
to any scheduler as the group charged, but grants its members nothing: that
group is often one every user on the system is in, and saying nothing about
groups is not asking to share. `prte_job_t.uid` is recorded when a tool
connects, from the `PMIX_USERID` its PMIx server established, and descends
the job tree from there, so a job's owner is always the user who asked for
it - which is what is compared. `session->owner` (a namespace) says where
the reservation's notifications go and whose subtree drains it; it grants
nothing. There used to be an `owners[]` list of namespaces that granted the
right to spawn onto the reservation, extended with each job spawned in; a
namespace says nothing about who is asking that its job's uid does not, and
the list never shrank.

**A pending session is in the registry but not in the lookups.** A
scheduler that has queued a request and not granted it - `ras/slurm`'s
extend, from `salloc` naming the job until the grant - is recorded as a
session flagged `PRTE_SESSION_FLAG_PENDING`, so that the allocation queries
can list it and a cancel can name it by its `PMIX_ALLOC_ID`. It holds no
nodes, so `prte_get_session_object()`, `prte_get_session_object_from_id()`
and `prte_get_session_object_from_refid()` all skip it: a spawn, an extend, a
release or a session directive naming it is "not found", as it was before
the scheduler answered. Three ask for it by name:
`prte_get_pending_session()` (the cancel path, and the grant that takes it
over), `prte_get_allocation_session()` (the allocation queries), and the id
checks `prte_session_id_in_use()`/`prte_session_alloc_id_in_use()`, which
must count a pending session or a second one could be registered under an
id that is about to be granted. A loop that walks `prte_sessions` itself
meets pending sessions and has to decide for itself - `apply_to_all()` in
`pmix_server_session.c` skips them. `test_session_pending` in
`test/unit/runtime` pins all of it.

Note the trap any comparison with the scheduler's name has stepped in:
**`PMIX_CHECK_NSPACE` answers "true" when either side is an empty
nspace** — that is its wildcard rule.
`prte_pmix_server_globals.scheduler.nspace` is empty until a scheduler
connects, so testing it unguarded declares every namespace to be the
scheduler on every DVM running without one. Guard any such comparison with
`PMIX_NSPACE_INVALID` first.

---

## Progress threads

`prte_progress_thread_init(name)` is refcounted by name and returns an
existing base for a name already in use. Each tracker owns an event base, a
`pmix_thread_t`, and a persistent long-timeout event that exists purely so
the base is never empty (an empty base makes `prte_event_loop` return
immediately and the engine spin).

`prte_progress_thread_pause(NULL)` means "pause them all" and is what
`prte_finalize` uses. With a name, `pause`/`resume`/`finalize` all report
`PRTE_ERR_NOT_FOUND` for a name that does not exist — the header has always
said so.

`prte_progress_thread_parse_cpus()` expands the `prte_progress_thread_cpus`
specification. It is deliberately outside the `HAVE_PTHREAD_SETAFFINITY_NP`
guard its only caller sits behind, so it can be tested on a platform without
`pthread_setaffinity_np`; ranges are **inclusive** of their upper bound.

### The worker pool

`prte_worker_pool.[ch]` is the **one** pool of worker threads in the process.
Two subsystems want work off the main progress thread — the OOB, for a peer's
socket send/recv handlers, and odls, for the fork/exec of a local child — and
both used to carry a private pool, private sizing rules and a private
round-robin cursor. They now both call `prte_worker_pool_assign()`.

- Sized by `prte_num_worker_threads` (default **8**). Zero means no workers,
  and then every assignment is `prte_event_base` — the shape the tree ran in
  before any of this existed.
- Built in `prte_init()` and only for `PRTE_PROC_IS_MASTER ||
  PRTE_PROC_IS_DAEMON`; a tool has neither peers to service nor children to
  fork, so it spins nothing. Released in `prte_finalize()` right after the
  `ess` framework closes, which is what tears the OOB and odls down.
- **The threads are already stopped by then.** `prte_finalize` calls
  `prte_progress_thread_pause(NULL)` at its very top, long before
  `prte_ess.finalize()` runs, so no worker is inside an event handler while
  the OOB destructs its peers. `prte_worker_pool_finalize()` is giving the
  trackers back, not racing anything.
- **The rotation is the ring, not a cursor.** The bases sit on a
  `pmix_ring_buffer_t`; an assignment pops the oldest and pushes it straight
  back, which advances the ring by one. That is the whole point of using a
  ring here — there is no separate index that can fall out of step with the
  pool's size, which is the bug both of the old private pools were shaped
  around avoiding.
- `prte_worker_pool_assign()` **never returns NULL.** Callers use the result
  unconditionally, so "no pool" has to be an answer rather than a special
  case: before init, after finalize, and with zero threads configured, it
  hands back `prte_event_base`.
- A thread that fails to start shrinks the pool rather than failing the init.
  `prte_worker_pool_size()` is the answer; `prte_num_worker_threads` is only
  the request.

### The SIGCHLD reaper, and what a worker thread owes it

`wait_signal_callback` (`prte_wait.c`) is on `prte_event_base` and reaps
with `waitpid(-1, WNOHANG)` — every child the process has, not just the
one whose death raised the signal, because SIGCHLDs coalesce. It
attributes each pid it reaps by scanning `pending_cbs` for a tracker whose
`child->pid` matches, and **a pid it cannot attribute is gone**: `waitpid`
has consumed the status and nothing retries.

So a forker owes the reaper the pid *before the child can die*, and where
that costs nothing — `plm/ssh`, `plm/slurm`, `ras/slurm` all fork on the
progress thread itself, so the reaper cannot run in between — it is free.
The one forker that does not is `odls/pdefault`, which forks on a worker
thread precisely so the launch does not serialize on this one; it holds
the child on a pipe until the store is done. See
[`src/mca/odls/pdefault/AGENTS.md`](../mca/odls/pdefault/AGENTS.md), "The
gate". Any *new* off-thread fork owes the same, and getting it wrong is
not a crash: it is a proc stuck in `RUNNING`, a job that never counts it
terminated, and a launch that hangs with all of its output printed.

The reaper says so, at verbosity 5 on `prte_debug_output`, when it reaps a
pid no tracker claims. That is routine — the `popen()` helpers scattered
around the tree are our children too and `waitpid(-1)` takes whichever
exits first — but it is the only trace such a hang leaves.

---

## Gotchas before you edit

- **`prte_config.h` first.** Every `.c` file in the tree, no exceptions.
- **Logical macros are `#if`, not `#ifdef`.** `configure` emits things like
  `PRTE_PICKY_COMPILERS` and `PRTE_WANT_HOME_CONFIG_FILES` with
  `AC_DEFINE_UNQUOTED` as `0` or `1`, so they are *always defined* and
  `#ifdef` never excludes anything. `prte_finalize`'s entire teardown sat
  behind `#ifdef PRTE_PICKY_COMPILERS` and had therefore always run — and
  "correcting" it to `#if` would have silently deleted the teardown from
  every normal build. If you find one of these, work out which behavior is
  the intended one before changing the spelling.
- **The `#else` arms get compiled somewhere.** `--disable-per-user-config-files`
  turns `PRTE_WANT_HOME_CONFIG_FILES` off, and that arm had been calling a
  function that does not exist. If you add a variant arm, build it.
- **`PMIX_NEW` does not zero the allocation.** Anything a destructor
  `free()`s, or any field a comparison reads, has to be set by the
  constructor. The campaign objects and the data-server objects both learned
  this the hard way.
- **A pointer array's `size` is not the caller's to set.** Copy through
  `pmix_pointer_array_set_item` and let the array grow itself; blitting the
  bookkeeping across and then writing `addr[i]` directly overruns whatever
  the destination constructor allocated (`PRTE_GLOBAL_ARRAY_BLOCK_SIZE`
  entries).
- **`strtoul`'s end pointer is never NULL.** It points at the first
  unconsumed character, so a "did it stop at a delimiter" test has to look
  at `*end`, not at `end`.
- **Attributes are `prte_attribute_t`, not `prte_value_t`.** They look
  similar enough to walk with the wrong type and still compile; the value
  then comes from the wrong offset and the key is dropped entirely.
- **Only `PRTE_ATTR_GLOBAL` attributes go on the wire.** That asymmetry is
  load-bearing — the mapper works on an unpacked *copy* of the job, so an
  attribute it must read has to be GLOBAL. See
  [`data_type_support/AGENTS.md`](data_type_support/AGENTS.md).
- **Everything runs on the PRRTE progress thread.** Nothing in this
  directory may be touched from a PMIx callback without a thread-shift; see
  the golden rule in the top-level `AGENTS.md`.
- **Warnings are errors.** Debug builds enable `--enable-devel-check`.

---

## Session teardown at finalize

`prte_finalize` releases the sessions, and the node pool goes with them.
Four constraints fix the order, and all four have to hold:

0. **Jobs before the sessions.** `job->session` and `job->target_sessions[]`
   are counted references, so a session is not reclaimed until the last job
   naming it has gone. Sweeping `prte_job_data` first is what makes the
   session sweep the last word on every session — without it, constraint 2
   below silently stops being true: `prte_default_session` would survive its
   own release (the daemon job still names it) and the node pool would be
   carried away later, by the job sweep, after `ras` had already closed.
1. **Sessions before the pool.** A reservation holds a *counted* reference
   on each of its nodes, so it has to give those back while the nodes are
   still alive.
2. **The default session last.** Its node array *is* `prte_node_pool`, so
   releasing it performs the pool teardown — every other session must
   already have let go by then. `prte_finalize` keeps a fallback loop for
   the case where there is no default session at all (a process that failed
   partway through `prte_init`).
3. **Before the `ras` framework closes.** `session_des` calls
   `prte_ras_base_release_allocation`, which walks
   `prte_ras_base.selected_modules`, so `ras` has to still be open while the
   sessions go down. `prte_finalize` therefore closes it **itself**,
   immediately after this block and under a `PRTE_PROC_IS_MASTER` guard —
   `ess/hnp` opens it (no other role may allocate) but cannot close it,
   because `prte_ess.finalize()` runs long before the sessions do. Nothing
   may be inserted between the teardown and that close. Note the failure
   mode if you get this backwards is silent, not a crash:
   `PMIX_LIST_DESTRUCT` leaves the list empty but walkable, so the release
   simply never reaches a module and a dynamically-acquired allocation is
   never handed back.

Reaching `release_allocation` here is deliberate, not collateral: it only
cancels an allocation PRRTE itself created dynamically and still tracks, so
a DVM that exits still holding a sub-allocation gives it back, while a
user's own resource-manager allocation is left alone.

Sessions do not form a tree. `prte_session_t` used to carry a `children`
array and a `prte_sessions_related()` predicate over it, but nothing in the
tree ever populated the array, so the predicate could only ever report
identity; both are gone. If a reservation hierarchy is ever needed, build it
deliberately rather than reviving these.

## Known gaps

- **`prte_job_copy` and `prte_proc_copy` have no callers.** They are
  `PMIX_RETAIN` + assign, i.e. aliases rather than copies, which is a
  surprising thing for a function named `copy` to be. `prte_app_copy` and
  `prte_map_copy` have no callers either but are real deep copies.

---

## Testing

**Unit tests — `test/unit/runtime/test_runtime.c`, run by `make check`.**
Covers what needs no DVM, which is most of this directory: the job/session
registries (including slot reuse and duplicate rejection), session ownership,
proc lookups, node matching and its aliases, the copy functions (including a
map with more nodes than one array block, and the refcount arithmetic when
both maps are released), the pack/unpack round trips for job/app/proc/node/map
and the GLOBAL-vs-LOCAL attribute split, object lifetimes and the borrowed
backpointer contract, the exit-status macros, the data server's range checks
and object construction, the progress-thread cpu parser and lifecycle, the
worker pool (the empty and negative cases, and two laps of the rotation over
three real threads), and
the two-phase parameter registration (it writes a parameter file and points
`prte_param_files` at it *before* calling `prte_init_util`, then checks that
a core `prte_*` parameter and an RML one came back carrying the file's
values).

It builds the global arrays by hand (`prte_init_util` does not) and calls
`PMIx_server_init` because `PMIx_Data_pack` refuses to run until PMIx is up.

**Multi-node — `contrib/dockerswarm`, the `test_runtime` phase.** The data
server is a genuinely distributed service — the store lives on the HNP and
every participant reaches it over the RML — so publish/lookup/unpublish
across nodes, the range and userid access checks between real processes, and
the `PMIX_WAIT` path where a lookup parks until a later publish satisfies it
all need real daemons. So does DVM teardown, which is where the object
destructors actually run.

**What is not covered anywhere:** the `prte_init`/`prte_finalize` sequence
itself beyond the smoke test, and the `#else` arm of
`PRTE_WANT_HOME_CONFIG_FILES` (nothing in CI configures with
`--disable-per-user-config-files`).
