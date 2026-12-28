# AGENTS.md — `src/util/hostfile`

Orientation for AI agents and human contributors working in
`src/util/hostfile/`. This is a map, not the rulebook: the authoritative
guidance lives in the top-level [`AGENTS.md`](../../../AGENTS.md), under
[`docs/`](../../../docs/), and in [`src/util/AGENTS.md`](../AGENTS.md). When
this file and those disagree, **the docs win** — and please fix this file.

---

## What lives here

The hostfile parser: `hostfile.c`, reading one line at a time through
[`src/util/textfile.h`](../textfile.h), and two entry points over it. A
hostfile is one node per line, optionally with keyword modifiers.

| Entry point | Used for | Behavior |
|-------------|----------|----------|
| `prte_util_add_hostfile_nodes()` | building an allocation (`prte --hostfile`, `--add-hostfile`) | Adds every named node to the caller's list, merging duplicates and dropping the excluded ones. |
| `prte_util_filter_hostfile_nodes()` | selecting for a job (`prun --hostfile`) | Removes from the caller's list every node the hostfile does not name, and caps the ones it keeps (see below). Returns `PRTE_ERR_TAKE_NEXT_OPTION` if the hostfile was empty, and refuses a hostfile naming a node the allocation does not have. |

There is no lexer any more. `prte_textfile_next()` hands back one logical
line, already stripped of comments and split into fields with `=` always a
field of its own, and this file decides what the fields mean: field 0 is the
host entry, and the rest are `<key> = <value>` groups looked up in one
keyword table. The four name *types* the scanner used to distinguish —
string, hostname, IPv4, IPv6 — were never once told apart by this file or by
the rankfile parser, both of which funnelled all four into the same branch;
what replaces them is `valid_nodename()`, which asks only whether the field
is made of characters a name may contain.

---

## Syntax the parser accepts

```
# comment                    // also a comment, and /* block */ comments
hostname                                 one slot
hostname slots=4                         explicit count (also cpu=, count=)
hostname slots=4 max_slots=8             also slots-max=, max-slots=, cpu_max=
user@hostname, username=...             REFUSED: no host may name an account
hostname port=2222                       ssh port
^hostname                                EXCLUDE this node
192.168.1.10   /  fe80::1                IPv4 and IPv6
+n3                                      relative: the 3rd node of the allocation
+e   /  +e:2                             relative: all / N currently-empty nodes
rank 0=hostname                           rankfile form (the rank is ignored here)
```

The `^` exclusion is easy to break and was in fact broken for a long time.
Under the old scanner the `^` was allowed only inside the *optional* `user@`
group, and the `@` makes that group mandatory, so a bare `^host` line never
matched the hostname rule at all — it fell through to the catch-all and the
**whole hostfile** was rejected as a parse error. `hostfile_parse_line()` had
always known how to strip the `^` and move the node to the exclude list; it
simply never saw one. `valid_nodename()` now takes a leading `^` on any name,
which is the shape that regex could not express in one rule. Keep the swarm
case that reads a hostfile with a `^` line.

**No entry may name an account to reach the host as.** `user@host` and the
`username=` keys used to record `PRTE_NODE_USERNAME`, which `plm/ssh` put on
the launch agent's command line, so the daemon there ran as a user other
than the DVM's. The DVM runs no daemon as another user, so
`hostfile_parse_host()` refuses any entry with an `@` in it - plain, `^`
excluded, or the host of a `rank N=` line - and `HKEY_USERNAME` refuses the
keys, both with the `user-host` topic, naming file and line. Refused, not
dropped: dropping the account would reach the host as our own user, which
is not what the file asked for.

## An exclusion-only hostfile is a selection, not an empty file

`prte_util_filter_hostfile_nodes()` answers `PRTE_ERR_TAKE_NEXT_OPTION` for
a hostfile that names nothing, and its caller treats that as "no filter". A
file of nothing but `^host` lines also names nothing positively, and used to
get the same answer — so `prun --hostfile` with `^nodeA` in it mapped the job
across every node, `nodeA` included, and leaked the exclude list. It now
selects every node on the caller's list except the excluded ones (with
`remove`, the others are released; without, the survivors are marked
`PRTE_NODE_FLAG_MAPPED`). Where a file names nodes *and* excludes some, an
exclusion only takes a node back out of what the file named — which is why
the two cases are handled apart.

`PRTE_ERR_TAKE_NEXT_OPTION` is therefore only "the file was empty", and
`prte_rmaps_base_filter_nodes()` must go on to the `-host` filter when it
gets one. It used to return it straight away, logging it as a `PRTE ERROR`
on the way, and the `-host` given beside an empty hostfile was never applied.

**A job that gives `--host` as well uses
`prte_util_filter_hostfile_nodes_some()`.** The host list picks among the
file's nodes, and an allocation built for that job holds only the hosts in
the list, so the file's other entries are not on the caller's list and must
not be refused. A file none of whose nodes is on the list still is, and a
`--host` that is not in the file is refused by the dash-host filter.

## What the goldens are for

`test/unit/util/test_hostfile_corpus.c` pairs 78 hostfile bodies with a
canonical rendering of what parsing each one produces — every field the
parser can set on a node, plus the return code. It exists because this parser
was rewritten from a scanner to a line reader, and a rewrite of that size can
only be done honestly against a written-down "before". Seven goldens changed
in that rewrite and each is argued in the commit that changed it; the rest
reproduce exactly.

That makes it the right place to add a case for anything you change here, and
the wrong place to quietly re-baseline. A golden that moves is a decision.

---

## Every refusal names the file and the line, and says so only once

A hostfile is user input, and every way of getting it wrong has to come back
as a `prte_show_help()` message out of `help-hostfile.txt` carrying
`cur_hostfile_name` and `cur_hostfile_line`. Two failures did not:

- A value with an `@` in it - which once meant an account, and a malformed
  one (a second `@`, or nothing on one side). It used to print `WARNING:
  Unhandled user@host-combination` through `pmix_output` at two sites (the
  plain host entry and the `rank N=<host>` form), naming neither the file
  nor the line. Both sites now go through `hostfile_parse_host()` and the
  `user-host` topic, which refuses any `@`. Before that, while the split
  was done with `PMIx_Argv_split()`, which drops empty fields, `someone@`
  was a node named `someone` — added to the allocation for a launcher to try
  to reach — and `@hostA` and `someone@@hostA` were accepted as `hostA`.
- A `rank N` whose `=` never arrives. The loop that skips to the `=` runs to
  the end of the file, and the `done` arm returned a bare error with no
  message at all.

The other half of "says so only once": a path that has already shown help
must return **`PRTE_ERR_SILENT`**, not `PRTE_ERROR`. `PRTE_ERROR_LOG()`
drops `PRTE_ERR_SILENT` and prints everything else, and the callers
(`prte_ras_base_allocate`, `prte_rmaps_base_filter_nodes`) log whatever they
are handed — so a `PRTE_ERROR` return put `PRTE ERROR: Error in file
ras_base_allocate.c at line 408` above the user's own diagnostic, pointing
at our source for their typo. The default hostfile, asked for by name and
missing, returned `PRTE_ERR_NOT_FOUND` after its message for the same
effect; it is silent now too.

A read that fails part way is refused the same way (`read-error`), not taken
for the end of the file: `prte_textfile_next()` returns NULL for both, and
`hostfile_parse()` checks `tf.failed` after its loop. A hostfile on a network
file system that stopped answering was otherwise an allocation of the nodes
that happened to arrive.

---

## The parser state is process-global

The open file and its line counter now live in a `prte_textfile_t` on
`hostfile_parse()`'s stack, which is what removed most of this section: there
is no shared `FILE*`, no shared scanner buffer, and no line counter to forget
to reset. What is left global is `cur_hostfile_name` and `cur_hostfile_line`,
file-scope statics the error helpers read so that every message can name the
file and the line without every call site passing them. Consequences:

- **Close on every exit path**, not just the clean one — route every exit
  through `cleanup:`. The error paths used to `goto` straight past
  `fclose()` and `prte_util_hostfile_lex_destroy()`, leaking a descriptor
  per failed parse and leaving the scanner buffer live for the next one.
  `prte_textfile_close()` is safe on a file that was never opened, which is
  what lets the error paths all go through one label.
- The parser is **not reentrant** and must not be called from two threads.
  Everything that calls it runs on the PRRTE progress thread.
- A line the parser does not understand must set an error return. It used to
  call `pmix_show_help()` and then fall out of the loop with whatever `rc`
  the previous line left behind — reporting a parse error and returning
  success.

---

## Slot counts, and what "given" means

`PRTE_NODE_FLAG_SLOTS_GIVEN` is the difference between "this node has 4 slots
because the user said so" and "this node has 4 slots because that is what we
found on it". It matters in three places here:

- A name repeated on several lines **increments** the count and sets the flag —
  that is the "one line per slot" form.
- `slots=` **sets** the count and sets the flag, and a second `slots=` for the
  same node is an error (`slots-given`), not a silent overwrite.
- The relative forms (`+n<K>`, `+e[:N]`) are **placeholders**: they name a node
  without saying anything about its size. A placeholder's `slots` is the
  constructor's zero, so anything reading it has to check the flag before
  treating it as a subdivision request — otherwise every node a bare `+n0` or
  `+e` resolved to would be capped to zero slots.
- In the filter, a count means the same thing whether the entry named its
  node outright or by position: `hostfile_cap_for_job()` applies it to a node
  selected by name, by `+n<K>`, and to each node `+e` takes. The positional
  forms used to have their `slots=` parsed and then dropped.

"Empty", for `+e`, means `slots_inuse == 0` — not `num_procs == 0`, which is
the count the mapper is still *building* for the job being mapped. The
dash-host parser uses the same definition; keep them the same.

---

## Relative node syntax indexes the ALLOCATION, not the pool

`+n<K>` means "the K'th node of the allocation, counting from zero". The head
node always occupies `prte_node_pool` slot 0, so when it is **not** part of
the allocation the pool is offset by one and the index has to be adjusted:

```c
if (!prte_hnp_is_allocated) {
    nodeidx++;
}
```

Both places that resolve `+n<K>` — here and dash-host's `parse_dash_host()` —
must make the same adjustment, or the same index means a different node
depending on which one the user typed it at.

In the filter, a `+n<K>` whose node is not on the caller's list is refused
with `hostfile:extra-node-not-found`, exactly as a node named outright is.
It used to be skipped without a word, so a file of `+n1` and `+n2` mapped a
job onto one node when the other was not available to it.

---

## A `slots=` that selects is a cap on the *job*, and it must be given back

`prte_util_filter_hostfile_nodes()` does more than select: a `slots=` count
smaller than the node's own replaces it, which is how a user subdivides an
allocation somebody else built. The nodes on the caller's list are the node
**pool's own objects**, so that write is to the DVM's idea of the node, and
what the hostfile stated is only what *this job* may take there — exactly what
a `-host node:N` states, and the opposite of `--add-hostfile`, which is how an
allocation is changed.

So the count has to come back. Record it with
`prte_rmaps_base_record_resize()` before writing, and
`prte_rmaps_base_restore_resized()` at `map_job`'s `cleanup` puts it back on
both outcomes of the map. Left unrecorded (issue #2698), one job's hostfile
shrank the node for every job the DVM ran afterwards — jobs that never named
the hostfile — and since the write only ever lowers the count, the allocation
could only shrink, with nothing short of restarting the DVM to undo it.

**Only the `remove == true` caller may do this**, because that is the one
running inside `prte_rmaps_base_map_job()`, which restores what it recorded
before it returns. `prte_rmaps_base.resized_nodes` is a framework global, not
a per-job list, and a DVM maps one job while another is still forming its
daemons — so an entry made outside a map is one that some unrelated job's map
would put back. The other caller, `prte_plm_base_setup_virtual_machine()`, is
marking which nodes are to host a daemon: it never maps and reads no slot
count, so it has nothing to resize for.

---

## Ownership, and the `keep` list

`prte_util_filter_hostfile_nodes()` moves the caller's nodes onto a local
`keep` list and puts them back at the end so the result is in hostfile order.
Every early return therefore has to either restore or release that list —
those are the **caller's** nodes, and dropping them on the floor leaks node
objects. Route every exit through the single `cleanup:` label.

A list of nodes is torn down with `PMIX_LIST_DESTRUCT`, never
`PMIX_DESTRUCT`: the plain destructor releases none of the items. The filter
used the plain one on its parse-failure and empty-file returns, which leaked
every node read before a bad line, once per job. Every refusal inside its
resolution loop also leaked the entry being resolved, which has already been
taken off `newnodes`; `cleanup:` releases it now.

The same applies to walking a list while removing from it: save the successor
*before* releasing the item.

---

## Testing

- `test/unit/rmaps/test_resize.c` (`test_hostfile_cap`) covers the section
  above: that the cap applies and is recorded when selecting for a map, that
  it is restored, that VM-setup marking leaves the node alone, that a
  count *larger* than the node changes nothing, that `+n<K> slots=` and
  `+e slots=` cap what they select, that an empty hostfile does not stop a
  `-host` beside it from filtering, and every relative form the filter
  resolves — either case of the letter, an index past the pool or too large
  for an int, a bad letter, and an `+e:N` asking for more nodes than there
  are. It lives under `rmaps` because the record/restore list is a framework
  global that needs the framework opened.
- `test/unit/util/test_hostfile_corpus.c` is the golden corpus described
  above — 78 bodies against their parse results. Add a case there for
  anything you change.
- `test/unit/util/test_textfile.c` covers the line reader underneath it:
  where a line ends, where a comment does, and that there is no maximum line
  length.
- `test/unit/util/test_util.c` writes temporary hostfiles and parses them:
  slot counts, `max_slots`, comments, the `^` exclusion (including a duplicated
  excluded name), the refusal of a `user@host` entry and of a second `@` in both
  the plain and the `rank N=` form, a `rank` entry with no host, a malformed
  file, a good file parsed straight after a failed one, an exclusion-only
  filter both selecting and marking, and a missing default hostfile
  refused silently.
- `contrib/dockerswarm/run-tests.sh` `test_util` covers what a single node
  cannot: that a `^host` line removes *that* machine and no other, and that a
  failed parse does not poison the next one across a real launch.
- The offline mapper harness consumes what this produces; run
  `make -C test/offline check-offline` after changing slot accounting.
