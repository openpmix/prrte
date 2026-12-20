# AGENTS.md — `plm/slurm` (SLURM `srun` launcher)

Component guide for `src/mca/plm/slurm/`. Read the
[framework guide](../AGENTS.md) first for the module contract, the
state-machine handlers, the daemon callback/wireup, and the base helpers
referenced throughout.

---

## Role and priority

`slurm` launches the `prted` daemons by running a **single `srun`** that
starts one daemon per node across the allocation. Priority **75**,
selected when running inside a SLURM allocation. Unlike `ssh` it does
**one** launcher invocation for the whole DVM — `srun` fans out to the
nodes itself. It lists the nodes in vpid order and has `srun` start the
daemons in that order, so each daemon's node is known at launch
(`daemon_nodes_assigned_at_launch = true`).

Built only when SLURM is detected at configure time (`PRTE_CHECK_SLURM`);
PRRTE does **not** link against any SLURM library — it just execs `srun`.

Files:

| File | Contents |
|------|----------|
| `plm_slurm_component.c` | Registration (`plm_slurm_args`), `query` (SLURM detection + version check via [`common/slurm`](../../common/slurm/AGENTS.md) → priority 75). |
| `plm_slurm_module.c` | `plm_slurm_init`, `plm_slurm_launch_job` (spawn), `launch_daemons` (build & exec srun), `plm_slurm_start_proc` + `srun_env` (start srun through `prte_child`), `srun_wait_cb`, terminate/signal/finalize. |
| `plm_slurm.h` | `prte_mca_plm_slurm_component_t` (`custom_args` — the version state lives in `common/slurm`, not here). |
| `help-plm-slurm.txt` | Error text (no-srun, srun-failed, ancient-version). |

---

## When/why selected (`prte_mca_plm_slurm_component_query`)

Offers itself at priority **75** when a Slurm job id is in the environment
(`prte_common_slurm_jobid()`, which knows both spellings). It then asks
[`common/slurm`](../../common/slurm/AGENTS.md) for the version — that
library runs the `srun --version` probe **once per process**, so
`ras/slurm` and `ess/slurm` read the same answer instead of each running
their own. Two of its flags are used here:

- `ancient` — older than 17.11 (`srun_wait_cb` refuses to run against it).
- `early` — older than 23.11; controls whether `--external-launcher` is
  passed (added on newer SLURM).

If no Slurm command can be run, or the version cannot be parsed
(`!available`), it declines.

---

## Spawn → launch flow

`plm_slurm_launch_job` (the `spawn` entry) just activates
`PRTE_JOB_STATE_INIT` (or `MAP` for restart). The work is in
**`launch_daemons`** (registered on `PRTE_JOB_STATE_LAUNCH_DAEMONS`):

1. `prte_plm_base_setup_virtual_machine`; handle `DO_NOT_LAUNCH` and
   `num_new_daemons == 0` by fast-forwarding to `DAEMONS_REPORTED`.
2. **Build the `srun` argv:**
   - `srun`
   - `--external-launcher` (unless `early`) — a compact with SLURM about
     the *command line*; see the rule below for what it does and does not
     promise.
   - `--ntasks-per-node=1` (one `prted` per node)
   - `--no-kill --kill-on-bad-exit=0`, always — see the rule below.
   - `--mpi=none` (daemons aren't MPI tasks), `--cpu-bind=none` (don't
     let TaskAffinity pin the prted to one core).
   - any `plm_slurm_args`.
   - a **nodelist**: the nodes of this launch's daemons, in vpid order,
     the vpids `daemon_vpid_start` to `daemon_vpid_start + num_new_daemons - 1`.
     Not a walk of the daemon map, which also holds an earlier launch's
     nodes until their daemons report: under two overlapping grows that
     walk gave the second srun the first grow's node and job id.
   - `--jobid=<id>` — taken from the first of those nodes'
     `PRTE_NODE_ALLOC_ID` attribute and the matching session; lets PRRTE
     launch into another allocation than the one it's in. Errors if no
     job id / session.
   - `--distribution=arbitrary --nodelist=<node file>` and `--ntasks=N`,
     where `N = num_new_daemons`, on every launch. See "The node file"
     below. The arbitrary distribution numbers the tasks in file order,
     which is vpid order. Slurm's own node order need not be: a node
     granted again after a release keeps its old place in the pool, which
     is the order `setup_vm` hands out vpids in. `srun` takes the node
     count from the file and refuses `--nodes` alongside this
     distribution.
3. **Build the `prted` argv** appended after srun's:
   `prte_plm_base_setup_prted_cmd`, then
   `prte_plm_base_prted_append_basic_args(..., "slurm", &proc_vpid_index)`.
   Substitute `map->daemon_vpid_start` into the vpid slot — SLURM starts
   the tasks and each daemon offsets from this base by its task index
   (`SLURM_PROCID`, see [`ess/slurm`](../../ess/slurm/AGENTS.md)) to
   compute its own vpid. That base is recomputed by
   `setup_virtual_machine` on **every**
   launch, and this component is one of the three reasons it must be: a
   stale base (left over from DVM formation) tells the daemons of a later
   `--add-host` launch to claim ranks that live daemons already own. `ssh`
   never sees it, so the invariant is pinned in `test/unit/plm`, not in
   the swarm. `prte_plm_base_wrap_args` quotes multi-word args (in case srun is
   wrapped by a script).
4. Read the prefix(es) from the daemon job object and exec via
   `plm_slurm_start_proc`. Set state `DAEMONS_LAUNCHED`. On any error jump
   to `cleanup:` and activate `FAILED_TO_LAUNCH`.

### The node file

srun gets the node list in a file, never inline: as one `--nodelist`
argument the list hits the kernel's per-argument limit (`MAX_ARG_STRLEN`,
128 KiB, around 13k nodes). srun reads a `--nodelist` value containing
`/` as a file (`slurm_read_hostfile`), on the HNP's host, so no shared
file system is needed. An explicit `--nodelist` also overrides an
inherited `SLURM_HOSTFILE`.

- **Where:** `<daemon job session_dir>/srun-nodes.<daemon_vpid_start>`,
  one name per line. `session_dir.c` refuses a session directory the
  user does not own or that group or others can write.
- **How:** `O_CREAT|O_EXCL`, mode 0600, so anything already at the path
  fails the launch. A failed write fails it too, with a plain error.
- **Names:** `slurm_read_hostfile` ends a name at a newline, splits it at
  a comma, reads `*N` as N copies, and reads `#` as a comment unless
  written `\#`. `#` is escaped; a name with a newline, a comma, or a `*`
  followed by a number fails the launch. Nothing else is restricted. A
  name Slurm does not know is no error to srun, from a file or inline: it
  starts the task on another node of the job.
- **Lifetime:** the srun's tracker owns the path once `start_proc`
  succeeds, and `srun_release` unlinks it when srun exits. If the launch
  fails before that, `launch_daemons` unlinks it. Session-dir teardown
  removes anything left.
- **Logging:** the srun command line shows only the path, so the node
  list is logged at the verbosity the command line is (`plm_base_verbose`
  1 and up).

### `plm_slurm_start_proc` — starting srun

srun is started with `prte_child_start()`
([`src/util/prte_child.h`](../../../util/prte_child.h)), which does
nothing between `fork()` and `execve()` that is not async-signal-safe -
the HNP is threaded, and a child that allocates can deadlock on a lock
another thread held at the fork. So everything is ready before it: srun's
path (`pmix_path_findv` over our `PATH`), its argv, and its environment,
which `srun_env()` builds as a new array:

- **Our environment without `PMIX_*`/`PRTE_*`** — SLURM forwards the
  whole environment to the daemons, which we must not do (it could carry
  tool-connection envars); everything needed is on the command line. The
  allocation-shape values inherited from the DVM's own job go too
  (`srun_env_drops()`, see the comment there).
- **The DVM key**, which goes nowhere else.
- `PATH`/`LD_LIBRARY_PATH` rewritten and `PRTE_PREFIX`/`PMIX_PREFIX`
  exported if a prefix was set (so srun propagates them).

srun's stdout/stderr are `/dev/null` unless debugging or verbose, and
ours then. It gets a process group of its own (so shell `Ctrl-C` doesn't
hit srun), keeps ignoring SIGHUP if we do, and has every other signal
reset and every other descriptor closed - srun lives as long as the
daemons, so a socket it inherited would stay open until the job ended.
The first srun's pid becomes `primary_srun_pid`. The helper's exit
callback (`srun_ended`) hands srun's pid and raw wait status to
`srun_wait_cb`, with the `plm_slurm_srun_t` (the Slurm job id, the node
file, and the consecutive daemon vpids the srun launched), freed by
`srun_release` on every path. An srun that cannot be started is the
`no-srun` diagnostic; the node file then stays the caller's.

---

## srun exit handling (`srun_wait_cb`)

`srun` returns the **highest** exit code among the tasks it ran, so a
non-zero status could be srun itself failing *or* a `prted` exiting
badly — either way the job didn't start, so the pid reported is
meaningless (it's srun's, not the failed proc's). The callback:

- Refuses to proceed against an `ancient` SLURM (`ancient-version`).
- On non-zero exit → `srun-failed` help + activate
  `DAEMONS_TERMINATED`.
- **Except** in elastic mode, when the step's daemons have left on purpose:
  either `srun_daemons_departed()` - every daemon this srun launched is not
  `ALIVE` and at or past `TERMINATED`, as a shrink, a rolled-back grow
  (`grow_rollback` in `plm/base`) or errmgr/dvm marks it - or
  `srun_exit_expected()`, which asks the same of the step's Slurm session
  (released, or down to the HNP's node). Both are needed: a grow rolled back
  inside the job the DVM already runs in (an activation) leaves its nodes in
  that session, neither `DOWN` nor released, so only the first sees that
  the step is over; and a departing daemon exits non-zero, so without it the
  rolled-back grow took the DVM down. Neither applies while any daemon of the
  step is still in the DVM, so the rule below stands.
- On clean exit of the **primary** srun → `DAEMONS_TERMINATED` (set
  `num_terminated = num_procs` first to avoid a bogus error message) so
  `prun`/the HNP can exit. That is sound because **this component never
  passes `--daemonize`**, so the process srun tracks *is* the daemon: a
  `prted` forks only when told to, and a `prted` launched by a resource
  manager must remain the task the RM is watching. See
  [`src/tools/prted/AGENTS.md`](../../../tools/prted/AGENTS.md) —
  detaching ends the step, and under `proctrack/cgroup` `slurmstepd` then
  kills the daemon along with it. Do not "fix" a spurious termination here
  by teaching this callback to ignore the exit; if srun is exiting while
  the DVM is alive, the daemon has left its step and *that* is the bug
  ([#2757](https://github.com/openpmix/prrte/issues/2757)).

`plm_slurm_terminate_prteds` similarly special-cases the "we never
launched additional daemons" case (`primary_pid_set == false`) by firing
`DAEMONS_TERMINATED` directly instead of waiting on a nonexistent srun.

---

## Key struct and MCA param

`prte_mca_plm_slurm_component_t` (`plm_slurm.h`) holds one thing:
`custom_args` (MCA `plm_slurm_args`, appended to srun). The version state
that used to sit beside it — `early`, `ancient`, `major`, `minor`, filled
in by `query` from its own popen — now lives in
[`common/slurm`](../../common/slurm/AGENTS.md), because `ras/slurm` needs
the same answer and two components deriving it separately is two places
for it to drift. `signal_job` just forwards to
`prte_plm_base_prted_signal_local_procs` (signals go through the daemons,
not srun).

---

## Things to watch when editing

- **One srun, placement in list order.** There is no per-node launch
  loop like ssh — srun places the daemons, in the order the node file
  gives. That order is what binds each vpid to its node: keep the file in
  vpid order and the distribution arbitrary, or daemons claim each
  other's vpids and `prted_report_launch` renames their nodes to match.
- **Version gates are load-bearing.** `--external-launcher` (23.11+) and
  the `ancient`/`early` flags come straight from the version
  [`common/slurm`](../../common/slurm/AGENTS.md) parsed out of
  `srun --version`. Change a threshold there, not here — and remember a
  third component reads the same struct.
- **`--external-launcher` freezes the command line, not the behavior.**
  SLURM added the option precisely for projects like this one. SLURM wants
  to keep changing `srun`'s command line at will — adding options,
  removing them, changing what a flag means — and any of those changes can
  break an integration that execs `srun` the way we do. Passing
  `--external-launcher` declares that we are one of those integrations, and
  in exchange SLURM undertakes that the `srun` command line we see will not
  change under us. So when something goes wrong here, the argv we build is
  an *unlikely* culprit — not impossible, but look elsewhere first.

  What that guarantee explicitly does **not** cover is `srun`'s *behavior*.
  SLURM does change it, occasionally in ways that reach us: how the procs
  `srun` starts get bound is the standing example, and a binding change on
  SLURM's side can require a matching change in what the `prted` does, or in
  the `prted` command line we hand it. So a failure that survives an
  unchanged argv is far more likely to be a behavioral change on SLURM's
  side than a command-line one — diagnose it by looking at what `srun`
  *did* to the daemons (binding, environment, step membership), not at what
  we typed.
- **The kill flags are unconditional, and must stay that way.**
  `--kill-on-bad-exit` tells `srun` to take down the *whole step* when any
  one task exits non-zero, and `--no-kill` is what stops a single node's
  failure doing the same — so between them they decide whether losing one
  daemon costs us one daemon or all of the daemons that `srun` launched.
  Which daemon losses are survivable is PRRTE's judgement to make: that is
  what [`errmgr/dvm`](../../errmgr/dvm/AGENTS.md) and the `recoverable` and
  `continuous` runtime options are for, and the scheduler must not pre-empt
  it by killing the survivors.

  This has been got wrong once already, and quietly. `8d67814366` made the
  flags unconditional; `538e4ada35`, whose subject describes only *adding*
  them for elastic mode, reinstated the `--kill-on-bad-exit` branch for
  everything else and said nothing about it. It went unnoticed for as long
  as it did because a `prted` daemonized out of its step, so the flags only
  ever governed a fork's parent that had already exited. They reach live
  daemons now.
- **Environment purge in the child is mandatory** — SLURM forwards the
  full environment; leaving `PMIX_`/`PRTE_` vars in breaks tool
  connections and duplicates command-line settings.
- Multi-node behavior that does not need SLURM (tree-spawn, throttling,
  the prted command line) is covered by
  [`contrib/dockerswarm`](../../../../contrib/dockerswarm/) — which has no
  SLURM of any kind, so no DVM over there is launched by this component at
  all.
- The SLURM-specific paths need an allocation, and
  [`contrib/slurmswarm`](../../../../contrib/slurmswarm/) is one: ten
  containers running a real SLURM, where the daemons really do go out over
  `srun --jobid=<the allocation>`. It asserts the three things only a live
  scheduler shows — that the step joins the caller's job rather than
  queueing a second one, that the daemons stay *inside* the step srun
  launched them in (the srun is still running, the step is still
  registered, and SLURM accounts the `prted`'s pid to it), and that `pterm`
  does not take the user's allocation down with the DVM. Run it with
  `PRTE_SLURM_PROCTRACK=cgroup PRTE_SLURM_PRIVILEGED=true` for the process
  tracking a real cluster does; the unprivileged default lets a detached
  daemon escape its step and survive, which hides that whole class.
