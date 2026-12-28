# AGENTS.md — `src/prted` (the daemon body and the tool front ends)

Orientation for AI agents and human contributors working in
`src/prted/`. This is a map, not the rulebook: the authoritative project
guidance lives in the top-level [`AGENTS.md`](../../AGENTS.md) and under
[`docs/`](../../docs/). When this file and those disagree, **the docs
win** — and please fix this file.

---

## What lives here, and what does not

`src/prted/` is not an MCA framework. It is the **body of the running
system**: the code that every PRRTE process actually executes, as opposed
to the pluggable policy that the frameworks under `src/mca/` supply.

The name is historical and misleading in one important way: this
directory holds far more than the `prted` daemon. Everything here is
compiled into `libprrte`, and the thin `main()` wrappers under
`src/tools/` call into it.

| File | Runs in | Purpose |
|------|---------|---------|
| `prte.c` | `prte`, `prterun` | The HNP/DVM-master body. Command line → PRRTE init → DVM startup → (optionally) spawn one job → event loop. ~1700 lines, and the single longest function in the tree. |
| `prted_comm.c` | every daemon incl. the HNP | The `PRTE_RML_TAG_DAEMON` command dispatcher: one `switch` over `prte_daemon_cmd_flag_t`. This is how the HNP tells daemons to launch, signal, kill, shrink, halt. |
| `prte_app_parse.c` | `prte`, `prterun`, `prun` | Turns an application command line (with `:`-separated app contexts) into a list of `prte_pmix_app_t`. |
| `prun_common.c` | `prun`, and `prterun --dvm` | The tool-side body: attach to a DVM as a PMIx tool, spawn, forward I/O and signals, wait for termination. |
| `prted.h` | — | The handful of symbols the tools need from here. |
| `pmix/` | every daemon | The PMIx **server host module** — the ~10k lines that answer PMIx's upcalls. It has its own [`AGENTS.md`](pmix/AGENTS.md); read it before touching anything in there. |

Not here: `src/tools/prted/prted.c` is the daemon's `main()` and its
startup/rollup logic. `src/runtime/` holds the globals
(`prte_job_t`, `prte_node_t`, `prte_proc_t`) that all of this code
manipulates.

**The rollup message is a wire format with two ends.** A daemon builds it in
`src/tools/prted/prted.c` and the master unpacks it in
`prte_plm_base_daemon_callback()`
([`plm_base_launch_support.c`](../mca/plm/base/plm_base_launch_support.c)) —
change one and you must change the other, in field order. Today it carries:
the daemon's name, its `PMIX_PROC_URI` (RML contact info), the node name,
node aliases, and
optionally the topology. Note that a tree-spawning parent relays a child's
buffer by copying the payload wholesale and only *peeking* at the first two
fields for its own use, so appending a field is safe there — but inserting
one before `PMIX_PROC_URI` is not.

---

## Who executes what

This is the first thing to get straight, because the same file often runs
in three different roles with different rules:

```
        prte / prterun                prted (per node)          prun (tool)
        ────────────────              ────────────────          ───────────
 body:  prte.c                        src/tools/prted/prted.c   prun_common.c
        prted_comm.c (as a daemon)    prted_comm.c              (no daemon cmds)
        prted/pmix/*   (as HNP)       prted/pmix/*  (as prted)  —
```

- **The HNP is also a daemon.** `prte.c` registers
  `prte_daemon_recv` for `PRTE_RML_TAG_DAEMON` just as `prted` does,
  because "send this to all daemons" includes the HNP. Any new daemon
  command must therefore behave sensibly at the HNP too — several
  existing cases branch on `PRTE_PROC_IS_MASTER` for exactly this reason.
- **`prterun` is `prte` wearing a different hat.** `prte()` detects that
  it is being run as a proxy (`prte_schizo_base_detect_proxy`), and, if
  `--dvm` was given, hands straight off to `prun_common()` and never
  starts a DVM at all. Otherwise it starts a one-shot DVM, spawns the
  job, and exits when it completes (`prte_persistent == false`).
- **`prun` never runs any of this except `prun_common.c` and
  `prte_app_parse.c`.** It is a PMIx tool; it has no PRRTE runtime.

---

## The thread rule — this is where it bites hardest

`src/prted` sits directly on the boundary between the PMIx progress
thread and the PRRTE progress thread, so the top-level golden rule
("thread-shift every PMIx callback and server-module upcall") is not
abstract advice here: it is the single most common source of bugs in this
directory. Read that section of the top-level
[`AGENTS.md`](../../AGENTS.md) before writing anything that takes a
callback.

Two concrete consequences specific to this directory:

**The daemon's event base is driven by its main thread.** Both
`src/tools/prted/prted.c` and `prte.c` run

```c
while (prte_event_base_active) {
    prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
}
```

so every RML receive callback — including `prte_daemon_recv` — executes
*on the thread that drives the event base*. That means:

- A `prte_pmix_shifted_wakeup()` posted from the PMIx thread can only be
  processed by that same thread. Code here that blocks waiting for such a
  wakeup must use the loop-driving idiom, never `PRTE_PMIX_WAIT_THREAD`:

  ```c
  while (prte_event_base_active && lock.active) {
      prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
  }
  ```

  `prte.c` does this in five places and says so in comments at each; copy
  that pattern rather than inventing a new one.

- **No daemon command blocks the loop.** `prted_comm.c` contains no
  `PRTE_PMIX_WAIT_THREAD` at all, and should not acquire one. The three
  commands that have to wait on PMIx — `HALT_VM`, `SHRINK` and
  `DVM_CLEANUP_JOB` — are written as continuations instead: the command
  issues the PMIx call and returns, PMIx's completion callback captures
  and thread-shifts (`_daemon_cont_cbfunc`), and the work that would have
  followed a wait runs in `_daemon_continue()` on the progress thread.
  A `prte_daemon_caddy_t` carries the state across.

  This is not stylistic. Blocking there froze the daemon's entire event
  loop — no RML traffic, no timers, no other command — and, worse, meant
  that anything PMIx needed *from us* to finish the call could never run.
  The `prte.notify.donotloop` marker on those notifications exists
  precisely because one such deadlock was found the hard way.

  Two things to keep right when adding to this pattern: the info array
  must be heap-allocated and owned by the caddy (PMIx needs it valid
  after `prte_daemon_recv` has returned, so a stack array is a
  use-after-free), and a PMIx call that returns anything other than
  `PMIX_SUCCESS` will *not* invoke the callback — run the continuation
  directly in that case, since you are already on the right thread.

**`prun_common.c` is the exception.** `prun` is a tool: its main thread
does not drive a PRRTE event base, so the classic
`PRTE_PMIX_WAIT_THREAD` / `PRTE_PMIX_WAKEUP_THREAD` pair is correct there
and is used throughout. Do not "fix" it to match `prte.c`.

**And the exception does not travel.** The same code moved into `prte.c`
is a hang, and moving it is easy because the two files do many of the same
things and `prterun` is the tool wearing `prte.c`'s body. The rule in
`prte.c` is absolute: **no blocking PMIx call may be made from the thread
that drives `prte_event_base`** — not just the `PMIx_Notify_event` case the
top-level `AGENTS.md` describes. `prte` *is* the PMIx server, so a call
like `PMIx_Job_control` is handed straight to our own host module, which
thread-shifts the work back onto `prte_event_base`; the blocking form then
waits inside `PMIX_WAIT_THREAD` for a completion only this thread could
produce, and the whole DVM master stops — no RML, no timers, no PMIx
replies, forever.

That is not hypothetical: `signal_forward_callback()` did exactly this,
and every forwardable signal is forwarded by default, so one
`kill -USR1 <prterun>` wedged the run permanently. It now uses
`PMIx_Job_control_nb`. Note what the non-blocking form then requires:
**PMIx borrows the targets and directives arrays rather than copying them**,
and reads them on its own thread long after the call returns, so neither may
live on the caller's stack. The completion callback frees them, and may run
on either thread, so it must touch nothing but the allocation.

The other half of that function is worth knowing before you write anything
that names "our" job: **an empty namespace is not a safe way to say "no
job".** Handed to the job-control path it is packed into the daemon command
verbatim, and `prted_comm.c` reads an empty namespace as *every* job — so
the signal is delivered to every process in the DVM. Check for it
explicitly.

There are two ways to arrive there with one, and both are live. In `prte.c`
a persistent DVM has no job of its own, so `spawnednspace` is only ever set
on the `prterun` path. In `prun_common.c` it is a *window*: the forwardable
signals are taken with `signal()` before the tool has connected to anything,
and `spawnednspace` is not written until `PMIx_Spawn` returns — so a
`SIGTSTP` or a `kill -USR1` that lands while the tool is still connecting,
still parsing, or still inside the spawn finds it empty. Both
`signal_forward_callback()`s refuse an empty namespace now; keep it that way,
and note that the window is not small — the spawn covers the whole mapping
and launch of the job.

**In `prun_common.c` the handler only writes the signal number down a
pipe.** It is a plain `signal()` handler and may run on any thread -
including PMIx's progress thread, where a blocking PMIx call is refused
outright - and at any moment, so it may call nothing that is not
async-signal-safe. `forward_signal()`, on a progress thread of its own
(`prun-signals`), reads the pipe and makes the non-blocking
`PMIx_Job_control_nb` request. The main thread cannot do it: it spends the
run parked in `PRTE_PMIX_WAIT_THREAD` and never looks at an event base.
That thread is stopped before `PMIx_tool_finalize`; the pipe is left open,
so a late signal never writes to a descriptor number reused for something
else.

**And the borrowed-array rule above is about a pure server, not about
`prun`.** `prun_common.c`'s `defhandler()` hands `PMIx_Job_control_nb`
a `pmix_proc_t` and a `pmix_info_t` on its own stack, and that is correct:
the entry point only borrows the arrays and defers the pack when the caller
is the host's server. A tool or launcher peer — which is what `prun` is,
and what `PMIX_LAUNCHER` in its `PMIx_tool_init` makes it — takes
`pmix_job_control_relay()` instead, which packs both arrays into the message
before it returns. Do not "fix" that call by heap-allocating its arguments,
and do not read `prun`'s pattern as licence for the same thing in `prte.c`.

---

## `prte.c` — the HNP body

One enormous function, `prte()`, in roughly this order. Knowing the order
matters because a surprising amount of the code depends on *when* it runs
relative to `prte_init()`.

1. **Pre-init.** Save a pristine environment for launched procs (all
   `PMIX_`/`PRTE_` vars stripped), pre-scan argv for MCA params, open the
   event base, install signal handlers, open and select `schizo`.
2. **Personality & proxy detection.** `detect_proxy` picks the schizo
   module. If it returns NULL we cannot continue — every later use of
   `jdata->schizo` is an unchecked dereference.
3. **Command-line parse** through the selected schizo, then the standalone
   options (`--daemonize`, `--report-uri`, `--singleton`, `--prefix`,
   `--report-pid`, `--keepalive`, …).
4. **Proxy hand-off.** `--dvm` + proxy ⇒ `prun_common()` and `exit()`.
   It must be handed `pargc`/`pargv` - the copy the MCA pre-scan, the
   spelling normalizer and the `--app` expansion worked on - never the raw
   `argv`: that made the app parse see `--map-by` where the tables spell
   `--mapby`, so `mpirun --dvm ... --map-by X` was refused outright.
5. **`prte_init(PRTE_PROC_MASTER)`.** After this the daemon job object,
   the node pool, and the PMIx server all exist. **Anything that must
   reject bad user input before PMIx sees it has to happen above this
   line** — `--singleton` is the cautionary tale: the value is handed
   straight to `PMIx_server_init` as `PMIX_SINGLETON`, so a malformed one
   faults inside the PMIx library long before PRRTE's own
   `prep_singleton()` would look at it.
6. **DVM startup.** `PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOCATE)`,
   then loop the event base until `prte_dvm_ready`.
7. **Spawn (non-persistent only).** Build `pmix_app_t`s from the parsed
   apps, `PMIx_Spawn_nb`, push stdin.
8. **`proceed:`** — loop the event base until something clears
   `prte_event_base_active`, then `prte_finalize()` and `exit()`.

### Things in `prte.c` that are easy to get wrong

- **`goto DONE` is the only exit.** It runs `prte_finalize()`. An early
  `return` after `prte_init()` leaks the session directory.
- **The `--prefix` normalizers.** There are four textually identical
  copies (PRRTE prefix from the command line, from `PRTE_PREFIX`, PMIx
  prefix from the command line, from `PMIX_PREFIX`). They now all call
  `prte_strip_trailing_pathsep()`. Do not re-inline the loop: the version
  that was inlined four times used `sizeof(param)` on a `char *` and
  overran the heap for any prefix shorter than a pointer.
- **The signal handlers are not async-signal-safe.**
  `abort_signal_callback()` is installed with `signal()` and, on the third
  ctrl-c, calls `prte_job_session_dir_finalize()` and
  `PMIx_server_finalize()`. That is a known wart on a
  we-are-dying-anyway path; do not add to it. The first ctrl-c correctly
  does nothing but `write()` to `term_pipe`, which wakes `clean_abort`
  inside the event loop.
- **`prte_event_reinit()` after `--daemonize`.** The event base is opened
  before the fork and some backends (kqueue on macOS) do not survive it.
- **The `--dvm <keyword>` values are keywords, not prefixes.** The
  translation of `--dvm` into the key that names a DVM now lives in
  `prun_common()` (`translate_dvm_option()`), so `prun` under the ompi
  personality - whose option table offers `--dvm` and none of prun's own
  `--dvm-uri`/`--pid`/`--namespace` - gets it too; it used to be done only
  here, before the proxy hand-off. It tests `file:`, `uri:`, `pid:` and `ns:` as prefixes, which they
  are, and then `system`, `system-first` and `search`, which are not.
  Testing those three with `strncasecmp(..., 6)` made `system-first`
  unreachable — it matches `system` in its first six characters, so the
  earlier arm always won — and `--dvm system-first` silently became
  `--dvm system`, failing outright wherever it was supposed to fall back.
  They are matched exactly now; keep it that way, and note that each
  keyword must be rewritten to the key that actually carries its meaning
  (`system-first` is `PRTE_CLI_SYS_SERVER_FIRST`, which becomes
  `PMIX_CONNECT_SYSTEM_FIRST` — it is not a namespace).

- **`PRTE_UPDATE_EXIT_STATUS` discards a zero.** It only writes when the
  new status is non-zero, so `PRTE_UPDATE_EXIT_STATUS(rc)` on a path where
  `rc` still holds `PRTE_SUCCESS` is a no-op and the tool exits 0 having
  failed. Three failure paths did this. Pass the failure you actually
  detected, and if you have nothing better, `PRTE_ERR_FATAL`.

- **`prte_load_appfile()` (in `src/util/prte_cmd_line.c`) is the `--app`
  reader**, shared with `prun` and unit-tested from both. `prte.c` used to
  carry its own, `prte_parse_appfile()`; the two drifted — this one
  skipped `#` comment lines and prun's did not, so a comment in a `prun`
  appfile became an app context named `#`. Do not grow a second one.
  `PMIx_Argv_split` returns **NULL**, not an empty array, for a string
  that yields no tokens, so a blank line in an appfile — entirely
  ordinary — segfaulted the tool on `split[0]`. Such a line is skipped
  whole rather than merely contributing no words: emitting the `:`
  delimiter for it would hand the parser an empty app context. The file
  is appended with no leading `:`, so its first line joins the command
  line's own last app segment (see `src/tools/prun/AGENTS.md`).

- **`prep_singleton()` builds a job by hand.** It fabricates a
  `prte_job_t`/`prte_app_context_t`/`prte_proc_t` and registers the
  nspace, so a singleton can `PMIx_Init` against this DVM. It is the only
  place outside the mappers that constructs a job map.
  The process started itself, so its pid is not known here: `_client_conn()`
  records the one PMIx reports when it connects.

---

## `prted_comm.c` — the daemon command dispatcher

`prte_daemon_recv()` is a single `switch` over the command byte. Adding a
command means: a new `PRTE_DAEMON_*` value in
[`src/mca/plm/plm_types.h`](../mca/plm/plm_types.h) (unique offset — see
the top-level AGENTS.md rule on hand-assigned codes), a `case` here, and
a string in `get_prted_comm_cmd_str()`.

| Command | Effect |
|---------|--------|
| `KILL_LOCAL_PROCS` | Kill the named procs, or all of them if the list is empty. |
| `SIGNAL_LOCAL_PROCS` | Deliver a signal to the local procs a list of targets names - each a job and rank, `PMIX_RANK_WILDCARD` for the whole job; an empty list is every local proc. Built by `prte_plm_base_prted_signal_targets()`; a job is marked suspended or resumed only when the whole of it was signalled. |
| `ADD_LOCAL_PROCS` / `DVM_ADD_PROCS` | Hand the launch message to `odls.launch_local_procs`. |
| `DEFINE_PSET` / `DELETE_PSET` | Record or forget a process set, and tell the local PMIx server. The master did both before it broadcast, so it skips them here: by now it may have changed the set again. |
| `EXIT_CMD` | Orderly shutdown once our children and routing children are gone. |
| `HALT_VM_CMD` | Abnormal shutdown; notify attached tools, then terminate. |
| `SESSION_ENDED_CMD` | A session has ended; drop what our own data store held for as long as it lasted. The master did so before it broadcast. |
| `SHRINK_CMD` | We are being removed from the DVM (see below). |
| `DVM_CLEANUP_JOB_CMD` | A job finished; end the collectives waiting for it, deregister its nspace and clear pending server ops. Sent under `prterun` too while another job runs. |
| `GET_STACK_TRACES` | Run `gstack` on each local proc of a job and ship the output to the HNP. |

**Only the master commands a daemon.** `prte_daemon_recv()` takes a
command from the master directly, or by a broadcast, which grpcomm hands to
this tag as a message from the daemon itself; it ignores a command from any
other daemon before it reads the command byte. A daemon that needs a
command carried out across the DVM - `pmix_server_job_ctrl.c` forwarding a
kill or signal a local tool asked for - sends it to the master, and the
master broadcasts it.

Rules that this switch has broken before and will break again:

- **Every `case` owns its allocations.** The `switch` has one shared
  `CLEANUP:` label that does nothing but `return`. There is no common
  teardown, so a `goto CLEANUP` from the middle of a case leaks whatever
  that case had allocated — buffers, `PMIx_Proc_create` arrays, unpacked
  strings. Free explicitly before jumping.
- **`PMIX_NEW` objects need `PMIX_RELEASE`, not `free()`.** A
  `prte_proc_t` built to carry a name still has a destructor.
- **`break` inside a `for` inside a `case` leaves the loop, not the
  switch.** Read carefully before adding one.
- **`GET_STACK_TRACES` runs `gstack` through `prte_child`**, one local
  proc of the job at a time (`traces_start` / `traces_next`), and sends
  the reply when the last has ended. gstack is found on the daemon's own
  `PATH`, in the parent, and run with no shell, as the daemon's user - it
  has to be able to attach to the procs - from the daemon's environment
  and from `/`, in a process group of its own so that stopping it stops
  its gdb. The HNP stops waiting after `prte_timeout_for_stack_trace` and
  prints nothing it has not been sent by then, so the daemon sends what it
  has after three quarters of that: a gstack still running is stopped,
  and the procs not reached get a line saying so.
- **Do not block.** See the thread rule above — a command that must wait
  on PMIx is written as a continuation, not as a wait on a lock.
- **Do not assume the daemon job object exists.** `prte_get_job_data_object`
  can return NULL during teardown.
- **A `case` with no sender is dead, and there is no compatibility reason
  to keep one.** `ABORT_PROCS_CALLED` was such a case for a long time: an
  app calling `PMIx_Abort` reaches `pmix_server_abort_fn` and is answered
  entirely inside `prted/pmix` (`_client_abort` activates
  `PRTE_PROC_STATE_CALLED_ABORT`), and nothing anywhere packed the daemon
  command. Its ~100 lines carried a file-static array of every proc ever
  ordered to die, retained and never emptied, which on a persistent DVM
  would have grown for the life of the daemon. Before adding a command
  here, grep for something that packs it; before keeping one, grep the
  same way.

### The shrink path is subtler than it looks

A daemon told to leave the DVM must **not** exit immediately in elastic
mode: the master completes the shrink campaign from the broadcast's
collective ACK, so leaving before our subtree's ACK propagates means the
completion handler never fires. `PRTE_DAEMON_SHRINK_CMD` therefore sets
`prte_dvm_leaving` and arms a bounded (2 s) departure timer, with
`prte_rml_route_lost()` providing an earlier exit if the lifeline
actually drops. The legacy (non-elastic) path exits at once because
nothing is tracking completion. The long comment above
`prte_shrink_depart_ev` is the authoritative explanation.

---

## `prte_app_parse.c` and `prun_common.c`

`prte_parse_locals()` splits the command line on `:` into app contexts
and produces `prte_pmix_app_t` list entries plus two out-params
(`hostfiles`, `hosts`) and a `jobdata` list of directives that belong to
the **job** rather than to any one app. That last list is why
`--map-by` written on the *first* app segment and nowhere else applies to
the whole job however many apps there are — `prte.c` and `prun_common.c`
both walk `jobdata` looking for `PMIX_MAPBY`/`RANKBY`/`BINDTO` and the two
prefix keys. Written on any later app it stays with that app, and the apps
that gave none fall back to the defaults: saying nothing is not the same as
agreeing.

**A job-wide option counts wherever on the line it is given.** The tool's
own parse stops at the first application, so an option such as `--timeout`
or `--stdin` given after a `:` was parsed with that app and then never
looked at. `prte_collect_job_options()` parses each app's segment and adds
the options listed in `job_wide_options[]` to the tool's results; two
segments that give one of them different values are refused. **An option
that describes the job rather than an app has to be in that list.** It runs
after an app file has been folded into argv and before anything reads the
results.

**Every exit from `prte_parse_locals()` owns `temp_argv`.** It has three:
the `create_app()` failure inside the segment loop, the one after it for the
trailing segment, and the success path. Only the last released it, so any
command line whose *final* segment fails to parse leaked it —
`--display map --display cpus` is enough, because a repeated option is
refused right there. (There used to be an `env` array here too, threaded
through `create_app()` as the "base environment" an appfile's recursive
parse would need. There is no recursion — `prte_load_appfile()` folds an
appfile into the command line before any of this runs — and `create_app()`
had long since stopped writing through the parameter, so it was always
NULL. It is gone.)

**`create_app()` owns `results` and `app` on every path, and the only exit
that releases them is `cleanup:`.** Six error paths used a bare
`return PRTE_ERR_FATAL` instead and leaked a fully-parsed command line plus
a half-built app apiece. It also must not return the last
`PMIX_INFO_LIST_ADD`'s status by accident: those failures are not acted on
where they happen, so the success path sets `rc` explicitly before handing
the app over — otherwise the caller gets an error together with
`made_app == true` and drops the app it was just given.

**Each prefix conflict check must count its own option.** The three blocks
(`--prefix`, `--pmix-prefix`, `--app-prefix`) each take
`pmix_cmd_line_get_ninsts()` — which is just `PMIx_Argv_count(opt->values)`
— and walk `opt->values` up to it. The `--pmix-prefix` block passed
`PRTE_CLI_PREFIX`, so it skipped the check entirely whenever no `--prefix`
was given (conflicting `--pmix-prefix` values were silently accepted, first
one wins) and walked past the terminator whenever more `--prefix` values
were given than `--pmix-prefix` ones. `--prefix /x --prefix /x
--pmix-prefix /y` segfaulted the tool. `test/unit/prted` covers all three.

**A command-line value that has to be a number must be checked for being
one.** `strtol` returns 0 for a string with no digits in it, and 0 is a
meaningful value in several places here — for `-n` it is the spelling of
"let the mapping policy compute the count", so `-n four` launched some
other number of processes and said nothing. The idiom is a leading-`isdigit`,
full consumption of the string, `errno`, and a range check against the field
the value lands in (`maxprocs` is an `int`, so `-n 4294967297` must be
refused rather than truncated to 1), and it is packaged as
`prte_parse_uint_option()` in [`../util/prte_cmd_line.c`](../util/prte_cmd_line.c)
— reach for that rather than writing the fourth copy. `--timeout`,
`--spawn-timeout`, `--max-restarts`, `--wait-to-connect`,
`--num-connect-retries` and `--stdin`'s rank all went through a bare
`strtol` and quietly meant something else; `--stdin garbage` sent the
tool's stdin to rank 0.

The same goes for a value that has to be a **truth**: `prte_cli_bool_value()`
refuses one that is neither, because the test underneath reports anything it
does not recognize as false — so `--gpu-support maybe` meant "no GPU
support".

`prun_common()` is the tool body: `PMIx_tool_init` (with whatever DVM
search directive the user gave), register event handlers for job
termination and debugger events, `PMIx_Spawn`, push stdin, wait, then
report the job's exit status. Signal forwarding is done with
`PMIx_Job_control_nb(PMIX_JOB_CTRL_SIGNAL)` against the spawned nspace,
from the `prun-signals` progress thread (see above), which is what
eventually arrives at `prted_comm.c`'s `SIGNAL_LOCAL_PROCS`.

**prun's own name is the static `myproc`, never `prte_process_info.myproc`.**
`PMIx_tool_init()` fills in `myproc`; nothing sets
`prte_process_info.myproc` in a tool, so it holds an empty namespace. The
environment harvest (`PMIx_server_setup_application`) was asked in that
empty name, PMIx refused it, and `setupcbfunc()` threw the status away — so
for as long as that lasted, nothing from the submitting shell (`PMIX_MCA_*`,
`OMPI_MCA_*` under the ompi personality, the MCA param files) reached any
job, while prun still told the DVM the harvest was done so no daemon did it
either. `-x` kept working because it does not go through the harvest. A
failed harvest now fails the launch. The IOF-failure kill in `defhandler()`
had the same fault; it targets `spawnednspace`. The job prun *launched* is
`spawnednspace`, prun itself is `myproc`, and there is no third name.

**Its return value IS the tool's exit status**, and `rc` holds
`PRTE_SUCCESS` for most of the function's length — it is left there by the
last thing that succeeded. So a `goto DONE` that does not assign `rc` first
reports success: a command line the tool had just *refused*, and a spawn
that was never attempted, both came back 0. Assign the failure you actually
detected. (`PRTE_UPDATE_EXIT_STATUS` cannot rescue this — it discards a
zero, and `prterun`'s proxy path `exit()`s the return value directly without
consulting `prte_exit_status` at all.)

**Every `PMIx_Register_event_handler()` here is followed by a wait on the
lock its `regcbfunc` will wake, so every one of them must check the
return.** The entry point refuses an uninitialized or shutting-down
library, and a failed allocation, *in front of* the thread-shift that
eventually calls the callback — so on those returns the wait is permanent.
`PMIx_Deregister_event_handler()` is the same. Only `PMIX_SUCCESS` promises
a callback; anything else means there is nothing to wait for.

**Only one handler is ever deregistered, and which one is positional.**
`regcbfunc` writes a single file-scope `evid`, so the id the teardown
deregisters is whichever registration ran *last* — the job-termination
handler. The default, launch-failed and ready-for-debug handlers stay
registered until `PMIx_tool_finalize`. That is why the release lock they
carry may not be destructed at the end of the wait: it lives on
`prun_common()`'s stack, and a handler firing after `PRTE_PMIX_DESTRUCT_LOCK`
locks a destroyed mutex. It is destructed after the finalize, which is the
point past which no handler can run.

**`prte_prun_parse_common_cli()` is shared by all three tools, and they do
not offer the same options.** `--enable-recovery` and `--continuous` are in
`prun`'s option table only, so for `prte` and `prterun` those two blocks
never run — which is how the `flag` they set came to be read, uninitialized,
by the `--get-stack-traces` and `--report-state-on-timeout` blocks below
them. `--get-stack-traces` silently did nothing, because the DVM reads the
value and not the key's presence. Do not share a scratch variable across
blocks here; set what you are about to send.

**There is no `--daemonize` arm to the session handling, and re-adding one
is not a fix.** Neither `prun` nor `prterun` offers the option (it was
removed from `prterun`), so the fork-and-wait that used to sit at the top of
`prun_common()` — pipe, `prte_daemon_init_callback()`, `wait_dvm()`,
`prte_state_base.parent_fd` — could not be reached, and nothing on the tool
side ever wrote the 'K' its parent was waiting for.

**"The job" means the whole spawn tree, and the `PMIX_EVENT_JOB_END`
handler is deliberately *not* filtered to our own namespace.** A job
spawned by ours outlives it by default, so our job's termination is not
the end of what we launched — and `prterun`, which owns its DVM and shuts
it down only once every job in it has terminated, waits for the lot and
returns what the lot came back with. Filtering the handler with
`PMIX_EVENT_AFFECTED_PROC` hid exactly the events needed to match that:
the spawned job's termination names the *spawned* job, so `prun` left the
moment its own job ended, and the spawned job's output and exit status
went nowhere. So the handler now takes every job end in the session and
sorts them out itself:

- **Whose is it?** `ours()` accepts our own namespace, plus anything whose
  `PMIX_SPAWN_TREE_ROOT` is our tool namespace (the DVM builds a job object
  for a connected tool and roots the tree there) or our job's namespace
  (where it did not). Everything else is another user's work on a shared
  persistent DVM and must not make us wait.
- **Are we done?** `PMIX_SPAWN_TREE_ACTIVE` — how many jobs in that tree
  have yet to terminate. This is the part a tool cannot compute: it is
  told when a job *ends*, never when one starts, so at its own job's end it
  has no way to know whether to keep waiting. Zero is sound as a terminal
  condition rather than merely likely, because a job can only be spawned by
  a process that is still running.
- **What do we exit with?** The first non-zero status from anywhere in the
  tree, unless `report-child-jobs-separately` is in effect, in which case
  only the primary job decides and a child's non-zero status is reported on
  its own. The DVM cannot make that call on a persistent DVM — it is one
  launcher's policy, not the run's — so `prun` reads the directive off its
  own command line with `prte_state_base_report_child_sep()`.

Note where the child-status messages are rendered: the handler runs on the
**PMIx** progress thread, so it only records them, and `prun_common()`
walks the list and calls `prte_show_help()` after the wait completes and
the handler has been deregistered.

**It also closes the `ess` framework its caller opened, and the ordering
is load-bearing: every PRRTE framework must be closed while PMIx is still
up.** PRRTE has no component repository of its own — its components are
loaded and unloaded by PMIx's — so `PMIx_tool_finalize` reaches
`pmix_mca_base_close()` and dlcloses PRRTE's component DSOs too. A
framework closed after that walks its component list into memory that is
no longer mapped. That is invisible in the default build, where the
component structs are inside `libprrte`; in an `--enable-mca-dso` build it
segfaulted `prun` in teardown on every run, after the job had completed
correctly. Do not move the close back out to `prun.c`/`prte.c`.

---

## Testing

**Unit — `test/unit/prted/` (`make check`).** Everything in here that can
be exercised without a DVM: the `--prefix` normalizer, the `--singleton`
identifier parser, the `--app` appfile reader (including the blank and comment lines
that used to crash it), `prte_pmix_xfer_job_info()`'s directive handling
(including its conflict rejection and its cache-the-unknown default),
`prte_pmix_xfer_app()`'s translation and — importantly — its ownership
contract with the caller's job object, the job-info cache,
`prte_parse_uint_option()`, and `prte_prun_parse_common_cli()`'s
job-directive decisions. Extend it whenever you add a decision that does
not need a live runtime.

Note what the last of those has to do to be worth anything: it sets
`prte_tool_actual` per case, because that is what `schizo->parse_cli()`
picks its option table from, and a case written against the wrong tool's
table fails in the parse and proves nothing about the code under test.

**Offline mapper harness.** Not relevant here unless you touch how job
directives reach the mapper — but if you change `prte_pmix_xfer_job_info`,
run `make -C test/offline check-offline`, since that is the function that
turns a spawn request into a mapping policy.

**Live smoke test.** For anything touching the command dispatcher, DVM
startup, or teardown:

```sh
prte --daemonize && prun -n 4 hostname && pterm
```

**A lookup that finds no job must say WHICH kind of nothing it found.**
`prte_get_job_data_object()` returning `NULL` covers two opposite
situations: a job whose record has not reached us *yet* — a race worth
waiting out — and one that has already ended, whose object was released
and is never coming back. Code that cannot tell them apart assumes the
first and parks the request, and nothing on either side of that will ever
release it: PRRTE runs no timer over those arrays, and PMIx deliberately
sets no timeout on a host request so as not to race the host. The result
is a permanently wedged `PMIx_Get`.

`prte_pmix_server_job_has_departed()` is the discriminator, backed by a
bounded registry of the last jobs to go. **Every** path that fails such a
lookup and would otherwise wait must consult it — `dmodex_req()` (a local
client's get), `pmix_server_dmdx_recv()` (another daemon's), and the
retry cycle. Departures are recorded where the job object is released,
which is in two different places: a daemon does it under
`PRTE_DAEMON_CONT_CLEANUP_JOB` (`prte_daemon_job_done()`), and the master
in `state_dvm.c`'s `cleanup_job()`, because the master runs its own job
lifecycle. Adding a release site means adding a
`prte_pmix_server_job_departed()` beside it - and a
`prte_pmix_server_psets_drop()`: every daemon that registers a job with a
named process set keeps an entry holding a reference to the job, and only
those two sites let it go. The daemon side once lacked it, so on every
daemon but the master the job outlived its end for the life of the DVM,
and its stale entry answered a pset-membership query for a later job of
the same pset name.

**Multi-node — `contrib/dockerswarm/`.** Most of what is interesting in
this directory only exists across nodes: a daemon that hosts none of a
job's procs, a tool connecting through a non-master daemon, a signal that
must reach one job and not another, a shrink that has to ACK before it
departs. `run-tests.sh`'s `test_prted()` covers these; see
[`contrib/dockerswarm/AGENTS.md`](../../contrib/dockerswarm/AGENTS.md).

`prun`'s spawn-tree wait is here too, under the `src/tools` banner, and
belongs on the swarm rather than in a unit test for a specific reason: the
spawned job is mapped onto a *different node* from its parent, so the tree
the tool waits for spans daemons and the notification has to cross the DVM
to reach it. The case also proves the other half — that an unfiltered
job-end handler does **not** make one `prun` wait on another `prun`'s job
on the same persistent DVM.

---

## Debugging

```sh
prte --prtemca state_base_verbose 5 ...        # job/DVM state transitions
prte --prtemca plm_base_verbose 5 ...          # daemon launch
prte --prtemca pmix_server_verbose 5 ...       # every PMIx upcall and reply
prte --debug-daemons ...                       # the pmix_output() traces in prted_comm.c
prte --debug-daemons-file ...                  # ...to a file, per daemon
```

`prte_debug_daemons_flag` guards the plain-language traces in
`prted_comm.c`; `prte_pmix_server_globals.output` (verbosity ≥2) guards
the ones under `pmix/`.

---

## Where to go next

- [`pmix/AGENTS.md`](pmix/AGENTS.md) — the PMIx server host module. Two
  thirds of the code in this directory lives there.
- [`../mca/state/AGENTS.md`](../mca/state/AGENTS.md) — what
  `PRTE_ACTIVATE_JOB_STATE` actually does.
- [`../mca/plm/AGENTS.md`](../mca/plm/AGENTS.md) — the other end of the
  daemon command channel.
- [`../mca/odls/AGENTS.md`](../mca/odls/AGENTS.md) — what
  `ADD_LOCAL_PROCS` and `KILL_LOCAL_PROCS` hand off to.
