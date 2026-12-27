# AGENTS.md — `errmgr/prted` (the daemon-side reporter)

Component guide for `src/mca/errmgr/prted/`. Read the
[framework guide](../AGENTS.md) first for the module contract, the
state-machine callback model, and the progress-thread threading notes
referenced throughout.

---

## Role and priority

`prted` is the errmgr component that runs on **every prted daemon** (not
the HNP). Priority **1000** (MCA param `errmgr_prted_priority`), selected
by role: `errmgr_prted_component_query()` returns the module only when
`PRTE_PROC_IS_DAEMON`, otherwise `*module = NULL; *priority = -1;
return PRTE_ERROR`. Its job is the mirror image of the `dvm` component:
where `dvm` *decides* policy, `prted` *reports upward* — it detects local
process and daemon state changes, kills local children when required,
notifies the HNP over the RML, and exits cleanly when ordered.

Files:

| File | Contents |
|------|----------|
| `errmgr_prted_component.c` | Registration, `priority` MCA param (default 1000), `query` gated on `PRTE_PROC_IS_DAEMON`, open/close no-ops. |
| `errmgr_prted.c` | The module: `init`/`finalize`, handlers `job_errors`/`proc_errors`, the `prted_abort` distress path, and packing/killing helpers. |
| `errmgr_prted.h` | Exports `prte_mca_errmgr_prted_component` and `prte_errmgr_prted_module`. |

---

## How it wires into the state machine (`init`)

Same three registrations as `dvm`, but the handlers do daemon-local work:

```c
prte_state.add_job_state(PRTE_JOB_STATE_ERROR,          job_errors);
prte_state.add_proc_state(PRTE_PROC_STATE_COMM_FAILED,  proc_errors);
prte_state.add_proc_state(PRTE_PROC_STATE_ERROR,        proc_errors);
```

`finalize()` is a no-op.

---

## The HNP report protocol

Most of this component's work is packing a state update and sending it to
the HNP. The wire format built by the packing helpers is, in order:

1. `PRTE_PLM_UPDATE_PROC_STATE` command (`PMIX_UINT8`).
2. the job nspace (`PMIX_PROC_NSPACE`).
3. for each relevant proc: **rank, pid, state, exit_code, conn_type**
   (`prte_plm_base_pack_state_for_proc`).
4. a terminator rank `PMIX_RANK_INVALID` marking the end / job complete.

The buffer is delivered with `PRTE_RML_RELIABLE_SEND(rc,
PRTE_PROC_MY_HNP->rank, alert, PRTE_RML_TAG_PLM)`.
`prte_plm_base_pack_state_update` packs *all* local children of a job
(steps 2–4). The single-proc paths pack the nspace and then exactly one
`prte_plm_base_pack_state_for_proc` and **no terminator** — the reader
loop ends on `PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER`, which it treats
as a clean end, so the terminator is only needed to say "and the job is
complete". Both packers live in
[`plm/base/plm_base_receive.c`](../../plm/base/plm_base_receive.c),
beside their only reader `prte_plm_base_recv()`, and are pinned to it by
a round-trip test in `test/unit/plm`; the wire has no version, so a
change to one without the other silently desynchronizes a running DVM.
This component is one of two callers — `state/prted` sends the same
message for a *normal* termination, passing `skip_reported` so a proc
already flagged `PRTE_PROC_FLAG_TERM_REPORTED` is not sent twice.

A per-job **dedup flag**, `PRTE_JOB_FAIL_NOTIFIED`, ensures the daemon
reports a given job's failure to the HNP only once — except for
`PRTE_JOB_RECOVERABLE` jobs, which must receive *every* notification, so
the flag is deliberately not set for them.

---

## `job_errors` — daemon's view of job-level failures

After the standard acquire / `finalizing` / daemon-job back-fill and
`jdata->state = jobstate`, it switches on `jobstate`:

- `FAILED_TO_START` → `failed_start(jdata)` (see helpers), then fall
  through to send a state update to the HNP.
- `COMM_FAILED` → `killprocs(NULL, PMIX_RANK_WILDCARD)` (kill all local
  procs) then `prted_abort(...)` to order our own termination; `goto
  cleanup` (no HNP report — comms are gone).
- `HEARTBEAT_FAILED` → let the HNP handle it; `goto cleanup`.
- default → fall through.

The fall-through path packs `PRTE_PLM_UPDATE_PROC_STATE` +
`prte_plm_base_pack_state_update(alert, jdata, false)` and reliable-sends it
to the HNP. A launch failure comes through here more than once - the odls
activates the job state itself, and `proc_errors` does so again when every
local proc has failed - so the packer leaves out a proc whose failure has
already been sent, and the later message names no one. The single-proc
reports in `proc_errors` keep to the same rule: each is sent only if
`PRTE_PROC_FLAG_TERM_REPORTED` is not set, and sets it. A proc whose exec
failed goes through both, as `FAILED_TO_START` and then, once reaped, as
`TERM_NON_ZERO`.

The daemon-job back-fill gives up (with a `PRTE_ERROR_LOG`) if
`prte_get_job_data_object()` cannot find the daemon job, rather than
retaining and dereferencing NULL — a crash in the handler that reports
crashes is the worst outcome available here.

---

## `proc_errors` — daemon's view of process/daemon failures

The core reporter. After acquire and the `finalizing` guard it filters in
order:

1. **`HEARTBEAT_FAILED`** → ignore, the HNP owns it.
2. **Lifeline lost** (`LIFELINE_LOST`) → set exit status, `killprocs` all
   children, and `prte_quit()`. Our routed children will see us leave and
   die on their own.

   This is the daemon's suicide requirement, and it is the *whole* answer
   to losing the HNP: the root is the one rank with no inheritor to be
   routed around, so `prte_rml_route_lost()` returns `PRTE_ERR_FATAL` for
   it rather than repairing, and the OOB turns that into `LIFELINE_LOST`
   instead of `COMM_FAILED`. Anything that "recovers" here leaves orphaned
   daemons — and the application processes under them — running with
   nothing left to command them. `contrib/dockerswarm/run-tests.sh`
   ("losing the HNP is the one loss no daemon may survive") kills the HNP
   under a live job at radix 2, where ranks 1 and 2 lose that socket
   directly while the ranks below them get here the long way: they lose
   their own parent, repair the tree, land on rank 0, and only then find
   the root gone.
3. **Unreachable peer** (`UNABLE_TO_SEND_MSG`, `NO_PATH_TO_TARGET`,
   `PEER_UNKNOWN`, `FAILED_TO_CONNECT`) → **this is not, by itself, our
   lifeline**, and it must not end the daemon. See the gotcha below;
   only a failure against the HNP takes the exit path above.
4. Look up `jdata`; if `NULL`, the job is already complete — ignore.
5. **`COMM_FAILED`:**
   - to self → ignore.
   - to a **non-daemon** (an application proc) → we can't trust we'll
     catch its waitpid, so re-inject it as a waitpid event: build a
     `prte_wait_tracker_t`, `PMIX_RETAIN` the child, and activate
     `prte_odls_base_default_wait_local_proc` on the event base. This
     reuses the normal local-termination path instead of duplicating it.
   - to a **daemon** → if `prte_prteds_term_ordered`, ask
     `prte_errmgr_base_any_live_children(NULL)` whether any local child is
     still alive and whether routed children remain
     (`prte_rml_base.n_children`); when all are gone activate
     `DAEMONS_TERMINATED` to exit; otherwise just continue.
6. Look up the `child` proc_t; a `NULL` is a `PRTE_ERR_NOT_FOUND` and
   forces `PRTE_JOB_STATE_FORCED_EXIT`.

Then, per specific application-proc state:

- **not local** → ignore, whatever the state: the HNP takes a report on a
  proc only from the daemon that hosts it, and marking the job
  `PRTE_JOB_FAIL_NOTIFIED` for one would silence the failures of the procs we
  do host. A client's abort of a proc elsewhere goes to the HNP as a request
  instead (`abort_proc()` in `pmix_server_gen.c`).
- **`CALLED_ABORT`** → record `child->state`; unless
  `PRTE_JOB_FAIL_NOTIFIED`, pack just this proc and reliable-send to the
  HNP, then set the dedup flag (skipped for recoverable jobs).
- **`TERM_NON_ZERO`** → same report-once-to-HNP dance. The state is left
  alone if the proc failed to start: the process forked for it exits too, and
  the report is to name the failed start.
- **`FAILED_TO_START` / `FAILED_TO_LAUNCH`** → set state, bump
  `jdata->num_terminated`, and **defer to the state machine**: only when
  `num_local_procs == num_terminated` (all local procs have attempted
  start) activate the corresponding job state so the HNP gets one
  consolidated report.
- **`state > TERMINATED`** (abnormal) → if `prte_prteds_term_ordered`,
  update the child's ALIVE/RECORDED bookkeeping and terminate the daemon
  when all children/routes are gone (no HNP alert — we're already
  leaving); if a sibling is still alive, fall through to `keep_going:`
  **with `child` still pointing at the proc that failed** (see the gotcha
  below). Otherwise (`keep_going:`) report the abnormal termination to
  the HNP once and set `PRTE_PROC_FLAG_TERM_REPORTED` and the
  `PRTE_JOB_FAIL_NOTIFIED` dedup flag.
- **plain `TERMINATED`** → cannot reach this handler at all, and no
  longer has code here. The state machine only falls back on the `ERROR`
  registration for states *above* `PRTE_PROC_STATE_ERROR` (50), all of
  which are above `PRTE_PROC_STATE_TERMINATED` (20). A normal termination
  goes to `state/prted`'s `track_procs`, which is where the "job is
  complete on this node" bookkeeping lives — the `PRTE_JOB_TERM_NOTIFIED`
  dedup, the local-children cleanup, the IOF completion and the PMIx
  notification. This component used to carry an unreachable partial copy
  of that, dedup and IOF missing and a bare `PMIX_RELEASE(jdata)`
  included; it is gone.

**This component does not retire a proc, and must not start doing so
again.** Its business is diagnosing and reporting; deciding that a proc is
finished belongs to the state machine, which does it in one place —
`prte_state_base_join()`, gated on the `WAITPID`/`IOF_COMPLETE`/`RECORDED`
triad. Three branches here used to carry their own copy of that gate, and
they did not agree: two had it, `CALLED_ABORT` did not, and the proc that
took the third was never retired at all. Its daemon's `num_terminated`
then stayed one short of `num_local_procs`, the batched
`UPDATE_PROC_STATE` gated on their equality was never sent, and the master
believed that rank was still alive forever — the job never completed and
`prterun` hung with every daemon up. If you find yourself wanting to
activate `TERMINATED` from here, the missing report is somewhere on the
producer side instead: the odls now always activates
`PRTE_PROC_STATE_WAITPID_FIRED` for a proc whose waitpid half is done,
whatever its diagnosis.

---

## `prted_abort` — the FORCED_TERMINATE distress path

Called when an internal failure (e.g. a pack/unpack error) means the
daemon must die but a bare `exit()` would give the user no message. It:

1. Runs at most once (`prte_abnormal_term_ordered` guard), then sets that
   flag.
2. Emits the message via `help-errmgr-base.txt: simple-message`, then
   frees it. Callers may pass no format at all, and that topic contains a
   `%s`, so a stand-in string is substituted rather than a NULL.
3. Packs a `PRTE_PLM_UPDATE_PROC_STATE` alert describing *itself*
   (nspace, its own vpid, its pid, `PRTE_PROC_STATE_CALLED_ABORT`, the
   error code, terminator rank) and reliable-sends it to the HNP on
   `PRTE_RML_TAG_PLM`, giving mpirun the chance to order termination.
4. Sets a **5-second self-destruct timer** (`wakeup` → `prte_quit`) so
   that if the messaging system itself is broken and the HNP never
   replies, the daemon still exits. If the reliable send fails outright
   it calls `prte_quit()` immediately.

---

## Local helpers

| Helper | Role |
|--------|------|
| `any_live_children(job)` | True if any child in `prte_local_children` for `job` (or any job, if nspace invalid) still has `PRTE_PROC_FLAG_ALIVE`. |
| `pack_state_for_proc(alert, child)` | Pack one proc's `{rank, pid, state, exit_code}`. |
| `pack_state_update(alert, jobdat)` | Pack nspace + every local child of `jobdat` + `PMIX_RANK_INVALID` terminator. |
| `failed_start(jobdat)` | Set the job `FAILED_TO_START`; for each local child in that state, force `IOF_COMPLETE`+`WAITPID` flags (so we don't hang on pipes that never opened) and activate `PRTE_PROC_STATE_TERMINATED`. |
| `killprocs(job, vpid)` | Kill local procs via `prte_odls.kill_local_procs` — all of them when `job` is invalid and `vpid == PMIX_RANK_WILDCARD`, else the single `{job, vpid}`. |

---

## Things to watch when editing

- **This component reports; it does not decide.** Keep DVM-wide policy
  (terminate the DVM, notify submitters) out of here — that belongs to
  `dvm`. The daemon's contract is: tell the HNP, manage local children,
  and exit only when ordered or when its lifeline is lost.
- **"Cannot reach a peer" is not "lost my lifeline".** These are separate
  states for a reason and the handler used to conflate them: for years it
  answered `UNABLE_TO_SEND_MSG`, `NO_PATH_TO_TARGET`, `PEER_UNKNOWN` and
  `FAILED_TO_CONNECT` by killing every local process and calling
  `prte_quit()`, under a comment claiming to test whether the peer was
  our lifeline — a test that was never written. Those states name
  whatever peer a message could not be handed to:
  `prte_rml_send_callback()` names the target of the failed send and
  `prte_oob_base_send_nb()` names the **next hop**, which for a daemon
  with a subtree is one of its own children. So one unreachable peer took
  down this daemon, its processes, and everything below it in the tree.
  The rules now are:
  - a peer outside the daemon job (a tool, an app proc) is never a reason
    to die;
  - `UNABLE_TO_SEND_MSG` / `NO_PATH_TO_TARGET` / `PEER_UNKNOWN` against a
    daemon other than the HNP are transient — very often a daemon that
    has been *recorded* but has not finished coming up, the normal state
    of affairs during an elastic grow — and are ignored; a real departure
    arrives separately as a dropped connection, which the OOB turns into
    a route repair plus `COMM_FAILED`;
  - `FAILED_TO_CONNECT` means the OOB has given up (`connect_max_time` /
    `max_recon_attempts`), so nothing else is coming: heal the tree with
    `prte_rml_route_lost()`, which is what `oob_tcp_connection.c` says
    should happen and which returns an error only for the HNP.

  The HNP-side handler has the mirror of this guard (the "has not
  reported for duty" branch in `errmgr/dvm`); if you change one, look at
  the other.
- **The liveness scan lives in the base.** `proc_errors` reports `child`
  to the HNP, and `child` is a plain local in the same scope as any loop
  you might write. It used to be the loop variable of the
  `prte_local_children` scan under `prte_prteds_term_ordered` — so on the
  path taken *because* a sibling was still alive, the daemon overwrote
  the failed proc with that sibling and reported the wrong process as
  having abnormally terminated. Call
  `prte_errmgr_base_any_live_children()`; never re-inline the scan.
- **`PRTE_JOB_FAIL_NOTIFIED` dedup, with the recoverable exception.**
  Every "alert the HNP" branch checks the flag and sets it afterward —
  *except* for `PRTE_JOB_RECOVERABLE` jobs, which must keep receiving
  notifications so the set is deliberately skipped. Preserve both halves.
- **Do not retire a proc from here.** See the note above `prted_abort`:
  the `WAITPID`/`IOF_COMPLETE`/`RECORDED` gate lives in
  `prte_state_base_join()`, and a copy of it in this file is how the
  CALLED_ABORT teardown hang happened. The `RECORDED` tests that remain
  here are counting a termination, not deciding one.
- **`COMM_FAILED` to a non-daemon is re-routed as a waitpid**, not
  handled inline, to avoid duplicating the odls termination path — keep
  the `prte_wait_tracker_t` + `prte_odls_base_default_wait_local_proc`
  hand-off intact (including the `PMIX_RETAIN` guarding the race).
- **`prted_abort` must stay idempotent and must always arm the timer.**
  The 5-second `wakeup` timer is the only guarantee of exit when
  messaging is itself broken; a refactor that skips it on some path can
  wedge a daemon forever.
- **Every `proc_errors` exit now routes through `cleanup`; keep it that
  way.** The handler acquires the caddy up front and every exit must
  release it. All exits — including the *pack*-error branches inside the
  per-proc report blocks (`CALLED_ABORT`, `TERM_NON_ZERO`, the
  `keep_going:` abnormal-termination report, and the all-terminated
  block), which formerly bare-`return`ed and leaked the caddy — now
  `goto cleanup`. So do the `prte_finalizing` early return in
  `job_errors` (which releases the caddy inline, mirroring the same fix
  in the `dvm` component) and the normal "all procs terminated"
  completion path (which `goto cleanup`s *after* releasing `jdata`).
  When adding a new exit, prefer `goto cleanup` unless you have already
  released or transferred ownership of the caddy on that path. The
  send-failure paths (`PMIX_DATA_BUFFER_RELEASE(alert)` after a failed
  `PRTE_RML_RELIABLE_SEND`) deliberately fall through rather than jump —
  they still reach `cleanup`. Note `prted_abort` is a different function
  with no caddy; its bare `return`s are correct.
- **`alert` is a `pmix_data_buffer_t`, not an object.** Dispose of it with
  `PMIX_DATA_BUFFER_RELEASE`. `PMIX_RELEASE` compiles, and casts the
  buffer to a `pmix_object_t` so that the refcount it decrements overlaps
  `pack_ptr` and the class it would run destructors through is read out of
  `base_ptr`; against a debug PMIx that aborts on the magic-id assertion,
  and otherwise it silently leaks. Four send-failure paths here got this
  wrong (and two more elsewhere in the tree).
- **Nothing may be read out of the caddy before `PMIX_ACQUIRE_OBJECT`,**
  including in a variable initializer — see the threading section of the
  [framework guide](../AGENTS.md).
