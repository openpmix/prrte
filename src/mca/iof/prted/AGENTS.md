# AGENTS.md — `iof/prted` (the per-daemon I/O relay)

Component guide for `src/mca/iof/prted/`. Read the
[framework guide](../AGENTS.md) first for the module vtable, the
sink/read/write/proc structs, the tag model, and the base sink engine
referenced throughout.

---

## Role and selection

`prted` is the **relay**. It runs in **every per-node daemon** (`prted`),
where the application procs actually live. Its two jobs are:

1. **Capture** each local proc's `stdout`/`stderr` and forward the bytes
   to the HNP over the RML (while also handing a copy to the local PMIx
   server), and
2. **Deliver** `stdin` that arrives from the HNP down to the local
   proc(s) that pulled it.

A daemon never talks IOF to another daemon — output goes up to the HNP,
stdin comes down from the HNP.

Selection is role-gated. `prte_iof_prted_query()` in
[`iof_prted_component.c`](iof_prted_component.c) returns priority **80**
and the module **only when `PRTE_PROC_IS_DAEMON`**; otherwise it declines
with `-1`/`PRTE_ERROR`.

Component state (in [`iof_prted.h`](iof_prted.h)'s
`prte_mca_iof_prted_component_t`): a `pmix_list_t procs` of endpoint
bundles. Whether we have asked for a job's stdin to be paused is recorded in
the job itself, `prte_job_t.stdin_behind`.

---

## Files

| File | Contents |
|------|----------|
| `iof_prted_component.c` | Registration + `query` (gate on `PRTE_PROC_IS_DAEMON`, priority 80). |
| `iof_prted.c` | The module vtable: `init`, `prted_push`, `prted_pull`, `prted_close`, `prted_complete`, `finalize`, `prted_push_stdin`, and the local `stdin_write_handler`. |
| `iof_prted_read.c` | `prte_iof_prted_read_handler` — reads a local proc's stdout/stderr, echoes locally via the PMIx server, and forwards to the HNP. |
| `iof_prted_receive.c` | `prte_iof_prted_recv` (the `PRTE_RML_TAG_IOF_PROXY` handler — incoming stdin, and output relayed for a tool of ours) + `deliver_relayed_output` + `prte_iof_prted_stdin_behind` (flow control back to the HNP). |
| `iof_prted.h` | Component struct + prototypes. |

A daemon receives stdin passively over the RML — but it can also be *asked*
to inject it, so `push_stdin` is implemented here too. See
[Relaying a tool's stdin](#relaying-a-tools-stdin-prted_push_stdin) below.

---

## Output capture and forward (`prted_push`, `iof_prted_read.c`)

`prted_push` (called from `prte_iof_base_setup_parent` after the daemon
forks an app proc) sets the fd non-blocking, finds-or-creates the
`prte_iof_proc_t` for the proc, verifies the proc's job data exists
locally (`prte_get_job_data_object`), and arms a `PRTE_IOF_READ_EVENT` on
the read end of the stdout or stderr pipe (per `src_tag`) with
`prte_iof_prted_read_handler` as the callback. As in the HNP, both read
events are *defined* first and only *activated* (guarded by `activated`)
once `revstdout && revstderr` both exist, so an early EOF on one stream
can't prematurely trip IOF completion.

On each fire, `prte_iof_prted_read_handler`:

1. `read(rev->fd, …)` up to `PRTE_IOF_BASE_MSG_MAX` (4096) bytes.
2. `numbytes < 0` with `EAGAIN`/`EINTR` → re-arm and return; other
   `numbytes <= 0` → EOF, jump to `CLEAN_RETURN`.
3. **Local echo:** wrap the bytes in a `prte_iof_deliver_t`, map the tag
   to PMIx channel bits, and call `PMIx_server_IOF_deliver` — this lets a
   local PMIx server / tool see the output without a round-trip.
4. **Forward to HNP:** pack `{ tag (uint16), proc name, numbytes (int32),
   bytes }` into a `pmix_data_buffer_t` and
   `PRTE_RML_RELIABLE_SEND(..., PRTE_PROC_MY_HNP->rank, buf,
   PRTE_RML_TAG_IOF_HNP)`. The tag is packed first because it is what tells
   the HNP how to read the rest.
5. Re-arm the read event.

At `CLEAN_RETURN` (EOF/error) it releases the finished read event and,
when both `revstdout` and `revstderr` are gone, fires
`PRTE_PROC_STATE_IOF_COMPLETE` for the proc — the same completion signal
the HNP uses, so the state machine can reap the proc.

Note the daemon **does not buffer** output waiting for HNP acks: each read
is immediately reliable-sent. The wire format is decoded by the HNP's
`prte_iof_hnp_recv`.

---

## Stdin delivery (`prted_pull`, `iof_prted_receive.c`)

`prted_pull` registers where local stdin goes. Called from
`prte_iof_base_setup_parent` with `PRTE_IOF_STDIN` and the write end of the
proc's stdin pipe, it sets the fd non-blocking, finds-or-creates the
proc's endpoint (matching by full name via
`prte_util_compare_name_fields`), and `PRTE_IOF_SINK_DEFINE`s a
`prte_iof_sink_t` on `proct->stdinev` with the local `stdin_write_handler`.
Only `PRTE_IOF_STDIN` is supported; anything else returns
`PRTE_ERR_NOT_SUPPORTED`.

`prte_iof_prted_recv` is the persistent `PRTE_RML_TAG_IOF_PROXY` receive
posted by `init()`. Incoming buffers carry `{ stream (uint16), target
proc, numbytes (int32), bytes }` — the same shape the daemon uses when
forwarding output HNP-ward:

1. Take the message only from the HNP: sent by its rank directly, or
   broadcast, which grpcomm hands to the tag as a message from this daemon
   itself. Only the HNP sends on this tag - stdin for a local proc, and
   output relayed for a tool of ours; a tool attached to some other daemon
   has its stdin push relayed through the HNP - so anything else is logged
   and dropped before even the stream is read. With every sender the HNP,
   the stdin queue past the XOFF below is bounded by what was already in
   transit when it went out: every PMIx PRRTE accepts has
   `PMIx_server_IOF_flow_control`, so the HNP does stop its producers.
2. Unpack the stream. An output stream (`PRTE_IOF_STDOUTALL`) is relayed
   output for a tool of ours — see [Relayed
   output](#relayed-output-deliver_relayed_output). `PRTE_IOF_XOFF`/`XON`
   names a job that tools of ours feed, and pauses or resumes them. Anything
   else but `PRTE_IOF_STDIN` is a protocol error
   (`PRTE_ERR_COMM_FAILURE`).
3. Unpack the target proc, then the byte count, then `malloc` storage of
   exactly that size and unpack the data into it. A count of zero means
   "close this proc's stdin" and carries no payload.
4. Walk `procs`, matching the target by nspace **strictly** — an empty
   namespace names no job, and `PMIX_CHECK_NSPACE` would take it as a match
   for every one — and by rank (`PMIX_CHECK_RANK` honors wildcard, so a
   broadcast reaches every local proc of the job that pulled stdin). For each match with a live `stdinev`, call
   `prte_iof_base_write_output(&target, stream, data, numbytes,
   proct->stdinev->wev)`.
5. If that write backs up past `PRTE_IOF_MAX_INPUT_BUFFERS` (50), call
   `prte_iof_prted_stdin_behind(nspace, true)`, which tells the HNP to stop
   this job's stdin if it has not already.

A zero-byte payload is forwarded through `write_output` too, so it flushes
preceding data and then closes the proc's stdin fd.

### `stdin_write_handler` (in `iof_prted.c`)

The daemon's sink write callback drains `wev->outputs` to the local proc's
stdin fd with the usual non-blocking handling (EAGAIN/EINTR → prepend +
re-arm; partial write → `prte_iof_base_adjust_short_write` + prepend +
re-arm; `numbytes == 0` → release the sentinel chunk, release the write
event, and null `sink->wev` to close — the chunk in hand came off the list,
so releasing the write event does *not* free it, and it leaked here for
years). Its distinctive
behavior is **flow-control recovery**: on a fatal write error it says the
job is behind, unless every proc of the job gets stdin (the others still
want theirs), and at the `CHECK` label, once the backlog has fallen below
`PRTE_IOF_MAX_INPUT_BUFFERS`, or once end-of-input has been written, it
says the job no longer is. The inline `RHC:` comment flags the unsolved
case of several procs of a job fighting over XON/XOFF at different
consumption rates.

The HNP acts on both, pausing and resuming what feeds this job at its source
— see the framework guide's *Flow control* section. Every PMIx PRRTE accepts
has that call. A sink here therefore stops growing once what was in transit
when the XOFF went out has arrived.

### Relaying a tool's stdin (`prted_push_stdin`)

A tool does not have to attach to the master. A `prun` started on a compute
node of a persistent DVM, with no `--dvm-uri`, finds its **local** daemon's
rendezvous file and attaches there — and then pushes its stdin through that
daemon's PMIx server, which lands in `prte_iof.push_stdin`. Every `prun` does
this even with nothing to send, because the zero-byte end-of-input marker
goes down the same path.

A daemon cannot route that itself: only the master can resolve which daemon
hosts the target proc, and only the master can xcast a wildcard target. So
`prted_push_stdin` packs `{ PRTE_IOF_STDIN, target proc, numbytes, bytes }`
— the same shape the daemon uses to forward output — and reliable-sends it to
the HNP on `PRTE_RML_TAG_IOF_HNP`. `prte_iof_hnp_recv` recognizes the leading
stdin tag, treats the proc that follows as the *recipient* rather than the
source, and hands it to the HNP's own `push_stdin`. From there it is
indistinguishable from stdin pushed by a tool attached to the master, but for
one thing: to have the tool pause, the HNP has to ask us, since the tool is a
peer of our PMIx server and not of its own.

This slot used to be `NULL`, which made that push a NULL call: the daemon
segfaulted, and the tool — whose PMIx server had just died — hung forever
waiting for a `PMIX_EVENT_JOB_END`
([#2568](https://github.com/openpmix/prrte/issues/2568)). If you are tempted
to drop it again, note that a zero-byte push is unavoidable and arrives on
*every* job a non-master-attached tool runs.

### Relayed output (`deliver_relayed_output`)

The mirror image of `prted_push_stdin`. A tool attached to us registered its
IOF request with **our** PMIx server, so we are the only server that can
deliver to it — but we only ever see the output of procs we host. The master
sees all of it, and relays what we are missing on
`PRTE_RML_TAG_IOF_PROXY` with an output stream tag leading. We unpack
`{ source proc, numbytes, bytes }` and hand it to `PMIx_server_IOF_deliver`.

**With `PMIX_IOF_LOCAL_OUTPUT` set false**, and that is the point. Every
daemon registers the job's namespace with the same output directives, and
the daemon that hosts those procs has already written whatever they called
for. Delivering here without the directive would emit a second copy — with
`--output file=` in effect, two daemons writing one file. The directive says
"deliver to your registered requestors; this is not yours to write."

The info array is a function-scope `static` built on first use, not a stack
variable: the delivery is non-blocking, so PMIx reads the directive on its
own progress thread after we have returned. It holds nothing allocated and
never varies, so one copy serves every delivery and never needs releasing.

The whole path is compiled out when `PRTE_PMIX_IOF_DELIVER_LOCAL` is 0 — the
master does not relay against such a PMIx, so nothing should arrive, and if
something does it is logged rather than emitted.

### `prte_iof_prted_stdin_behind` (`iof_prted_receive.c`)

Records in the job whether our procs of it are behind on their stdin and, if
that is a change, reliable-sends the HNP the `PRTE_IOF_XOFF`/`XON` tag and
the job's name on `PRTE_RML_TAG_IOF_HNP` — the same tag used for forwarded
output, distinguished by the leading tag value.

---

## Close, completion, teardown

- `prted_close(peer, source_tag)` releases the sink and/or read events for
  the tag bits and drops the proc from `procs` once all three streams are
  gone. Closing stdin also tells the HNP the job is no longer behind: the
  sink released here never reaches the write handler, which is where that
  is otherwise said.
- `prted_complete(jdata)` sweeps `procs` and releases any endpoint whose
  nspace matches the finished job, and says the same.
- `finalize()` `PMIX_LIST_DESTRUCT`s `procs` **and**
  `PRTE_RML_CANCEL`s the `PRTE_RML_TAG_IOF_PROXY` receive — unlike the HNP
  module, the daemon explicitly cancels its RML receive on shutdown.

---

## Gotchas when editing

- **Two consumers per read: local PMIx server + the HNP.** Every
  successful read both delivers locally (`PMIx_server_IOF_deliver`) and
  reliable-sends to the HNP. Dropping either breaks a use case (local
  tools attached to the daemon vs. the user's terminal). The
  `prte_iof_deliver_t` is freed by the delivery callback; on a failed
  submit, `PMIX_RELEASE` it as the code does.
- **Forwarded output is never acked/buffered here.** The daemon fires and
  forgets over the RML; backpressure only exists on the *stdin* side via
  XON/XOFF. Don't assume symmetric flow control.
- **Leave `stdin_behind` to `prte_iof_prted_stdin_behind`.** It is what
  keeps the HNP told once per change; setting it anywhere else causes stdin
  stalls or floods.
- **`prte_get_job_data_object` must succeed in `prted_push`.** A proc
  whose job data isn't present locally is an error (`PRTE_ERR_NOT_FOUND`);
  don't relax that — it means the daemon was asked to forward for a proc
  it doesn't own.
- **Match on full name for stdin, nspace+rank for delivery.** `prted_pull`
  uses `prte_util_compare_name_fields(PRTE_NS_CMP_ALL, …)`; `recv` uses
  `PMIX_CHECK_NSPACE` + `PMIX_CHECK_RANK` (wildcard-aware). Keep those
  matching rules — they're what make wildcard-stdin fan-out work.
- **Zero-byte stdin means close.** Preserve the zero-length forward path
  through `write_output`.
- **A stdin fragment is sized by the wire, not by a constant.**
  `prte_iof_prted_recv` allocates from the packed `numbytes` and frees the
  buffer on every exit path. It used to unpack into a fixed
  `data[PRTE_IOF_BASE_MSG_MAX]` (4096), which dropped any larger fragment
  outright (an over-long unpack fails with
  `PMIX_ERR_UNPACK_INADEQUATE_SPACE`). Don't reintroduce a fixed-size
  stdin buffer — the sender is bounded only by what the PMIx server hands
  the HNP.
- **The `proct` NULL check comes before the first dereference.** Both read
  handlers test `rev->proc` immediately after `PMIX_ACQUIRE_OBJECT`, ahead
  of the verbose trace that prints `proct->name`. Keep that order; the
  guard was previously placed after the deref and could never fire.
