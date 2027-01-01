# AGENTS.md — `plm/base` (the launch machinery itself)

Guide to `src/mca/plm/base/`. Read the
[framework guide](../AGENTS.md) first — it covers the module contract,
component selection, and which component runs where. This file is about
the code *underneath* the components: the state-machine handlers, the
daemon callback, `setup_virtual_machine`, the command processor, and the
elastic launch fence. A component is mostly glue; nearly every launch bug
lives here.

```
base/
  base.h                    # what other frameworks may call (state handlers, spawn_response,
                            #   the UPDATE_PROC_STATE writers)
  plm_private.h             # framework-internal API + prte_plm_globals_t
  plm_base_frame.c          # open/close/register, the MCA alias, the DEFAULT local-only module
  plm_base_select.c         # pick-ONE selection
  plm_base_receive.c        # the HNP's inbound command processor + the state-update writers
  plm_base_launch_support.c # 3000+ lines: everything else
  plm_base_prted_cmds.c     # xcast terminate/kill/signal
  plm_base_jobid.c          # HNP nspace + per-job nspace assignment
  help-plm-base.txt         # user-facing text (mostly consumed by src/prted, not by plm)
```

---

## `setup_virtual_machine` — the one function to understand

Every component calls it first thing in `launch_daemons`. It answers:
**which nodes need a new daemon, and what vpid does each get?**

It is a switchyard of mutually exclusive branches, each selecting a
different candidate node set, all converging on the `process:` loop that
creates the daemon procs:

| Branch | Selected when | Candidates |
|--------|---------------|-----------|
| fixed DVM | `PRTE_JOB_FIXED_DVM` | none — returns at once |
| **grow** | `PRTE_JOB_EXTEND_DVM` | pool nodes marked `PRTE_NODE_STATE_ADDED`, and *only* those |
| dynamic spawn | the job has an originator | first pass: the whole pool (singleton); later: `ADDED` nodes |
| multi-sim | `PRTE_JOB_MULTI_DAEMON_SIM` | every usable pool node except the HNP's, procs or not |
| initial VM | otherwise | the whole pool, filtered through the app specs |

### The per-launch reset (read this before adding a branch)

The daemon job's **map is persistent** — it accumulates the DVM's nodes
for the life of the session. Two of its fields are not cumulative:

- **`map->num_new_daemons`** — what every component keys its "is there
  anything to launch?" test off;
- **`map->daemon_vpid_start`** — the base vpid `slurm`, `lsf` and `pals`
  substitute into the prted command line, from which each daemon the RM
  starts computes its own name.

Both describe *this* launch, so `setup_virtual_machine` clears them once,
at the top, before any branch runs. That is deliberate placement: when
each branch cleared them for itself, two of the four forgot, and a second
launch that added a node (`--add-host`, an elastic grow) handed an RM
launcher the *first* launch's start vpid — telling the new daemons to
claim ranks that live daemons already own. `ssh` never showed it, because
it substitutes each node's own vpid per node. `test/unit/plm`'s
`test_setup_vm` pins the invariant: each pass must report its own
daemons.

### Releasing the candidate list, and the vpid array beside it

`setup_virtual_machine` returns from a dozen places, and every one of them
releases the candidate list with **`PMIX_LIST_DESTRUCT`**. Keep it that way.
`PMIX_DESTRUCT` on a `pmix_list_t` only re-initializes it - it releases
nothing - so it silently drops the `PMIX_RETAIN` each candidate was added
under. Five of the returns used to spell it that way and were correct only
because each sat behind a `0 == pmix_list_get_size(&nodes)` guard; that made
every one of them a thing a reader had to go and verify, and a thing a later
edit could quietly invalidate by letting a node reach the path. Since
`PMIX_LIST_DESTRUCT` is a drain loop followed by `PMIX_DESTRUCT`, it is
exactly equivalent on an empty list and correct on a full one, so there is
no case that wants the other.

The candidate loop also builds `new_vpids` with `realloc`, and that array
belongs to the grow campaign only once the campaign exists. Every error
return between the first assignment and `PMIX_NEW(prte_grow_campaign_t)`
owns it and has to free it.

### vpid assignment

Normally the next unused vpid (`daemons->num_procs`). In a **bootstrapped
DVM** it is the node's canonical rank (`node->index`, recorded by
`ras/bootstrap` from `prte.conf`) — not a preference: the daemon computed
that same rank for itself before it ever contacted the HNP, and
`prted_report_launch` looks a reporting daemon up *by the rank it claims*.

`daemons->num_procs` is maintained as the vpid **span**, grown to cover
the vpid just used rather than blindly incremented, so a canonical rank
cannot leave it short of the highest daemon in the job (which would
truncate the nidmap span).

### Elastic bookkeeping

In elastic mode the function also records a **grow campaign** and raises
`prte_dvm_launch_fence`. Two details are load-bearing:

- the campaign's target list is **collected as the vpids are assigned**,
  not reconstructed afterwards as a run starting at `daemon_vpid_start`.
  That reconstruction is right only while vpids come out consecutively,
  which is not the rule in a bootstrapped DVM (there a daemon takes its
  node's canonical rank), and a campaign naming ranks it did not launch
  never drains its fence;
- the requester is found by scanning **all** the targets' session
  backpointers rather than trusting the first — see the framework guide
  for the shrink-then-grow case that motivated it.

The DVM's own bring-up is recorded as a campaign in elastic mode as well, and
drained at the first `VM_READY`; it is not a grow, so nothing below applies to
it - `prte_plm_base_grow_target_failed()` claims no rank until
`prte_dvm_started`, and a daemon lost during bring-up fails the launch through
errmgr/dvm as it does outside elastic mode.

When a target fails to start, `prte_plm_base_grow_target_failed()` rolls its
campaign back through `grow_campaign_failed()` (`grow_rollback`), aborts the
pre-map held jobs, and - once no campaign remains - calls
`grow_failed_release_cache()`. That last step is the
failure half of `VM_READY`'s re-entry: an `--add-host`, `--add-hostfile` or
`--activate` marks the DVM not-ready and parks its job in `prte_cache`, and
nothing else would ever mark it ready again. It answers the cached jobs that
asked to grow with `ALLOC_FAILED` and launches the rest, taking the former
out of the cache *before* draining it (the drain spawns synchronously). It is
deliberately **not** called from `prte_plm_base_grow_drain(false)`, whose only
caller is the DVM shutting down - releasing the cache there would launch jobs
into a DVM on its way out.

`grow_rollback` marks each started target it tells to leave as departed (not
`ALIVE`, `TERMINATED`, out of `num_daemons`) as it sends the order - the way
a shrink's completion marks its targets. The comm failure each exit raises is
then the errmgr's echo, not a node that died, and an srun whose daemons have
all gone this way has exited as expected (see `plm/slurm`).

A target that has **not reported** (`rml_uri` still NULL - `ALIVE` says only
that its launch was recorded) has no address to be told at. `grow_rollback`
gives up on it instead: it leaves `num_daemons`, its rank is recorded as gone,
and it is added to `num_reported`. That last is what lets a later grow finish.
`num_procs` is the span of ranks handed out and never comes down, so the gate
in `progress_daemons()` is met only if every rank is accounted for - and since
counting them can be what meets it, `prte_plm_base_grow_target_failed()` runs
the gate again when another grow is in flight.
`prte_plm_base_daemon_given_up()` recognizes such a daemon afterwards: the
WIREUP packer leaves it out, plm/ssh does not start it if it was still queued,
and the daemon callback ignores a report from it rather than counting it twice.
What makes such a daemon exit is losing the HNP, so its connection is closed: by
`grow_rollback` if it has one, and by `prte_oob_tcp_peer_accept()` if it dials
in later. Waiting for its report would not do - once a later grow's WIREUP has
gone out, its rank is a gone one inside the tree, and RELM drops what it sends.

A grow whose daemons all came up can fail too: under `--uniform-nodes`,
`uniform_topology()` refuses a node that may use different cpus, and calls
`grow_campaign_failed()` with no trigger (`PMIX_RANK_INVALID`), so nothing is
routed around.

### When the HNP's routing tree moves

In the HNP `num_daemons` is a count of the daemons there are, and the daemon
job's `num_procs` is the span of ranks handed out, which goes on including those
that left. A grow therefore *adds* its new daemons to the first rather than
copying the second into it: `filem/raw` and the stack-trace collector wait to
hear from `num_daemons` daemons. Whatever means the span - the nidmap, the
routing tree, a new daemon's command line - takes `num_procs`.

`setup_virtual_machine` updates `num_daemons` at once, but it recomputes the
routing tree **only on the DVM's first launch** (`prte_rml_base.n_dmns` still
1): plm/ssh tree-spawns that launch off the tree, and nobody else is in it to
be misled. A grow leaves the HNP's tree alone; `state/dvm`'s `vm_ready()`
recomputes it immediately before the WIREUP xcast, over `num_procs` (the span
the nidmap hands every daemon - `num_daemons` may have lost a daemon since).

Existing daemons switch only when the WIREUP reaches them, and the HNP switches
with them. With the grown tree in hand early, it forwarded every broadcast of
the window to new children it could not reach yet, and `forward_lost` wrote off
their subtrees. A grow could then place an existing daemon *under* a new one -
it no longer can, see `src/rml/AGENTS.md` - and a session signal to such a
daemon was accepted and never delivered. Nothing in a grow needs the
tree early: secondary launches are never tree-spawned, and new daemons report
to the HNP directly. For the same reason `grow_rollback` sends its
`PRTE_DAEMON_SHRINK_CMD` **directly** to each started target - a failed grow
never sent a WIREUP, so the targets are in nobody's tree. The dockerswarm
case `test_grow_window_broadcast` holds the window open and covers it.

---

## The daemon callback — `prte_plm_base_daemon_callback`

The recv on `PRTE_RML_TAG_PRTED_CALLBACK`; the framework guide walks the
five steps. Two ownership rules that are easy to get wrong:

- **`node->topology` is a counted reference** into `prte_node_topologies`.
  Assigning one means retain-new/release-old.
- **`node->topodiff` is owned by the node** and freed by
  `prte_node_destruct`. `hwloc_topology_diff_build()` allocates a list
  *whenever it has anything to say* — including the `TOO_COMPLEX` entry it
  returns **1** with when the topologies genuinely differ, which is the
  common outcome while walking the recorded topologies looking for a
  match. Every list this code does not adopt has to be destroyed, or a
  heterogeneous DVM leaks one diff per node per recorded topology; and the
  node's previous diff has to be destroyed before a new one is stored,
  because a daemon can report in more than once (the bootstrap unheal
  path).

The whole loop is written so a daemon may report **twice**: the URI is
freed before being replaced, the topology reference is released before
being re-taken, and a returning daemon that had been marked
`COMM_FAILED` restores the daemon count.

Everything the loop records lands on `daemon->node`, so it checks that
the proc *has* a node before it starts. `setup_vm` links the two when it
creates a daemon, so a report naming a rank with no node is a report from
something we did not launch — a diagnostic, not a segfault in the HNP.

A report that cannot be used fails the launch rather than being used: an
empty URI or node name (either may unpack as NULL), a compressed topology
PMIx will not decompress (it can return false without writing the output
byte object, which is therefore constructed first), and a topology string
that unpacks as success with no topology. The daemon is marked `RUNNING`
and alive — and a returning one restored to the daemon count — only after
its whole report has been read, so a report that fails part way leaves the
daemon as it was. `test_malformed_daemon_report` sends one of each.

---

## `plm_base_receive.c` — the command processor

`prte_plm_base_recv` handles `PRTE_RML_TAG_PLM` inside an event (so it is
on the progress thread). Beyond the command dispatch described in the
framework guide, two invariants govern `PRTE_PLM_LAUNCH_JOB_CMD`:

**Ownership of the unpacked job.** `own_jdata` tracks whether the job
object belongs to nobody but us. It is true from the unpack until the job
is handed to a session; the `ANSWER_LAUNCH` error path releases it only
while it is still ours. Anything that can reject the request must
therefore run **before** the job is added to `session->jobs` — that array
*borrows* its entries, and a job leaves it only by completing or being freed.
What can only be refused later - its hosts, its own allocation - must take it
out with `prte_plm_base_unlink_job()`, or it stays there as a phantom for
the life of the session. That takes it off its parent's `children` as well,
where it would pass for a child still running.

**A process set name is unique in the DVM**, as a group's ID is, and
`prte_plm_base_check_psets()` refuses a request that repeats one with
`PRTE_EXISTS`. `prte_plm_base_pset_in_use()` is what says a name is taken,
and the request to define a set at run time asks it too
(`prte_pmix_server_pset_request()`). It reads the names off the accepted
jobs' apps, through `session->jobs`: a job is there from the moment it is
accepted, while `prte_pmix_server_globals.psets` has its sets only once it is
registered, several events later, and two requests could both pass in
between. The sets defined at run time have no app to name them, so those it
does take from `psets`.

**A spawn request arrives with no namespace — so name it, first thing.**
The requester cannot name what it sends: the jobid counter is the HNP's,
so `interim()` packs an unnamed job on whatever daemon hosts the client
and this is where the HNP first has the object. An unnamed job carries the
*empty* namespace, and `PMIx_Check_nspace` treats an empty side as a
**wildcard** — so until it is named, every identity test the job passes
through answers true against every namespace in the DVM. Three separate
bugs came out of that window: the reservation-ownership grant recorded an
empty namespace as an owner and thereby opened the reservation to
everyone, `errmgr/dvm` took an early-failing job for the *daemon* job and
terminated the DVM, and a completing job cleared another job's
slot in `session->jobs`. `prte_plm_base_create_jobid()` is therefore
called immediately after the unpack, before the sender, the personality,
the session or anything else is looked at.

Naming is **not** registration. Entering the job in `prte_job_data` still
waits for `INIT` (`prte_plm_base_setup_job`), because that array is what a
joining daemon is caught up from (`prte_util_pack_job_catchup`) and what
the job queries enumerate — and a job named here may still be waiting on
an allocation it requested, or parked in `prte_cache` until the DVM is
ready, with no map to describe. Reaching `INIT` is what says the job is
going to be launched.

**A job's owner is decided here.** It is the owner of the job that asked
for it (the `PRTE_JOB_LAUNCH_PROXY`), with one exception: the apps of a
session the scheduler instantiated arrive already naming their owner, as
`PRTE_JOB_OWNER_UID`/`_GID` - the user the scheduler named with
`PMIX_ALLOC_UID`/`_GID` (`build_session_job()` in
`src/prted/pmix/pmix_server_session.c`). Those are taken only from a job
the master built itself (`sender` is the master); on a job from any other
sender they are removed before the owner is decided. Everything after this
point - the user the job runs as, the directives it may carry, the
reservations it may use - is judged by that owner.

The decision is `prte_plm_base_job_owner()`, and it **refuses a job whose
requester's job the master does not hold** (`requester-unknown`,
`PRTE_ERR_NOT_FOUND`). Leaving the owner unset there is not a neutral
answer: `prte_pmix_server_job_owner()` reads an unset owner as the DVM's
own user, so the job would run as the DVM rather than as whoever asked.
Only a job the DVM asks for itself (prterun's, whose requester is in our
own namespace) and a session's apps the master built take an owner without
that lookup; a singleton's job records no owner, so what it
spawns is given our own user and group - every daemon has to be told them,
or each would use the group it runs under itself. `test_plm`'s
`test_job_owner` covers each case.

Placing a job on a reservation is vetted here, by the job's owner - the
uid recorded for its requester's job - through `session_usable()`, which
asks `prte_pmix_server_session_usable_uid()` - the rule for using a
reservation, which admits the owner's group where it was named, unlike
the rule for managing one. Nothing is granted to the
job's namespace: a reservation belongs to its user (see
`src/runtime/AGENTS.md`).

### `TOOL_ATTACHED` — ask the daemon, don't index the pool

A tool that connects through some daemon is reported to the master, which
builds a job object for it. To record *where* the tool is, ask the
reporting daemon: `daemons->procs[sender->rank]->node`. Indexing
`prte_node_pool` by the daemon's rank — which this used to do — assumes
vpids and pool indices run in step, and they need not: the pool holds
every node the allocation named, including ones no daemon was ever
launched on (excluded by a `-host`/hostfile spec, marked `DO_NOT_USE`,
shrunk away), while vpids go only to nodes that get a daemon. And not
knowing where a tool sits is no reason to make the DVM exit, which is
what the old `NOT_FOUND` did by falling into the master's `CLEANUP`
(→ `FORCED_EXIT`).

### What ends the DVM from here, and what does not

The master's `CLEANUP` still activates `FORCED_EXIT` for a message it cannot
read: a report cut short leaves the rest of its buffer meaningless. A report
that can be read but names a proc or job the master does not hold
(`report_unknown()`), and a command with no handler, are logged at verbosity
1 and dropped, and a message's other entries are still taken: there is no
state for them to change, and a job can end before its last report arrives.
`LOCAL_LAUNCH_COMP` reads an entry's pid, state and exit code before it
looks at the proc, so a dropped entry does not leave the buffer mid-entry.

### Two handlers that used to live here

`prte_plm_base_vm_ready()` and `prte_plm_base_setup_job_complete()` are
**gone**. The DVM state machine registers `state/dvm`'s `vm_ready()` and
`init_complete()` on those states; the copies here were never registered
by anything, so they drifted while looking authoritative — the live
`vm_ready()` also builds the WIREUP xcast and drains the elastic grow
campaigns, neither of which the copy knew about. If you are looking for
the VM_READY behavior, it is in `state/dvm`.

---

## Telling the requester what happened

`prte_plm_base_spawn_response(status, jdata)` is the single answer to a
spawn request, and it is called with **failures** too (`errmgr/dvm` and
`state/dvm` both route a failed job through it, so a quick-failing job
cannot leave its requester unanswered). Three things travel, and they are
not interchangeable:

| What | To whom | When |
|------|---------|------|
| the diagnostic (`report_launch_failure`) | prterun: the job's stderr. A separate tool: a `PMIX_ERR_JOB_FAILED_TO_LAUNCH` event custom-ranged to it | failure only, once (`PRTE_JOB_FLAG_ERR_REPORTED`) |
| `PMIX_LAUNCH_COMPLETE` | the launch proxy of a tool-requested (`PRTE_JOB_DVM_JOB`) spawn | **success only** — the event says the job is running, and a tool is entitled to read it that way |
| the spawn response (status + nspace + room) | the originator, locally or over `PRTE_RML_TAG_LAUNCH_RESP` | always; this is what releases `PMIx_Spawn` |

Both events go through `prte_pmix_server_notify_requester()`, since the
requester may be a client of another daemon's PMIx server, which ours cannot
reach.

`PRTE_JOB_SPAWN_NOTIFIED` makes the whole thing single-shot on both the
local and the relayed path.

**The two ends of `prte_plm_base_spawn_response()` are in different
numbering schemes, and both are load-bearing.** The `status` it takes is a
**PMIx** status - it is packed as `PMIX_INT32` and `pmix_server_launch_resp()`
hands it to the tool as-is, so a PRRTE code passed in here arrives at the
requester as some other, real PMIx error. Its **return** is a PRRTE code:
every caller in the tree spells the check `PRTE_SUCCESS != rc` and logs it
with `PRTE_ERROR_LOG`. So a PMIx status produced inside the function has to be
converted before it is returned, and the fact that `PRTE_SUCCESS` and
`PMIX_SUCCESS` are both zero hides the mistake on the path everyone tests.

That single-shot matters because a short job can be answered twice over:
`state/dvm`'s `check_complete` responds when the job ends, and a launch
report that arrived late still drives `prte_plm_base_post_launch` for a job
that has already terminated. `post_launch` (and `prte_plm_base_registered`)
must therefore not write the job's state once it has reached
`PRTE_JOB_STATE_UNTERMINATED` - see "A job's state must never go backwards"
in [`../../state/AGENTS.md`](../../state/AGENTS.md). `test_plm`'s
`test_late_report_keeps_termination` pins it.

---

## The `UPDATE_PROC_STATE` writers live here on purpose

`prte_plm_base_pack_state_for_proc()` / `prte_plm_base_pack_state_update()`
sit beside their only reader because the wire carries no version. There
used to be three copies of the writer. `test/unit/plm` round-trips both
shapes through an unpacker that repeats the receiver's sequence — that
test *is* the format contract.

Note the other three PLM message bodies (`REGISTERED`,
`LOCAL_LAUNCH_COMP`, `READY_FOR_DEBUG`, all written by `state/prted`)
have no shared writer and no terminator: their readers loop until the
buffer runs out. If you add a field to one, change both ends in the same
commit — see the top-level AGENTS.md on mixed-version DVMs.

`PRTE_RML_TAG_REPORT_REMOTE_LAUNCH` is a fourth such body, and the one
whose two ends sit furthest apart: `plm/ssh` writes it (from
`ssh_wait_daemon`, a decoded exit status, and from `remote_spawn`, a PRRTE
error code) and `prte_plm_base_daemon_failed()` here reads it. Rank, then
status, both `PMIX_INT32` — the status is **not** a `pmix_status_t` and must
not be unpacked as `PMIX_STATUS`, which is a different
`pmix_data_type_t` (20 vs 9).

**A type disagreement on any of these is invisible in most builds.** PMIx
tags each packed item with its type only when the buffer is *fully
described*, and it picks that mode from **PMIx's** own build flags —
`PMIX_ENABLE_DEBUG` — not PRRTE's. A PRRTE `--enable-debug` tree linked
against an optimized PMIx packs non-described buffers, where two types of
the same width are indistinguishable and a mismatched unpack silently
returns the right bytes under the wrong name. Against a debug PMIx the same
code fails the unpack with `PMIX_ERR_PACK_MISMATCH` and the value is lost.
This is why these wires need a unit test rather than a run.

---

## Slot sizing — the vocabulary lives in two places

`prte_plm_base_set_slots()` is the only reader of the `prte_set_default_slots`
MCA parameter, which is registered - and *documented* - over in
[`src/runtime/prte_mca_params.c`](../../../runtime/prte_mca_params.c). The
two drifted: the parameter advertised `"packages"`, which the reader did not
recognize, so the value fell through to the numeric arm where `strtol` read
it as **zero** and every node that arrived without slot information got no
slots at all - a DVM that refuses every launch and says nothing about why.

Two rules follow. Keep the accepted names and the registered description in
step; and remember that the numeric arm is the *fallback*, so it must reject
what is not a number (`strtol`'s `endptr`) rather than let a misspelling
become a slot count. Matching is by prefix - `strncmp` against the length of
the *given* string - which is why the registered default `"core"` works at
all.

## `prte_plm_globals_t` — keep it honest

Three fields were removed from it in the 2026 review because nothing read
them: `daemonlaunchstart`, `tree_spawn_cmd`, and `node_regex_threshold`.
The last one was worse than dead: it was registered as the MCA parameter
`plm_node_regex_threshold` and documented as controlling whether the node
regex went on the prted command line, while the regex has travelled in the
launch message for years. A knob that does nothing is worse than no knob —
a user who hits a too-long command line sets it, sees nothing change, and
cannot tell a wrong setting from a wrong diagnosis. (`plm_ssh_delay` was
retired for the same reason.) The real remedy for an over-long command
line is `plm_ssh_pass_environ_mca_params 0`, which `help-plm-ssh.txt`
names.

What remains: `base_nspace` (+ `next_jobid`), `daemon_nodes_assigned_at_launch`,
and `pass_environ_mca_params`. If you add a field, make sure something
reads it.

---

## Testing what is in here

| Layer | What it reaches |
|-------|-----------------|
| [`test/unit/plm`](../../../../test/unit/plm/) | `plm_types.h` code uniqueness, the module vtable, `wrap_args`, `setup_prted_cmd`, the full `prted_append_basic_args` command line, `set_hnp_name`/`create_jobid`, the `UPDATE_PROC_STATE` round trip, the sender checks on the proc reports (`test_reports_from_host_daemon`), and `setup_virtual_machine`'s per-launch accounting (`test_setup_vm`, which builds the global job/node pools by hand as `test/unit/ras` does) |
| [`test/offline`](../../../../test/offline/) | `setup_virtual_machine` on the `DO_NOT_LAUNCH` path, across the mapper matrix |
| [`contrib/dockerswarm`](../../../../contrib/dockerswarm/) | everything that needs daemons to actually come up: tree-spawn, throttling, the `=`-bearing MCA value, alias reconciliation, and a second launch adding a daemon to a running DVM |

`test/unit/plm`'s `main()` sets `PMIX_BFROP_BUFFER_TYPE` to
`PMIX_BFROP_BUFFER_FULLY_DESC` before it brings PMIx up, so every wire test
in that binary is checked against the packed type tags no matter how the
PMIx it links was built (see the note on the message bodies above). Leave
that in place; without it `test_state_update_wire` and
`test_remote_launch_wire` pass vacuously wherever PMIx was built optimized,
which is nearly everywhere.

A pure/structural check belongs in the unit test. Anything that needs a
daemon belongs in the swarm. Note that a change to `plm_private.h` changes
the layout of `prte_plm_globals` — rebuild from the **top** of the build
tree before running the unit test, or you will be testing a stale object
against a new library.
