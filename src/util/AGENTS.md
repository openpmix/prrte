# AGENTS.md — `src/util`

Orientation for AI agents and human contributors working in `src/util/`.
This is a map, not the rulebook: the authoritative project guidance lives in
the top-level [`AGENTS.md`](../../AGENTS.md) and under [`docs/`](../../docs/).
When this file and those disagree, **the docs win** — and please fix this
file.

---

## What lives here

`src/util` is PRRTE's own utility layer: the helpers that are specific to
PRRTE's data model and therefore cannot live in PMIx. It is **not** a general
toolbox. PRRTE gets its argv handling, string helpers, path manipulation,
lists, hash tables, output streams, `show_help`, environment handling and
command-line parsing from **PMIx** (`src/util/pmix_*.h` in the PMIx install).
If what you need is generic, it belongs in PMIx — see
[Generic CLI code lives in PMIx](../../AGENTS.md) and do not add a local
copy here.

Everything in this directory is compiled into `libprrteutil.la`, which is
linked into `libprrte`. There are no MCA components here.

| Area | Files | What it is |
|------|-------|------------|
| **Attributes** | `attr.[ch]` | The typed key/value store hung off `prte_job_t`, `prte_app_context_t`, `prte_node_t` and `prte_proc_t`. Get/set/append/prepend/fetch/remove, the load/unload marshalling, the key→name renderer, and the flag pretty-printers. |
| **Names** | `name_fns.[ch]` | Rendering and parsing of `pmix_proc_t`/`pmix_nspace_t`, `prte_util_compare_name_fields()`, and `prte_xml_escape()` for any name written into a `--display ...:parseable` document. |
| **Node specifications** | [`hostfile/`](hostfile/AGENTS.md), [`dash_host/`](dash_host/AGENTS.md) | The two ways a user names machines. Each has its own AGENTS.md. |
| **Rankfile** | [`rankfile/`](rankfile/AGENTS.md) | Reading the per-rank placement file. Here rather than in `rmaps/rank_file` because parsing a file the user wrote is not a mapping policy. |
| **Line-oriented files** | `textfile.[ch]` | One logical line at a time, comments stripped and fields split, for the hostfile and rankfile parsers above and the `rmaps/seq` sequence file. `prte_textfile_open()` takes only a regular file, and decides that on the descriptor it opened, non-blocking, rather than by a `stat()` of the path ahead of the open, so the answer is about the file actually read; these files are read on the DVM master's progress thread, which must not block. It takes the user and group to open the file as - the owner of the job that named it (`prte_pmix_server_job_user()`), the requester of an allocation that did (`prte_pmix_server_request_user()`), or our own user for the DVM's own configuration - and the `open()` and the **whole read** are made as that user, in a child (`prte_pmix_server_work_as()`): one that has become the user when the master is root acting for another, and one that is simply us otherwise - but always a child, because the master waits for it no longer than PMIx's `pmix_runas_timeout`, and a path on a filesystem that has stopped answering stalls an open or a read made as ourselves exactly as surely. The child copies the file into a `tmpfile()` of the master's, after a status byte saying what it found (regular, not regular, too large, a read error), and the master reads only that copy. A child that did not finish is `limit` `PRTE_TEXTFILE_LIMIT_TIME`, reported by `prte_textfile_report_limit()` like the size limits. So a file the user could not read is not read for it, and no file costs the master more than the timeout. Read any new file a spawn can name through it, as the job's owner; never pass our own user for a file someone else named. `prte_output_file_write_as()` is the same for a file the master writes for a job (the proctable): the master writes the content into a `tmpfile()`, and a child acting as the owner opens the target with `prte_output_file_open()`'s checks and copies it there. Neither hands a descriptor on the user's file back to the master: anything read or written on one here would be waited on with no bound. What replaced PRRTE's flex scanners. Lines are read whole - never with a fixed `fgets()` buffer, which hands a long line back in pieces, the next piece read as a line of its own - and `failed` tells a read error or a NUL byte from the end of the file. **What a file may hold is bounded**: `PRTE_TEXTFILE_MAX_BYTES` (64 MiB) for the file, checked on the descriptor at the open and again as it is read, and `PRTE_TEXTFILE_MAX_LINE` (1 MiB) for a line, stopped where it is met so no line is ever held whole, and `PRTE_TEXTFILE_MAX_ENTRIES` (1,000,000, fixed - not an MCA parameter) for the entries - lines with anything on them, each a node or a rank - since the byte limit alone admits tens of millions of one-character lines. `prte_textfile_next()` counts each line it returns; `prte_textfile_count_entry()` is the same count for a `prte_textfile_getline()` reader to call on each line it takes as an entry. These files are named by whoever starts a job and read on the master's progress thread, so one file must not cost the DVM an unbounded time or amount of memory. A file past any of them sets `failed` and `limit`, and a caller reports it with `prte_textfile_report_limit()` before falling back to its own read-error message. A reader with a syntax of its own (`ras/hosts`) takes raw lines with `prte_textfile_getline()`, under the same limits (and counts its entries with `prte_textfile_count_entry()`) - not `pmix_getline()` on `tf.fp`, which has none. |
| **Nidmap** | `nidmap.[ch]` | The compressed node-name/daemon-vpid map the HNP ships to every daemon. |
| **Errors and states** | `error.[ch]`, `error_strings.[ch]` | `prte_strerror()`, `PRTE_ERROR_LOG()`, and the four state→name renderers. |
| **Process info** | `proc_info.[ch]` | The `prte_process_info` global: hostname and its aliases, uid/gid, session-dir paths, proc type. Also `prte_pid_descends_from()`, which asks the kernel whether one process of this node descends from another. |
| **Output files** | `prte_output_file.[ch]` | A file a tool writes at a path the user gave (`--report-pid`, the proctable): written afresh only if it is a regular file of the user's own with one link, never through a symlink at the name, and removed only if it is still the file written. The stack-trace file applies the same rule inline, because it is opened in a signal handler. |
| **Session directories** | `session_dir.[ch]` | Construction and teardown of the `$TMPDIR/<prefix>.<pid>/<jobid>/<rank>` tree. |
| **Tool option values** | `prte_cmd_line.[ch]` | Value interpreters more than one tool needs (`--pid`, `--app`, the daemon umask), and the vocabularies of the directive-valued options - see "Directive vocabularies" below. See [`src/tools/AGENTS.md`](../tools/AGENTS.md). |
| **Configuration files** | `prte_config_file.[ch]` | `prte_open_config_file()`: open a file whose contents decide how this process behaves - bootstrap's `prte.conf` and its `DVMNodes` file, the file naming a data server - only if nobody could have put it there but root, the user we run as, our groups, and those who could already have changed the code we run. Not a symlink, a regular file with one name, owned by root, us or a *code owner* - the owner of the file holding the libprrte we have mapped (the executable, in a static build) or of a directory above it, found from `/proc/self/maps` on Linux and an absolute `dladdr()` name and its `realpath()` elsewhere, never from `prte_install_dirs`, whose values follow the environment, and nobody at all when it cannot be found - writable by nobody else but a group we are in, in a directory owned by one of those held to the same rule unless it is sticky; run as root, no group write at all. That is PMIx's rule for a parameter file (`pmix_util_keyval_parse()`), plus the refusal of links. The file's tests are made on the descriptor opened, non-blocking. `*why` names the test that failed, for the caller's message. |
| **Bootstrap** | `prte_bootstrap.[ch]` | Reading `prte.conf` for a launcher-less DVM. It and a `DVMNodes=file:` list are opened with `prte_open_config_file()`; a refusal stops the daemon (`bootstrap-file-refused`). |
| **DVM key** | `prte_dvm_key.[ch]`, `prte_hmac.[ch]`, `prte_poly1305.[ch]` | The per-DVM key daemons prove they hold before the OOB treats them as daemons, how each launcher delivers it, and the SHA-256/HMAC that proof is made with. See "The DVM key" below. |
| **External commands** | `prte_child.[ch]` | Running a command - salloc, scontrol, tar, a launch agent, srun, aprun - with no shell and without holding up the progress thread. `prte_child_start()` forks and `execve()`s an argv as given; the program is `opts.path` if one is given (run under the name `argv[0]` gives it), else `argv[0]` found on the `PATH` of the environment the command gets - in the parent, because **nothing between `fork()` and `execve()` may allocate**: the HNP and the prteds are threaded, and a child that takes a lock another thread held at the fork deadlocks before it execs. The child only moves its descriptors into place, closes every other one, resets every signal and unblocks them, optionally takes a process group of its own (`own_pgrp`, set on both sides) and ignores SIGHUP (`ignore_hup`), changes directory if asked, and execs. Its stdin is `/dev/null` or `opts.input`, written by event and zeroed once written - a DVM key goes this way. Its stdout is `/dev/null`, ours (`PRTE_CHILD_OUTPUT_INHERIT`), or read by event and handed back whole (`COLLECT`), a line at a time (`LINES`) or as a stream (`STREAM`); its stderr is `/dev/null`, ours, or with its output. Its end comes through `prte_wait_cb()` as `exit_fn`, with the raw wait status. `prte_child_run()` is the blocking form, for where no event loop runs (component selection, finalize), and `prte_child_terminate()` ends one at finalize. Every component that runs a command uses it; do not add a `fork()` that does its own work in the child, add what that child needs to `prte_child_opts_t`. Tested by `test/unit/util/test_child.c`. |
| **Process plumbing** | `daemon_init.c`, `sys_limits.[ch]`, `stacktrace.[ch]` | Daemonizing, `setrlimit` (the daemon's own, `prte_set_max_sys_limits`; and a job's `PMIX_SPAWN_RLIMITS`: parse, collect a tool's own, lower a child's - see `src/mca/odls/AGENTS.md` 6b), and the crash handler. |
| **Help delivery** | `prte_show_help.[ch]` | `prte_show_help()` — a drop-in for `pmix_show_help()` that works on a **daemon**, and delivers a message about a request only to the tool that made it. See below. |
| **Generated** | `prte_show_help_content.c`, `prte-convert-help.py` | Every `help-*.txt` in the tree, compiled in. **Never edit the generated file.** |

---

## GOLDEN RULE: this directory is on everyone's include path — assume nothing

A function here is called from tools that never ran `prte_init()`, from
parsers that run before the globals exist, and from the PMIx progress thread
by way of `PRTE_NAME_PRINT` in a verbose message. So:

- `prte_job_data`, `prte_node_pool`, `prte_sessions` and
  `prte_node_topologies` are **NULL** until `prte_init()`. Anything reachable
  from a tool or a parser must tolerate that. (`prte_check_host_is_local()`
  is called by both hostfile and dash-host parsing, which is why it checks
  `prte_process_info.nodename` for NULL.)
- Do not modify an argument, even temporarily. Several functions here take a
  `const pmix_nspace_t` and used to punch a `'\0'` into it to split it,
  restoring it afterwards. That argument is normally a live `jdata->nspace`:
  the truncation is visible to any other thread that reads the name in that
  window, and it is undefined behavior outright for a string literal. Copy
  out the part you want (`"%.*s"` works well) instead.
- `PRTE_NAME_PRINT` and friends hand back a pointer into a **per-thread ring
  of 16 buffers**. That is what makes `pmix_output(0, "%s -> %s", NAME(a),
  NAME(b))` correct. It also means the pointer is only good until the same
  thread has printed 16 more names — never store one.

---

## Attributes

`prte_attribute_t` is a `pmix_value_t` plus a key and a `local` flag, on a
`pmix_list_t`. The API is in [`attr.h`](attr.h); the type marshalling is
`prte_attr_load()`/`prte_attr_unload()`.

Things that are easy to get wrong:

- **`local` is really "do not pack me".** `PRTE_ATTR_GLOBAL` means the
  attribute travels with the job when it is packed. A spawn request is
  *always* packed, so the mapper sees an unpacked **copy** of the job — any
  attribute the mapper must read has to be `PRTE_ATTR_GLOBAL`. This has bitten
  the mapper before.
- **A `PMIX_BOOL` attribute is THREE-STATE, and has its own accessors.**
  `prte_get_bool_attribute()` answers `PRTE_ATTR_TRUE`, `PRTE_ATTR_FALSE` or
  `PRTE_ATTR_NOT_SET`, and `prte_set_bool_attribute()` stores **both** truths
  — a false value is not removed, because "false" and "nobody has said" are
  different answers and only the second is what a caller applies a default
  to. `prte_remove_attribute()` is how a key goes back to unset.
  `PRTE_ATTR_IS_TRUE(list, key)` is the shorthand for "explicitly on" and is
  false for `FALSE` and `NOT_SET` alike; reach past it wherever the three
  states differ.

  `prte_get_attribute()`/`prte_set_attribute()` **refuse `PMIX_BOOL`**, and
  [`test/unit/check_attr_pairing.py`](../../test/unit/check_attr_pairing.py)
  fails the build on one. That is not tidiness: reads used to be by presence
  while the setter *removed* a false boolean already on the list but
  *appended* one that was not, so the same call did opposite things — and a
  stored false read as **true**, which is how `PMIX_DO_NOT_LAUNCH=false` came
  to mean "do not launch".
- **`prte_get_attribute` refuses a type mismatch** rather than reinterpreting
  the bytes, and logs it. Pass the type the setter used.
- **Unload allocates for the pointer types** (`PMIX_STRING`, `PMIX_BYTE_OBJECT`,
  `PMIX_PROC`, `PMIX_PROC_NSPACE`, `PMIX_ENVAR`, `PMIX_DATA_ARRAY`) and
  `memcpy`s into caller storage for the scalars — so for a scalar you must pass
  the address of a pointer that already points at your variable:
  `int val; int *p = &val; prte_get_attribute(l, k, (void**)&p, PMIX_INT);`
- **A reload must fully release what it replaces.** Every branch of
  `prte_attr_load` that frees a pointer has to NULL it before conditionally
  reassigning, or a value the new data does not supply leaves a pointer to
  freed storage for the destructor to free again.
- **Adding a key means adding its name** to `prte_attr_key_to_str()`. A key
  with no entry renders as `UNKNOWN-KEY: <n>`, which is what
  `--display-map devel` and every attribute diagnostic will print.
  `test/unit/util` requires the names to be **unique**, which is how a
  copy/pasted name gets caught.

Attribute keys live in [`attr.h`](attr.h), numbered from
`PRTE_ATTR_KEY_BASE` within per-object bands (`PRTE_APP_*`, `PRTE_NODE_*`,
`PRTE_JOB_*`, `PRTE_PROC_*`, `PRTE_RML_*`). Append at the end of a band; do
not renumber, and do not reuse a skipped value.

---

## Names, and how they compare

A PRRTE namespace is `"<dvm-identifier>@<local-jobid>"`, so **every job in a
DVM has a namespace of the same length as its siblings' and differs only in
the trailing number.** Any comparison of namespaces therefore has to look at
their contents. `prte_util_compare_name_fields()` returns
`PRTE_EQUAL` / `PRTE_VALUE1_GREATER` / `PRTE_VALUE2_GREATER`, and callers
depend on both halves of that contract:

- `errmgr/prted` and `iof/prted` ask only "equal?" — a false equal routes one
  job's stdin, or one job's failure, to another job's process.
- `rml/oob/tcp` needs the **ordering** to break a simultaneous-connect tie. If
  both ends compute `PRTE_EQUAL` they both step aside and the connection is
  never made.

`PRTE_NS_CMP_WILD` makes an empty namespace or `PMIX_RANK_WILDCARD` match
anything; without it a wildcard is compared as the literal value it is.

---

## Errors and states

Two rules, both enforced by `test/unit/util`:

1. **Every error code needs a `prte_strerror()` entry.** `PRTE_ERROR_LOG()`
   prints nothing else, so a missing entry surfaces to the user as
   `PRTE ERROR: Unknown error in file ... at line ...`. The test sweeps the
   whole numeric range of [`constants.h`](../include/constants.h) rather
   than a hand-kept list, skipping only the reserved hole between the two
   documentation groups.
2. **Every job/proc/node/app state needs a name**, and no two states may
   share a name *or* a value. The state families in
   [`plm_types.h`](../mca/plm/plm_types.h) have intentional holes, so the
   test carries an explicit table — extend it when you add a state.

`PRTE_ERR_SILENT` is the "already reported, say nothing more" code;
`PRTE_ERROR_LOG()` suppresses it. `PRTE_ERR_TAKE_NEXT_OPTION` is a
control-flow signal, not a failure.

---

## Session directories

One tree per process, named for the **tool's own** session prefix:
`$TMPDIR/<sessdir_prefix>.XXXXXX/` for the top level (made by `mkdtemp()`, with
an empty `node.<nodename>` file in it), then `<local-jobid>/`, then `<rank>/`. Each tool has its own prefix (`prte`, `prterun`, `prted`), and
each holds a PMIx server rendezvous file — which is why a stale directory from
a dead DVM makes the *next* `prun` report "multiple possible servers ...
connection handles have been read from files named `pmix.*`" instead of
finding the live DVM. Anything that leaves a session directory behind is a
bug, and `contrib/dockerswarm/run-tests.sh` clears all three prefixes between
cases for exactly this reason.

**The top-level directory is always made, never found.**
`prte_session_dir_create()` (`_claim_dir()`) takes the stem
`<tmpdir>/<prefix>` and makes `<stem>.XXXXXX` with `mkdtemp()`: atomically,
mode 0700, under a name no other process has - on this node or, over a file
system shared between nodes, any other. So any number of instances of each
tool run at once whatever their pids or pid namespaces, and a directory
already in the tmpdir, whoever owns it, is never taken over. Nothing looks a
session directory up by name - it is passed to PMIx (`PMIX_SERVER_TMPDIR`,
`PMIX_TMPDIR`) and everywhere else by value, and PMIx finds rendezvous files
by searching subdirectories. The prefix is kept, so cleanup by prefix
(`/tmp/prte.*`, as `contrib/dockerswarm` does) still catches it. `prun`'s own
session directory is made the same way.

**The node marker.** Inside the top-level directory `_claim_dir()` puts an
empty file, `node.<nodename>` (`_node_marker()`, with any `/` made `_`), so a
directory found later on a shared file system can be traced to its node. At
finalize `_check_file()` keeps it, and `_drop_marker()` removes it only when
nothing else is left - so a directory kept for its `output-*` files still
says where it came from.

**The ownership check is for the job and rank directories.** They are made
inside the top-level directory, which no one else can write to, and
`_check_owner()` still refuses one not owned by our euid or group/other
writable, inspecting it through an `O_NOFOLLOW` descriptor - cheap, and it
keeps the rule should a directory ever be composed elsewhere.

**A job whose processes run as its owner has directories that are the
owner's.** A root daemon starts a job owned by a different user as that user
(`prte_pmix_server_job_run_as`, see `src/mca/odls/AGENTS.md`), and those
processes are handed their job and rank directories as `PMIX_NSDIR` and
`PMIX_PROCDIR` - where an MPI library keeps its shared-memory files. So
`_check_owner()` is told the user and group the job runs as: a directory
we just made is given to them through the descriptor it checked
(`fchown`), still `0700`, one already theirs is accepted, and one of ours
that was already there is left ours - only `_create_dir()` making it lets
`_check_owner()` give it away. The
top-level directory stays ours; `open_to_foreign_tools()` gives it search
permission only.
A job whose directory is refused must also forget
the path (`jdata->session_dir = NULL`), because finalize recursively destroys
whatever that names. Verifying the foreign-owner refusal needs a second uid,
so it was checked in the dockerswarm image as root planting the name for the
`ubuntu` user; a planted *symlink* is already refused by PMIx.

`prte_job_session_dir_finalize()` keeps non-empty regular `output-*` files
(that is what `--output file=...` wrote) and removes everything else.
`_check_file()` looks at each with `lstat()`: the job's directories may be
its owner's, and a link left under that name is neither kept nor followed.

A job's directory is named by the part of its namespace after the last `@`
(`PRTE_LOCAL_JOBID_PRINT`), so `_setup_job_session_dir()` refuses one that
is empty, contains a `/`, or is `.` or `..` (`prte:session:dir:name`):
whatever it names is given to the job's owner and destroyed recursively when
the job ends.

The `prte_process_info.rm_session_dirs` flag means the resource manager will
clean up and PRRTE must not.

---

## The nidmap

`prte_util_nidmap_create()` packs, and `prte_util_decode_nidmap()` unpacks,
four lockstep lists — node name, aliases, daemon vpid, and the node's slot in
the sender's `prte_node_pool` — plus the *span* of the daemon vpid space. It
is sent to every daemon whenever the DVM's membership changes, so a daemon
decodes it **many times**, and each decode has to leave the daemon's view
equal to the master's:

- **The pool slot travels on the wire because it is the node's identity.**
  It is the `PMIX_NODEID` a daemon hands its local clients, and the subscript
  a `PMIX_NODEID` qualifier on a query resolves through. It is *not* the
  position in the packed list: the sender skips nodes that have no daemon, so
  after a shrink the packed sequence is compacted while the pool is not, and
  a receiver that used the packed position renamed one node's entry into
  another's and gave two machines one nodeid. It is not the daemon's vpid
  either — a shrink retires a vpid permanently but leaves the node's slot.
- **Every decode rebinds, it does not just fill gaps.** A node's daemon
  changes (grow, shrink, re-grow), so `nd->daemon` and
  `daemons->procs[vpid]` are (re)established on every pass, releasing the
  reference the node held. Binding only newly-created entries made every
  decode after the first a no-op, which is how a daemon that predated a grow
  never learned the new daemon existed — and `odls` resolves the parent of
  *every* proc in a job, not just its own, so that daemon launched nothing
  and the master, which had no such gap, waited forever (#2616).
- **A node the sender did not name has lost its daemon** and its backpointer
  is cleared, mirroring what the master did to its own pool on the shrink.

`prte_util_pack_job_catchup()` / `prte_util_decode_job_catchup()` ride in the
same message, immediately after the nidmap. They carry **the jobs already
running in the DVM** — a daemon that has just joined never saw their launch
messages and so cannot resolve their namespaces. They live beside the nidmap
because they answer the same question, *what does the DVM currently consist
of*, and because that message is sent on exactly the event that changes the
answer. After the jobs come the process sets defined while the DVM runs, for
the same reason; a set named at launch is part of its job, and is registered
with it. Four things about them:

- **No job whose launch message is still to come is caught up** — not the
  job being launched, and not the jobs the elastic launch fence is holding
  for the grow this message completes (`PRTE_JOB_FLAG_LAUNCH_PENDING`, set
  when `setup_job` registers the job and cleared once its launch message has
  been broadcast). That message reaches every daemon in the DVM, so the
  catch-up copy is not redundant but fatal: a daemon that already holds the
  namespace cannot take the launch message for it, and the job forks nothing
  anywhere but on the master. The fence makes this the ordinary case, not a
  race — `vm_ready` packs this catch-up *before* `grow_drain` admits the
  held jobs.
- **The procs' placement comes out of `prte_job_pack`'s own maps.** It
  packs a node map and a proc map per app, from which the receiver rebuilds
  each proc's rank and hosting daemon; the catch-up needs nothing of its own
  for that, and the launch message used to pack the parent vpid a second
  time alongside. It does mean this decode has to run **after** the nidmap
  in the same message, since that is what puts the nodes in the pool.
- **A job's map places only procs that are on a node in the DVM.** The
  catch-up tells a daemon which of a job's procs are its own by the node
  they are on, so a proc left on a node the DVM has released would be
  claimed by a daemon started there again. `ras/base`'s release takes every
  proc off such a node first (`release_node_procs()`); a rank so removed, or
  recovered from a recoverable job, is still in the job but in neither map.
- **The decode registers each new namespace with the local PMIx server and
  does not wait.** Nothing later in the message depends on it, and no launch
  message can be about one of these jobs: every job caught up has already
  had its launch message broadcast (see the first point).

This replaced a block at the head of the launch message, which tied that
message's size to the number of jobs resident in the DVM and still left a
daemon added by a bare elastic grow knowing nothing, since a grow launches no
job and therefore sends no launch message.

---

## The DVM key

`prte_dvm_key` is a 256-bit value every daemon of one DVM holds and nothing
else does; the OOB connect handshake (`src/rml/oob/AGENTS.md`) has each end
prove it holds the key before anything else happens. The whole value of it is
that **it stays private to the DVM's own processes**:

- never on a command line (`ps` shows every command line on the node) - and
  so never as a `PRTE_MCA_` environment variable either, because
  `prte_plm_base_prted_append_basic_args` copies those onto the prted's;
- never in a file other users can access (`prte_dvm_key_from_file` refuses one
  that is group/other accessible, not ours, or a symlink);
- never left in a daemon's environment once read (`prte_dvm_key_scrub_env`
  wipes the bytes - `/proc/<pid>/environ` shows them, `unsetenv` alone does
  not remove them - and every prted calls it before it can start anything).

Each launcher has its own channel: `plm/ssh` the ssh's stdin (read by
`prte_dvm_key_from_fd` before the prted daemonizes, since daemonizing replaces
stdin), `plm/slurm`/`lsf`/`pals` the launcher's environment
(`prte_dvm_key_setenv`, scrubbed from an `env` array with
`prte_dvm_key_scrub_array` before it is freed), `plm/tm` a pipe to its TM
helper, which adds it to the environment `tm_spawn()` hands each prted and
puts it nowhere else, and a bootstrapped DVM the
`DVMKeyFile` named in `prte.conf`. A new launcher must pick a channel of the
same kind, or its daemons are no longer the only processes that can join.

`prte_poly1305.[ch]` - Poly1305 (RFC 8439), checked against that RFC's
vectors in `test/unit/util` - is the authenticator for the OOB's per-message
tags; a Poly1305 key must never tag two
messages, so its caller derives one per message - `prte_oob_tcp_msg_tag()` in
`src/rml/oob/oob_tcp_connection.c`, from the connection's direction key and
the message's sequence number.

`prte_hmac.[ch]` - SHA-256 and HMAC-SHA256, checked against the FIPS 180-4 and
RFC 4231 vectors in `test/unit/util` - is generic code (so is
`prte_poly1305.[ch]`), and the rule below says generic code belongs in PMIx.
It is here for now because PRRTE must not wait on a PMIx release to
authenticate its own daemons; if PMIx grows the same primitives, use them and
delete these. Compare a received proof with `prte_secure_equal`, never
`memcmp`.

## `prte_process_info`

A single global, filled in by `prte_setup_hostname()` and `prte_proc_info()`.
The part that matters to everything else is the **hostname and its aliases**:
`nodename` is the canonical short name, and `aliases` carries the FQDN, any
prefix-stripped form, `localhost` and `127.0.0.1`. `prte_check_host_is_local()`
is the only correct way to ask "is this name me?", and both node parsers call
it on every name they read so that a node the user named by an alias resolves
to the same `prte_node_t` the daemon reports itself as.

`prte_keep_fqdn_hostnames` and `prte_strip_prefix` are MCA parameters read
here, and the stripping has to happen *here* so the names exchanged through
the modex match the names found locally.

### A host name takes its final form where it enters

Unless `prte_keep_fqdn_hostnames` is set, PRRTE knows a host by its name
without its domain. **That is decided once, at the point a name enters the
system, by `prte_hostname_strip_domain()`** - and nothing after that point
deals with domains at all: every comparison is between names already in the
same form, so `prte_check_host_is_local()`, `prte_node_match()` and the node
index stay plain string comparisons. The entry points are:

| Where a name enters | Who strips it |
|---------------------|---------------|
| our own hostname | `prte_setup_hostname()` (the qualified name is kept as an alias) |
| an allocation, from any `ras` component | `prte_ras_base_node_insert()`, over the whole list **before** it compares any name |
| a hostfile, including a rankfile read as one | `hostfile_parse_host()` |
| `--host` (adding, filtering, and `compute_slots`) | `dash_host.c` |
| a rankfile | `prte_util_parse_rankfile()` |
| `--add-hostfile` | `ras/hosts`' own reader, for its lookup |
| a request's or command line's node list that is only looked up (`--display topo/cpus`, a release, `--activate`) | `ras_base_match_given()` in `ras_base_allocate.c` |
| a query's `PMIX_HOSTNAME` qualifier | `pmix_server_queries.c`, on its own copy |
| an LSF affinity file | `rmaps/lsf` |

Where a name is kept, the form it was written in stays on the node as an
alias and as `rawname`, which is what `plm/ssh` launches to - the short name
is not necessarily resolvable. A name that goes back to a resource manager
(the node lists `ras/slurm` hands to `salloc`/`scontrol`) is passed as the
RM wrote it, not stripped.

Moving the stripping to one place downstream instead - `node_insert`, which
the hostfile and `--host` *filters* never reach, and which stripped only
after its comparisons - is how a node file naming the HNP's node
`n01.cluster.org` on a host calling itself `n01` came to start a second
daemon beside the HNP, and a hostfile naming `n02.cluster.org` came to
select nothing from an allocation that held `n02`. A new way for host names
to come in needs its own entry in that table.

Which names are taken at all is decided at the same entry points, by one of
two rules in `dash_host.c`. `prte_util_host_name_ok()` - letters, digits,
`.`, `-`, `_`, not beginning with `-` - holds what a user writes: `--host`,
hostfiles, `--add-hostfile`. `prte_util_node_name_ok()` holds what a
resource manager or a daemon reports, and refuses only what would break
something (empty, over `PRTE_NODE_NAME_MAX` = 255 bytes, a space or
control character, a leading `-`), since those names are not PRRTE's to
narrow. Anything that writes such a name into XML escapes it with
`prte_xml_escape()`.

---

## Testing

- **`test/unit/util/test_util.c`** (`make check`) covers attributes, names,
  error/state strings, the dash-host parser, the hostfile parser and the
  system-limit parser. Almost everything in this directory is a pure function
  of its arguments, so if you add one here, it should be testable there — and
  if it is not, say why in the file's header comment.
- **`contrib/dockerswarm/run-tests.sh`** (`test_util` phase) covers what a
  unit test cannot: the *multi-node* meaning of the two parsers. With one node
  in the pool a slot-count or node-selection defect looks correct, which is
  precisely how several of them survived. Anything that changes which
  machines a specification names belongs there too.
- The **offline mapper harness** (`make -C test/offline check-offline`) drives
  `--map-by`/`--rank-by`/`--bind-to` over synthetic topologies. It consumes
  what `dash_host`/`hostfile` produce, so run it after touching either.

Not unit-testable, and deliberately left to the live smoke test: most of
`session_dir` (it creates directories under the real `$TMPDIR`), `stacktrace`
(installs signal handlers), `daemon_init` (forks), and `nidmap` (needs a
populated DVM). The exception is claiming a top-level directory
(`prte_session_dir_create()`), which takes the stem it is given, so
`test/unit/util/test_session_dir.c` drives it inside a scratch directory:
the directory and its marker, a second instance, a directory already at the
stem, the marker at finalize with and without a kept file, and the failures.
A directory owned by another user needs a second uid, so that case is in
`contrib/dockerswarm`'s `test_util` phase, which can make one as root.

`nidmap` in particular needs a DVM that has **changed size**, and a job that
**spans a daemon which predates the change** — a one-proc job lands on the
master, whose copy of the map is authoritative and never decoded. That is the
elastic grow/shrink/grow case in `contrib/dockerswarm/run-tests.sh`.

---

## Directive vocabularies

`--map-by`, `--rank-by`, `--bind-to`, `--membind`, `--output`, `--display`
and `--rtos` take values that are a small language of their own -
`package:span:pe=2`, `tag,file=out:nocopy` - and each set of words a user
chooses from is one `pmix_cli_choice_t` table in `prte_cmd_line.c`, with an
enum of tags beside it in `prte_cmd_line.h`. Two rules:

- **One table per vocabulary, and every reader uses it.** The schizo sanity
  checker, which refuses a bad command line, and the parser that acts on a
  good one used to keep a list apiece, and the lists drifted. Adding a word
  means adding a table entry and a `case` for its tag in the parser; the
  checker then knows it without being told.
- **Match with the whole table, never one word at a time.**
  `prte_cli_match()` wraps PMIx's `pmix_cli_match()`: a word given in full
  is that word, an abbreviation must fit exactly one entry, entries sharing
  a tag are spellings of one thing (`parseable`/`parsable`), and each entry
  says whether it takes a value. It reports an ambiguous word, or a value
  that is wrong for its word, with the generic `cli-*` topics in
  `help-prte-util.txt`; a word that matches nothing comes back
  `PRTE_ERR_NOT_FOUND` *unreported*, because each option has its own
  message listing what it does accept. A chain of
  `PMIX_CHECK_CLI_OPTION()` tests cannot see ambiguity at all - it answers
  for one option at a time - which is why `--bind-to n` quietly meant
  `none` while `numa` fits as well.

## `prte_show_help()` — because `pmix_show_help()` does not work on a daemon

`pmix_show_help()` renders correctly everywhere and **delivers nowhere on
a `prted`.** It hands the rendered text to PMIx's `plog` framework, and
`plog/stdfd` writes its own `stderr` only when the caller is a PMIx
*client or tool*. A daemon is a PMIx *server*, so it takes the other
branch, which passes the text to `PMIx_server_IOF_deliver()` tagged with
the daemon's own identity — and nothing has an IOF sink for a daemon's
own output. The message is built and thrown away. The head node looks
fine only because there the daemon's PMIx server is the one holding the
tool connection (and under `prterun` it *is* the tool).

`prte_show_help()` has the same rendering, one extra leading argument
(below), and:

- on the **HNP**, on a **tool**, or in an **application**, delivers
  locally, exactly as `pmix_show_help()` would;
- on any **other daemon**, renders locally and ships the text to the HNP
  over `PRTE_RML_TAG_SHOW_HELP`, where `prte_show_help_recv()` delivers
  it. Aggregation and duplicate suppression then happen **once**, on the
  HNP — which is what you want anyway when 500 nodes hit the same error.
  The relayed buffer carries the nspace alongside the filename and topic;
  a DVM is single-version by rule, so that wire has no format marker and
  its packer and unpacker change together or not at all.
- falls back to local delivery if there is no HNP to send to yet (early
  startup, or teardown), so a message is never simply lost.

**Local delivery sometimes has to write `stderr` itself, and that write is
not suppressed.** `pmix_show_help_norender()` is not a local write on a
daemon: PMIx routes a *server* peer's log through IOF, and IOF honors
`PMIX_IOF_LOCAL_OUTPUT`, which PRRTE sets false for a persistent DVM's HNP
and for every `prted`. So where PRRTE has concluded the message is its to
show and nobody else's — a `prted` with no HNP to relay to, and a
persistent DVM that has not started yet — `deliver_locally()` writes it
out directly. PMIx's duplicate suppression lives *downstream* of that, in
`plog` (`pmix_help_check_dups`), so the direct write bypasses it: while a
persistent DVM is starting, one message relayed by N daemons prints N
times rather than once with a count. Do not reach for
`pmix_help_check_dups()` to close that — its list is process-global,
carries no lock, and must be called on the **PMIx** progress thread, which
is not the thread `deliver_locally()` runs on. The missing piece is a PMIx
entry point meaning "write this to my own stderr, with suppression", and it
belongs beside `pmix_show_help_norender()` in PMIx.

### The first argument names the job the message is about

PMIx keys duplicate suppression on `(nspace, filename, topic)`, so every
call has to say which job it is talking about. This is not bookkeeping: a
DVM is one process that runs many jobs, in parallel and one after another
for as long as it lives, and suppression that could not tell them apart
told the first job to trip a diagnostic about it and left every later one
in silence — for days, on a persistent DVM.

Most messages are about the DVM or the tool rather than any job a user
submitted — command-line parsing, startup failures, daemon launch — and
those pass `PRTE_PROC_MY_NAME->nspace`, which *is* that job. It is a
global reachable from anywhere, so no call site is unable to answer.

A message that stems from a particular job says so with
`prte_show_help_job(jdata, ...)`: all of `rmaps`, because a mapping
failure is a failure to map one job; the binding-policy parsing in
`src/hwloc` for the same reason; spawn, allocation, file pre-positioning,
the `odls` binding and launch paths, and the `state`/`errmgr` reports of a
job ending. It takes NULL for "the DVM's own" - policy parsing passes NULL
to set the DVM-wide default rather than one job's value, and branches on
it - so there is no dereference to get wrong on the error path. Pass the
job, not its namespace: a spawn whose request is still being parsed has no
namespace yet, and is not in the registry the namespace would be looked up
in (see "Who a message is for", below). Where the job object is *gone*
rather than absent - `prte_state_base_orphaned_proc()` exists precisely
for that case - `prte_show_help()` with the proc's own `nspace` is all
there is; the report is still about that job, and it goes to everyone,
since there is no longer anything to say who asked for it.

**The whole tree is converted** — every one of the ~420 call sites that
used to say `pmix_show_help(` now says `prte_show_help(`, so a plain
`grep` for the PMIx spelling in a `.c` file should come back empty. A new
`pmix_show_help()` is therefore a message that will be invisible off the
head node, and nothing will tell you: no warning, no error, just silence
on 999 nodes out of 1000. Use `prte_show_help()` everywhere. It is
identical outside a daemon, so there is no case where the PMIx spelling
is the better choice.

(`pmix_show_help_string()` and `pmix_show_help_norender()` are different
functions with different signatures; `prte_show_help()` is built on top
of them. `pmix_show_help_norender()` takes the nspace too — that is how
the job reaches PMIx's suppression.)

`prte-convert-help.py` recognizes every spelling - the PMIx one and the
`prte_show_help*()` variants below, each with its file and topic in their
own positions - when it scans for help citations and counts arguments, so
converting a call site does not remove it from the help-file cross-check.
A new variant has to be added there too, or every topic it shows is
reported as unused and the build stops.

### Who a message is for

On the master, `prte_show_help()` is logged as the PMIx server's own
output, and PMIx sends the server's own output to **every tool connected
to the DVM** - each one is registered for it when it connects. That is
right for a message about the DVM, and wrong for one about a request: a
hostfile that would not parse, quoting the line it stopped at, is the
business of the tool that named the file, not of every other user's
`prun`. So a message about a request carries `PMIX_LOG_TARGET`, and PMIx
delivers it only to the tools it names - to nobody else, and not cached
for a later connection; when none of them is connected any more it goes to
the master's own stream.

The target is **the tool at the top of the request**, found on the master
from its own data (`top_requester()`):

- a job's requester is its `PRTE_JOB_LAUNCH_PROXY` - or, while a spawn's
  request is still being parsed and the proxy is not yet set, its
  `originator`;
- when that is a process of another job - an application that spawned
  this one - that job's requester is taken, and so on up to the tool that
  started the tree (bounded, so two jobs that name each other cannot spin
  it);
- a tool's own job is that tool, and our own namespace is the DVM - under
  `prterun`, the HNP *is* the tool, so its messages stay on its terminal;
- a requester with no job here - neither a connected tool nor one of our
  jobs - made its request through the scheduler, so the message goes to the
  scheduler with `PMIX_REQUESTOR` naming whom it is for. Without a
  scheduler it is targeted at the requester itself, which, not being
  connected, sends it to the master's stream.

A job with no requester at all - the DVM's own daemon job - is the DVM,
and its messages still go to everyone.

The call says which request it was:

| Call | Use it for |
|------|-----------|
| `prte_show_help(nspace, ...)` | The DVM itself (`PRTE_PROC_MY_NAME->nspace`), or a registered job by namespace - the job's requester is looked up from it. |
| `prte_show_help_job(jdata, ...)` | A job's request, including one still being parsed. NULL is the DVM. |
| `prte_show_help_proc(requester, ...)` | A request with no job: an allocation, a session, a publish - `&req->tproc`, `&ctl->requestor`. |
| `prte_show_help_procs(procs, n, ...)` | A collective - a fence, a group - whose members may come from several jobs and so several tools. Each is told. |
| `prte_show_help_info(req, nreq, ...)` | Code handed a *requester info array* rather than the request (below). NULL, 0 is the DVM. |

On a `prted`, the relay to the master carries which of these it was and
the job or procs it named, and the master resolves the target from its own
data - a daemon does not know which tools are connected. Each form scopes
duplicate suppression to the job the request is about, or to the
requester's own: two tools that make the same mistake are each told.

#### The requester info array

The leaf parsers - `prte_util_add_hostfile_nodes()`,
`prte_util_filter_hostfile_nodes()`, the three `dash_host` entry points,
`prte_util_parse_rankfile()`, `prte_textfile_report_limit()`, and the ras
and rmaps readers built on them - act *for* a request without holding it.
They take one `const pmix_info_t *req, size_t nreq` describing whoever
named the file or list: `PMIX_USERID` and `PMIX_GRPID`, whose permissions
a file is opened with (read back by `prte_requester_ids()`, which answers
our own for an array that names none or names them with the wrong type);
`PMIX_NSPACE`, the job the request is about, for duplicate suppression;
and the `PMIX_LOG_TARGET` (and any `PMIX_REQUESTOR`) its messages go to.
Build it with `prte_requester_info_job(jdata, ...)` - the owner
`prte_pmix_server_job_user()` names, and the job's requester - or
`prte_requester_info_proc(requester, uid, gid, ...)`, and release it with
`PMIX_INFO_FREE`. `NULL, 0` is the DVM's own configuration: read as our
own user, and its messages go to everyone. This replaces the `uid, gid`
pair those functions used to take, so "who asked" is one argument that
answers both questions.

The routing is checked in `test/unit/runtime/test_runtime.c`
(`test_show_help_target`); the delivery, in PMIx's
`test/unit/iof_log_target.c`.

---

## `show_help` content is generated

`prte_show_help_content.c` is built by `prte-convert-help.py` from **every**
`help-*.txt` in the tree — including `help-prte-util.txt` here and the ones
in `dash_host/` and `hostfile/`. In a git clone (`PRTE_DEVEL_BUILD`) the
Make rule depends on `FORCE`, so every `make` re-runs the converter, which
writes the file only when its content changes. **Keep that comparison** —
without it every `make` recompiles the file and relinks. A tarball ships
the generated file and keeps the old rule, which depends only on the
converter; there, `rm src/util/prte_show_help_content.c && make` picks up a
help-text edit. `make clean` removes the file only in a developer build,
so it never deletes the copy a tarball ships.

`prte-convert-help.py --check-only` (run by `make check`, and by the
generation rule under `--purge`) checks the calls against the help files:

| Check | Fails on |
|-------|----------|
| `purge()` | a topic no call shows |
| `check_citation_files()` | a call naming one of our help files with the name mangled |
| `check_citation_topics()` | a call naming a topic its help file does not have - the user would get PMIx's "couldn't find that topic" placeholder |
| `check_call_arguments()` | a call passing a different number of arguments than the topic has `printf` conversions - the topic is the format string, so the compiler cannot |

Only calls with a literal file and topic are checked, a call citing a help
file PMIx owns is left to PMIx, and a topic that pulls in other text with
`#include` is not counted.

---

## Do not grow this directory

Two things belong somewhere else:

- **Generic utilities belong in PMIx.** A local copy is two maintenance paths.
  If PRRTE needs a helper PMIx does not have yet, add it to PMIx and require
  the PMIx that has it (`PRTE_CHECK_PMIX_CAP`), rather than shimming it here.
- **Dead code is a liability.** This directory accumulated an unused CRC
  library, an unused URI encoder (with a heap overflow in it), an unused
  number-to-string pair, an unused bit-ops header, an unused malloc-debug
  wrapper, and a `parse_options.c` that duplicated PMIx's and was not even in
  `Makefile.am`. If nothing calls it, delete it.
