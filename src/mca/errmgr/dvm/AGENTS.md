# AGENTS.md — `errmgr/dvm` (the HNP error policy engine)

Component guide for `src/mca/errmgr/dvm/`. Read the
[framework guide](../AGENTS.md) first for the module contract, the
state-machine callback model, and the progress-thread threading notes
referenced throughout.

---

## Role and priority

`dvm` is the errmgr component that runs **only on the HNP / DVM master**.
Priority **1000** (MCA param `errmgr_dvm_priority`), but selection is by
role, not number: `dvm_component_query()` returns the module only when
`PRTE_PROC_IS_MASTER`, otherwise `*module = NULL; *priority = -1;
return PRTE_ERROR`. It is the process that decides DVM-wide policy when
something fails — whether to notify a job's submitter, terminate a single
job while keeping the DVM up, or tear the whole DVM down.

Files:

| File | Contents |
|------|----------|
| `errmgr_dvm_component.c` | Registration, `priority` MCA param (default 1000), `query` gated on `PRTE_PROC_IS_MASTER`, open/close no-ops. |
| `errmgr_dvm.c` | The module: `init`/`finalize`, the two state handlers `job_errors` and `proc_errors`, and helpers `_terminate_job` and `check_send_notification`. |
| `errmgr_dvm.h` | Exports `prte_mca_errmgr_dvm_component` and `prte_errmgr_dvm_module`. |

---

## How it wires into the state machine (`init`)

`init()` registers three callbacks and returns `PRTE_SUCCESS`:

```c
prte_state.add_job_state(PRTE_JOB_STATE_ERROR,          job_errors);
prte_state.add_proc_state(PRTE_PROC_STATE_COMM_FAILED,  proc_errors);
prte_state.add_proc_state(PRTE_PROC_STATE_ERROR,        proc_errors);
```

`PRTE_JOB_STATE_ERROR` and `PRTE_PROC_STATE_ERROR` are the **generic
error catch-alls**: activating any job/proc *error* state routes here
(the actual `caddy->job_state` / `caddy->proc_state` carries the specific
value). `COMM_FAILED` is registered separately because it is meant to run
at message priority so last messages from the failing peer can still be
drained. `finalize()` is a no-op.

---

## `job_errors` — job-level failures

Fires when a job is activated into an error state. Flow:

1. `PMIX_ACQUIRE_OBJECT(caddy)`; bail immediately if `prte_finalizing`.
2. If `caddy->jdata == NULL`, this refers to the **daemon job** — back-fill
   it from `prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace)` and
   `PMIX_RETAIN` it. If that lookup comes back `NULL` the handler gives up
   rather than retaining and dereferencing it: a crash inside the handler
   whose job is to report crashes is the worst possible outcome here.
3. Copy `caddy->job_state` into `jdata->state`.
4. **A job with no namespace is answered and dropped, before anything else.**
   See the section below — this test has to come first, because *both* of
   the policies underneath it are wrong for such a job.
5. **Two policies, chosen by whose job it is:**

   **The daemon job itself** (`nspace == PRTE_PROC_MY_NAME->nspace`) —
   the DVM is in trouble:
   - `FAILED_TO_START` / `NEVER_LAUNCHED` / `FAILED_TO_LAUNCH` /
     `CANNOT_LAUNCH`: the DVM could not be formed — disable routing
     (`prte_routing_is_enabled = false`) and activate
     `PRTE_JOB_STATE_DAEMONS_TERMINATED` to exit. For the two states that
     mean *we tried and they did not come up* — `FAILED_TO_START` and
     `FAILED_TO_LAUNCH` — also show
     `help-errmgr-base.txt: failed-daemon-launch`. That is the only place
     the message is emitted; it used to be attempted from `proc_errors`'
     *application*-proc switch, behind a test asking whether the proc was
     a daemon — which it never is there, because the daemon branch above
     that switch always exits first. So a user whose DVM failed to form
     got a non-zero exit and silence.
     `NEVER_LAUNCHED`/`CANNOT_LAUNCH` are deliberately excluded: they mean
     we never got as far as launching, and whoever decided that has
     already said why (plm/ssh's `agent-not-found`, for one), so a generic
     checklist of reasons daemons fail would only bury the real message.
   - `ABORTED` while `num_procs != num_reported`: a daemon likely died
     without finding its way back — show `help-errmgr-base.txt:
     failed-daemon` and disable routing.
   - Otherwise mark `num_terminated = num_procs` and activate
     `PRTE_JOB_STATE_TERMINATED` — there is nothing to do but exit,
     because the failure is in the DVM plumbing.

   **A submitted application job** (any other nspace) — keep the DVM
   alive, only the job dies:
   - Convert the job state to a PMIx error
     (`prte_pmix_convert_job_state_to_error`) and send a **spawn
     response** (`prte_plm_base_spawn_response`) so a quick-failing job
     still generates a reply to its requestor (`jdata->originator`).
   - `_terminate_job(jdata->nspace)` to kill any of its procs still
     running.
   - If the job never actually launched (`FAILED_TO_START`,
     `NEVER_LAUNCHED`, `FAILED_TO_LAUNCH`, `ALLOC_FAILED`, `MAP_FAILED`,
     `FILES_POSN_FAILED`, `CANNOT_LAUNCH`), activate
     `PRTE_JOB_STATE_TERMINATED` explicitly — no proc states will fire to
     drive termination otherwise.  **Keep this list in step with the
     pre-launch failure states**: `FILES_POSN_FAILED` was missing from it,
     and from `prte_pmix_convert_job_state_to_error`, so a job refused at
     pre-positioning (`--preload-files` naming two files that collide, or
     a name that steps out of the working directory) was never driven to
     `TERMINATED` and its requestor was told only `PMIX_ERROR`.
5. `PMIX_RELEASE(caddy)` on every exit path.

The `MAP_FAILED`/`ALLOC_FAILED`/`FILES_POSN_FAILED`/`NEVER_LAUNCHED`
cases are exactly the failure states `rmaps`/`ras`/`filem`/`plm` funnel
here — this is the far end of those frameworks' `..._FAILED` transitions.

---

## `proc_errors` — process- and daemon-level failures

The larger handler. After the standard acquire / `finalizing` / `jdata`
lookup, it splits into **daemon** vs **application** proc handling.

### Daemon proc errors (`nspace == PRTE_PROC_MY_NAME->nspace`)

For the communication-loss family — `COMM_FAILED`, `HEARTBEAT_FAILED`,
`UNABLE_TO_SEND_MSG`, `FAILED_TO_CONNECT`, `FAILED_TO_START`:

1. **Ignore my own connection** (`proc->rank == PRTE_PROC_MY_NAME->rank`).
2. **Elastic shrink echo-guard.** If `prte_elastic_mode` and the daemon
   is already not-`ALIVE` with `state >= PRTE_PROC_STATE_TERMINATED`, this
   is a harmless late comm-failure for a daemon already torn out of the
   DVM (the collective shrink-completion handler in `ras_base_allocate.c`
   proactively marked it, as `grow_rollback` in `plm/base` marks each
   started target of a rolled-back grow) — ignore it, or we would double-decrement
   `num_daemons` and re-drive the abort logic. The `state >= TERMINATED`
   test is deliberate: it lets a genuine `FAILED_TO_START` daemon (never
   alive, but state still below TERMINATED) fall through and be handled.
3. Mark the daemon gone: `PRTE_FLAG_UNSET(pptr, PRTE_PROC_FLAG_ALIVE)`,
   record `pptr->state = state`, and `--prte_process_info.num_daemons`.
4. **Elastic grow rollback.** If `prte_plm_base_grow_target_failed(rank)`
   claims this rank (it was an in-flight grow target), the grow campaign
   absorbs the loss — `goto cleanup` and skip the general daemon-loss
   handling, which would otherwise abort the whole DVM over a failure the
   rollback already handled. It claims nothing until the DVM has started
   (`prte_dvm_started`): the bring-up is recorded as a campaign in elastic
   mode too, but a daemon lost then fails the launch here, as it does
   outside elastic mode, rather than rolling the whole bring-up back.
5. **Ordered termination in progress** (`prte_prteds_term_ordered ||
   prte_abnormal_term_ordered`): record the daemon as gone via
   `prte_rml_route_lost`, and if no routed children remain
   (`prte_rml_base.n_children == 0`) and all local children are dead,
   activate `DAEMONS_TERMINATED` to exit; else just note the remaining
   routes. `goto cleanup`.
6. **Unexpected daemon loss** (the real fault path): show
   `node-died` (unless `FAILED_TO_START`; and a daemon that was recorded
   but never placed has no `node`, so the message names it "unknown"
   rather than dereferencing NULL), call `prte_rml_route_lost`.
   **Except while the DVM is first forming** (`!prte_dvm_started`): a
   `FAILED_TO_START` daemon then skips the repair and falls through to the
   abort below. On the HNP `prte_rml_route_lost` succeeds for any daemon, and
   the sweep that follows ends jobs by terminating their procs - but nothing
   is mapped before the DVM forms, so there is nothing to terminate, and the
   launch waited forever for a daemon that had already exited (any daemon
   that died at startup, e.g. one that found no usable interface, hung
   `prterun`).
   On success **the HNP walks every job** and marks each proc that lived
   on the lost daemon's node `PRTE_PROC_STATE_TERM_WO_SYNC`, then
   `goto cleanup`. (That sweep used to be gated on `PRTE_PROC_MY_NAME->rank
   == 0` as a stand-in for "am I the HNP". This component only ever runs
   on the HNP, so the test bought nothing — and it is not a reliable
   spelling of the question either: `prte_plm_base_set_hnp_name()` takes
   the HNP's rank from `PMIX_SERVER_RANK` when PRRTE comes up under an
   existing PMIx server, and any non-zero value there skipped the sweep,
   leaving the job waiting on processes whose node was already gone.) Otherwise mark the
   daemon job `PRTE_JOB_STATE_COMM_FAILED`, stash the offending proc in
   `PRTE_JOB_ABORTED_PROC`, set `PRTE_JOB_FLAG_ABORTED`, and set
   `exit_code` (defaulting to `PRTE_ERR_COMM_FAILURE`).
7. Because comms have failed we cannot trust the routing tree — force
   `prte_abnormal_term_ordered = true` and activate `DAEMONS_TERMINATED`.

Any non-comm daemon state hits the `pmix_output(0, "UNSUPPORTED DAEMON
ERROR STATE …")` branch — a real one indicates a bug upstream.

**Step 2 versus step 6 is the most useful thing in a verbose log.** Both
report the same event — a daemon's socket died — and which branch a given
daemon takes says whether PRRTE *was told* it was going away:

```
Comm failure for already-departed daemon [...] - ignoring it   <- PRRTE released it
Comm failure: daemon [...] - aborting                          <- nobody told PRRTE
```

The first is not entirely ignored: it is the news a completed shrink waits
for before it reports (`prte_ras_base_daemon_departed()`; see
[`ras/AGENTS.md`](../../ras/AGENTS.md)). The daemon has really gone, and with
it its hold on the node.

A DVM that dies with both kinds in one trace is not usually an errmgr defect;
it is something destroying daemons behind PRRTE's back, and the ones that were
released prove the guard works. That contrast is what identified a test harness
`scancel`ing allocations a live DVM had absorbed — the daemons PRRTE had
genuinely released were all swallowed, and only the ones taken from underneath
it were fatal. Aborting there is correct: a daemon that vanishes without being
released *is* a fault for a non-recoverable DVM. Read the scheduler's log
alongside PRRTE's before suspecting this component.

### Application proc errors

First, idempotency: `pptr->state = state` only if
`pptr->state < PRTE_PROC_STATE_TERMINATED` (a proc can be reported more
than once). If `prte_prteds_term_ordered`, ask
`prte_errmgr_base_any_live_children(NULL)` whether any local child is
still alive and, if not and no routed children remain, exit. Ask the
base; do not write the scan out here — the obvious loop variable in this
scope is `pptr`, the proc whose error is being handled, and clobbering it
corrupts every branch below.

Then it always marks the waitpid fired
(`PRTE_ACTIVATE_PROC_STATE(WAITPID_FIRED)`) and, for a **remote** proc,
also marks `IOF_COMPLETE` (we'll hear nothing more about it). So it does
for a **local** proc that never launched (`FAILED_TO_START`,
`FAILED_TO_LAUNCH`): it has no output for the IOF to finish reading, and
without the mark it is never counted as terminated, so a job that failed
to start on the HNP's own node is never retired. A daemon does the same
for its own procs (errmgr/prted's `failed_start()`). A duplicate
completion is harmless: `track_procs` counts a proc once
(`PRTE_PROC_FLAG_RECORDED`). It computes
`flag = RECOVERABLE || CONTINUOUS` from the job attributes — the pivot
between "notify and keep going" and "abort the job":

| Proc state | `flag` set (recoverable/continuous) | `flag` clear |
|------------|-------------------------------------|--------------|
| `KILLED_BY_CMD` | notify `PMIX_ERR_PROC_KILLED_BY_CMD` + recover resources | if all procs terminated → `TERMINATED` |
| `ABORTED_BY_SIG` | notify `PMIX_ERR_PROC_ABORTED_BY_SIG` + recover | set `JOB_STATE_ABORTED_BY_SIG`, record aborted proc, `_terminate_job` |
| `TERM_WO_SYNC` | notify `PMIX_ERR_PROC_TERM_WO_SYNC` + recover | set `ABORTED_WO_SYNC`; if `exit_code == 0` force `PRTE_ERROR_DEFAULT_EXIT_CODE` so the user sees an error; `_terminate_job`. (No notification: this arm has just flagged the job ABORTED, and `check_send_notification` declines to speak about a proc in an aborting job, so the call that used to sit here could never send.) |
| `KILLED_BY_RELEASE` | notify `PMIX_ERR_PROC_KILLED_BY_RELEASE` + recover | set `KILLED_BY_RELEASE`; force `PRTE_ERROR_DEFAULT_EXIT_CODE` when the killed proc reported none; `_terminate_job` |
| `FAILED_TO_START` / `FAILED_TO_LAUNCH` | *(unconditional)* set `FAILED_TO_START`/`_LAUNCH`, `_terminate_job`, activate `FAILED_TO_START` | same |
| `CALLED_ABORT` | notify `PMIX_ERR_PROC_REQUESTED_ABORT` + recover | set `CALLED_ABORT`, `_terminate_job` |
| `TERM_NON_ZERO` | if `PRTE_JOB_ERROR_NONZERO_EXIT` also set: notify `PMIX_ERR_EXIT_NONZERO_TERM` + recover | set `NON_ZERO_TERM`, `_terminate_job`; always bump `PRTE_JOB_NUM_NONZERO_EXIT` |
| default | if `num_terminated >= num_procs` → `TERMINATED` (`>=`, not `==`: this is an unrecognized state's last chance to end a job whose procs are all gone, and an exact test the count has stepped past never fires again) |

The abort branches all guard on `!PRTE_JOB_FLAG_ABORTED` so only the
**first** offending proc drives the abort, `PMIX_RETAIN` the recorded
proc so it survives, and stash it in `PRTE_JOB_ABORTED_PROC` for the
eventual error report. `prte_state_base_recover_resources` is what makes
a recoverable/continuous job survivable — it frees the dead proc's slot
so a replacement can be mapped.

---

## A job with no namespace must not enter either policy

An empty namespace is PMIx's **wildcard**: `PMIx_Check_nspace()` returns
true if *either* side is invalid. A `prte_job_t` that failed before
`prte_plm_base_create_jobid()` named it therefore matches the daemon
namespace, and both of `job_errors`' arms do the wrong thing with it:

| arm | what it does to a nameless job |
|-----|-------------------------------|
| daemon (`nspace == mine`) | `NEVER_LAUNCHED` is in its list, so it disables routing and activates `PRTE_JOB_STATE_DAEMONS_TERMINATED` — which is `prte_quit`. One application's failure takes the **whole DVM** down. |
| everything else | hands `_terminate_job()` that same empty namespace, which every daemon's odls reads as **every local proc**. |

Testing the namespace properly is therefore not the fix on its own — it
just moves the damage from the first row to the second. `job_errors`
screens for `PMIX_NSPACE_INVALID(jdata->nspace)` *before* either arm and
answers the requester directly with `prte_plm_base_spawn_response()`,
which routes on the job's originator and room number rather than on its
name. Nothing is running under such a job and nothing downstream can
address it, so an answer is the whole of what is owed.

**The window this guarded is now closed at its source**, and the guard
stays as a backstop rather than as the load-bearing fix. A job used to be
named only when it reached `INIT`, so everything between the HNP unpacking
a spawn request and `prte_plm_base_setup_job()` ran against the wildcard —
including `setup_job`'s own two `NEVER_LAUNCHED` paths, which is where
this was found. `prte_plm_base_recv()` now names the job the moment it is
unpacked (see [`plm/base`](../../plm/base/AGENTS.md)), so no job should
reach here without one. Keep the screen: it costs one comparison, and it
is the only thing standing between a future unnamed job and the daemon
arm. `prte_plm_base_spawn_alloc_failed()` and the `dvm_held` unwind in
`prte_ras_base_modify()` avoid the state machine for the same reason and
call `prte_plm_base_spawn_response()` directly.

**The pattern is still present in `state_dvm.c`'s `check_complete()`**,
which opens `if (NULL == jdata || PMIX_CHECK_NSPACE(jdata->nspace, ...))`
and would likewise take a nameless job for the daemon job and call
`prte_plm.terminate_orteds()`. Nothing reaches it with one today — the
screen above is upstream of every route there — and hardening it in
isolation is not obviously an improvement, because a nameless job would
then fall through to the normal completion path (reservation dispositions,
`dvm_notify`, `cleanup_job`) which is no better equipped for it. Left as
is, deliberately; do not "fix" it without deciding what that path should
do.

---

## Helpers

### `_terminate_job(nspace)`
Builds a one-element proc array holding `{nspace, PMIX_RANK_WILDCARD}`
and calls `prte_plm.terminate_procs()` — the standard "kill this whole
job" call.

**It refuses an invalid namespace, and that guard is not decoration.** The
command it builds is xcast to every daemon, and
`prte_odls_base_default_kill_local_procs()` *skips its namespace filter*
when the nspace is invalid:

```c
if (!PMIX_NSPACE_INVALID(proc->name.nspace) &&
    !PMIX_CHECK_NSPACE(proc->name.nspace, child->name.nspace)) {
    continue;
}
```

So `{"", RANK_WILDCARD}` does not terminate nothing — it terminates every
application process on every node in the DVM.

### `check_send_notification(jdata, proc, event)`
Emits a PMIx event to the *surviving* procs of a recoverable/continuous
job. Bails if `PRTE_JOB_NOTIFY_ERRORS` is not set, if
`prte_dvm_abort_ordered`, or if the job is already `ABORTED`. Otherwise
it hand-packs a data buffer — source rank (`PRTE_NAME_INVALID->rank` so
the PMIx server injects it locally), the `pmix_status_t` event, the
source proc, a `PMIX_RANGE_CUSTOM` range, then an info array
(`PMIX_EVENT_AFFECTED_PROC`, `PMIX_EVENT_CUSTOM_RANGE` = the whole job,
and `PMIX_EXIT_CODE` when `exit_code != -1`) — and `prte_grpcomm.xcast`s
it on `PRTE_RML_TAG_NOTIFICATION`. This is the mechanism a fault-tolerant
application uses to learn a peer died without the whole job being killed.

---

## Things to watch when editing

- **Daemon-job vs application-job is the top-level fork** in both
  handlers (`PMIX_CHECK_NSPACE(jdata->nspace,
  PRTE_PROC_MY_NAME->nspace)`). Keep the two policies distinct: a daemon
  failure may kill the DVM; an app failure must not.
- **The elastic guards are load-bearing and gated on `prte_elastic_mode`.**
  The shrink echo-guard (`!ALIVE && state >= TERMINATED`) and the grow
  rollback (`prte_plm_base_grow_target_failed`) each `goto cleanup` to
  skip the general daemon-loss abort. Removing or reordering them
  re-introduces the double-decrement / spurious-abort bugs recorded in
  the repo memory — do not touch without re-running the dockerswarm
  grow/shrink harness.
- **`flag` (recoverable/continuous) decides notify-vs-abort** for every
  application proc state. Preserve the `!PRTE_JOB_FLAG_ABORTED` "first
  failure wins" guard and the `PMIX_RETAIN` on the recorded proc, or you
  will either double-abort or free a proc that the later error report
  still needs.
- **Every path must `PMIX_RELEASE(caddy)`.** The handlers are littered
  with `goto cleanup`; a new early return that skips it leaks the caddy.
  (The `prte_finalizing` early return in `job_errors` was one such
  leak — it now releases the caddy before returning.)
- **Compare the state, don't test the constant.** The
  `FAILED_TO_START`/`FAILED_TO_LAUNCH` arm of `proc_errors` compares
  `PRTE_PROC_STATE_FAILED_TO_START == state`. An earlier version wrote
  `if (PRTE_PROC_STATE_FAILED_TO_START)` — a constant that is always
  true — which silently forced the `FAILED_TO_LAUNCH` case down the
  `FAILED_TO_START` branch. When you extend a state switch, always
  compare `state` explicitly.
- **In a liveness loop, test the iterated child, not the failed peer.**
  The daemon ordered-termination arm of `proc_errors` walks
  `prte_local_children` looking for one still `PRTE_PROC_FLAG_ALIVE`
  before it decides the node is empty and activates
  `DAEMONS_TERMINATED`. That test must read the loop variable
  (`proct`) — an earlier version tested the *failed daemon* `pptr`,
  whose `ALIVE` flag had just been cleared a few lines above, so the
  guard was always false and the DVM could declare itself done while a
  local child was still alive. This is the one such scan still written
  inline, because it adds a `state < PRTE_PROC_STATE_UNTERMINATED` test
  the shared helper does not make; every other one in the framework now
  calls `prte_errmgr_base_any_live_children()` instead, after the same
  mistake in `errmgr/prted` caused it to report the *wrong proc* to the
  HNP. If you touch this loop, consider whether the extra state test is
  still earning its keep, and if not, use the helper.
- **Nothing may be read out of the caddy before `PMIX_ACQUIRE_OBJECT`,**
  including in a variable initializer — see the threading section of the
  [framework guide](../AGENTS.md).
