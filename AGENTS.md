# AGENTS.md — Orientation for AI Coding Agents and Human Contributors

This document is an orientation guide for AI coding agents and their human operators working in the PRRTE code base.
This file is an *orientation map*, not the
full rulebook: the authoritative, human-maintained documentation lives
under [`docs/developers/`](docs/developers/) and
[`docs/contributing.rst`](docs/contributing.rst) (rendered at
<https://docs.prrte.org/>). When this file and those docs disagree,
**the docs win** — and please fix this file.

AI-assisted contributions are welcome. But PRRTE runs on the largest
supercomputers in the world and across a huge range of operating
systems and hardware. It is also used by numerous research groups
looking at developments such as elastic environments. We want careful,
portable code — not plausible-looking code that solves one problem in
one environment or use-case at the expense of others. Hold yourself to
the same bar as a thoughtful human contributor.

> **Note on layout:** PRRTE and PMIx are developed together, and many
> contributors work in both trees.  This guide deliberately follows the
> same section order as the companion
> [PMIx `AGENTS.md`](https://github.com/openpmix/openpmix/blob/master/AGENTS.md)
> so that a rule you learned in one project sits in the same place in the
> other.

---

## GOLDEN RULE: a bug you find is a bug you fix — attribution is not the work

**Never answer a defect with who caused it.** Not "that is pre-existing", not
"that is not my change", not "that came from another project", not "that is
the harness". Whether a problem is yours, mine, a contributor's from four
years ago, or an upstream library's, changes exactly one thing — where the
fix gets written — and nothing else. It never determines *whether* the problem
gets fixed, and it is never the headline of a report.

This is a rule about how effort is spent. Time spent proving a fault belongs
to someone else buys the project nothing: the bug is still there afterwards,
and everyone involved is now poorer by the hours it took. The same hours
spent on the fault itself end with it gone. So when a test goes red, when a
run hangs, when something crashes — go at the mechanism, not the ownership.

What this rule requires in practice:

- **Root-cause it, then fix it.** Finding a defect creates the obligation to
  deal with it. Land the fix in the same effort where you can; where the fix
  genuinely belongs in another repository (PMIx, hwloc), write it there and
  say so plainly — that is routing, not attribution.
- **Report the mechanism, never the blame.** "A proc can be activated RUNNING
  after its terminate join completed, so the HNP never sees it die" is a
  report. "This is pre-existing, not from my change" is a deflection wearing
  a report's clothes. State what breaks, how it breaks, and what fixes it.
- **Provenance appears only where it does work.** In a commit message
  explaining what a change restores, in a regression test's comment naming the
  case that produced it, in a decision about which branch a fix lands on. If
  the sentence you are writing is arguing about *whose* fault it is, delete
  it.
- **Never weigh whether an unrelated defect is worth reporting because of
  where it came from.** Discovering a real bug in code you did not touch is a
  good outcome, not an inconvenience, and it does not become someone else's
  problem by virtue of its age.

There is exactly one legitimate use for the A/B test that separates "before my
change" from "after": deciding whether your change *introduced* a regression
you must then repair. That is a debugging technique, and its output is a fix.
The moment its output becomes an argument about ownership, it has stopped
being engineering.

---

## What is PRRTE?

PRRTE (PMIx Reference RunTime Environment) is an open-source, production
runtime system for launching and managing parallel jobs in HPC environments.
Unlike a library, PRRTE exposes no public API for callers — it is a
collection of executable tools that users invoke directly.  PRRTE acts as a
reference implementation of the PMIx-defined runtime services, and it relies
heavily on the PMIx project for its internal infrastructure: MCA
(Modular Component Architecture), utility routines, data structures, and
threading primitives.  Many PMIx symbols and headers PRRTE uses are internal
PMIx interfaces, **not** the PMIx public library API.

Source repository: https://github.com/openpmix/prrte
Documentation: https://docs.prrte.org/

---

## Terminology

Understanding PRRTE's vocabulary is essential before reading or modifying
code.

| Term | Meaning |
|------|---------|
| **DVM** | Distributed Virtual Machine — a persistent set of PRRTE daemons spread across an allocation, ready to launch jobs on demand. |
| **HNP** | Head Node Process — the `prte` process that acts as the DVM controller.  Also called the DVM master. |
| **prted** | PRRTE daemon — one instance runs on each node in the DVM and manages local processes. |
| **job** | A set of processes launched together under a single `prun` invocation.  Each job has a unique namespace. |
| **namespace** | A string that uniquely identifies a job within a DVM session (inherited from PMIx). |
| **rank** | A process's integer identifier within its namespace (global rank), within its node (node rank), or within the local set of processes on a node (local rank). |
| **app context** | A description of one executable to run: path, argv, environment, and process count.  A single `prun` may specify multiple app contexts. |
| **session** | The lifetime of a DVM — from `prte` startup through `pterm` shutdown. |
| **schizo** | The "personality" framework.  Schizo components translate between PRRTE's internal model and the command-line conventions of specific launchers (e.g., Open MPI's `mpirun`, SLURM's `srun`). |
| **MCA** | Modular Component Architecture — the plugin system, inherited from PMIx, that PRRTE uses for every swappable subsystem. |
| **framework** | An MCA abstraction layer that defines the interface for one functional area (e.g., `plm`, `rmaps`). |
| **component** | A plugin that implements a framework's interface for a specific environment or algorithm (e.g., `plm/slurm`). |
| **module** | The active instance of a component, returned after it wins selection. |

---

## User-Facing Tools

PRRTE provides no linkable library.  All user interaction is through
executables.

| Tool | Source | Purpose |
|------|--------|---------|
| `prte` | `src/tools/prte/` | Start a DVM (the HNP process).  Allocates and connects daemons across an allocation. |
| `prun` | `src/tools/prun/` | Submit and manage a job within a running DVM.  The everyday launch command. |
| `pterm` | `src/tools/pterm/` | Terminate a running DVM cleanly. |
| `prted` | `src/tools/prted/` | The per-node daemon, normally launched by the HNP — not invoked directly by users. |
| `prte_info` | `src/tools/prte_info/` | Query build configuration, list available MCA components, and display version information. |
| `pcc` | `src/tools/pcc/` | Compiler wrapper for applications that directly embed PMIx (not PRRTE — PRRTE has no linkable library). |

---

## Source Layout

```
src/
  tools/          # Executable entry points (prte, prun, pterm, prted, prte_info, pcc)
  mca/            # All MCA frameworks and their components
  runtime/        # Global state, init/finalize, job/node/proc data structures
  rml/            # Runtime Messaging Layer (point-to-point communication between daemons)
  grpcomm/        # DVM-wide collectives: broadcast (xcast), allgather/barrier (fence), PMIx groups
  util/           # Internal utilities (hostfile parsing, name formatting, attributes, ...)
  include/        # Internal header files (types.h, constants.h, ...)
  pmix/           # Thin shim connecting PRRTE to its PMIx dependency
  event/          # Libevent integration
  hwloc/          # hwloc integration (topology, binding)
```

The three central data structures — `prte_job_t`, `prte_node_t`, and
`prte_proc_t` — are defined in `src/runtime/prte_globals.h` and carry
all runtime state for a running job.  Code throughout the tree reaches
for these; understand them before touching launch, mapping, or error
handling paths.  [`src/runtime/AGENTS.md`](src/runtime/AGENTS.md) covers
the object model, who owns whom (several of those references are
deliberately *borrowed*, not counted), the three-stage init, and the
global registries.

Topology is the other thing code all over the tree reaches for.
[`src/hwloc/AGENTS.md`](src/hwloc/AGENTS.md) covers the hwloc integration:
why NUMA is counted through PRRTE's own wrappers rather than hwloc's, the
data PRRTE caches on hwloc `userdata` pointers, the binding-policy word,
and the fact that in the HNP almost every topology in play belongs to some
*other* machine.

Two small directories underpin everything above them.
[`src/event/AGENTS.md`](src/event/AGENTS.md) covers the event API — why
`prte_event_base` and `prte_sync_event_base` are deliberately the *same*
object, and why `prte_event_alloc()` must return zeroed storage.  PRRTE
builds against **Libevent only**; the libev alternative is gone, because
PRRTE shares an event base with PMIx and PMIx is Libevent-only.
[`src/include/AGENTS.md`](src/include/AGENTS.md) covers the constants and
the portability layer — in particular that the error codes must stay based
at `PMIX_EXTERNAL_ERR_BASE`, the range PMIx reserves for projects built on
it.

---

## MCA Frameworks

Every swappable PRRTE subsystem is an MCA framework.  The framework
directory contains a `base/` subdirectory (selection, default behaviors,
utility stubs) and one or more component subdirectories.

| Framework | Location | Responsibility |
|-----------|----------|----------------|
| `ess` | `src/mca/ess/` | Environment-Specific Services — init/finalize for each process role (HNP, daemon, tool). |
| `plm` | `src/mca/plm/` | Process Launch Manager — spawns prted daemons across the system. Components: `ssh`, `slurm`, `tm`, `lsf`, `pals`. |
| `ras` | `src/mca/ras/` | Resource Allocation Subsystem — discovers nodes and slots. Components: `slurm`, `pbs`, `lsf`, `flux`, `gridengine`, `hosts`. |
| `rmaps` | `src/mca/rmaps/` | Resource Mapping — assigns processes to nodes/slots. Components: `round_robin`, `ppr`, `rank_file`, `seq`. |
| `odls` | `src/mca/odls/` | PRRTE Daemon Local Launch Subsystem — the per-node daemon (prted) forks/execs application processes. |
| `iof` | `src/mca/iof/` | I/O Forwarding — routes stdout/stderr/stdin between daemons and the HNP. |
| `errmgr` | `src/mca/errmgr/` | Error Manager — handles process faults, abnormal exits, and propagation of errors. |
| `state` | `src/mca/state/` | State Machine — drives the DVM and job lifecycle through defined states/transitions. |
| `schizo` | `src/mca/schizo/` | Personality layer — parses CLI options and environment for specific launcher personalities (prte, ompi). |
| `filem` | `src/mca/filem/` | File Management — pre-positions files across nodes before launch. |
| `prtereachable` | `src/mca/prtereachable/` | Reachability — determines which network interfaces can reach each node. |
| `prtebacktrace` | `src/mca/prtebacktrace/` | Backtrace support for crash diagnostics. |
| `prteinstalldirs` | `src/mca/prteinstalldirs/` | Installation directory queries. |

### MCA component structure

Each component directory must contain:
- `<component>.h` — component struct (`prte_<fw>_<name>_component_t`)
- `<component>.c` — component registration, open, query, close
- `<name>_module.c` (or similar) — module implementation
- `Makefile.am`

The component's `query` function returns a priority; the highest-priority
component that successfully opens wins selection.

### Framework interface versions

A framework states the version of the interface its components are built
against, and PMIx's `pmix_mca_base_components_open()` refuses a component
that does not match. That matters because components are run-time
loadable: an installed plugin older than the library loading it is what
any partial upgrade produces, and it presents whatever module struct its
header had at the time.

**The numbers live in one place: the framework's own header.** Three
macros — `PRTE_MCA_<name>_MAJOR_VERSION`, `_MINOR_VERSION`,
`_RELEASE_VERSION` — feed both the component stamp and the framework
declaration, which reach them by pasting the framework's name through
`PRTE_MCA_FW_VER()` in [`src/pmix/pmix-internal.h`](src/pmix/pmix-internal.h):

```c
/* in plm.h */
#define PRTE_MCA_plm_MAJOR_VERSION   2
#define PRTE_MCA_plm_MINOR_VERSION   0
#define PRTE_MCA_plm_RELEASE_VERSION 0

/* in each plm component */
    PRTE_MCA_BASE_VERSION(plm),

/* in plm_base_frame.c */
PRTE_MCA_BASE_FRAMEWORK_DECLARE(plm, NULL, ...);
```

Neither side restates the numbers, so bumping an interface is one edit in
one header. **Bump it whenever you change `prte_<fw>_base_module_t` in a
way a component built against the previous version would not survive** —
adding an entry point is the usual case, since an older component leaves
it NULL and the caller has no reason to expect that.

The framework name is a **bare token, lower case, and must be the
framework's directory name**: the same token is stringified into the
component struct and pasted into the macro names, so `plm` and not
`"plm"` or `PLM`. (This is why `prtebacktrace` components now stamp
`prtebacktrace` where they used to say `backtrace` — the old spelling did
not match the framework, which would have put any MCA parameter they
registered under the wrong prefix.)

PRRTE keeps its own `PRTE_MCA_BASE_VERSION` / `PRTE_MCA_BASE_FRAMEWORK_DECLARE`
rather than using PMIx's because PMIx's stamp the project as `"pmix"`
with PMIx's version numbers; these say `"prte"` with PRRTE's. Everything
below that level is PMIx's code.

---

## PRRTE's Relationship with PMIx

PRRTE depends on PMIx (minimum version `7.0.0`) and uses PMIx internals
extensively.  This is not the same as calling the PMIx public library API.

**What PRRTE takes from PMIx:**

- **MCA infrastructure** (`src/mca/base/`, `src/mca/mca.h`) — the entire
  plugin/component system is PMIx's code, not PRRTE's.
- **Data structures and classes** — `pmix_list_t`, `pmix_pointer_array_t`,
  `pmix_hash_table_t`, `pmix_ring_buffer_t`, `pmix_value_array_t`.
- **Threading primitives** — `pmix_mutex_t`, `pmix_condition_t`,
  `pmix_threads_*`.
- **Utility functions** — `pmix_argv_*`, `pmix_environ_*`,
  `pmix_output_*`, `pmix_cmd_line_*`.
- **Event loop** — PMIx's libevent integration and progress threads.
- **Data packing/unpacking** — PMIx's buffer and bfrops subsystem.

Include paths for these symbols come from PMIx's installed headers (found
via `pkg-config` or `--with-pmix=`).  The shim at `src/pmix/pmix-internal.h`
and `src/pmix/pmix.c` is PRRTE's integration point — consult it before
reaching for PMIx symbols elsewhere.
[`src/pmix/AGENTS.md`](src/pmix/AGENTS.md) covers it, and in particular the
one rule that governs every crossing of this boundary: **PRRTE's codes and
PMIx's are different numbering schemes**, so convert at the boundary with
`prte_pmix_convert_rc()` / `prte_pmix_convert_status()`, and never spell a
proc state as a bare integer.

PRRTE's *error codes* are now based at `PMIX_EXTERNAL_ERR_BASE`, the range
PMIx reserves for projects layered on it, so an unconverted one at least
lands somewhere PMIx will never assign.  That was not true until recently —
46 PRRTE codes had the value of a live PMIx status meaning something else —
and it is still **not** true of the *proc and job states*, which share PMIx's
numbering by design.  Convert; do not rely on a bad value looking wrong.

### Check capability flags

PRRTE uses the `AC_PREPROC_IFELSE` idiom in its configure script to test for PMIx capability flags at build time.  PRRTE's `config/prte_setup_pmix.m4` defines a helper macro `PRTE_CHECK_PMIX_CAP` that reduces the check to:

```m4
PRTE_CHECK_PMIX_CAP([MY_NEW_FEATURE],
    [action if supported],
    [action if not supported])
```

The macro succeeds when `PMIX_CAP_MY_NEW_FEATURE` is defined in the installed `pmix_version.h`; it fails (and triggers the third argument) when the definition is absent, meaning the running PMIx predates the feature.

Code requiring a specific PMIx feature that is covered by a capability flag must be protected by an appropriate `#if FOO` clause.

---

## Coding Rules

These rules apply to **all** PRRTE C source files without exception.

### Mandatory header order

`prte_config.h` **must be the first `#include`** in every `.c` file.
Nothing comes before it — not system headers, not other PRRTE headers.

```c
#include "prte_config.h"

#include <stdio.h>          /* system headers follow */
...
#include "src/util/name_fns.h"  /* then PRRTE/PMIx headers */
```

### Symbol prefixes

| Scope | Prefix |
|-------|--------|
| Exported (tools, public data) | `PRTE_` (macros) / `prte_` (functions, types) |
| Internal only | `prte_` with no `PRTE_EXPORT` annotation |
| MCA component | `prte_<framework>_<component>_` |

Do not use `PMIX_` or `pmix_` prefixes for new PRRTE symbols.

Use `PRTE_EXPORT` to annotate symbols that must be visible outside the
compilation unit that defines them (for example, functions a tool or
another framework calls).  Leave purely internal symbols unannotated —
do not mark them `PRTE_EXPORT`.

### New files need the standard copyright/license header.

Copy the multi-institution BSD header block — including the `$COPYRIGHT$` and
`$HEADER$` tokens — from a neighboring file. If you substantially
change an existing file, add your copyright line to its block.

### `#define` logical macros to `0` or `1`; never `#undef` them.

Test with `#if FOO`, not `#ifdef FOO`, so a misspelling is a compiler
error, not a silent false.

### Constant-on-left comparisons

Always put the constant or NULL on the left side of an equality test:

```c
if (NULL == ptr)    /* correct */
if (ptr == NULL)    /* wrong — easy to mistype as assignment */

if (PRTE_SUCCESS == rc)   /* correct */
```

### Always brace blocks

Use `{ }` around every conditional or loop body, even single-line ones.

### Indentation

4 spaces, never tab characters.

### Spacing on conditional statements

Use a space to separate the condition from the surrounding keywords —
write `if (condition) {`, not `if(condition){`.  When a condition spans
multiple lines, put the combining operator at the end of the preceding
line:

```c
if (condition1 ||
    condition2) {
```

### Stay compiler-warning-free

PRRTE strives to build with zero compiler warnings. Do not introduce
code that adds new warnings. `--enable-devel-check` is implied when
building from a git repo with `--enable-debug`; it instructs the compiler
to treat all warnings as errors and enables maximum warning coverage
(e.g., unused variables). CI runs with this setting, so your code must
be warning-free before submitting.

### No hand-editing of generated files

Do not modify files produced by autotools (`configure`, `Makefile.in`, etc.), pre-rendered documentation, or third-party vendored code. Edit the source code instead.

### Update `.gitignore` for build products you introduce

If your change adds a new source file, component, or generated artifact
that the build produces something new from — a new executable or test
binary, a newly generated source/header, an object or library in a
directory that did not have one before — add the resulting build product
to the appropriate `.gitignore` so it does not show up as an untracked
file.  Never commit the build product itself; ignore it.  Check
`git status` after a clean build to confirm no generated file you created
is left untracked, and match the nearest existing `.gitignore` pattern
style (many component directories carry their own `.gitignore`).

### `show_help` content is generated, and a git clone regenerates it

The `show_help` messages are embedded into the binary from a generated
source file, `src/util/prte_show_help_content.c`, produced by
`src/util/prte-convert-help.py` from the `help-*.txt` files scattered
across the tree.  In a git clone, configure enables a developer build
(`PRTE_DEVEL_BUILD`) in which the converter runs on every `make`, so an
add, delete, or modification of `show_help` content — including a
brand-new `help-*.txt` file — is picked up by a plain `make`.  The
converter rewrites the file only when its content changes, so an
untouched tree does not recompile.  Never edit or commit the generated
file.

A tarball ships the generated file and does not regenerate it.  If you
change help text in an unpacked tarball, delete it and rebuild:

```sh
rm src/util/prte_show_help_content.c
make
```

The same converter also **cross-checks each tool's help file against that
tool's `schizo` command-line option table** and fails the build when they
disagree — a help file that documents an option the parser rejects, or a
help topic for an option the tool does not accept.  Because a tarball
build does not re-run the generation rule, that check also runs on every
`make check`.  If you add or remove a
command-line option, expect to touch both the option table and the
matching `help-*.txt`; run the check directly with:

```sh
python3 src/util/prte-convert-help.py --root . --check-only \
    --cppflags="$(pkg-config --cflags-only-I pmix)"
```

The same run checks the calls against the help files, in both directions:
every topic in a help file must be shown by some call, and every topic a
call names in one of PRRTE's help files must exist there - a missing one
does not fail, it prints PMIx's "couldn't find that topic" placeholder in
place of the diagnostic. So adding a call means adding its topic, and
removing the last call to a topic means removing the topic.

The check also counts arguments: every `prte_show_help()` or
`pmix_show_help()` call whose file and topic are string literals must pass
exactly as many arguments as the topic has `printf` conversions. The topic
text *is* the format string, so the compiler never sees it, and a call that
passes too few reads whatever happens to be on the stack - with a `%s`
among them, it dereferences it. When you change a topic's conversions,
change every call that shows it.

### Mixed-version DVMs are strictly forbidden

Every process in a DVM comes from the same build. There is no version
negotiation, no compatibility window, and no supported way to mix a `prte`
of one version with a `prted` or `prun` of another.

That is a rule for users (see
[`docs/versions.rst`](docs/versions.rst)), and for you it is a *licence*:
the messages daemons exchange carry no format version and no
self-description, so you may add, remove or retype a packed field **provided
you change the packer and the unpacker together, in the same commit**. You do
not have to keep an old field for compatibility, and you must not invent a
version byte to avoid changing both sides. See
[`src/runtime/data_type_support/AGENTS.md`](src/runtime/data_type_support/AGENTS.md).

Nothing catches a half-done change: a type of the same width silently yields
wrong values, and a different width desynchronizes the rest of the buffer.

### Unique numeric values for status and state codes

Error constants, job states, and process states are hand-assigned
numeric values, and every value must be **unique** within its family — a
duplicate silently makes two distinct codes compare equal and is a
miserable bug to track down.

- Error/return codes live in [`src/include/constants.h`](src/include/constants.h),
  numbered as offsets from `PRTE_ERR_BASE` — which **must** stay defined as
  `PMIX_EXTERNAL_ERR_BASE`, the range PMIx reserves for projects built on
  it.  See [`src/include/AGENTS.md`](src/include/AGENTS.md).
- Job and process states live in
  [`src/mca/plm/plm_types.h`](src/mca/plm/plm_types.h), numbered as
  offsets from `PRTE_JOB_STATE_ERROR` and `PRTE_PROC_STATE_ERROR` (note
  the sequences already skip some offsets — do not reuse a skipped one
  assuming it is free).

When adding a code, append it at the end of its list with the next
unused offset, and grep the relevant header to confirm no existing entry
already claims that value.

### Error handling

Functions that can fail return `int`.  Check every return value.  Use
`PRTE_ERROR_LOG(rc)` to record unexpected errors.  Use
`PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_*)` to trigger state
transitions rather than handling errors inline in launch paths.

### Memory management

Use `PMIX_NEW` / `PMIX_RELEASE` (PMIx's reference-counted object system)
for all PRRTE objects that embed `pmix_object_t`.  Raw allocations use
`malloc`/`free` directly — avoid `PMIX_MALLOC`/`PMIX_FREE` for plain
buffers unless interfacing with PMIx routines that require it.

### C standard

PRRTE targets C11.  Do not add `-Wno-*` flags to suppress warnings —
fix the underlying issue.  C++-style `//` comments are allowed and
preferred.

### Use the `__prte_attribute_*__` macros for compiler attributes.

[`src/include/prte_config_bottom.h`](src/include/prte_config_bottom.h),
pulled in transitively by `prte_config.h`, defines portable wrappers —
`__prte_attribute_unused__`, `__prte_attribute_noreturn__`,
`__prte_attribute_format__`, `__prte_attribute_deprecated__`, and many
more — that expand to the appropriate `__attribute__((...))` on
compilers that support it and to nothing elsewhere. Reach for these
(for example, to mark an unused function parameter) rather than writing
a bare `__attribute__` or leaving a warning unaddressed.

---

## Build & Test Procedures

PRRTE uses GNU Autotools.  The generated `configure` script is **not** in
the git repository; it is produced by running:

```sh
./autogen.pl
```

This must be re-run whenever `configure.ac` or any `*.m4` file under
`config/` is modified or added.  Editing a `Makefile.am` does **not** require the
full `autogen.pl` + `./configure` cycle — PRRTE builds in maintainer
mode, so a plain `make` regenerates the affected `Makefile[.in]` files and
completes the build.  After `autogen.pl`, build **out of tree** (see the
golden rule below):

```sh
mkdir build && cd build
../configure [options]
make -j$(nproc)
make install
```

Common configure options:

| Option | Purpose |
|--------|---------|
| `--with-pmix=<path>` | Path to PMIx installation (required if not in default search path) |
| `--with-hwloc=<path>` | Path to hwloc installation |
| `--with-libevent=<path>` | Path to libevent installation |
| `--with-slurm` | Enable SLURM support |
| `--with-lsf=<path>` | Enable LSF support |
| `--with-pbs=<path>` | Enable PBS support: `ras/pbs` and `plm/tm`. The path is where PBS is installed (default: the default search paths), and `--with-pbs-libdir=<path>` says where `libpbs` is if not in its `lib` or `lib64`. Not finding `tm.h` and `libpbs` is a configure **error**. Only the libexec helper `prte_tm_spawn` links `libpbs` - see [`src/mca/plm/tm/AGENTS.md`](src/mca/plm/tm/AGENTS.md). |
| `--with-flux=<dir>` | Enable Flux support |
| `--enable-slurm-extensions` | Force `ras/slurm`'s elastic allocation extensions — the PMIx allocation extend/release/cancel surface and the `scontrol show job --json` parser — on or off. They need jansson and **SLURM 24.05 or later** (the release whose JSON schema the parser reads), and configure decides by asking the SLURM it can find. Where there is no SLURM to ask — a build node, a container — the default is *on*, so a build that has always had them keeps them; use `--disable-slurm-extensions` to gate them off when you know the target's SLURM is older. See [`src/mca/ras/slurm/AGENTS.md`](src/mca/ras/slurm/AGENTS.md). |
| `--enable-debug` | Build with debug symbols and extra assertions |
| `--enable-devel-check` | Enable strict compiler warnings (treat warnings as errors); on by default when `--enable-debug` is used in a git repo build |
| `--enable-testbuild-launchers` | **Compile-only.** Build the `plm`/`ras`/`ess` components that an ordinary developer machine cannot, so they are compiled somewhere. Two shapes: the `plm`/`ras` launchers that need third-party headers (LSF, Flux, jansson) are built against declaration-only stubs, and must be run-time loadable plugins (the default `--enable-mca-dso` list) because a stub's unresolved symbols only fail to `dlopen`, whereas in `libprrte` they break the link of every tool. `ess/lsf` and `ess/pals` need no stubs and link nothing — their entire dependency on that RM is a `getenv` — so they build straight into `libprrte`; the gate is all that was keeping them from being compiled, which is exactly why they had drifted into not compiling at all. Such a tree builds and runs, but the stubbed components can do no actual work; don't install one over a good installation. See [`src/mca/ras/AGENTS.md`](src/mca/ras/AGENTS.md). |

Version requirements: PMIx ≥ 7.0.0, hwloc ≥ 2.1.0, libevent ≥ 2.0.21.
The PMIx floor is `pmix_min_version` in [`VERSION`](VERSION), and it is
enforced twice — `configure` refuses an older library, and the daemon
re-checks `PMIX_VERSION_NUMERIC` against `PRTE_PMIX_MINIMUM_VERSION` at
startup.  So a PMIx capability flag introduced in the 7.0 development
series tells you nothing a PRRTE build can act on: every PMIx that gets
this far defines it.  The `PRTE_CHECK_PMIX_CAP` machinery below is for
flags that genuinely straddle a supported range, not for recording which
PMIx commit added a feature.

### GOLDEN RULE: build with `make` from the top of your build tree — never try to short-circuit the build

Do not waste effort trying to compile a single `.c` file by hand or
otherwise short-circuit the build system (invoking the compiler
directly, replaying a compile command, building one object in
isolation).  Just go to the top of your build tree and run
`make -j$(nproc)` — it is quick, it only rebuilds what changed, and it
always builds what you need.

Running `make` from the top is what respects the generated headers and
the per-target compiler flags; building from deep inside a subdirectory
can miss a regenerated header and give you a misleading result.

If you configured with `--enable-mca-dso` (components built as separate
DSOs rather than statically linked into the tools), you can rebuild a
single component after editing it by running `make install` in that
component's build directory — you do not have to relink every tool.  In
the default static build, a component change requires a normal
top-level `make` so the tools are relinked.

### GOLDEN RULE: build out of tree — the source tree holds sources, not objects

**Do not run `./configure` or `make` at the repository root.**  Configure
from a separate build directory, and the source tree stays exactly what
its name says.  This is a rule, not a preference for tidiness — an
in-tree build actively costs you two things:

- **It is destroyed the moment you use the container harness.**
  [`contrib/dockerswarm/build.sh`](contrib/dockerswarm/) compiles your
  live tree out of tree, and automake sets `VPATH = srcdir`, so an
  incremental out-of-tree `make` will happily resolve an object target
  from a stale in-tree `src/**/*.lo` — and pick up the source tree's
  stale `prte_config.h` ahead of the one configure just wrote.  So
  `build.sh` distcleans any in-tree build it finds, every time.  Keeping
  one means every multi-node test run wipes it and costs you a full
  reconfigure and rebuild.  See
  [`contrib/dockerswarm/AGENTS.md`](contrib/dockerswarm/AGENTS.md),
  "When a distclean is actually needed", for why that cannot be
  narrowed.
- **It puts you in maintainer mode's way.**  A root-level `make` against
  stale timestamps can kick off the partial in-tree Autotools
  regeneration described in the next section, which frequently fails and
  leaves the tree unbuildable — recoverable only with the full
  `autogen.pl` + `configure` cycle.

Out of tree, neither happens, several builds coexist from one pristine
checkout (a debug build and a release build, or a macOS host build and a
Linux container build), and the tree is always ready to hand to the
harness:

```sh
./autogen.pl
mkdir -p build/debug && cd build/debug
../../configure --enable-debug [options]
make -j$(nproc)
make check
make -C test/offline check-offline
```

If you work with the container harness, its `build.sh` will set the host
side up for you — `./build.sh macos` builds into `vpath-macos/` and
installs into `vpath-macos/install`, and `make -C vpath-macos check` runs
the unit tests from there.

`vpath-*/` and `build/` are git-ignored.  Whatever you name your build
directory, keep it out of the source tree's way and never commit it.

### Modifying the configure / build system

Editing the build system means regenerating it — `make` alone can't, and
trying will wedge the tree.  If you change `configure.ac` or any
`config/*.m4` file (including the embedded oac/Autotools macros), the
change does not take effect until the build system is regenerated.  Do
not rely on a plain `make`: PRRTE builds in maintainer mode, so `make`
auto-triggers a partial in-tree Autotools regeneration that frequently
fails (e.g., unexpanded `OAC_*` macros, `config.status` errors) and can
leave the tree half-regenerated and unbuildable.  Instead, regenerate and
reconfigure explicitly:

```sh
./autogen.pl
cd <your build dir> && ../<path>/configure <same options as before>
make -j
```

Recover the original configure invocation options from the existing build
directory with `./config.status --config` (or read the header of
`config.log`).

Note this failure is not confined to build-system edits: a stale set of
timestamps is enough to make an ordinary `make` attempt the regeneration
and wedge on it.  An out-of-tree build (see the golden rule above) keeps
you clear of it, which is one of the reasons that rule exists.
This process is slow but mandatory after any build-system source change —
there is no safe shortcut.  As noted above, editing a `Makefile.am` alone
is the exception: a plain `make` regenerates the relevant `Makefile[.in]`
files and completes the build without the full cycle.

### Testing

PRRTE now ships real automated tests in addition to integration-level
launch testing.  Use the right layer for what you touched.

**Unit tests (`make check`).**  Self-contained unit tests live under
[`test/unit/`](test/unit/) and are wired into `make check` (for example,
`test/unit/rmaps/test_rmaps` exercises the mapper's policy parsing,
option resolution, rank assignment, node-availability accounting, and each
mapping component — `round_robin`, `ppr`, `seq`, `rank_file` — with no live
DVM).  Run them from the build tree:

```sh
make check
```

Add new unit tests here, under the framework they cover, and wire them
into the appropriate `Makefile.am` `TESTS =` list so `make check` picks
them up.  A new directory also needs a line in
[`config/prte_config_files.m4`](config/prte_config_files.m4) (which
means re-running `./autogen.pl` — see "Modifying the configure / build
system" above), a `SUBDIRS` entry in
[`test/unit/Makefile.am`](test/unit/Makefile.am), and the resulting test
binary added to `.gitignore`.

**Offline mapper harness (`make check-offline`).**  Mapping, ranking, and
binding behavior can be exercised without launching anything.
[`test/offline/run_offline_maps.py`](test/offline/) drives
`prterun --rtos donotlaunch --display map` over a matrix of `--map-by`,
`--rank-by`, and `--bind-to` directives crossed with the synthetic hwloc
topologies in [`test/topologies/`](test/topologies/), then checks each
printed map against invariants derived from the topology.  It is **not**
part of `make check` (it needs a freshly built `prterun` and runs well
over a thousand cases); run it on demand from a build tree:

```sh
make -C test/offline check-offline
```

Whenever you change the mapper, run this harness — it is the cheapest way
to catch a mapping regression.

**Integration testing.**  For launch, I/O forwarding, and lifecycle
changes, run an actual DVM:

```sh
prte --daemonize                    # start DVM
prun -n 4 hostname                  # basic launch smoke test
pterm                               # shut down DVM
```

**Multi-node testing on a real cluster.**  The multi-node suite is not a
container thing that happens to run in containers — it is a runtime test
suite, and `contrib/dockerswarm/run-tests.sh cluster` runs the *same*
cases on real nodes over `ssh`.  The cases speak in logical node names
(`node1`..`node10`) and reach them through a transport layer; only that
layer knows the difference.  Prepare a cluster with
[`contrib/dockerswarm/cluster-setup.sh`](contrib/dockerswarm/cluster-setup.sh)
and see [`docs/testing/cluster.rst`](docs/testing/cluster.rst):

```sh
cd contrib/dockerswarm
./cluster-setup.sh --prefix /shared/prrte     # helper clients + node checks
PRTE_CLUSTER_PREFIX=/shared/prrte \
PRTE_CLUSTER_NODES=cn01,cn02,cn03,cn04 ./run-tests.sh cluster
```

Anything your laptop cannot have — your interconnect, your file system,
your resource manager, your NUMA and GPUs, your scale — is only covered
here.  **A case added to that suite must go through the transport**
(`RUN`, `ON`, `ONT`, `EXEC_SH`, `EXEC_TOOL`, `COPY_IN`, `kill_stray`) and
never call `docker` directly, or it silently becomes container-only.

**Multi-node testing without a cluster.**  Use the container harness in
[`contrib/dockerswarm/`](contrib/dockerswarm/) — its
[`AGENTS.md`](contrib/dockerswarm/AGENTS.md) is the authoritative guide.
Its `build.sh` bind-mounts your live working tree into a builder
container and compiles it out-of-tree into a shared volume the ten
"node" containers read, so the swarm always runs your uncommitted
changes; `run-tests.sh` drives the multi-node suite (launch, IOF,
preload, mapping/ranking across nodes, elastic grow/shrink, relay).  Do
not invent an ad-hoc container flow — use the harness.

**Testing under a real SLURM.**  [`contrib/slurmswarm/`](contrib/slurmswarm/)
is the same harness with an actual SLURM installation in the ten
containers — a real `slurmctld`, ten `slurmd`s, real `salloc`/`srun`/
`sbatch`/`scancel` — so `ras/slurm` and `plm/slurm` can be exercised
against a scheduler that can say no.  It is the only place SLURM of any
kind runs -- the sibling harness has none, by design -- and so the only
place `plm/slurm` runs at all and the only place PRRTE's `scontrol show
job --json` parser meets SLURM's own output.  See its
[`AGENTS.md`](contrib/slurmswarm/AGENTS.md); note in particular that
`ras/slurm`'s JSON parser requires **SLURM 24.05 or newer**, which is why
that image builds SLURM from source rather than taking the distribution
package.  Everything that is not about the scheduler belongs in
`contrib/dockerswarm`, which is faster and needs no SLURM.

**Testing under a real PBS.**  [`contrib/pbsswarm/`](contrib/pbsswarm/) is
the same harness again with OpenPBS, built from source, in the ten
containers - a real `pbs_server`, ten `pbs_mom`s, real `qsub`/`qdel`,
`pbs_tmrsh` and the TM API - so `ras/pbs` and PBS daemon launch can be
exercised against PBS itself, including what PBS charges a job for
(`resources_used.cput`) and whether `qdel` takes the daemons down. See its
[`AGENTS.md`](contrib/pbsswarm/AGENTS.md). It is OpenPBS, not Altair's
commercial PBS Pro, so what is specific to that build still needs a PBS Pro
site.

For LSF integration, test within an actual allocation on the relevant
system.

**Never bend a test to accommodate a bug.** Do not weaken, skip, or
rewrite an existing test — and do not craft a new one — merely to make
buggy behavior pass.  Tests encode intended behavior: when one fails, the
default assumption is that the code is wrong, not the test.  If you find a
genuine bug in the code base, identify it, report it, and where
appropriate fix it — don't paper over it in the test suite.

### Did I break it? — verification checklist

Before you consider a change finished, work down this list; do the steps
that apply to what you touched:

1. **Clean, warning-free build.**  Configure with `--enable-debug` (which
   turns warnings into errors) and confirm the tree builds clean — pay
   special attention to conditionally-compiled paths (code behind a
   capability flag or an RM `--with-*` option) that your local build may
   not even be exercising.
2. **`make check`.**  The unit tests must pass.
3. **Offline mapper harness** (`make -C test/offline check-offline`) for
   any change to mapping, ranking, or binding.
4. **Live smoke test.**  Start a DVM, launch a small job, and shut it down
   (`prte --daemonize` → `prun -n 4 hostname` → `pterm`) for any change to
   launch, I/O forwarding, or the state machine.
5. **Docs build.**  For user-visible changes, update the RST under
   [`docs/`](docs/) and build the docs (`make` in `docs/` produces the
   Sphinx HTML) to confirm they render warning-free.
6. **Multi-node suite** (`contrib/dockerswarm/run-tests.sh linux`) for
   anything that only exists between daemons — launch, IOF, file staging,
   collectives, elastic resize, routing.
7. **Broaden when feasible.**  Where you can, repeat across environments
   and resource managers — PRRTE's whole reason for existing is
   portability across systems you may not have in front of you.  If you
   have real nodes, `run-tests.sh cluster` runs the same suite on them
   (`docs/testing/cluster.rst`); that is the only layer that can speak for
   your interconnect, file system and resource manager.

---

## Thread Safety & the Progress Thread

### Thread model

PRRTE is event-driven and single-threaded on the progress thread.  Use
the PRRTE event loop (`prte_event_base`) for deferred work.  Do not block on
the progress thread.

### GOLDEN RULE: thread-shift every PMIx callback and server-module upcall

All callback functions invoked by PMIx, and all PMIx server module
function upcalls, execute on the **PMIx** progress thread.  PRRTE
objects must never be accessed from that thread.  Every such callback
or upcall must therefore thread-shift into the PRRTE progress thread
(via the caddy pattern below, posting to `prte_event_base`) **before**
performing any operations — the function body that PMIx calls should do
nothing beyond capturing its arguments and posting the event.

This applies even to a callback that does nothing but complete a
blocking request: a `prte_pmix_lock_t` is a PRRTE object, so do **not**
call `PRTE_PMIX_WAKEUP_THREAD` (or touch the lock in any other way)
directly from the PMIx thread.  Capture the arguments, thread-shift,
and perform the wakeup in the handler running on the PRRTE progress
thread.  The bare-wakeup shortcut loses races: a waiter on the thread
that drives `prte_event_base` waits by re-checking `lock.active`
between `prte_event_loop(PRTE_EVLOOP_ONCE)` iterations rather than
blocking in the lock's condition variable, so a direct cross-thread
signal delivered while the loop is parked inside the event backend is
never observed and the process hangs (this was the cause of an
intermittent `prterun` spawn hang).  Posting the wakeup as an event
both wakes the event loop and serializes the flag update.  The
`prte_pmix_shifted_wakeup()` helper (declared in
[`src/pmix/pmix-internal.h`](src/pmix/pmix-internal.h)) packages this
pattern for completion callbacks whose only job is to record a status
(and optionally a message string) and wake a waiter.

The corollary on the waiting side: code that must block on the thread
that drives `prte_event_base` (for example, `prte()` itself while
waiting for a spawn to complete) must wait with the loop-driving idiom —

```c
while (prte_event_base_active && lock.active) {
    prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
}
```

— never with `PRTE_PMIX_WAIT_THREAD`, which would park the only thread
able to run the thread-shifted wakeup handler.

### Thread-shifting with caddies

A **caddy** is a short-lived heap object whose sole job is to carry a request's parameters across states within the progress thread.  Every caddy struct must contain at minimum:

| Field | Type | Purpose |
|-------|------|---------|
| ev | `pmix_event_t` | Required by Libevent to queue the caddy; **must be named `ev`** |
| lock | `prte_pmix_lock_t` | Thread synchronization (blocking operations wait on this; handlers wake it) |
| cbdata | `void *` | Opaque pointer passed through to the callback |
| callback pointer(s) | function pointer(s) | Cache the caller-supplied callback function(s) |

The pattern:

1. Allocate a caddy with `PMIX_NEW(caddy_type_t)`.
2. Assign the caddy's fields to point at the caller's parameters — **do not copy the data**.
3. Call `PRTE_PMIX_THREADSHIFT(cd, evbase, handler_fn)` to post the caddy to the progress thread's event queue.
4. The progress thread fires `handler_fn(cd)`, which performs the actual work.

Never read or write shared library state outside of the progress thread; do it only inside the handler that runs on the progress thread.
Do not allocate a caddy on the stack — it must outlive the function that creates it.

#### Blocking operations

When the caller must wait for the work to finish, embed a
`prte_pmix_lock_t` and block on it after the thread-shift.  The handler
wakes the caller by calling `PRTE_PMIX_WAKEUP_THREAD` on the same lock
before it returns:

```c
prte_pmix_lock_t lock;
PRTE_PMIX_CONSTRUCT_LOCK(&lock);
cd->lock = &lock;                                  /* caddy carries the lock */
PRTE_PMIX_THREADSHIFT(cd, prte_event_base, _do_the_work);
PRTE_PMIX_WAIT_THREAD(&lock);                      /* block until woken */
rc = lock.status;
PRTE_PMIX_DESTRUCT_LOCK(&lock);
```

The handler running on the progress thread does its work, records the
result in `lock->status`, and finishes with `PRTE_PMIX_WAKEUP_THREAD(cd->lock)`.

#### Non-blocking operations

When the caller supplies a callback and must not block, thread-shift and
return immediately:

```c
PRTE_PMIX_THREADSHIFT(cd, prte_event_base, _do_the_work);
return PRTE_SUCCESS;
```

Here the handler performs the work, invokes the caller's callback, and
releases the caddy with `PMIX_RELEASE(cd)` — there is **no**
`PRTE_PMIX_WAKEUP_THREAD` because no one is waiting on a lock.

### GOLDEN RULE: mark locally-originated event notifications `prte.notify.donotloop`

When PRRTE itself originates an event notification with
`PMIx_Notify_event` — a grow/shrink completion, a job-start or
ready-for-debug event, an allocation-timeout relay, a job-end, etc. —
add a `"prte.notify.donotloop"` boolean to the event's info array:

```c
PMIX_INFO_LOAD(&info[idx++], "prte.notify.donotloop", NULL, PMIX_BOOL);
```

PMIx loops any event it is handed back through this daemon's **own**
`notify_event` server upcall (`pmix_server_notify_event`) so the daemon
can propagate it to its peers. That upcall thread-shifts its work
(state activation, pack, xcast) onto `prte_event_base` and returns
`PMIX_SUCCESS`. So if you originate the event with the **blocking** form
of `PMIx_Notify_event` (a `NULL` completion callback, which waits on an
internal condition) **from the progress thread**, you deadlock the
process: the progress thread parks inside `PMIx_Notify_event` waiting for
a completion that can only be produced by the thread-shifted upcall
handler — which cannot run until the progress thread is free. The
`notify_event` upcall checks for the `prte.notify.donotloop` marker
**first** and, when present, returns `PMIX_OPERATION_SUCCEEDED`
synchronously without thread-shifting; the blocking call then completes
at once and PMIx still delivers the event to any locally-registered tool
or process. The marker also serves its original purpose of breaking the
xcast echo loop (an event broadcast to every daemon must not be
re-injected and re-broadcast when it arrives).

An event raised this way reaches only the clients of **this** daemon's PMIx
server. The process that asked for a job may be a client of any other, so an
event for it goes through `prte_pmix_server_notify_requester()`, which passes
it to the daemon that relayed the request. One for a process known only by
name goes through `prte_pmix_server_notify_any_node()`, which sends it to every
daemon. The marker is needed in both.
Omit the marker only when the event must be broadcast to every daemon — and
in that case never originate it with a blocking `PMIx_Notify_event` on the
progress thread (use the non-blocking form with a real completion callback
instead). Getting this wrong produces an intermittent, hard-to-trace hang:
the symptom is a wedged progress thread (`futex_wait_queue`, event base idle)
that stops servicing everything, including new `PMIx_tool_init` connections.

---

## Performance Considerations

PRRTE launches and manages jobs at extreme scale, so the daemon startup,
mapping, and collective paths are performance-sensitive.

- Do not add allocations, locks, or branches to hot paths (launch,
  mapping, RML message handling, collectives) without a measured
  justification.
- Guard verbose debug output and expensive assertions behind
  `#if PRTE_ENABLE_DEBUG` (or a framework verbosity check) so they cost
  nothing in a production build.
- Prefer an MCA parameter over a hard-coded constant for any value that
  might need tuning across different systems or scales.

---

## State Machines

PRRTE drives both the DVM lifecycle and individual job lifecycles through
explicit state machines defined in `src/mca/state/`.  Process and job
states are declared in `src/mca/state/state_types.h`.  When debugging
launch or termination problems, enable framework verbosity to trace
state transitions:

```sh
prte --prtemca state_base_verbose 5 ...   # trace job state transitions
prte --prtemca plm_base_verbose 5 ...     # trace daemon launch
prte --prtemca rmaps_base_verbose 5 ...   # trace process mapping
```

Key job states in order: `PRTE_JOB_STATE_INIT` →
`PRTE_JOB_STATE_ALLOCATE` → `PRTE_JOB_STATE_MAP` →
`PRTE_JOB_STATE_LAUNCH_DAEMONS` → `PRTE_JOB_STATE_RUNNING` →
`PRTE_JOB_STATE_TERMINATED`.

---

## Working in a shared repository

Don't assume you're the only agent (or person) using this clone.  In
particular, if you're working in a **git worktree**, other worktrees may
be active against the same underlying repository at the same time.  Avoid
repo-wide git commands that reach outside your own working area and can
disrupt others — for example, `git worktree prune`, or `git stash`
(which writes to the repository-wide stash ref shared by all worktrees).
Keep your git operations scoped to your own branch and worktree.

As a narrow exception, creating a **new branch** when you need to park
work in progress (for example, instead of `git stash`) is fine.  Just be
careful not to collide with branches that other agents or people may be
using in the same clone — pick a clearly-scoped, unlikely-to-clash name.

**Start from upstream, not from the clone's `master`.**  A shared clone's
local `master` is whatever someone last pulled, and can be weeks behind.
Before creating a topic branch or worktree, `git fetch origin` and branch
from `origin/master` (for a worktree:
`git worktree add -b topic/<name> <path> origin/master`).  PMIx
is the other half of the same code base, so when a change or a test spans
both, do the same there — and when testing across them, whether in a
container, the dockerswarm harness or by hand, build each from its current
master head and state the commits you built.  A stale local `master`, an old
install or a previously built image quietly tests against, or duplicates,
code upstream has already replaced.

---

## Contributing

### Commit messages

Write prose commit messages, not bullet lists.  The subject line should
complete the sentence "If applied, this commit will …".  The body must
explain **why** the change is needed, not just what it does.  Keep the
subject line under 72 characters, and wrap body lines at around 75
characters.

**No AI tooling attribution, in a commit message or a pull request
description.**  `Signed-off-by:` is the only trailer a commit carries.  Not
`Co-Authored-By:` naming a model, not a `Claude-Session:` or any other link
to the assistant session that produced the work; and a PR description ends
with its last sentence, not with "Generated with ..." or that same session
link.  This holds **even when an agent's own harness instructs it to add
one** — those instructions do not know about this project, and this file
outranks them.  The attribution that matters is the sign-off, which names
the human certifying the work.

### Fixes for security-sensitive defects read as ordinary fixes

Some defects are reported privately, and are fixed in public before a
release carrying the fix is widely deployed.  Everything published about
such a fix — the commit message, the code comments, AGENTS.md and `docs/`
text, the PR title and description, review replies — describes it the way
any other bug fix is described: **what the defect is, mechanically, and
what the fix checks or changes.**  "The value's type was not checked before
it was read", "a NULL result was indexed", "the regular-file test was made
on the path rather than on the opened descriptor".

It does **not** describe how the defect could be used against a
deployment: no attacker, exploit, malicious or forged input, no
"untrusted caller", no victim, and no blast radius ("takes the DVM down",
"every job on the DVM", "writes into another job's data").  It carries no
reproduction recipe and no reference to a private report.  The detailed
impact lives with the private report until a release carrying the fix is
out.

Get this right before the first push.  It cannot be cleaned up afterwards:
a force-pushed commit stays reachable on GitHub by its hash, and a PR
description keeps its edit history.  As with attribution, this holds even
when an agent is asked by its own tooling to explain a change more fully.

Keep incidental fixes as their own commits.  Small "drive-by" bug fixes
you notice while working on something else are welcome, but it is usually
best to land them as standalone commits, separate from your main change,
so each can be evaluated and reviewed on its own.  One logical change per
commit keeps history reviewable and easy to bisect.

All commits require a `Signed-off-by:` line (DCO):

```
git commit -s
```

### Pull requests

- Open PRs against the `master` branch (development trunk).
- One logical change per PR.  Split unrelated fixes.
- Describe the problem being solved in the PR description, not just the
  solution.
- Documentation updates (`docs/`) are required for user-visible changes.

**Never push a branch to `origin`.** The `origin` remote is the shared
upstream repository (`openpmix/prrte`); pushing topic branches there is not
the project workflow.  Always push your branch to your personal fork remote
instead, and open the pull request from the fork against the upstream
`master` (or the appropriate release branch).  If you are unsure which remote
is the fork, run `git remote -v` and ask rather than guessing.

### Reporting bugs

File issues at https://github.com/openpmix/prrte/issues.  Include the
output of `prte_info --all` and a minimal reproduction case.

---

## General Guidance

When in doubt:

- Match the style and conventions of the surrounding code.
- Read the relevant pages under [`docs/developers/`](docs/developers/)
  before inventing a new pattern — the mechanism you need often already
  exists.
- For significant work, raise a GitHub issue to discuss the approach
  before implementing it.

PRRTE runs on the world's largest supercomputers across a wide range of
operating systems and hardware.  The project values careful, portable
code — not plausible-looking solutions that work in one environment or
use-case at the expense of others.
