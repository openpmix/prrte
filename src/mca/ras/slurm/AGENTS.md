# AGENTS.md — `ras/slurm` (SLURM allocator)

Component guide for `src/mca/ras/slurm/`. Read the
[framework guide](../AGENTS.md) first for the module contract, the
session/pool model, and the node→session deviation summarized below.

---

## Role and priority

`ras/slurm` reads a SLURM allocation from the environment. It makes
itself available (query priority **50**) only when `SLURM_JOBID` is set;
otherwise it disqualifies. It is the richest ras component: besides
initial discovery it implements the full **elastic modify** surface
(extend / release / cancel) by driving `scontrol`/`salloc` and parsing
SLURM's JSON.

Files:

| File | Contents |
|------|----------|
| `ras_slurm_component.c` | Registration; `query` gates on `SLURM_JOBID`; many `propagate_*` MCA params. |
| `ras_slurm_module.c` | `init`, `allocate`, `modify`, `finalize`; the `SLURM_NODELIST` regex parser; session/tagging helpers; jobid/hostname validation. |
| `ras_slurm_modify_extend.c` | `PMIX_ALLOC_EXTEND`/`PMIX_ALLOC_NEW`: vet the request, build & launch a `salloc --no-shell` expander job, wait for it, trim its time limit, absorb new nodes. |
| `ras_slurm_modify_release.c` | `PMIX_ALLOC_RELEASE`: `scontrol update job` to shrink; remove nodes by count. |
| `ras_slurm_modify_cancel.c` | `PMIX_ALLOC_REQ_CANCEL`: track and cancel pending extend requests. |
| `ras_slurm_modify_common.c` | Shared helpers: `kill_job`, control-char checks, command-output draining. |
| `ras_slurm_jansson.c` | JSON path: reads a record through a fixed window; knows nothing of its shape past `jobs[0]`. |
| `ras_slurm_jansson_nodes.c` | Walks `job_resources.nodes.allocation`, with the two readers that consume it. |
| `ras_slurm_jansson_fields.c` | Reads the top-level fields, the job state and the job's times. |
| `ras_slurm_jansson.h` | What those three share. |
| `ras_slurm_jansson_stub.c` | No-Jansson stubs so the component builds without the JSON parser. |
| `ras_slurm.h` | Component struct, constants, field enums, the session-stack item type. |

---

## How `allocate()` works

`prte_ras_slurm_allocate`:

1. Requires `SLURM_JOBID`; else `PRTE_ERR_TAKE_NEXT_OPTION`.
2. If a `prte_session_t` already exists for that jobid
   (`prte_get_session_object_from_id`), returns **`PRTE_EXISTS`** —
   `SLURM_NODELIST` is per-job, so distinct job steps re-discover the
   same set and must not re-insert it.
3. Reads `SLURM_NODELIST` (checked against `max_envar_length` by
   `check_taint`) and the per-node task counts:
   - default: `SLURM_TASKS_PER_NODE`, one slot per task. `SLURM_CPUS_PER_TASK`
     is not read at all. It used to be read and checked, so a value that was
     not a positive number refused the allocation, though nothing used it: the
     slot count is not scaled by it and it does not become the job's cpus per
     process, so `-c 2` gives each
     rank one cpu unless the user asks for `--map-by slot:pe=2`. Applying it
     as the default `pe` is not a one-liner: SLURM counts a "CPU" as a
     hwthread on most SMT configurations, PRRTE's `pe` counts cores unless
     the job uses hwthreads as cpus, so `pe=N` taken literally asks for twice
     the cores the job was given;
   - with `use_entire_allocation`: `SLURM_JOB_CPUS_PER_NODE` (a debug
     edge case where the tool got 1 task/node but should use it all).
4. `prte_ras_slurm_discover` expands the compressed nodelist regex
   (e.g. `foo[2-10,12],bar` with `2(x10),5`) into `prte_node_t`s with
   per-node `slots`, via `parse_ranges`/`parse_range` (zero-padding
   aware).
5. `prte_ras_slurm_tag_node_allocation` stamps each node with
   `PRTE_NODE_ALLOC_ID` (the numeric jobid).
6. `prte_ras_slurm_assign_new_session` creates a tracking session keyed
   by jobid and pushes a LIFO `prte_slurm_session_stack` item.

Node names and jobids are validated (`validate_hostname`,
`validate_jobid`, `convert_jobid`) against length and character
allowlists before they reach a command line. No shell ever sees them —
every command goes through `prte_child` as an argv, see below — but each
one is still an argument to a Slurm command, so taint control matters.

---

## The node→session deviation (read before touching sessions)

`prte_ras_slurm_assign_new_session` retains a reference to each **real**
pool-bound node (never a `prte_node_copy` duplicate — those are
daemon-less and unusable by the mapper) inside the per-jobid session, but
**deliberately leaves `node->session == NULL`**. These nodes are the
DVM's startup/default session and must remain in the general pool; the
session object is a tracking handle for later identify/release, *not* a
reservation. Setting `node->session` here would withhold the entire base
allocation from mapping. See repo memory *Node-reservation SLURM
deviation* and the framework guide.

---

## `modify()` — elastic extend / release / cancel

`modify` dispatches on `req->allocdir`:

- **`PMIX_ALLOC_EXTEND`** → `serve_extend_req`: propagates the original
  job's SLURM attributes (account, partition, qos, cwd, time,
  threads-per-core, per-node GRES, reservation, node features, excluded
  nodes, and the memory and per-GPU options read as described below — each
  gated by a `propagate_*` MCA param, all default true), builds `salloc`
  args, launches an **expander job**, waits for its `salloc` to exit, trims
  its time limit to the parent's end, then adds the modified resources.
  Answers in two phases — see below.
- **`PMIX_ALLOC_NEW`** → the same request; see below.
- **`PMIX_ALLOC_RELEASE`** → `serve_release_req`: shrinks the SLURM job
  with `scontrol update job`, removing nodes by count or by name while
  protecting the node the HNP is running on.
- **`PMIX_ALLOC_REQ_CANCEL`** → `serve_cancel_req`: cancels a pending
  extend, and answers it (see below). A pending request is named two ways.
  By its `PMIX_ALLOC_ID` - the Slurm job id it was queued as, which the
  requester is answered with at once and `PMIX_QUERY_ALLOC_IDS` lists - from
  any process (`serve_cancel_by_alloc_id()`); that takes precedence when a
  cancel carries both. And by the namespace that made it together with its
  `PMIX_ALLOC_REQ_ID` - a req_id need not be unique, so it names a request
  only to the job that made it, and two jobs may each have one pending
  under the same req_id. Either way the record's user decides who may: it
  records the user the PMIx server named for the extend that made it, and
  only that user, root and the DVM's own user may cancel it
  (`prte_ras_slurm_pending_req_permitted()`). A cancel naming an extend
  Slurm has already granted, by id or by the requesting job's req_id, has
  nothing to cancel. `answer_granted()` answers `PMIX_ERR_EXISTS` with the
  `PMIX_ALLOC_ID` if the requester may release it
  (`prte_pmix_server_session_permitted()`, the release rule), else not
  found, so it reveals nothing the requester could not already list or
  release. A req_id used for more than one granted extend is refused as
  ambiguous (`ras-base:req-id-ambiguous`). The extend path's own cleanup
  calls `prte_ras_slurm_cancel_pending_req()` directly.

### Whom an extend is for: the DVM's own user, for now

Every extend arrives carrying `PMIX_ALLOC_UID`/`GID`, the user and group
the allocation is for (see "Whom an allocation is for" in the framework
guide). `salloc` runs as the DVM's own user, so the job Slurm creates is
that user's whoever asked, and this module says exactly that: its answer
returns the DVM's uid and gid as `PMIX_ALLOC_UID`/`GID`, and every session
`prte_ras_slurm_assign_new_session()` makes records them as its owner.
Asking Slurm for the user and group the request names, and checking the
job record says so, is not done; what it would take is written up on
`prte_ras_slurm_serve_extend_req()`, for whoever maintains this component
to decide.

### `PMIX_ALLOC_NEW` is a synonym for `PMIX_ALLOC_EXTEND`

Slurm cannot grow an allocation in place, so an extend here is always a second,
disjoint Slurm job — "new" to the scheduler. The DVM spans both, they share a
deadline, and a release crosses them by node count, so the two directives name
one request.

Either directive may carry `PMIX_ALLOC_NUM_NODES` or `PMIX_ALLOC_NODE_LIST`,
never both: Slurm allocates named nodes (`--nodelist=`) as readily as a count,
and queues until it can — including for a node the DVM already holds, which
`--exclusive` keeps it from granting twice. Names are vetted before anything
is submitted: no per-node slot counts, since Slurm sizes the node. A grow
naming neither selector is refused, not passed on — inside a Slurm allocation
no other module could legitimately serve it.

A name the parent excluded is refused by Slurm at submit ("Invalid node name
specified"), since the parent's `--exclude` goes to the expander too.

### The expander continues the parent

An extend makes the new nodes a continuation of the parent allocation. The
request picks how many nodes or which; everything else the expander is,
it takes from the parent through the `propagate_*` parameters, and a request
cannot override them.

### Memory and per-GPU options come from the environment, not the record

`--mem-per-cpu`, `--mem`, `--mem-per-gpu` and `--cpus-per-gpu` are taken from
`SLURM_MEM_PER_CPU`, `SLURM_MEM_PER_NODE`, `SLURM_MEM_PER_GPU` and
`SLURM_CPUS_PER_GPU`. The first two hold the memory Slurm settled on for the
job; the per-GPU two are exported only for options the job was given. An
unset variable sends nothing, so the expander gets the same default as the
parent. The two per-GPU options are sent only with a `--gres`, since Slurm
refuses them on a job that asks for no GPU — the expander of a `--gpus` or
`--gpus-per-task` parent.

The memory Slurm settled on includes a default: a batch job exports the
partition's `DefMemPerCPU` or `DefMemPerNode`, else the cluster's, as though
asked for (salloc exports nothing), so its expander asks for the default
explicitly.

The record cannot be read for this. Once a job has GPUs and the partition a
`DefMemPerGPU`, Slurm keeps the per-GPU default in the job's one memory
slot, and `scontrol show job --json` prints it as `memory_per_node`: a job
given `--mem-per-cpu=30` reads `memory_per_node: 100`, and one with two GPUs
reads 100 for an allocation of 200. `DefCpuPerGPU` and `DefMemPerGPU` are
also printed into `cpus_per_tres` and `memory_per_tres` as if requested.

GRES itself is read from the record: `tres_per_node` holds `--gres` and
`--gpus-per-node` alike (`gres/gpu:2`), and goes back verbatim as `--gres=`.
`--gpus` and `--gpus-per-task` land in `tres_per_job` and `tres_per_task`,
which are not propagated: one counts GPUs for the whole job, the other per
task, and the expander has neither the parent's size nor tasks. `--exclusive`
already hands the expander every GPU on its nodes; the request is what makes
Slurm choose nodes that have them.

### Node features: a satisfied preference becomes a requirement

`features` goes back as `--constraint`, expressions (`a&b`, `a|b`) included.
`prefer` is not propagated: Slurm empties it when the job starts, moving a
preference the nodes met into `features` and dropping one they did not. The
parent is always running when it grows, so `prefer` is always empty there,
and a `--prefer` its nodes satisfied reaches the expander as a hard
`--constraint` — the expander gets the node type the parent got.

### Fields a site names: `ras_slurm_propagate_extra`

Further members of the record, as comma-separated `json_key:--option` pairs
(`comment:--comment`). Each sends `--option=<the parent's value>`; the value
always comes from the parent, never from the parameter, so an extend stays a
continuation.

- **Checked once, in `modify_extend_init`**, so only where extends can run.
  A bad entry is reported with `propagate-extra-bad-entry`, naming it, and
  every extend is then refused with `propagate-extra-refused`; the DVM still
  comes up, since a failed `init()` would only hand the allocation to the
  next component. Keys are top-level member names (`[a-z_]+`); options are
  long ones (`--[a-z][a-z0-9-]*`); neither may repeat; and an option may not
  be, or abbreviate, one PRRTE sets (`initial_args`, `owned_formats`) —
  getopt_long takes abbreviations, so `--exc` would reach `--exclusive`.
- **Read with the built-ins**, in the same pass over the record. A string
  goes as is; a `{set, infinite, number}` object holding a whole number goes
  as that number, and is omitted when unset or infinite; empty and null are
  omitted. A member the record lacks, or of any other type, fails the extend
  with `propagate-extra-bad-member`. PRRTE's own entries in that table
  (`record_job_data_fields`) carry a `:`, so no member can overwrite them.
- **No transforms.** The value is sent as Slurm printed it, so only members
  that round-trip verbatim work. Some do not; for example, Slurm prints a
  default `wckey` with a leading `*`.

### The expander job ends with the parent allocation

The expander must not outlive the allocation it was grown for, which takes two
steps. At submit, `limit_to_parent_remainder` asks for the parent's remaining
time instead of its whole limit. At the grant, `trim_job_to_parent` makes the
window exact — `scontrol update job <id> TimeLimit=<minutes>` — because Slurm
counts a limit from the job's own start, which a queued job does not have yet.

- **Only ever shortens**, truncating to the minute. A parent with no end time
  is left alone: Slurm prints one for such a job anyway (start plus a year),
  which `get_job_times` reports as 0.
- **Never zero minutes.** Slurm reads `TimeLimit=0` as *no limit*, so a window
  under a minute becomes one minute.
- **Neither step failing fails the extend.** A generous request is still a
  valid one, granted nodes are usable, and the limit is site policy; both
  report and carry on.
- Only the trim is clock-safe: the submit step compares Slurm's end time
  against the local clock.
- Both are gated by `ras_slurm_propagate_time`.

### An extend is answered when the DVM has grown, not when Slurm has granted

No daemon runs on the new nodes until the grow campaign drains, so phase one
reports `PMIX_OPERATION_IN_PROGRESS` with the allocation id and
`PMIX_DVM_IS_READY` is the answer — the shape a release already has.

**For a PMIx client, phase one comes as soon as Slurm has queued the job.**
The allocation id is the Slurm job id, and `salloc` names the job the moment
slurmctld has it, pending or not, so `answer_when_queued()` answers the
request then, with the same four keys the grant would carry. The grant, or
its failure - a cancel, a timeout, a node that could not be inserted - then
arrives as the phase-two event, `PMIX_ERR_DVM_MOD` carrying the cause; the
grow campaign sends `PMIX_DVM_IS_READY` as it always did. That is what lets
a requester, or a process it passes the id to, cancel a request Slurm has
queued, and it means a client's wait for phase two includes the time the job
spends queued. So the session records the grant (`session->granted`), and
the grow's `PMIX_DVM_IS_READY` and the allocation properties carry it as
`PMIX_ALLOC_GRANT_TIME`. It is when `salloc_exited` saw salloc end, which
it does as the job leaves `PENDING`; `extend_add_resources` copies it to the
session, which only exists after several more Slurm queries. Beside it goes
`PMIX_ALLOC_SUBMIT_TIME` (`session->submitted`), when the master received
the request (`req->submitted`, stamped by `prte_ras_base_modify()`). Both are
on the master's clock, so a requester on another host uses their
difference. The stamp is taken before `salloc` runs, not when Slurm accepts
the job, so Slurm's submission latency counts as time waited.

- **Only for a request a PMIx client made** (`req->answer_when_queued`, set
  by `pmix_server_alloc_fn()` and by the master's relay of one). The
  allocation a spawn carries (`PMIX_SPAWN_ALLOC`) reads
  `PMIX_OPERATION_IN_PROGRESS` as the grant and would launch onto nodes it
  does not have yet, so it is answered at the grant, as before.
- **Only with `PRTE_HAVE_DVM_MOD_EVENTS`.** Without the events phase one is
  the only answer, and it stays at the grant.
- **Once answered, the request is not answered again** (`trk->answered`).
  `req->info` is then the array PMIx was handed, which it may still be
  reading, so the completion leaves it alone; and the answer's release
  callback has given back the request's `local_reqs` slot, so the completion
  does not clear it either. The tracker's own reference keeps the request
  alive until the completion is done.
- **The campaign finds its requester through the nodes.** `extend_add_resources`
  records `session->requestor` on the per-jobid tracking session, and
  `setup_virtual_machine` resolves it from the node's `PRTE_NODE_ALLOC_ID`
  because `node->session` is NULL by design. Keeping the association on the node
  is what makes concurrent extends correct: each node names its own request, and
  one campaign can cover several.
- **Without a requester a failed grow is silent.** `grow_target_failed` notifies
  only a campaign that has one.
- **An extend never runs outside `prte_elastic_mode`.** The ras base refuses
  it before any module sees it (`ras_base_allocate.c`).
- **Both phase-one statuses are `#if PRTE_HAVE_DVM_MOD_EVENTS`.**
  `prte_plm_base_dvm_mod_notify` compiles away without the event codes.

### A queued extend is a session of its own

From the moment `salloc` names the job until it is granted or ends, the
request is a `prte_session_t` flagged `PRTE_SESSION_FLAG_PENDING`
(`prte_ras_slurm_register_pending_session()`): the Slurm job id as its
`session_id` and `PMIX_ALLOC_ID`, the req_id where the user gave one, the
requester as `requestor` and `requested_by`, the DVM's user as owner, and no
nodes. `PMIX_QUERY_ALLOC_IDS` lists it and `PMIX_QUERY_ALLOC_PROPERTIES`
reports it, with `PMIX_ALLOC_STATUS` = `PMIX_OPERATION_IN_PROGRESS` and
`PMIX_ALLOC_RELEASABLE` false. Every other lookup skips it - see
`src/runtime/AGENTS.md`.

- **It lives exactly as long as the pending record.**
  `prte_ras_slurm_pending_req_free()` is the one way out of a record - cancel,
  remove, a failed submit, finalize - and it calls
  `prte_ras_slurm_drop_pending_session()`, which releases the session only if
  it is still pending. The registry holds the only reference.
- **The grant takes it over.** `prte_ras_slurm_assign_new_session()` finds the
  pending session, attaches the nodes and clears the flag, instead of
  registering a second session under the same id (which
  `prte_set_session_object()` would refuse). A failure there leaves it
  pending, for the extend's cleanup to drop with the record. The record's
  removal after a grant then finds nothing pending and leaves the session
  alone.
- **At finalize the table is gone first.** `prte_finalize` releases the
  session table before it closes `ras`, so the drop that the finalize's
  cancels make finds nothing - which is why it looks the session up rather
  than holding a reference of its own.

### Every Slurm command is run by event, never waited on

`salloc`, `scancel` and every `scontrol` — the job record reads and the
`scontrol update`s that trim and shrink a job — go through
[`src/util/prte_child.c`](../../../util/prte_child.c): forked and exec'd
from an argv with no shell, its output read by an event on the progress
thread, its end delivered by the SIGCHLD reaper. Nothing on the progress
thread waits for slurmctld, so a slow scheduler holds up the request that
asked it and nothing else.

That makes extend, release and cancel chains of callbacks, each step
started by the one before it; the extend's chain is laid out at the top of
`ras_slurm_modify_extend.c`. What follows from that:

- **A call that reads a record is started, not answered.** The readers in
  `ras_slurm.h` return `PRTE_SUCCESS` once `scontrol` is running and then
  call their callback once, from the event loop; any other return means the
  callback will never come. Whatever a call is given to fill in must last
  until then, so it lives on the tracker, not the stack.
- **An extend can be answered while a step is in flight.** A cancel answers
  it as soon as its job is named (`prte_ras_slurm_extend_abort_request`), so
  every step holds its own reference to the tracker and checks, when its
  command ends, that the extend is still live before it does anything.
- **A release is finished when the session has caught up.** A partial
  release runs `scontrol update` and then re-reads the record; its tracker
  stays listed until both are done (`in_flight`), because being listed is
  what keeps a second release of the same job out.
- **`detach_nodes` matches at the end.** It collects the names the record
  lists and matches them against the session only once the record is in, so
  nothing of the session is held across the wait; a session whose node count
  changed meanwhile is refused.
- **The resize scripts land in the session directory.** `scontrol update
  ... ReqNodeList=` writes `slurm_job_<id>_resize.{sh,csh}` into its working
  directory, so it is run in `prte_process_info.top_session_dir` and they
  are removed from there, never from the directory the DVM was started in.
- **The trim is not waited for.** Nothing after a grant depends on it, so
  the extend goes on while it runs and a failure is reported when it
  happens.

`ras_slurm_modify_common.c` records each command until it ends
(`prte_ras_slurm_cmd_start`), for finalize — see below.

### The salloc child outlives the step that started it

`--no-shell` is what makes the expander job shrinkable. Allocating with
`sbatch` meant a batch script, and **a batch script is the job** — the job
lives exactly as long as the script runs, which is why it had to be `sleep
infinity`. That script runs on the job's first node, so releasing that node
would kill it and take the whole allocation down with it: the one node that
could never be handed back on its own. `--no-shell` runs nothing at all, so no
node anchors the job and any of them can go.

The price is that `salloc` is the process holding the handshake with
slurmctld, and it does not exit until the allocation is granted. Three
consequences, in `launch_expander_job` and the two callbacks it starts
salloc with:

- **It is not waited on.** The job ID is read off the child's output a line
  at a time (`salloc_said`) — salloc names the job as soon as slurmctld has
  it, pending or not — and the child is left running until it exits
  (`salloc_exited`). It runs in its own process group with `SIGHUP` ignored,
  so that a `^C` or a hangup in the shell the DVM was started from cannot
  revoke an allocation the DVM is waiting on.
- **Killing it while the job is pending revokes the allocation.** That is the
  intended way out of a failed submit, and the reason nothing else may kill it.
- **Its output is read until it exits.** The line naming the job is the one
  that matters; the rest is kept, to a bound, for the diagnostic when it
  fails. The pipe stays open throughout, so salloc never sees an `EPIPE`
  part way through the grant.

### The child's exit drives the extend

`salloc --no-shell` exits when the job leaves `PENDING` — the same transition
`prte_ras_slurm_check_resources` tests for. So `salloc_exited` triggers the
check, and **nothing polls a queued job**.

- **The exit status is diagnostic, never the answer.** Slurm's job state decides
  the outcome; the job may have been cancelled rather than granted.
- **`slurm_grant_check_cb` retries, boundedly.** It closes a gap of
  milliseconds before slurmctld reports the outcome, not a queue wait.
  Exhausting the budget fails the request and `scancel`s the job.
- **The child holds a reference to the extend, and the extend to the
  child**, until the child exits; the extend may be answered first, and then
  only checks, when salloc exits, that there is nothing left to do.
- **A cancelled extend is answered by whoever cancelled it.** `serve_cancel_req`
  calls `prte_ras_slurm_extend_abort_request` after `cancel_pending_req`, in
  that order so the completion finds no record and does not `scancel` twice.
  Not from `cancel_pending_req` — the completion path calls that, and it would
  recurse.

### Finalize cleans up in flight extends itself

An incomplete extend owns a pending-request record, a wait tracker and a live
`salloc`. Nothing cleans those up after `finalize` returns: the event base is
stopped, so neither a retry timer nor the SIGCHLD reaper fires again, and no
command's end is delivered. So each half keeps a registry and empties it
inline — cancel `scancel`s every job still listed, extend deletes the
timers, the session drain `scancel`s the dynamic sessions, and only then are
the commands still running dealt with (`prte_ras_slurm_cmds_finalize`):
salloc killed and reaped, everything else disowned. Cancel goes first:
`scancel` is what gives the resources back, and killing a child is not.

Four rules for that teardown:

- **Do not answer the requester.** `pmix_server_finalize()` has already run,
  so the tracker holds the last reference to its request.
- **Blocking is fine here, and only here.** `prte_ras_slurm_finalize` sets
  `prte_ras_slurm_finalizing` first, and from then on `kill_job` waits for
  its `scancel` (`prte_child_run`): there is no event loop left to hear of
  its end.
- **Kill outright.** Nothing is left to ask for: the allocation is handled
  elsewhere — by the cancel half, or by the session drain — and a submission
  that failed was already signalled. `salloc` does not reliably act on a
  `SIGTERM` anyway.
- **Reap.** PID 1 is not always something that reaps — under the `slurmd`
  that is PID 1 in the test containers, an unreaped child is a zombie for the
  life of the machine.

A completed extend needs none of this: its job belongs to a session, and
`prte_ras_slurm_drain_session_stack` scancels those.

`init` allocates `prte_slurm_session_stack`, the pending-request tracker and
the in-flight extend registries; `finalize` tears them down. A successful
atomic modify returns `PMIX_OPERATION_SUCCEEDED` so the base completes the
request.

The JSON helpers (the three `ras_slurm_jansson*.c` files) are compiled only when the
**extensions** are built — jansson available *and* a new enough SLURM, see
the build gate below; otherwise `ras_slurm_jansson_stub.c` provides
`prte_ras_slurm_have_jansson()==false` and no-op stubs. All three `modify`
entry points ask `prte_ras_slurm_have_extensions()` before doing anything,
so a build without them refuses the request and leaves the DVM running.

---

## Things to watch when editing

- **`PRTE_EXISTS` vs `PRTE_SUCCESS`.** Returning `PRTE_SUCCESS` on a
  re-discovered jobid would double-insert the whole allocation. Keep the
  session-exists check.
- **Never set `node->session`** in `assign_new_session` (see above).
- **Taint/validate before shelling out.** Every jobid/hostname that
  reaches an `scontrol`/`salloc`/`squeue` command line must pass the
  validators; `check_taint` also bounds `SLURM_NODELIST` length.
- **Guard JSON features behind `prte_ras_slurm_have_jansson()`** so the
  no-Jansson build path stays correct.
- **Nodes an extend brings in must be `PRTE_NODE_STATE_ADDED`, not `UP`.**
  A DVM grow launches daemons on the nodes in that state and only those
  (`prte_plm_base_setup_virtual_machine`), so a node handed over as plain
  `UP` — the state an *initial* discovery uses — lands in the pool with no
  daemon and the extend adds resources the DVM cannot use. Both producers
  here have to agree: `add_modified_resources` for newly granted nodes and
  the reused-node branch of `extract_reused_nodes` for ones the pool
  already knows.
- **This component is a plugin** (`ras-slurm` is in the default
  `--enable-mca-dso` list), so nothing outside it — the ras unit test
  included — can name its symbols. `test/unit/ras` reaches it the way the
  DVM does: find the component in the framework's list, `query` it, call
  the module it returns.

### Where each half is tested

Without jansson the component is **detect-and-report only**: `query` and
`allocate` work, and `serve_extend_req`/`serve_release_req`/
`serve_cancel_req` each return `PRTE_ERR_NOT_AVAILABLE` immediately. The
coverage follows that seam.

| Half | Covered by |
|------|------------|
| `query` + `allocate` (nodelist expansion, taint refusal, `PRTE_EXISTS` on re-discovery) | `test/unit/ras/test_ras.c` — no scheduler needed, since both read only the environment |
| `modify` (extend/release/cancel, the JSON parser, `validate_hostname`, the commands it runs) | [`contrib/dockerswarm`](../../../../contrib/dockerswarm/) — it runs Slurm's commands and is inherently multi-node, and it is one of the two automated builds that configure `--with-jansson`, so the `ras_slurm_jansson*.c` files are compiled nowhere else |
| the same surface against a scheduler that can refuse it | [`contrib/slurmswarm`](../../../../contrib/slurmswarm/) — ten containers running a real SLURM, so `salloc` really allocates, `scontrol update ... ReqNodeList=` really has to be a resize SLURM accepts on a RUNNING job, and the JSON is SLURM's own |

### A job record is streamed, never held

Slurm prints every socket and every core of every allocated node, so a
record grows with the total core count of the job's nodes: on a 10k-node DVM
it is hundreds of megabytes, and several times that again as a jansson DOM.

`prte_ras_slurm_json_start` therefore walks the record with
`src/util/prte_json_window.c` through a fixed 1MB window
(`PRTE_SLURM_JSON_WINDOW_SIZE`). The walker knows nothing about JSON beyond
the punctuation between values: it hands this file the bytes of a member it
asks for, and measures and discards every other member as it arrives. Jansson
only ever sees the bytes of a member this file wants. Two entry points sit on
it:

- `prte_ras_slurm_read_job_fields` returns an object holding just the named
  members, so the helpers that used to read a whole record work unchanged.
- `prte_ras_slurm_walk_alloc_nodes` reports `job_resources.nodes.allocation`
  one element at a time, releasing each before the next is read.

The members to keep are listed by name and everything else goes, whatever it
holds. `gres_detail` carries one string per node and arrives *before*
`job_resources`, so discarding only the member known to be large would have
left that one in memory.

Two consequences worth knowing. The record is always drained, so `scontrol`
exits on its own terms and its status means what it says. And
`threads_per_core` is a member of the job that Slurm prints *after* the node
array, which is why `add_modified_resources` settles slot counts once the
walk returns rather than inside it.

The only size that can still be refused is a single member larger than the
window, which is reported by name and maps to `PMIX_ERR_OUT_OF_RESOURCE`.

### The extensions are a separate build gate: SLURM 24.05 or newer

`ras_slurm_jansson_nodes.c` reads
`job_resources.nodes.{count,list,allocation}`, which is the shape SLURM
adopted in data parser **v0.0.41**. Through 23.11 the same query answers with
`job_resources.nodes` as a plain *string* alongside a flat `allocated_nodes`
array, and every extend fails with *"Failed to parse input JSON"* — a
diagnostic that says nothing about versions and sends people looking at
PRRTE. That floor was found by `contrib/slurmswarm`, and is why its image
builds SLURM from source rather than taking the distribution package.

[`configure.m4`](configure.m4) now decides this at build time.
`PRTE_RAS_SLURM_CHECK_VERSION` asks the client tools (`scontrol`, then
`srun`/`sbatch`/`sinfo`) what version they are, and
`PRTE_RAS_SLURM_CHECK_EXTENSIONS` turns that into one flag:

| Artifact | Use |
|----------|-----|
| `PRTE_HAVE_SLURM_EXTENSIONS` (0/1) | the C gate — test with `#if`, never `#ifdef` |
| `PRTE_SLURM_VERSION_STRING`, `PRTE_SLURM_MIN_EXT_VERSION` | what the run-time diagnostic names |
| `PRTE_WANT_SLURM_EXTENSIONS` (automake) | the **build** gate: `Makefile.am` compiles the three `ras_slurm_jansson*.c` files or `ras_slurm_jansson_stub.c`, and configure drops the jansson flags entirely when off |
| `--enable`/`--disable-slurm-extensions` | the override, in both directions. A feature switch, not a package location: the component links no SLURM library, so there is nothing to point a `--with-` at |

Three things about that decision are deliberate:

- **Undetectable means enabled.** Every SLURM client establishes a
  configuration source before it will print `--version`, so on a build node
  with the binaries but no `slurm.conf` the command exits 1 saying
  *"Could not establish a configuration source"* and reports no version at
  all. Configuring somewhere that is not a SLURM client is entirely
  ordinary, and defaulting off there would quietly remove a working feature
  from builds that have always had it. Erring the other way costs exactly
  the run-time failure this check exists to explain, and no more. Use
  `--disable-slurm-extensions` to gate it off locally when you know the
  target's SLURM is older than that.
- **`--enable-testbuild-launchers` forces it on.** That flag exists to
  *compile* what the machine cannot run, so the version of any SLURM sitting
  next to it is beside the point.
- **Only the parser is switched.** The `ras_slurm_modify_*.c` sources build
  command lines and are not tied to any SLURM release, so they keep
  compiling and there is no stub surface to drift. Each of their three entry
  points calls `prte_ras_slurm_have_extensions()`
  ([`ras_slurm_modify_common.c`](ras_slurm_modify_common.c)) first, which is
  also where the two *distinct* reasons for refusal are reported. They used
  to share one message naming jansson, which is a plain falsehood on a
  machine that has jansson and a SLURM too old — and that machine is every
  stock Ubuntu 24.04.

The harness is [`contrib/slurmswarm`](../../../../contrib/slurmswarm/) —
ten containers running a real `slurmctld`, so an extend really submits a job,
a resize really has to be one SLURM accepts on a running job, and a release
really removes an allocation. The two things a live scheduler will not do on
request are supplied by
[`slurm-shim.py`](../../../../contrib/slurmswarm/slurm-shim.py), which
*wraps* `salloc`/`scontrol`/`scancel` rather than replacing them: it records
the argv PRRTE built (a job record cannot show that an argument was correctly
omitted) and can arm unparsable JSON or a failing `scancel`. Read
[its AGENTS.md](../../../../contrib/slurmswarm/AGENTS.md), §6 and §14, before
adding a case. Two things that trip people up:

- **The request shapes are not a plain grow.** `modify()` accepts only
  `PMIX_ALLOC_EXTEND`/`PMIX_ALLOC_NEW` with `NUM_NODES` or `NODE_LIST`,
  `PMIX_ALLOC_RELEASE` with one of `NODE_LIST`/`NUM_NODES`/`ALLOC_ID`, and
  `PMIX_ALLOC_REQ_CANCEL`.
- **An extend answers in two phases, like a release.** Phase one reports
  `PMIX_OPERATION_IN_PROGRESS` with the allocation id once Slurm has
  *queued* the job; `PMIX_DVM_IS_READY` (or `PMIX_ERR_DVM_MOD`) follows when
  the grow campaign drains and the daemons are wired up, or when the request
  fails. A case asserting on the phase-one status has to expect that, not
  `PMIX_SUCCESS` - and must not read the `ALLOC_ID` in phase one as a grant.

Some slot counts are asserted from `ras_base_verbose` output rather than
from the node pool: the verbose line is what *this component* computed,
so it isolates a parser error from anything the launch path does with the
number afterwards.

### Reference ownership across the session/tracker web

This component holds nodes and sessions in three places at once; the
rules are easy to get wrong and the failures are silent leaks.

- **`session->nodes` holds a retained reference per node**
  (`assign_new_session` does `PMIX_RETAIN` before
  `pmix_pointer_array_add`). Anything that removes a node from that array
  must release it.
- **`prte_ras_slurm_detach_nodes` hands the dropped nodes back through
  its `removed_nodes` out-parameter and does NOT release them.** That
  parameter exists precisely so the caller can. `PMIX_DESTRUCT` on a
  `pmix_pointer_array_t` frees the array, never its items — destructing
  it without releasing first leaks one reference per detached node on
  every partial shrink.
- **`prte_slurm_session_stack` retains a reference on each session it
  holds** (released automatically by `prte_session_stack_item_t`'s
  destructor), independent of the session's own creation reference —
  removal sites just do `pmix_list_remove_item` + `PMIX_RELEASE(item)`.
- The creation reference is separate: `rollback_session` and
  `shrink_complete`'s full-release branch also release the session
  itself, ending the allocation's lifecycle. `prte_ras_slurm_drain_session_stack`
  (`finalize()`) releases only what the stack retained and leaves the
  creation reference alone — releasing it too could double-free if
  whatever else holds it releases its own copy later.
- No more reactive `release_allocation` hook: the stack's own reference
  means `session_des` can't run until the item is already removed, so
  `scancel` is decided explicitly at each removal site instead.
- `prte_ras_slurm_rollback_session` relies on `session_des` clearing
  `prte_sessions[index]`, so the released session leaves no dangling
  global entry. It deliberately does not `scancel` — the `complete:`
  block in the extend path does that via `cancel_pending_req`.
- `pmix_pointer_array_add` returns an **index**, not a status. The
  `0 > rc` tests are correct as failure checks, but feeding that value to
  `prte_pmix_convert_status()` yields a meaningless error code.
