# AGENTS.md — `filem/raw` (the xcast staging component)

Component guide for `src/mca/filem/raw/`. Read the
[framework guide](../AGENTS.md) first for the module contract, the
preposition/link entry points, and where this sits in the launch flow
(`VM_READY` → preposition → `MAP`).

---

## Role and priority

`raw` is the **only** `filem` component in the tree and the one that
actually stages files. Its `query` returns priority **0**
(`filem_raw_component.c`), so it wins by default whenever it is built;
if it is absent, the framework falls back to the no-op "none" module.

"raw" describes its transport: it does **not** shell out to `scp`/`rsync`
or negotiate remote paths. It reads each source file on the HNP, chops it
into fixed-size chunks, and **`xcast`-broadcasts** the raw bytes to every
daemon over the RML. Each daemon reassembles the file into its node's
session directory, auto-extracts archives, and later copies the result
into the working directory of each app it is about to launch.

`raw` implements exactly two of the framework's vtable slots —
`preposition_files` and `link_local_files` — plus `filem_init`,
`filem_finalize`, and `fault_handler`. Every put/get/rm/wait slot is
deliberately wired to the base `prte_filem_base_none_*` no-ops
(`filem_raw_module.c`, module struct at the top).

---

## When/why selected

Selection is automatic (priority 0, single-winner). The component only
*does* anything when a job's app contexts carry preload attributes:

- `PRTE_APP_PRELOAD_BIN` — stage the executable itself (set by
  `--preload-binary`).
- `PRTE_APP_PRELOAD_FILES` — a comma-separated list of files to stage
  (set by `--preload-files`).

With neither attribute set, `raw_preposition_files` finds nothing to do,
immediately fires the completion callback with `PRTE_SUCCESS`, and the
job proceeds to mapping.

---

## Files

| File | Contents |
|------|----------|
| `filem_raw_component.c` | Registration, the two MCA params (`flatten_directory_trees`, `chunk_window`), `query` (priority 0). |
| `filem_raw.h` | The four private classes, `PRTE_FILEM_RAW_CHUNK_MAX` (16384), `PRTE_FILEM_RAW_COPY_MAX` (8192), the `flatten_trees` flag and the `chunk_window`. |
| `filem_raw_module.c` | Everything: the module vtable, HNP send path, daemon receive path, placement, and class instances. |
| `help-prte-filem-raw.txt` | The daemon-side collision message. |

### MCA parameters

`filem_raw_flatten_directory_trees` (bool, default false). When true, a
staged file's remote target is just its basename — all files land flat in
the working directory instead of recreating their directory tree.

`filem_raw_chunk_window` (int, default 64). How many 16 KB chunks of one
file may be broadcast before the reader waits for the oldest of them to
reach the whole DVM. See *flow control* below — this is the only bound on
how much of a staged file the daemons hold at once.

---

## Private data structures (`filem_raw.h`)

| Class | Lives on | Role |
|-------|----------|------|
| `prte_filem_raw_outbound_t` | HNP | One preposition request. Holds the list of `xfers`, the aggregate `status`, and the caller's `cbfunc`/`cbdata`. When its `xfers` list drains, the callback fires. |
| `prte_filem_raw_xfer_t` | HNP | One file being sent. Carries the read `fd`, the libevent `ev` (the caddy field — **named `ev`** as required), `src` (local path, for dup detection), `file` (remote-relative path), `type`, `mode` (the source file's permission bits), `nspace` (the job whose transfer it is), `nchunk` (next chunk index), the flow-control state (`inflight`, `paused`, `retired`) described under *flow control*, and the delivery accounting (`nexpected`, `nrecvd`, the `acked` bitmap, `horizon`) described under *completion accounting*. |
| `prte_filem_raw_incoming_t` | daemon | One file of one job being received, keyed by `nspace` and `file` together (`prte_filem_raw_find_incoming()`). Carries the write `fd`, `ev`, `file`, the job's staging directory `dir` and `fullpath` in it, `type`, `mode`, the `receiving`/`failed` state described under *the receive rules*, the `outputs` list of pending write buffers, and `link_pts` (the paths, relative to `dir`, to place). |
| `prte_filem_raw_output_t` | daemon | One received chunk: `numbytes` + a `PRTE_FILEM_RAW_CHUNK_MAX` data buffer, queued on an incoming file's `outputs` list for the write handler. |

`xfer` and `incoming` both embed `ev` and drive their I/O on the progress
thread with it — they are long-lived caddies. An `xfer` is released when
its transfer is retired. An `incoming` lives until its job ends
(`raw_job_complete`, below), because `raw_link_local_files` reads it at
launch; its `ev` is set once, by the constructor, and only ever activated
after that, since a restaged file's first chunk can find it still pending.

---

## `raw_init` / `raw_finalize`

`raw_init` constructs the `incoming_files` list and posts a **persistent
RML recv** on `PRTE_RML_TAG_FILEM_BASE` bound to `prte_filem_raw_recv_files`
(this fires on every node — HNP and daemons — since the HNP is also a
target of its own broadcast). If it is the HNP, it also constructs
`outbound_files` and posts a second persistent recv on
`PRTE_RML_TAG_FILEM_BASE_RESP` bound to `prte_filem_raw_recv_ack`. The two
handlers are exported so the unit tests (`test/unit/filem`) can call them. `raw_finalize`
**cancels both recvs** and then drains and destructs those lists — in an
`--enable-mca-dso` build the framework close that follows unloads this
component, so a recv left posted is an RML callback pointing into memory
that is about to be unmapped.

Two file-scoped lists hold all state: `outbound_files` (HNP) and
`incoming_files` (every node).

**Nothing is kept from one job for the next.** Each job's files are
broadcast for that job and staged for it alone, even when an earlier job
preloaded the same name or the same path: a name can be reused for another
file and a file can be edited between jobs, and nothing here can tell. A
record of files already "positioned", which let a later job skip the
broadcast, was removed for that reason.

---

## HNP send path

### `raw_preposition_files(jdata, cbfunc, cbdata)`

The framework entry point on the master. Steps:

1. **Scan app contexts** for preload attributes and build a temporary
   `fsets` list of `prte_filem_base_file_set_t`:
   - `PRTE_APP_PRELOAD_BIN`: mark the file `PRTE_FILEM_TYPE_EXE`, and
     **rewrite the app** to run `./<basename>` from the session dir
     (`app->app`, `app->argv[0]`, and `PRTE_APP_SSNDIR_CWD` are all
     updated) so the staged copy is what actually executes.
   - `PRTE_APP_PRELOAD_FILES`: split on `,`; infer the `target_flag` from
     the suffix at the **end** of the name (`.tar.gz`/`.tgz`/`.gz`→GZIP,
     `.tar.bz2`/`.tbz`/`.bz2`→BZIP, `.tar`→TAR, else FILE — reading from
     the *first* dot instead left `run.v2.tar.gz` classified as a plain
     file that was never unpacked); compute
     the `remote_target` — the basename if flattening **or if the file was
     named by an absolute path**, else the relative path as given; then
     strip any leading `./`/`../` components so nothing escapes above the
     destination. The app's `PRTE_APP_PRELOAD_FILES` list is rewritten to
     the cleaned relative names so the daemon side can match them.

     The absolute case is not arbitrary: the file is going to be placed in
     the app's **working directory**, and reproducing an absolute source
     tree there (`/home/me/f.dat` → `./home/me/f.dat`) both puts the file
     somewhere the app never asked for and scatters directories through the
     user's own directory. A relative specification is kept as-is because
     that is exactly the name the app will open.
   A relative name is read against `PRTE_APP_PRELOAD_DIR`, the directory the
   tool was run in, and not against the master's own cwd. It cannot be made
   absolute by the tool, since it is also the name the file is delivered
   under, and it cannot be read against `app->cwd`, which `--wdir` replaces.
   A spawn that carries no such directory falls back to the master's cwd.
   A file that cannot be opened is reported to the job's requester
   (`preload-cannot-open`).
2. **Validate every delivered name**, then check for clashes:
   - A name that is empty, `.`, or contains a `..` component anywhere is
     refused (`preload-bad-path`, callback status `PRTE_ERR_BAD_PARAM`).
     Stripping the *leading* dot directories does not make a name safe:
     `a/../../f` has none at the front and still resolves two levels above
     the session directory, where the receive path would create it with
     `O_TRUNC` over whatever is there — on every node.
   - Two *different* files that would land under the same relative name
     (`/data/a/mesh.dat` and `/data/b/mesh.dat` both basename to
     `mesh.dat`). Only one could ever be delivered, so this fires the
     callback with `PRTE_ERR_PRELOAD_CONFLICT` instead of silently letting
     the second overwrite the first in the session dir.

   Both checks run over `fs->remote_target` **after** it has been
   normalized, which is why normalization happens once when the file set is
   built rather than later when the xfer is created: the clash check would
   otherwise miss `./foo` against `foo`.
3. If nothing was collected, fire the callback and return `PRTE_SUCCESS`.
4. Create one `outbound` object, stash `cbfunc`/`cbdata`, append it to
   `outbound_files`.
5. For each file set, **de-duplicate within the job**: skip anything
   already in an in-flight `outbound->xfers` for *this* job with the same
   source and delivered name, so a file named by several of its apps is
   broadcast once. Another job's transfer of it is not reused (see above).
6. `open()` the source `O_RDONLY`, set it `O_NONBLOCK`, build a
   `prte_filem_raw_xfer_t`, and `PRTE_PMIX_THREADSHIFT` it to
   `send_chunk`.
7. If every file turned out to be a duplicate (empty `xfers`), release
   the outbound and fire the callback immediately.

Note the return value only reports whether the *setup* succeeded; actual
completion is signalled later through the callback.

### `send_chunk(fd, argc, xfer)` — the read/broadcast pump

Runs on the progress thread, re-arming itself until EOF:

1. `read()` up to `PRTE_FILEM_RAW_CHUNK_MAX` (16 KB) bytes. On `EAGAIN`/
   `EINTR`, re-add the event and retry. On a hard error, record
   `PRTE_ERR_FILE_READ_FAILURE` on the xfer and force `numbytes = 0` to
   flush an EOF downstream — the receivers cannot tell a truncated file
   from a complete one and will ack it as staged, so this is the only
   place that knows the bytes never left.
2. If `prte_dvm_abort_ordered`, retire the xfer and stop.
3. Pack a buffer `{file(string), nspace, nchunk(int32), numbytes(int32),
   data(numbytes bytes)}`, leaving `data` out when `numbytes` is 0. Every
   chunk names the job: a file is staged for one job, and two jobs may be
   sending a file of the same name at the same time.
   The count travels ahead of the bytes because an unpack must ask for
   exactly the count that was packed (PMIx v7): a receiver that asked
   for `PRTE_FILEM_RAW_CHUNK_MAX` and took what came refused every short
   last chunk, and every preload failed. Then,
   on the **first chunk** (`nchunk == 0`) also append the `type` and the
   source file's `mode`. The mode matters: without it the receiver had to
   guess, and it guessed `0600` for anything not flagged as the job's
   executable, so `--preload-files helper.sh` delivered a script the ranks
   could not run.
4. `prte_grpcomm.xcast(PRTE_RML_TAG_FILEM_BASE, &chunk)` — broadcast to
   **all daemons at once**. Increment `nchunk`.
5. If `numbytes == 0` this was the EOF chunk: close the fd and stop.
6. Otherwise, if this file already has `filem_raw_chunk_window` chunks in
   flight, set `paused` and stop; `chunk_delivered` restarts the read.
   Otherwise re-arm the read event (`prte_event_active(..., PRTE_EV_WRITE,
   1)`) to pump the next chunk.

So a file of *N* chunks produces *N* payload broadcasts plus one final
zero-byte broadcast that tells receivers to close and finalize.

### Flow control — why the pump has to be gated

**Nothing else stops this loop from reading the whole file into memory.**
The broadcast is fire-and-forget and the only ack this component receives
is one per *file*, sent by each daemon at EOF, so it can never gate a read.
And `prte_event_active()` does not go back through the event loop's poll —
under `event_base_new()`'s defaults (`limit_callbacks_after_prio` is
INT_MAX, so `max_to_process` is INT_MAX and there is no dispatch deadline)
libevent keeps taking `TAILQ_FIRST(activeq)`, and a callback that re-arms
itself is simply run again. A self-re-arming event therefore starves the
poll outright: 2,000,000 iterations of that pattern against a real
libevent 2.1.12 base never let it service a socket once.

That matters because `xcast` **holds a broadcast's payload on every daemon
along the path** until that daemon's subtree confirms receipt, and
`finish_op` retires those holdings in strict broadcast order — so one slow
subtree pins every chunk behind it. Measured on the ten-node swarm with a
256 MB `--preload-files` and `prte_num_worker_threads 0` (which puts the
OOB's own events on the starved base, so nothing at all gets in): the HNP
went from 9 MB to **744 MB**, and the transfer took 84 s. With the window
it is 13 MB and 5.9 s — the read pauses, the loop polls, and the bytes
actually move.

The default configuration escaped the worst of it only by accident: the
OOB worker threads (`prte_num_worker_threads`, default 8) read acks on
their own bases and inject them with `PRTE_RML_ACTIVATE_MESSAGE`, i.e. a
cross-thread `prte_event_active` on `prte_event_base`, which *does* get in.
That is incidental relief, not flow control — the in-flight window was
still rate × ack-latency with no cap, and it grew with the file (+17 MB at
256 MB, +27 MB at 1 GB).

So `send_chunk` broadcasts with `prte_grpcomm_xcast_nb()` and asks to be
told when the chunk has reached the whole DVM:

| Field | Meaning |
|-------|---------|
| `inflight` | Chunks of this file broadcast and not yet confirmed delivered DVM-wide. |
| `paused` | The read stopped because `inflight` reached the window; a delivery restarts it. |
| `retired` | `xfer_retire` has run. A delivery arriving afterwards must give back its reference and nothing else. |

**Each in-flight chunk holds a reference on the xfer** (`PMIX_RETAIN` at
the broadcast, `PMIX_RELEASE` in `chunk_delivered`). Without it a transfer
retired while chunks are still travelling — by an error ack, by
`prte_dvm_abort_ordered`, by the fault handler — would have its completions
land on freed memory. `retired` is what stops a late completion re-arming a
read on a file that is finished; the reference is what stops it touching
anything at all.

The counterpart in grpcomm is that a broadcast **never** disappears without
telling its caller: `begin_xcast`'s pack and send failures now go through
`abandon_xcast`, which fires the completion callback before discarding the
op. Without that a failed broadcast would leave this pump paused forever
with the job wedged at `VM_READY`.

### `prte_filem_raw_recv_ack` — completion accounting

Each daemon sends an ack `{file, nspace, status, reason}` per file. The
reason goes to the user in `preload-failed`, once for a file; it is NULL
where the status says it all, and empty where the daemon has already
reported the failure itself. A daemon that cannot stage a file says so at
once, so every ack may be in before the master has read to the end of it:
`send_chunk` therefore asks `xfer_check_complete()` too, once it has.
`prte_filem_raw_recv_ack` offers it to each `xfer` in `outbound_files`
through `prte_filem_raw_take_ack()`, which takes it only for the same job
and file, and only from a daemon the file was broadcast to — the sender's
namespace is the DVM's and its rank is below `horizon`. The rank is the
sender's bit in `acked`, so one from anywhere else would grow that bitmap
by whatever rank it named. A taken ack records any non-success status, sets
the bit and bumps `nrecvd` the first time, and `xfer_check_complete()`
follows. When `nrecvd >= xfer->nexpected` the file is delivered and the
xfer is retired. When an outbound's `xfers` list is empty, its `cbfunc`
fires (this is the state machine's `files_ready`) and the outbound is
released.

**Four fields, maintained together, and none of them is a live global.**

| Field | Meaning |
|-------|---------|
| `nexpected` | How many daemons still owe an ack. Seeded from `prte_process_info.num_daemons` when the transfer starts; the fault handler decrements it as daemons depart. |
| `nrecvd` | How many daemons have the file **and are still in the DVM** — a departure takes its ack back out again. |
| `acked` | A `pmix_bitmap_t` of *which* daemons those are. |
| `horizon` | The daemon job's `num_procs` when the transfer started, i.e. the vpid line above which a rank must have joined later. |

The counting used to be a bare `nrecvd >= prte_process_info.num_daemons`
re-read on every ack, and the reasons it cannot be are worth keeping:

- **A daemon that dies owing an ack never sends one, and nothing revisits
  the transfer.** Completion is driven only by arriving acks, so the
  outbound hangs and the job wedges at `VM_READY`. The fault handler is
  what settles this, which is only possible if the arithmetic does not
  depend on a global it cannot trust at that instant — the shrink path
  repairs the routing tree (and so calls the handler) *before* it
  decrements `num_daemons`.
- **A repeated ack from one daemon is not another daemon reporting in.**
  Without `acked`, two acks for one file complete a transfer that some
  daemon still has no copy of. `acked` also lets the handler tell "it died
  before answering" from "it answered and then died", which need opposite
  adjustments.
- **A daemon that joins mid-transfer owes nothing.** `xcast` hands a late
  joiner the ops it missed as already complete, so those chunks never
  reach it and no ack will ever come. `horizon` is what keeps such a rank
  from being credited (or expected) by either path — vpids are never
  reused and a grow appends them, so "rank ≥ horizon" is exactly "joined
  after this broadcast began".

`xfer_check_complete()` also refuses to retire a transfer whose `fd` is
still open. Under normal delivery that cannot trigger — a receiver acks
only at EOF, which is broadcast in the same `send_chunk` call that closes
the fd — but an *error* ack can arrive at chunk 0, and retiring on it would
leave `send_chunk` pumping bytes for a file the job has been told is in
place.

**Every exit from a transfer goes through `xfer_retire()`**, which is the
one place that unlinks the xfer from `outbound->xfers`, releases it, and,
when that list empties, fires the completion callback and releases the
outbound. A non-success status, whether from the pump or from a daemon's
ack, becomes the outbound's and so the job's.

A bailout that only closes the fd and returns — which every pack and
`xcast` failure in `send_chunk` used to do — leaves the xfer on the
outbound's list with **no further event scheduled for it** and no ack ever
coming, so the completion callback never fires and the job wedges at
`VM_READY` forever. Releasing it in place instead (the old
`prte_dvm_abort_ordered` path) is worse: the outbound's list is left
walking freed memory.

---

## Daemon receive path

### `prte_filem_raw_recv_files` — reassemble chunks

Fires on `PRTE_RML_TAG_FILEM_BASE` for each broadcast chunk:

1. **Only a broadcast is taken.** grpcomm hands a broadcast to its tag as a
   message from this daemon itself, and nothing else sends on this tag, so
   a chunk from any other sender is dropped.
2. Unpack `{file, nspace, nchunk, nbytes}`, refuse a negative chunk number
   or a count outside `0..PRTE_FILEM_RAW_CHUNK_MAX`, and unpack exactly
   that many bytes; on chunk 0 also unpack `type` and `mode`, in that
   order - the packer and unpacker change together. A name that is empty,
   absolute or carries a `..` component is refused here too, even though
   the sender is supposed to have refused it already — this is the side
   that would do the `O_TRUNC`.
3. Find the record for this job's file (`prte_filem_raw_find_incoming`),
   and apply **the receive rules**:
   - **A first chunk starts the transfer afresh.** It creates the record,
     or resets an existing one (`incoming_reset`): an open descriptor is
     closed, chunks not yet written and the old link points are dropped,
     and a refusal is cleared. It sets `receiving`.
   - **A later chunk belongs only to a transfer under way** — a record
     that is `receiving`. One with no record, a refused record, or a
     record whose end was already queued is dropped. A later chunk never
     creates a record: it has no type, mode or directory to stage with.
   - **The end of the file** (a zero count) clears `receiving` once it is
     queued, so nothing after it is appended behind the EOF.
   - **A refusal is kept** (`incoming_failed`): the record stays on the
     list with `failed` set and its descriptor closed, the HNP is told,
     and the rest of the file's chunks are dropped against it, until a
     first chunk stages it again. Releasing the record instead would let
     the next chunk start one of its own.
4. **On chunk 0**: stage the file in the job's own directory,
   `<top_session_dir>/preload/<job dir>` (`prte_filem_raw_stage_dir`;
   `<job dir>` is the name the job's session directory has, under the same
   rule — a namespace that does not give a single directory entry is
   refused), creating it and the file's parent directories with
   `pmix_os_dirpath_create_under`, and `open()` the target for writing —
   `O_RDWR|O_CREAT|O_TRUNC` with the sender's `mode` **for its owner
   only** (plus `S_IRUSR|S_IWUSR` so we can write what we are about to
   write), followed by an `fchmod` because `open()` applies the mode only
   on create and trims it by our umask. Only our own user's jobs may
   preload, and they run as our own user, so the owner's bits are all the
   staged copy needs. The sender's whole mode stays on the incoming record
   (`incoming->mode`), and `place_file()` gives *that* to the copy in the
   working directory, so what is placed still arrives with the mode it was
   sent with. An archive's members are unpacked by `tar` with their own
   modes, and placed with them.
5. Copy the payload into a fresh `prte_filem_raw_output_t`, append it to
   `incoming->outputs`, and (if not already pending) activate the write
   event.

Every refusal of a file is reported back to the HNP via
`send_complete(file, nspace, err)`; a dropped stray chunk is not, since the
transfer it would belong to has already been answered for.

### `write_handler` — drain to disk, then finalize

Runs on the progress thread; consumes `incoming->outputs`:

- For each output with `numbytes > 0`, `write()` it to the fd. Short/`EAGAIN`
  writes push the remainder back onto the front of the list and re-arm.
- When it hits the **zero-byte** output (EOF), it closes the fd and
  finalizes by `type`:
  - `FILE`/`EXE`: register the file's own relative path as the single link
    point, then `send_complete(file, nspace, PRTE_SUCCESS)`.
  - `TAR`/`BZIP`/`GZIP`: list the archive (`list_archive`), refuse it
    unless `prte_filem_base_archive_members_ok()` accepts the listing,
    `chdir` to the job's staging directory, run `tar xf`/`tar xjf`/`tar xzf` on the
    archive's **full path** via `system()`, `chdir` back, then take the
    link points from the same listing (`link_archive`) and ack.

A write error, or any failure finalizing an archive, refuses the file as
above (`incoming_failed`).

**Link points are always relative to the job's staging directory**, which
is why the archive is unpacked *there* rather than beside itself: an archive staged as
`sub/bundle.tar` must still deliver its contents at the paths the archive
names them by, not under `sub/`. (Unpacking beside itself and naming the
archive by its staged relative name were both broken for any archive with a
directory component — `tar` was run from a directory the relative name no
longer resolved in, and the link points then pointed at a tree that was one
level up from where the files actually were.)

### `list_archive` / `link_archive` — the listing, taken before extraction

`list_archive` runs `tar tf <fullpath>` via `popen` and returns every
member as listed; a non-zero `pclose` status means the listing failed, and
the archive is then not extracted at all. **The archive is listed before it
is unpacked, and refused outright** (help topic `preload-archive-refused`,
shown for the job that sent the archive, so the master tells only the tool
that asked for that job - see `src/util/AGENTS.md`, "Who a message is
for") if any member has an absolute name, a `..` component, or lies beneath a
member that is not a directory - the shape of a member written through a
symbolic link the same archive made. Whether the system's `tar` keeps
every member inside the directory is otherwise up to that `tar`, which is
why this does not rely on it. The test is
`prte_filem_base_archive_members_ok()` in filem base; it needs only the
trailing `/` tar gives a directory, so it holds for any `tar`, and it
compares names with empty and `.` components removed.

`link_archive` then walks the same listing, skips directories and `.deps`
trees, and appends every remaining file path to `inbnd->link_pts`. Because
different apps may share a directory tree but need different files, each
individual file becomes its own link point.

**Both archive commands are run by `prte_child`** (`src/util/prte_child.h`):
`tar tf <path>` for the listing and `tar x[jz]f <path>` for the extract,
each with no shell, so a path is one argument whatever it contains, and
each read from events, so a large archive does not hold up the daemon.
The extract runs with its working directory set to the job's staging
directory; the daemon's own never changes. The listing is read a line at a
time, and a member name longer than the line limit refuses the archive: a
name cut short is not the one `tar` would write. `incoming_reset()` - a
restage, the job's end, the record's release - stops a `tar` still running
(`archive_stop()`), and the master hears of the file only from
`archive_extracted()`.

### `send_complete(file, nspace, status)`

Packs `{file, nspace, status}` and sends it to the HNP on
`PRTE_RML_TAG_FILEM_BASE_RESP` — the ack that `prte_filem_raw_recv_ack`
counts.

It goes out with `PRTE_RML_RELIABLE_SEND`, not a plain send. The ack is the
only thing that retires a transfer on the master, and a plain send in flight
through a daemon that then dies is simply dropped — leaving the master
waiting forever for an ack this daemon believes it has already given. RELM
re-drives it over the repaired tree.

---

## `raw_link_local_files(jdata, app)` — the daemon-side placement phase

Called by `odls` at fork time, **synchronously**, once per app context,
immediately after `setup_path` has resolved and `chdir`'d to the app's
working directory:

1. Gather the app's wanted files: the `PRTE_APP_PRELOAD_FILES` list plus,
   if `PRTE_APP_PRELOAD_BIN`, the executable basename.
2. Confirm there is actually a local child of this job/app still to launch
   (`INIT`/`RESTART`, not `ALIVE`). If not, return without touching
   anything — the user's directory is not ours to write in speculatively.
3. For each wanted file, find this job's `incoming` record of it — one
   staged in full, neither `receiving` nor `failed` — and, for each of its
   `link_pts`, `place_file()` it from the record's `dir` into
   **`app->cwd`** (creating intermediate dirs as needed).
4. Then check that every wanted file *had* such a record. It always should
   — the HNP does not advance the job past pre-positioning until every
   daemon has acked every file — but when it does not, the only symptom
   would be the app failing to open it. It names the missing file
   (`preload-not-staged`) and fails the launch.

### `raw_job_complete(job)` — a job's staged files go with it

The `job_complete` entry point, called from the daemon's job-cleanup
command (`PRTE_DAEMON_DVM_CLEANUP_JOB_CMD` in `prted_comm.c`), which every
daemon runs once per job, the master included. It is called **before** that
command looks the job up, because a daemon holds a job's staged files
whether or not the job ever had a proc there — the files reach every node
before the launch says where the procs go. It releases the job's records
and removes its staging directory, and `preload/` once that is empty.

`app->cwd` is the whole point: it is the directory every one of this app's
procs will start in, whatever put them there — the user's cwd, `--wdir`, or
the session dir a `--preload-binary`/`--set-cwd-to-session-dir` job runs
from. Placement is therefore per-**app**, not per-proc: one copy serves
every local rank of the app, and an MPMD job whose apps have different
working directories gets each app's files in its own.

---

## Fault handling

`raw_fault_handler` has exactly one job: **settle the ack accounting for
daemons that are never going to answer.** Everything else a transfer needs
in order to survive a daemon loss is supplied by the layers underneath it.

- The chunks ride `xcast`, which re-drives its in-flight ops over the
  repaired tree, so a daemon whose parent died still receives the rest of
  the file, in order, with no help from here.
- The acks ride RELM (`send_complete` uses `PRTE_RML_RELIABLE_SEND`), so an
  ack in flight through the daemon that died is re-driven rather than lost.
- Neither can produce an ack from a daemon that is *gone*. That is the one
  gap, and it is fatal on its own: completion is driven only by arriving
  acks, so a transfer still owing one to a departed daemon holds its
  outbound forever and the job wedges at `VM_READY`.

So the handler walks `outbound_files`, drops each failed rank from what the transfer is owed via
`credit_departures()`, and calls `xfer_check_complete()` on anything still
in flight. It is master-only — `outbound_files` exists nowhere else — and
does nothing at all on a daemon, whose incoming transfers need no repair.

Three filters keep it from acting on things that are not daemon deaths:

- **Non-master returns immediately.**
- **`PRTE_RML_FAULT_SCOPE_LOCAL` only.** The local pass carries the news
  first and is the *only* pass the elastic shrink path drives at all
  (`shrink_campaign_complete` calls `prte_rml_repair_routing_tree` with
  `global = false`), so keying on it runs this exactly once per departure
  on both routes.
- **An empty `failed_ranks` returns immediately.** A *revival* reaches this
  same entry point (`prte_rml_revive_routing_tree` calls
  `prte_filem.fault_handler` on the way back up) with nothing marked
  failed, and so does a duplicate fault notice for a rank already recorded
  as gone.

### What this replaced, and why the old shape was worse than the TODO said

The handler used to activate `PRTE_JOB_STATE_COMM_FAILED` whenever
`incoming_files` or `outbound_files` was non-empty, on the theory that a
non-empty list meant a transfer was in flight. It does not: **nothing ever
removes an `incoming` entry on success.** It cannot — `raw_link_local_files`
reads that list at fork time to find each file's link points — so after one
preload job every daemon, the HNP included (it receives its own broadcast),
holds a non-empty `incoming_files` for the life of the DVM.

The consequence was not "staging fails" but "the DVM ends". On a prted,
`PRTE_JOB_STATE_COMM_FAILED` kills every local proc and calls `prted_abort`
(`errmgr/prted`); on the HNP it terminates the daemon job
(`errmgr/dvm`, `job_errors`). So in any DVM that had *ever* staged a file,
the next daemon loss — an event the rest of PRRTE is built to absorb — took
the whole DVM down, as did an ordinary elastic **shrink** (which repairs the
routing tree, and so calls this handler, on every survivor) and, on a
bootstrap DVM, a daemon **revival**, where nothing had failed at all.

---

## Things to watch when editing

- **`ev` must stay named `ev`** in `xfer` and `incoming` — libevent/the
  threadshift macros require it. These objects are caddies that outlive
  the function that created them; never stack-allocate them.
- **Always ack, always callback.** Every receive error path must
  `send_complete` so the HNP's ack count can complete, and the HNP's
  outbound callback must fire on every path — a dropped ack or missed
  callback hangs the job at `VM_READY`. This is the classic `raw` bug.
- **De-duplication is within one job only.** The already-sent check in
  `raw_preposition_files` compares against this job's in-flight
  `outbound->xfers`. Do not widen it to other jobs or reintroduce a record
  of delivered files: a later job may mean different contents by the same
  name or path (see *raw_init*).
  The comparison is `same_source()` — `stat` identity, not `strcmp` —
  because `./mesh.dat` and `mesh.dat` are the same file and two apps of one
  job may name it each way. Read as different files they dedup as two
  transfers *and*, worse, trip the clash check as "two different files
  under one delivered name" and refuse a launch that was fine.
- **Chunk-0 carries the metadata.** File `type` and `mode` (and the
  fd-open decision) ride only on the first chunk; the zero-byte final chunk
  triggers finalize. Don't reorder or coalesce these. The job's namespace
  rides on every chunk and every ack: the job and the file name together
  are what identify a transfer.
- **Paths are forced relative** on both the send side (basename for an
  absolute spec, leading `./`/`../` stripped from a relative one, a `..`
  anywhere else refused) and the write side (rooted at the job's staging
  directory, then at `app->cwd`). This is a security property — staging must never
  let a user overwrite an arbitrary path on a remote node. Preserve it,
  and express it through the base helpers
  (`prte_filem_base_strip_leading_dots` / `..._has_dotdot`) rather than
  open-coding the walk: it was open-coded twice here and the copies had
  drifted, which is how the clash check came to compare `./foo` against
  `foo` and see two different files.
- **`raw` owns `PRTE_RML_TAG_FILEM_BASE`.** It posts its own recv in
  `raw_init`. The base used to carry a second, never-posted service on that
  same tag; it has been removed rather than left as a collision waiting to
  happen. If a future component needs its own receive, give it its own tag.
- **`raw_fault_handler` runs on daemons too**, where `outbound_files` was
  never constructed (`raw_init` only builds it on the master). Guard any
  new use of the HNP-only lists with `PRTE_PROC_IS_MASTER` —
  `raw_fault_handler` returns immediately off the master, and
  `raw_preposition_files` refuses outright, for the same reason: appending
  to a list that was never constructed is not a failure that announces
  itself.
- **A non-empty `incoming_files` does not mean a transfer is in flight.**
  Nothing removes an entry on success; the list is what `link_local_files`
  reads at fork time, so it is non-empty from the first staged file until
  the daemon exits. Any new "is staging active?" test must ask the
  outbound side, on the master.
- **The fault handler is also reached by a revival and by a shrink**, not
  only by a death. Read `status->failed_ranks` and `status->scope` before
  acting on anything.
- **A PMIx status is not a PRTE status.** The receive path acks failures
  back to the HNP, where the value becomes the completion callback's
  status and then a job state; convert with `prte_pmix_convert_status()`
  before it goes on the wire.
- **The archive path blocks the progress thread.** `write_handler` runs
  `tar` through `system()` (and `link_archive` through `popen()`) while the
  daemon's event loop waits. It also `chdir`s the whole process for the
  duration. Nothing else can run meanwhile, which is exactly why nothing
  else observes the changed cwd — but a very large archive stalls the
  daemon. If that ever matters, move the extraction off the progress
  thread rather than trying to make the `chdir` safe.
- **A receive-side failure marks the record; it does not release it.**
  Use `incoming_failed()`, which closes the descriptor, drops the queued
  chunks, tells the HNP and keeps the record on `incoming_files` with
  `failed` set. Releasing it lets the file's next chunk find nothing and,
  in the code this replaced, start a record of its own whose event had
  never been set. Likewise `prte_filem_raw_recv_ack` must `free()` the
  unpacked filename on the no-match fall-off, and the `write_handler` EOF
  marker output must be `PMIX_RELEASE`d before finalize — both were leaks.

- **On open failure, `raw_preposition_files` records the error and lets
  the async path report it — it must NOT free the `outbound`.** Files are
  threadshifted to `send_chunk` as the loop walks them, so an already-
  queued `xfer` has a live `send_chunk` event on the progress thread and
  an open fd. If a *later* file fails to `open()`, the fix sets
  `outbound->status = PRTE_ERR_FILE_OPEN_FAILURE` and `break`s; the queued
  xfers finish and the completion callback delivers that status (or, if no
  xfer was queued, the empty-`xfers` tail fires the callback with it).
  **Do not restore the old behavior of `PMIX_RELEASE`-ing the outbound and
  returning `PRTE_ERROR` mid-loop** — its destructor drains the queued
  xfers, so the pending events fire against freed memory (use-after-free,
  reproducible with `--preload-files good.dat,/nonexistent`), the xfers'
  fds leak, and the synchronous error return *plus* the eventual callback
  both drive `PRTE_JOB_STATE_FILES_POSN_FAILED`.

## Placement: copy the data, link only the binary

`place_file()` **copies** a staged data file into `app->cwd`; only a
preloaded *binary* is symlinked (`create_link`). That split is deliberate:

- A symlink into the working directory points into this node's session
  directory, which is a path **no other node can resolve** and one that
  does not outlive the DVM. Where the working directory is on a shared
  filesystem — the ordinary HPC case — every rank on every other node
  would get a dangling link. A copy is also what "preload the files to the
  remote machine's working directory" has always claimed to happen.
- The **binary** is the exception because `--preload-binary` sets
  `PRTE_APP_SSNDIR_CWD`, so the working directory resolved by `setup_path`
  *is* this job's own session directory on this node — never shared, never
  outliving the job. A link there costs nothing, where a second copy of a
  large executable can cost a great deal. If the cwd model ever changes,
  this exception has to move with it.

The copy goes to a temporary beside the destination and is `rename()`d into
place, so a proc never sees a half-written file — which matters precisely in
the shared-working-directory case, where several daemons may be placing the
identical file at the same moment.

Every step works through **one descriptor on the destination directory**,
from `prte_filem_base_open_dir_under(wdir, <dirs in the file's name>)`: the
existence check (`fstatat`), the comparison (`openat`), the temporary and the
`renameat`. That walk opens each directory below the working directory with
`O_NOFOLLOW`, creating what is missing, and accepts an existing one only if it
is the user's own or belongs to a group the user is in - a shared project
directory. A symlink at any of those components, or a directory of another
user and group, fails the placement. The working directory itself is the
user's and is opened the ordinary way. Resolving the path afresh at each step
is exactly what this replaced.

The temporary comes from `prte_filem_base_open_temp_at()`:
`<leaf>.prte-tmp.XXXXXX` with a random suffix, created `O_EXCL|O_NOFOLLOW`
in that directory, so it is always a new file under a name no other daemon
will pick - a pid alone is not unique across nodes sharing the directory. Its
mode is set on the descriptor, and if that fails the file is not used, since
what is placed must arrive with the mode it was sent with.

### Refusing to overwrite, without refusing ourselves

`place_file` fails with `PRTE_ERR_PRELOAD_CONFLICT` (and a `show_help`
naming the file, directory and node) when something of that name is already
there. The test for "already there" is `same_contents()` — a **byte-for-byte
comparison against what we were about to write** — and it has to stay that,
because every legitimate repeat looks like a collision otherwise:

- every proc of an app shares one working directory (we place once per app,
  but several apps or several jobs in a DVM may share the directory);
- a working directory on a shared filesystem is written by one daemon and
  found by all the others, each of whose session-dir paths is different;
- the user's own copy of the file they asked to preload is very often
  sitting in the directory they launched from.

An identical file is left alone. Anything else — different contents, a
directory, a dangling symlink — is somebody else's and aborts the launch.
The error is reported twice by design: the daemon's `show_help` names the
file (and is the only place that can), while `PRTE_ERR_PRELOAD_CONFLICT`
travels back as the failing proc's exit code so
`prte_render_launch_failure()` can say it again in the **tool's** voice —
a daemon's stderr on a remote node usually reaches nobody.

The placed copy carries the **staged file's permission bits**, `fchmod`'d
after creation so the daemon's umask cannot trim a mode the user chose.
Those bits are the source file's, carried across in chunk 0 — before they
were sent, the staged copy was `0600` and a preloaded script arrived
unrunnable.

### Never hand the user's directory to `pmix_os_dirpath_create`

It **chmods a path that already exists** to the mode it was given. Calling
it unconditionally on the working directory silently reduced the user's own
cwd to `0700`. `place_file` therefore `stat`s first and only creates a
directory that is missing, with `S_IRWXU|S_IRWXG|S_IRWXO` so the user's
umask decides. The copied *file* is the other way round — it takes the
staged file's exact permission bits and is `fchmod`'d so the umask cannot
touch them, because those bits are the user's own and were carried across
the wire for exactly that reason.

## `create_link` returns SUCCESS only when it means it

`raw_link_local_files` aborts the whole launch if `create_link` returns
non-success, so two things there are load-bearing:

- **Reset `rc` after tolerating `PMIX_ERR_EXISTS`.** `pmix_os_dirpath_create`
  returns `PMIX_ERR_EXISTS` (== `-11`) whenever the proc session dir
  already exists — the normal case. The code tolerates that in the guard,
  but must then set `rc = PRTE_SUCCESS` before the `symlink()`; otherwise a
  perfectly good link returns the stale `-11` (which surfaces as
  `PRTE_ERR_IN_ERRNO`) and every preload launch fails.
- **The symlink *source* is the job's staging directory, not
  `jdata->session_dir`.** `prte_filem_raw_recv_files` writes staged bytes
  under `<top_session_dir>/preload/<job dir>`, the record's `dir`, so
  `raw_link_local_files` passes that as `create_link`'s `my_dir`. The job's
  session directory is where a `--preload-binary` app *runs*, and so where
  the link goes: staging there too would link the file to itself.

Both were live bugs that made `--preload-files`/`--preload-binary` fail
outright.

### Verifying true delivery

A single-host run **cannot** prove staging works: the source file is
already present locally, so the app runs even if `filem` did nothing. The
real cross-daemon path is covered by the dockerswarm harness
(`contrib/dockerswarm/run-tests.sh`): `--preload-binary` compiles a marker
binary on node1 only and runs it on node2+node3; `--preload-files` writes a
data file on node1 only and has the remote ranks read it back by its bare
relative name out of their working directory; a relative `sub/pf.dat`
proves the directory component survives and is recreated; a `0755` script
proves the mode crossed with the bytes; an archive named
`"my run.v2.tar.gz"` proves both that the name reaches `tar` as one
argument and the end-of-name suffix classification; the collision case plants a *different* file of that
name on one node and requires the launch to be refused with that node's
data intact; and a `..` inside the delivered name must be refused rather
than resolved. None of them can pass unless the bytes were actually staged
and placed.

Two further cases cover the fault path, and neither can be reproduced on
one host: a daemon killed **after** a completed staging job, where the HNP,
the daemon holding the staged file, and the DVM itself must all survive and
a second staging job must still run; and a daemon killed **while** a large
file is in flight, where the job must finish rather than park at `VM_READY`
and the surviving ranks must still get their file. Run them (or an
equivalent multi-node test) after touching the send/receive/placement paths
or the fault handler — the `test/unit/filem` unit test covers the
base classes, the "none" module, the naming rules and, through the two
exported handlers, the receive rules and the ack accounting on one node,
but not delivery between daemons.
