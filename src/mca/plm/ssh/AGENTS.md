# AGENTS.md — `plm/ssh` (the default / reference launcher)

Component guide for `src/mca/plm/ssh/`. Read the
[framework guide](../AGENTS.md) first for the module contract, the
state-machine handlers, the daemon callback/wireup, and the base helpers
referenced throughout.

---

## Role and priority

`ssh` is the **default, always-available fallback launcher**, priority
**10** (MCA `plm_ssh_priority`, the lowest of all `plm` components). It
starts `prted` daemons by forking a remote-shell agent — `ssh` by
default, or `qrsh`/`llspawn` when it detects the corresponding batch
environment. It does **not** use `pbs_tmrsh`: that is not a remote shell -
the mom runs its arguments with no shell, the job's environment and no
stdin - so a daemon started through it never gets its DVM key. Inside a PBS
job [`plm/tm`](../tm/AGENTS.md) launches; with `--prtemca plm ssh` this
component launches with plain `ssh`, and PBS then does not account for the
remote daemons. It is the reference implementation: the
only component that does a **tree-based fan-out** (`remote_spawn`), and
the one to read to understand the whole framework. It targets any
environment without a native launcher (bare clusters, workstations), and
is the catch-all when no higher-priority RM component selects.

The `rsh` name is a registered alias for this component (set up in the
base's `mca_plm_base_register`), so `--prtemca plm rsh` still works.

Files:

| File | Contents |
|------|----------|
| `plm_ssh_component.c` | Registration (all MCA params), `query` (agent/RM detection, priority), `prte_plm_ssh_search` (locate an agent in PATH). |
| `plm_ssh_module.c` | The whole launcher: `ssh_init`, `ssh_launch` (spawn), `launch_daemons` / `launch_daemons_go`, `remote_spawn` / `remote_spawn_go` (tree fan-out), `with_remote_shell` (shell detection), `setup_launch` (build the remote cmd), `process_launch_list` (throttled launch through `prte_child`), `ssh_wait_daemon` / `daemon_ended` (agent exit). |
| `plm_ssh.h` | `prte_mca_plm_ssh_component_t` struct + `prte_plm_ssh_search` prototype. |
| `help-plm-ssh.txt` | User-facing error text (agent-not-found, deadlock-params, cmd-line-too-long, …). |

---

## When/why selected (`ssh_component_query`)

The query decides *which agent* to use and offers the module at priority
10 if it finds one:

1. If the user explicitly set `plm_ssh_agent` (source != default), skip
   RM detection and just look up that agent.
2. Otherwise probe the batch environment, in order:
   - **Grid Engine / SGE** (`SGE_ROOT` + `ARC` + `PE_HOSTFILE` +
     `JOB_ID`, unless `plm_ssh_disable_qrsh`) → agent `qrsh`, sets
     `using_qrsh`.
   - **LoadLeveler** (`LOADL_STEP_ID`, unless `disable_llspawn`) → agent
     `llspawn`, sets `using_llspawn`.
3. Fall back to looking up the `plm_ssh_agent` list (default
   `"ssh"`; it may be a colon-delimited preference list) in PATH via
   `ssh_launch_agent_lookup` → `prte_plm_ssh_search`. Each agent is
   located as a shell would locate it: a bare name (`ssh`) on the PATH,
   an absolute path as given, and a relative path (`./myssh`,
   `tools/myssh`) against the working directory alone - never the PATH.
   A bare name is never looked for in the working directory, but it *is*
   looked for in a directory the caller passes as `path`: that is how
   `qrsh` is found in `$SGE_ROOT/bin/$ARC`, so keep it.

If the user named an agent that cannot be found, it is a hard error
(`agent-not-found`, activates `NEVER_LAUNCHED`); if only the default
couldn't be found, the component simply declines (returns a module of
NULL). When an `ssh` agent is chosen it auto-adds `-x` (disable X11
forwarding) unless debugging or the agent already says `-x`/`-X`. It no
longer adds `-X` for `--xterm`: that is a per-job directive that arrives
long after a persistent DVM's daemons were launched, so a DVM meant to
host remote xterms is started with `ssh -X` as its agent.

`daemon_nodes_assigned_at_launch` is **`true`** for ssh: because we
`ssh` to a specific host, each daemon vpid's node is known at launch.

---

## Spawn → launch flow

`ssh_launch` (the `spawn` vtable entry) is trivial: it just activates
`PRTE_JOB_STATE_INIT` (or `MAP` for a restart) and returns. All the work
happens later in **`launch_daemons`**, the handler `ssh_init` registered
on `PRTE_JOB_STATE_LAUNCH_DAEMONS`:

1. `prte_plm_base_setup_virtual_machine(jdata)` — compute the daemon
   map. If `DO_NOT_LAUNCH` or `num_new_daemons == 0`, fast-forward to
   `DAEMONS_LAUNCHED`→`DAEMONS_REPORTED` and return.
2. Guard against the `--debug-daemons` **deadlock**: if sessions are
   left attached AND `num_concurrent < num_new_daemons`, the ssh tunnels
   never close and the launch would deadlock — bail with
   `deadlock-params`.
3. Pull the prefix(es) from the daemon job object (`PRTE_JOB_PREFIX` /
   `PRTE_JOB_PMIX_PREFIX`).
4. Pick a sample non-local node and call **`setup_launch`** to build the
   template remote command (see below).
5. Iterate `map->nodes`. **If tree-spawning** (`!no_tree_spawn`), only
   enqueue nodes whose daemon is one of *my* routing children
   (`prte_rml_base.children`); otherwise enqueue all. Skip nodes that
   already have a daemon (`PRTE_NODE_FLAG_DAEMON_LAUNCHED`). For each
   node: substitute the node name (and `-p <port>` from node attributes)
   and the real vpid into the template
   argv, wrap it in a `prte_plm_ssh_caddy_t`, and append to
   `launch_list`.
6. Set the job to `DAEMONS_LAUNCHED`, force `no_tree_spawn = true` (so
   any *secondary* launch is flat), and fire `launch_event` to drain the
   list.

### `setup_launch` — building the remote command

This is the intricate part. It assembles the argv passed to the agent:

`<agent> <agent-args> <host-placeholder> [shell prelude] "<remote cmd>"`

- Copies the agent argv (`ssh_agent_argv`) and any `plm_ssh_args`;
  records `node_name_index1` (the host slot, substituted per node).
- It is given the remote shell, which `launch_daemons` and `remote_spawn`
  found first (see "Finding the remote shell" below), and `setup_shell`
  prepends a `.profile`-sourcing prelude for `sh`/`ksh`.
- Builds the prefix/`LD_LIBRARY_PATH`/`DYLD_LIBRARY_PATH` exports —
  **shell-specific**: `PRTE_PREFIX=...; export ...` form for
  sh/ksh/zsh/bash vs. `setenv ...` with `$?LD_LIBRARY_PATH` guards for
  [t]csh (csh evaluation order is fiddly — see the inline comment).
- Splits the daemon command via `prte_plm_base_setup_prted_cmd` (default
  `prted`), prepends the prefix `bindir` when it's the stock `prted`, and
  handles a wrapper (`valgrind ... prted`).
- Joins the whole shell script with `;`, appends `--daemonize` (unless
  debugging or `--leave-session-attached`; the qrsh/llspawn toggles still
  apply). This flag is load-bearing rather than advisory: a `prted` forks
  only when told to, so without it the daemon stays in the foreground and
  holds the ssh session open for its whole life. It is withheld by the RM
  launchers on purpose — see
  [`src/tools/prted/AGENTS.md`](../../../tools/prted/AGENTS.md). Then the
  standard daemon options via
  `prte_plm_base_prted_append_basic_args(..., "env", &proc_vpid_index)`.
- Forces `--prtemca plm ssh` on the remote daemon, and — **when
  tree-spawning** — adds `--tree-spawn --prtemca prte_parent_uri
  <my-uri>` so each child learns its parent's contact info.
- **Everything in it is read by the remote shell**, which the agent hands
  the whole command to as one string, so every value put into it is
  quoted as one word by `sh_quote()` (single quotes, a `'` written as
  `'\''`; nothing inside is split or expanded by sh, ksh, bash, zsh, csh
  or tcsh): `plm_ssh_chdir`, the prefixes and the library paths built from
  them, `plm_ssh_pass_libpath`, the `prted` path built from a prefix, and
  each of the daemon's arguments. Only what is shell syntax on purpose
  stays bare - the commands, the shell prelude, `$LD_LIBRARY_PATH` after a
  path. A launch agent the user names (`prte_launch_agent`, a `valgrind
  ...` wrapper) is the user's shell text and is left as given. The daemon's
  arguments do *not* go through `prte_plm_base_wrap_args` here: its double
  quotes are for launchers with no shell in the way, and inside them the
  remote shell would still expand `$`, `` ` `` and `\`. The vpid slot is
  left bare, since it is filled in later with digits. If the resulting
  command exceeds `_SC_ARG_MAX`, error with `cmd-line-too-long`.

### Finding the remote shell

With `assume_same_shell` (the default) the remote shell is taken to be
ours (`local_shell()`). Otherwise `with_remote_shell` asks a node, with
`echo $SHELL` over the agent, and the launch goes on from the answer: the
part of `launch_daemons` after the probe is `launch_daemons_go`, and of
`remote_spawn`, `remote_spawn_go`. The progress thread never waits for the
agent, which can take its whole connect timeout over a node that does not
answer. The probe is run through `prte_child` as the launch runs the
agent: the program `ssh_init` found (`ssh_agent_path`, with the
`ssh_agent_argv` it built - `-x`, or qrsh's `-inherit -V`), the
`plm_ssh_args`, the launch environment, the node by the name and port the
launch uses, and `/dev/null` for its stdin - the HNP's stdin is a job's,
and an agent that inherits it reads bytes meant for rank 0. A probe still
waiting at finalize is ended there and its launch abandoned
(`probe_list`). `launch_daemons_go` reads the map again, because other
launches may have come and gone meanwhile, and goes no further if the DVM
is already coming down.

### `process_launch_list` — throttled launch

Drains `launch_list` up to `num_concurrent` (default **128**) at a time.
Each caddy's agent is started with `prte_child_start()`
([`src/util/prte_child.h`](../../../util/prte_child.h)), which does
nothing between `fork()` and `execve()` that is not async-signal-safe -
the HNP and the prteds are threaded, and a child that allocates can
deadlock on a lock another thread held at the fork. The argv, the
environment (`prte_launch_environ`) and the agent's path are all ready
before it; in the child the helper only moves descriptors, closes the
rest, resets every signal and unblocks them, and execs. The agent's
stdout and stderr are ours (`PRTE_CHILD_OUTPUT_INHERIT`). The **DVM key**
is the agent's stdin (`opts.input`), written by the helper and ended
after it, and the local copy is zeroed: ssh carries it, over its
encrypted channel, to the remote prted's stdin, which the
prted reads before it daemonizes (`setup_launch` adds
`--prtemca prte_dvm_key_stdin 1` to tell it to). That is the one route to
the remote daemon that stays private to the DVM's user - the remote
command is the ssh process's argv here and the shell's there, both
visible to `ps` - so do not move the key onto the command line, and an
agent that cannot forward stdin cannot launch a DVM.
Nor can one whose channel is unencrypted: the key would cross the network
as plain text. `launch_agent_setup` marks `rsh` and `remsh`
(`agent_unencrypted`), and `setup_launch` always refuses them with
`agent-unencrypted` - there, and not when the agent is chosen, so a DVM
that never launches a remote daemon is unaffected. Authentication cannot be
turned off, so there is no configuration in which PRRTE launches through
rsh, and `rsh` is not in the default agent list. Under Grid Engine the
agent is `qrsh -inherit`, which is never given `-nostdin`: with it, no
daemon would receive its key.
How private qrsh's channel is depends on the site's Grid Engine
configuration: `rsh_command` (the host's own configuration over the
cell's; unset means `builtin`) and, for the builtin transport, the cell's
`security_mode` (only `csp`, or `tls` where a Grid Engine calls it that,
protects commlib's stream). That is trusted, as the RM transport is for
Slurm, LSF, PALS and PBS, and not refused; but the first launch that
starts a daemon through qrsh asks (`ge_check_start()`): `qconf -sconf`,
then `qconf -sconf <this host>` - run through prte_child from beside qrsh,
by event, and the launch does not wait for them - and the cell's
`bootstrap` file. `prte_plm_ssh_ge_plaintext()` (exported for
`test/unit/plm`) decides, and `qrsh-unencrypted` is the warning: for
`builtin` outside CSP, or an `rsh`/`remsh` command. `NONE` (qrsh with a
command turned off) and anything else, ssh or a site script, is not
warned about. A qconf that fails - a host Grid Engine does not answer
from - means no warning; one still running at finalize is ended. Only the
HNP asks (`launch_daemons`), once per DVM; a daemon launching others
under tree spawn does not ask again. See
`src/util/prte_dvm_key.h`. The child gets a process group of its own
(`own_pgrp`, set on both sides of the fork) so a `Ctrl-C` to the HNP
doesn't `SIGINT` the ssh processes (which would litter the session dir
and lose orted diagnostics). The caller records the agent's pid as the
daemon's and marks the daemon `RUNNING`. An agent that cannot be started
at all - it was found at init and is gone now - is reported as one that
ran and failed would be (`daemon_ended(caddy, true, ...)`), so the daemon
it was for is accounted for rather than waited on forever.

Launch metering is via `launch_event` + `num_in_progress`:
`ssh_wait_daemon` decrements `num_in_progress` as each ssh exits and
re-fires the event to admit more — this is the concurrency throttle.

---

## The tree-spawn / qtree fan-out (the reference feature)

By default (`no_tree_spawn == false`) ssh does **not** have the HNP `ssh`
to every node. Instead it launches only its **direct routing children**
(`prte_rml_base.children`, from the RML routing tree computed in
`setup_vm`). Each launched daemon is told `--tree-spawn` and its parent's
URI. On the daemon side, once it wires up, it calls the module's
**`remote_spawn`** vtable entry (the *only* component that implements
it), which:

1. Returns immediately if the daemon has no children
   (`prte_rml_base.n_children == 0`) — it's a leaf.
2. Calls the same `setup_launch` to build a template command (finding the
   prefix from `PRTE_PREFIX`/`PMIX_PREFIX` in its environment, or the
   built-in default).
3. For each of *its* routing children (`prte_rml_base.children`),
   resolves the child's hostname, substitutes host + vpid, and enqueues a
   caddy — then fires the same `launch_event`/`process_launch_list`
   machinery to `ssh` to its children.

The result is a logarithmic-depth **fan-out tree**: the HNP spawns its
children, they spawn theirs, and so on, so launch time scales with tree
depth rather than node count — essential at extreme scale. Every daemon
still reports directly back to the HNP via
`PRTE_RML_TAG_PRTED_CALLBACK`; only the *spawning* is tree-structured.

**Secondary launches never tree-spawn.** After the initial launch (and in
`remote_spawn`), `no_tree_spawn` is forced `true`, so a dynamic
`add-host` launch is a flat, direct ssh from the HNP.

---

## Failure reporting (`ssh_wait_daemon` / `daemon_ended`)

`ssh_wait_daemon` is the helper's exit callback for each agent; it hands
the wait status, decoded, to `daemon_ended`. If the agent exited
abnormally (non-zero / non-`WIFEXITED`), or could not be started, and
we're not already terminating:

- **On a daemon** (tree-spawn child): pack the failed daemon's rank +
  exit code and send to the HNP on `PRTE_RML_TAG_REPORT_REMOTE_LAUNCH`
  (caught by `prte_plm_base_daemon_failed`); mark the daemon
  `FAILED_TO_START`.
- **On the HNP**: print the long "daemon failed to report back"
  diagnostic (unable to find prted, missing libraries, firewall blocking
  the TCP callback, …), update exit status, mark the daemon
  `FAILED_TO_START`, drop it from routing, and activate the
  proc-failure state so the DVM exits.

This message is the #1 symptom of a launch stuck at `DAEMONS_LAUNCHED`.

---

## Key structs and MCA params

`prte_mca_plm_ssh_component_t` (in `plm_ssh.h`) — the notable fields and
their MCA vars (`plm_ssh_*`):

| Field / param | Meaning |
|---------------|---------|
| `num_concurrent` (128) | Max simultaneous ssh forks. |
| `priority` (10) | Selection priority. |
| `no_tree_spawn` (false) | Disable the fan-out; flat launch from HNP. |
| `agent` (`"ssh"`) | Preference-ordered agent list. |
| `agent_argv` / `agent_path` | Resolved agent + its args. |
| `ssh_args` | Extra args appended to the agent. |
| `assume_same_shell` (true) | Skip the remote `echo $SHELL` probe. |
| `pass_libpath` | Prepend a path to the remote `LD_LIBRARY_PATH`. |
| `chdir` | `cd` on the remote node before exec'ing prted. |
| `force_ssh`, `disable_qrsh`/`disable_llspawn`, `daemonize_qrsh`/`daemonize_llspawn` | RM-detection and daemonize toggles. (`disable_tmrsh` went with the `pbs_tmrsh` support it disabled; `--prtemca plm ssh` is how to keep `plm/tm` out of a PBS job.) |
| `using_qrsh`/`using_llspawn` | Set by `query` when the batch env is detected. |

`prte_plm_ssh_caddy_t` — the per-daemon launch item on `launch_list`:
carries `argc`/`argv` (the fully-substituted command) and the `daemon`
proc (retained). It is released by `ssh_wait_daemon` when the agent
process exits — see the ownership note below.

---

## Things to watch when editing

- **A host goes on the agent's command line as an argument.**
  `launch_daemons` checks every node in the map - its name, raw name and
  any user name - before building anything, and `remote_spawn` checks
  each child's host, refusing one that begins with `-` (`bad-host-arg`)
  rather than handing the agent something it would read as an option.
  `--` is deliberately not inserted before the host: the agent may be
  `rsh`, `qrsh` or a site script, which need not accept it.

- **`num_concurrent` vs. `--debug-daemons` is a real deadlock**, guarded
  explicitly in `launch_daemons`. Any change to session-attach behavior
  must keep that check.
- **Tree-spawn only launches routing children.** The `children` loop in
  `launch_daemons` and `remote_spawn` depends on the RML routing tree
  being current — `setup_vm` recomputes it for the primary launch, so don't
  reorder that. It deliberately does *not* recompute it for a grow (see
  `plm/base/AGENTS.md`, "When the HNP's routing tree moves"), which is safe
  only because of the next rule.
- **Force `no_tree_spawn = true` after the primary launch.** Secondary/
  dynamic launches must be flat; the two force-assignments in
  `launch_daemons` and `remote_spawn` are load-bearing.
- **Process-group isolation (`setpgid`) is not optional** — without it a
  shell `Ctrl-C` kills the ssh processes mid-launch and litters session
  dirs.
- **Shell-specific env syntax.** The bash/sh/ksh/zsh vs. [t]csh split in
  `setup_launch` is subtle (csh evaluation order); test both when
  touching prefix/library-path emission.
- **Command-length limit.** Long environments blow past `_SC_ARG_MAX`;
  the fix the help text suggests is `plm_ssh_pass_environ_mca_params 0`.
  That knob is a *component* var but the code it controls lives in the
  base, so `ssh_init` copies it into
  `prte_plm_globals.pass_environ_mca_params`; keep that assignment or the
  documented remedy silently does nothing.
- **The caddy belongs to `daemon_ended`.** `process_launch_list` hands
  each `prte_plm_ssh_caddy_t` to the helper as `cbdata`, and nothing else
  frees it — so `daemon_ended` must `PMIX_RELEASE` the caddy on every exit
  path, not just the early ones. Each caddy holds a full copy of the
  remote command line and a retained daemon proc.
- **Check `node->daemon` before the tree-spawn filter.** The
  "is this daemon one of my routing children?" loop in `launch_daemons`
  reads `node->daemon->name.rank`, so it must come *after* the NULL
  check, not before it.
- **Nothing between fork and exec.** Every child this component starts -
  the agents and the shell probe - goes through `prte_child`, which builds
  everything first. Do not add a `fork()` here that does its own work in
  the child; add what the child needs to `prte_child_opts_t` instead.
- **Launch pacing is `num_concurrent`, nothing else.** There used to be a
  `plm_ssh_delay` parameter that was parsed into `component.delay` and
  never read by anything; it was retired rather than left advertising a
  throttle that did not exist. If inter-launch pacing is ever wanted, it
  belongs in `process_launch_list`.
- **A component registers its own variables and no others.** This one used
  to hang three deprecated synonyms off names it does not own —
  `prte_ssh_agent` and `pls_ssh_agent` for `plm_ssh_agent`, and
  `prte_assume_same_shell` for `plm_ssh_assume_same_shell`. They were
  retired rather than moved, because there is nowhere to move them to: a
  synonym needs the component variable's id, so only the component can
  register one, and any name it registers outside its own namespace is a
  project-level name that exists only in builds that include this
  component. If an old spelling must keep working, that is an argument
  for keeping the name, not for aliasing it from inside a component.
