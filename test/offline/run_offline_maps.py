#!/usr/bin/env python3
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
"""Offline mapping test harness for PRRTE's rmaps framework.

This driver exercises ``prterun --rtos donotlaunch --display map`` over a
matrix of ``--map-by`` / ``--rank-by`` / ``--bind-to`` directives, crossed
with every hwloc topology XML found in ``test/topologies/``, parses each
printed map, and verifies it against invariants derived from the topology
(no launching, no DVM).  See ``SPEC.rst`` and ``IMPL-PLAN.rst`` in this
directory for the full design.

Exit status: 0 = all pass, 1 = a failure, 77 = prerequisites missing (the
Automake "skip" convention).
"""

import argparse
import fnmatch
import glob
import os
import re
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field

SKIP = 77

# ---------------------------------------------------------------------------
# Directive vocabulary and the displayed-policy calibration (observed from
# prterun's own output against this build).  See SPEC "supported directive
# vocabulary".
# ---------------------------------------------------------------------------

# topology-level mappers used by the blanket matrix
MAP_BY = ["slot", "node", "package", "numa", "l3cache", "l2cache",
          "l1cache", "core", "hwthread"]
RANK_BY = ["slot", "node", "fill", "span"]
BIND_TO = ["none", "hwthread", "core", "l1cache", "l2cache", "l3cache",
           "numa", "package"]

# object-level mappers (everything except slot/node)
OBJECT_MAPS = {"package", "numa", "l3cache", "l2cache", "l1cache",
               "core", "hwthread"}

# Binding "fineness" rank (smaller == finer/deeper).  hwthread is strictly
# finer than core: PRRTE orders binding objects by hwloc depth (PU below Core)
# regardless of how many hwthreads a core holds, so "--map-by hwthread
# --bind-to core" is rejected (bind coarser than map) even on a 1-PU/core
# topology.  PRRTE rejects binding to an object that lies *above* (coarser
# than) the mapped object, so for an object-level map a bind is accepted only
# when its rank is <= the map's rank.  map-by slot/node accept any bind.
# (Rule derived empirically from prterun; see SPEC.)
FINENESS = {"hwthread": 0, "core": 1, "l1cache": 2, "l2cache": 3,
            "l3cache": 4, "numa": 5, "package": 6}


def bind_compatible(map_by, bind_to):
    if bind_to == "none" or bind_to is None:
        return True
    if map_by in ("slot", "node") or map_by is None:
        return True
    if map_by not in FINENESS:
        return True  # non-object map (ppr/seq/...): leave to prterun
    return FINENESS[bind_to] <= FINENESS[map_by]

# map directive -> hwloc object level used for placement/spans
MAP_LEVEL = {"package": "Package", "numa": "NUMANode", "l3cache": "L3Cache",
             "l2cache": "L2Cache", "l1cache": "L1Cache", "core": "Core",
             "hwthread": "PU"}
BIND_LEVEL = {"hwthread": "PU", "core": "Core", "l1cache": "L1Cache",
              "l2cache": "L2Cache", "l3cache": "L3Cache", "numa": "NUMANode",
              "package": "Package"}

# Displayed "Mapping policy" base string per directive.  PRRTE keeps the user's
# "core" as BYCORE whenever the topology has core objects -- even on a 1-PU/core
# topology where a core and a PU cover the same cpuset -- and only collapses to
# BYHWTHREAD when the topology exposes no cores at all (none of the test
# topologies do).
MAP_DISPLAY = {"slot": "BYSLOT", "node": "BYNODE", "package": "BYPACKAGE",
               "numa": "BYNUMA", "l3cache": "BYL3CACHE", "l2cache": "BYL2CACHE",
               "l1cache": "BYL1CACHE", "core": "BYCORE",
               "hwthread": "BYHWTHREAD"}

# Displayed "Binding policy" string per directive.  PRRTE honors the user's
# "core" as CORE wherever cores exist (see MAP_DISPLAY), so core and hwthread
# report distinctly even on a 1-PU/core topology.
BIND_DISPLAY = {"none": {"NONE"}, "hwthread": {"HWTHREAD"},
                "core": {"CORE"}, "l1cache": {"L1CACHE"},
                "l2cache": {"L2CACHE"}, "l3cache": {"L3CACHE"},
                "numa": {"NUMA"}, "package": {"PACKAGE"}}

JOBMAP_MARKER = "JOB MAP"


# ===========================================================================
# Topology model (Phase 3)
# ===========================================================================

# hwloc object levels we model
TOPO_LEVELS = ["Machine", "Package", "NUMANode", "L3Cache", "L2Cache",
               "L1Cache", "Core", "PU"]


def parse_cpuset(s):
    """Turn an hwloc cpuset string into an integer bitmask.

    The format is comma-separated 32-bit hex words, most-significant first.
    An empty field is a zero word (e.g. ``0x00000001,,,,,0x0`` is bit 160),
    so empties still shift the accumulator -- they must not be skipped.
    """
    if not s:
        return 0
    val = 0
    for word in s.split(","):
        word = word.strip()
        val = (val << 32) | ((int(word, 16) & 0xFFFFFFFF) if word else 0)
    return val


@dataclass
class Obj:
    level: str
    os_index: int
    logical: int
    cpuset: int
    core_logical: frozenset = field(default_factory=frozenset)


def _count_gpus(root):
    """How many compute GPUs this topology holds.

    Mirrors the rules pmix_hwloc_get_devices() applies, because the
    interesting number here is the one the runtime will arrive at: the unit
    is the PCI *function* (a GPU commonly exposes a card node, a render node
    and a vendor compute node, and they are one device), and a display-class
    function counts only if it carries a vendor backend or a DRM render node
    -- which is what separates a real GPU from a management controller's VGA
    adapter -- except a 3D controller (class 0302), which is never a
    management controller's display and counts with no OS device at all.
    """
    backends = ("cuda", "nvml", "rsmi", "levelzero", "opencl")
    ngpu = 0
    for pci in root.iter("object"):
        if pci.get("type") != "PCIDev":
            continue
        # A 3D controller (class 0302) is a GPU whether or not hwloc gave it
        # an OS device: an hwloc without the vendor backend, on a node with
        # no render nodes, records the function and nothing under it.
        cls_id = (pci.get("pci_type") or "").split()
        cls = cls_id[0].lower() if cls_id else ""
        is_display = cls.startswith("03")
        is_3d = (cls == "0302")
        osdevs = [c for c in pci if c.tag == "object" and c.get("type") == "OSDev"]
        if not osdevs and not is_3d:
            continue
        compute = False
        render = False
        for od in osdevs:
            if od.get("osdev_type") == "5":          # COPROC
                compute = True
            for inf in od.findall("info"):
                if (inf.get("name", "").lower() == "backend"
                        and inf.get("value", "").lower() in backends):
                    compute = True
            if (od.get("name") or "").lower().startswith("renderd"):
                render = True
        if compute or (render and is_display) or is_3d:
            ngpu += 1
    return ngpu


def _gpus_nameable(root):
    """Can every GPU in this topology be named to a vendor runtime?

    Mirrors the vendor-id table in pmix_hwloc_get_devices(): hwloc records a
    device's vendor identity only from its vendor backends, under one key
    per vendor.  PRRTE refuses --map-by device=<gpu class> when any GPU on
    the node carries none, because an assignment the process cannot act on
    is indistinguishable from a working run.

    Scanned across the whole PCI function, not per OS device: with the CUDA
    and NVML backends both loaded the function is named by "cuda0" while the
    uuid sits on the sibling "nvml0".
    """
    keys = ("nvidiauuid", "amduuid", "levelzerouuid")
    backends = ("cuda", "nvml", "rsmi", "levelzero", "opencl")
    for pci in root.iter("object"):
        if pci.get("type") != "PCIDev":
            continue
        # A 3D controller (class 0302) is a GPU whether or not hwloc gave it
        # an OS device: an hwloc without the vendor backend, on a node with
        # no render nodes, records the function and nothing under it.
        cls_id = (pci.get("pci_type") or "").split()
        cls = cls_id[0].lower() if cls_id else ""
        is_display = cls.startswith("03")
        is_3d = (cls == "0302")
        osdevs = [c for c in pci if c.tag == "object" and c.get("type") == "OSDev"]
        if not osdevs and not is_3d:
            continue
        compute = False
        render = False
        named = False
        for od in osdevs:
            if od.get("osdev_type") == "5":
                compute = True
            for inf in od.findall("info"):
                nm = inf.get("name", "").lower()
                if nm == "backend" and inf.get("value", "").lower() in backends:
                    compute = True
                if nm in keys:
                    named = True
            if (od.get("name") or "").lower().startswith("renderd"):
                render = True
        if (compute or (render and is_display) or is_3d) and not named:
            return False
    return True


class TopoModel:
    """Per-topology model derived entirely from the XML -- no hardcoded
    dimensions."""

    def __init__(self, name, by_level):
        self.name = name
        self.by_level = by_level
        ncore = len(by_level["Core"])
        npu = len(by_level["PU"])
        self.pus_per_core = (npu // ncore) if ncore else 1
        self.hwthread_eq_core = (self.pus_per_core == 1)
        self.all_cores = frozenset(o.logical for o in by_level["Core"])
        # map each PU logical id to the logical id of its containing core, so a
        # binding reported in hwthread terms (hwt:Lnn) can be expressed in cores
        self.pu_core = {}
        core_list = [(c.cpuset, c.logical) for c in by_level.get("Core", [])]
        for pu in by_level.get("PU", []):
            for (cb, cl) in core_list:
                if cb and (pu.cpuset & cb) == pu.cpuset:
                    self.pu_core[pu.logical] = cl
                    break

    @classmethod
    def from_xml(cls, path):
        root = ET.parse(path).getroot()
        by_level = {lvl: [] for lvl in TOPO_LEVELS}
        counters = {lvl: 0 for lvl in TOPO_LEVELS}
        for el in root.iter("object"):
            lvl = el.get("type")
            if lvl not in by_level:
                continue
            oi = el.get("os_index")
            o = Obj(level=lvl,
                    os_index=int(oi) if oi is not None else -1,
                    logical=counters[lvl],
                    cpuset=parse_cpuset(el.get("cpuset")))
            by_level[lvl].append(o)
            counters[lvl] += 1
        # assign each object the set of logical core ids contained in its cpuset
        cores = [(c.cpuset, c.logical) for c in by_level["Core"]]
        for lvl, objs in by_level.items():
            for o in objs:
                if lvl == "Core":
                    o.core_logical = frozenset([o.logical])
                else:
                    # cores this object's cpuset overlaps. For objects at or
                    # above core level this is the set of cores contained in
                    # the object; for a sub-core object (a PU on an SMT node)
                    # it is the single core that contains the PU.
                    o.core_logical = frozenset(
                        cl for (cb, cl) in cores
                        if cb and (cb & o.cpuset) != 0)
        model = cls(os.path.splitext(os.path.basename(path))[0], by_level)
        model.ngpus = _count_gpus(root)
        model.gpus_nameable = _gpus_nameable(root)
        model.osdev_names = frozenset(
            o.get("name") for o in root.iter("object")
            if "OSDev" == o.get("type") and o.get("name"))
        return model

    def objects_at(self, level):
        return self.by_level.get(level, [])

    def count(self, level):
        return len(self.by_level.get(level, []))

    def spans_at(self, level):
        """Set of frozensets of logical core ids, one per object at level."""
        return {o.core_logical for o in self.objects_at(level)}


# ===========================================================================
# Map output parsing (Phase 2)
# ===========================================================================

HEADER_RE = re.compile(
    r"Mapping policy:\s*(\S+)\s+Ranking policy:\s*(\S+)\s+Binding policy:\s*(\S+)")
CPUTYPE_RE = re.compile(r"Cpu Type:\s*(\S+)")
NODE_RE = re.compile(
    r"Data for node:\s*(\S+)\s+Num slots:\s*(\d+)\s+Max slots:\s*(\d+)\s+Num procs:\s*(\d+)")
PROC_RE = re.compile(
    r"App:\s*(\d+)\s+Process rank:\s*(\d+)\s+Bound:\s*(.+?)\s*$")
BOUND_RE = re.compile(r"(\w+)\[(\d+)\]\[(\w+):L(\d+)(?:-(\d+))?\]")
JOBID_RE = re.compile(r"prterun-\S+@\d+")


class ParseError(Exception):
    pass


@dataclass
class BoundSpec:
    obj: str
    os_index: int
    child_level: str
    lo: int
    hi: int

    def core_set(self, topo):
        # the L indices are core logicals when the binding is reported in core
        # terms, but PU logicals when reported in hwthread terms (hwt:Lnn) -
        # map those back to their containing cores so SMT bindings validate
        if self.child_level in ("hwt", "pu"):
            return frozenset(topo.pu_core.get(i, i)
                             for i in range(self.lo, self.hi + 1))
        return frozenset(range(self.lo, self.hi + 1))


@dataclass
class Proc:
    app: int
    rank: int
    bound: object  # BoundSpec or None


@dataclass
class NodeMap:
    name: str
    slots: int
    maxslots: int
    numprocs: int
    procs: list = field(default_factory=list)


@dataclass
class ParsedMap:
    map_base: str
    map_mods: list
    rank_policy: str
    bind_policy: str
    cpu_type: str
    nodes: list


def _parse_bound(text):
    text = text.strip()
    if text == "N/A":
        return None
    m = BOUND_RE.search(text)
    if not m:
        raise ParseError("unrecognized Bound field: %r" % text)
    lo = int(m.group(4))
    hi = int(m.group(5)) if m.group(5) is not None else lo
    return BoundSpec(m.group(1), int(m.group(2)), m.group(3), lo, hi)


def parse_map(raw):
    if raw.count(JOBMAP_MARKER) != 1:
        raise ParseError("expected exactly one JOB MAP block")
    hm = HEADER_RE.search(raw)
    if not hm:
        raise ParseError("no policy header found")
    map_field = hm.group(1)
    parts = map_field.split(":")
    map_base, map_mods = parts[0], parts[1:]
    cm = CPUTYPE_RE.search(raw)
    cpu_type = cm.group(1) if cm else ""
    nodes = []
    cur = None
    for line in raw.splitlines():
        nm = NODE_RE.search(line)
        if nm:
            cur = NodeMap(nm.group(1), int(nm.group(2)), int(nm.group(3)),
                          int(nm.group(4)))
            nodes.append(cur)
            continue
        pm = PROC_RE.search(line)
        if pm and cur is not None:
            cur.procs.append(Proc(int(pm.group(1)), int(pm.group(2)),
                                  _parse_bound(pm.group(3))))
    if not nodes:
        # a JOB MAP block was present (checked above) but not a single node
        # line matched NODE_RE - the output format is not the simple
        # user-facing map we parse (e.g. the verbose --display-devel-map
        # form). Treat that as a parse failure so the caller reports a clean
        # FAIL rather than handing an empty map to the checkers (which would
        # divide by zero on the node count).
        raise ParseError("JOB MAP block present but no node lines parsed")
    return ParsedMap(map_base, map_mods, hm.group(2), hm.group(3), cpu_type,
                     nodes)


def normalize(raw):
    """Strip non-deterministic noise so two runs of the same case compare
    equal (used for golden snapshots)."""
    out = []
    for line in raw.splitlines():
        if "compiled against libxml" in line:
            continue
        if line.startswith("Warning: This map has been generated"):
            break  # drop the trailing DONOTLAUNCH paragraph + footer
        line = JOBID_RE.sub("prterun-JOBID@N", line)
        line = re.sub(r"Total slots allocated \d+",
                      "Total slots allocated N", line)
        out.append(line.rstrip())
    return "\n".join(out).rstrip() + "\n"


# ===========================================================================
# Invocation and classification (Phase 1)
# ===========================================================================

@dataclass
class RunResult:
    argv: list
    rc: int
    out: str
    mapped: bool
    banner: str = None


def _is_libtool_wrapper(path):
    """A built-but-uninstalled libtool program is a shell wrapper script that
    execs the real binary under .libs/."""
    try:
        with open(path, "rb") as f:
            head = f.read(512)
    except OSError:
        return False
    return b"libtool" in head and b"wrapper" in head


def locate_prterun(top_builddir):
    """Return (executable, argv0) for invoking prterun, or None.

    prterun is just prte choosing its launcher personality from argv[0]; the
    installed bindir provides it as a "prterun -> prte" symlink created by
    prte's install-exec-hook.  An *uninstalled* VPATH build tree (as CI runs
    `make check` in) therefore has no prterun, and prte there is a libtool
    wrapper script that execs .libs/prte with a fixed argv[0] of "prte".
    Symlinking prterun -> that wrapper would silently run the DVM (prte)
    personality, which rejects --map-by -- so to get prterun behavior from a
    build tree we run the real .libs binary directly and pass argv[0]
    ="prterun" ourselves.
    """
    env = os.environ.get("PRTE_PRTERUN")
    if env and os.path.exists(env):
        return (env, env)
    from shutil import which
    found = which("prterun")
    if found:
        return (found, found)
    if top_builddir:
        tdir = os.path.join(top_builddir, "src", "tools", "prte")
        prte = os.path.join(tdir, "prte")
        if os.path.exists(prte):
            if _is_libtool_wrapper(prte):
                for cand in ("lt-prte", "prte"):
                    real = os.path.join(tdir, ".libs", cand)
                    if os.path.exists(real):
                        return (real, "prterun")
            # not a libtool wrapper (e.g. a fully static build with no shared
            # libraries): a prterun symlink beside prte selects the personality.
            link = os.path.join(tdir, "prterun")
            if not os.path.exists(link):
                try:
                    os.symlink("prte", link)
                except OSError:
                    return (prte, prte)
            return (link, link)
    return None


def build_argv(prterun_argv0, topo_path, case):
    argv = [prterun_argv0, "--rtos", "donotlaunch", "--display", "map"]
    argv += list(case.alloc_args)
    argv += [
            # pin the mapping-policy baseline so the harness is hermetic: do not
            # inherit a default mapping policy a developer may have set (e.g. in
            # ~/.prte/mca-params.conf). Defaults to the no-directive "" baseline;
            # cases needing oversubscription pin ":oversubscribe".
            #
            # Spelled "mapby", the variable's own name, rather than one of its
            # deprecated synonyms ("map_by", "rmaps_default_mapping_policy").
            # A synonym still pins the value, but PRRTE prints a deprecation
            # banner for it, and that banner then lands in every captured
            # golden - noise in the snapshots, and a spurious diff for anyone
            # who regenerates only some of them. A command-line setting beats
            # a file setting whichever spelling the file used, so nothing is
            # lost by using the current one.
            "--prtemca", "mapby", case.default_map_policy,
            "--prtemca", "hwloc_use_topo_file", topo_path,
            "-H", case.hostspec]
    if case.map_by is not None:
        argv += ["--map-by", case.map_by]
    if case.rank_by is not None:
        argv += ["--rank-by", case.rank_by]
    if case.bind_to is not None:
        argv += ["--bind-to", case.bind_to]
    argv += list(case.extra_args)
    if case.apps:
        first = True
        for app in case.apps:
            if not first:
                argv += [":"]
            if app.map_by is not None:
                argv += ["--map-by", app.map_by]
            if app.rank_by is not None:
                argv += ["--rank-by", app.rank_by]
            if app.bind_to is not None:
                argv += ["--bind-to", app.bind_to]
            argv += ["-n", str(app.n), app.exe]
            first = False
    else:
        argv += ["-n", str(case.n), "hostname"]
    return argv


def classify(out):
    mapped = out.count(JOBMAP_MARKER) == 1
    banner = None
    if not mapped:
        m = re.search(r"Topic:\s*(\S+)", out)
        if m:
            banner = m.group(1)
        else:
            m = re.search(r"(Valid directives:.*|.*not supported.*)", out)
            if m:
                banner = m.group(1).strip()
            else:
                stripped = [l for l in out.splitlines() if l.strip()]
                banner = stripped[-1].strip() if stripped else ""
    return mapped, banner


def run_case(prterun, topo_path, case, timeout=60):
    exe, argv0 = prterun
    argv = build_argv(argv0, topo_path, case)
    proc = subprocess.run(argv, executable=exe, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=timeout,
                          universal_newlines=True)
    mapped, banner = classify(proc.stdout)
    return RunResult(argv, proc.returncode, proc.stdout, mapped, banner)


# ===========================================================================
# Case model and generation (Phase 4)
# ===========================================================================

# layout name -> (-H spec, ordered list of (node, slots))
LAYOUTS = {
    "single": ("node0:8", [("node0", 8)]),
    "even": ("node0:8,node1:8,node2:8",
             [("node0", 8), ("node1", 8), ("node2", 8)]),
    "uneven": ("node0:8,node1:4", [("node0", 8), ("node1", 4)]),
}


@dataclass
class AppSpec:
    """One app context in an MPMD line, with optional per-app directives.

    A --map-by/--rank-by/--bind-to belongs to the app context it appears in:
    it may sit anywhere within that context's segment as long as it precedes
    the executable name.  build_argv() emits any that are set just before this
    app's ``-n`` purely for readability; PRRTE would associate them with the
    same app context wherever in the segment they fell.  Any app carrying such
    a directive drives rmaps down its per-app dispatch path."""
    n: int
    exe: str = "hostname"
    map_by: str = None
    rank_by: str = None
    bind_to: str = None


@dataclass
class Case:
    id: str
    group: str
    topo: TopoModel
    layout: str
    hostspec: str
    pool: list           # [(node, slots)]
    map_by: str = None
    rank_by: str = None
    bind_to: str = None
    n: int = 1
    apps: list = field(default_factory=list)   # list[AppSpec]
    extra_args: tuple = ()
    # Args that build the ALLOCATION the case selects within, emitted ahead
    # of everything else.  Every other case lets the -H spec build its own
    # allocation, which makes each node's slot count equal to its -H count -
    # the one shape in which a ":N" cap cannot disagree with the node.
    alloc_args: tuple = ()
    # {node: nprocs} this case must produce, for placements the generic
    # invariants below do not describe.
    expect_counts: dict = None
    expect: str = "map"          # "map" | "reject"
    expect_banner: str = None    # substring expected on reject
    # value pinned for the "mapby" MCA variable; "" = the no-directive
    # baseline. A case that wants oversubscription to come from the DVM
    # default rather than from the command line sets ":oversubscribe" here.
    default_map_policy: str = ""
    # every proc (of the listed apps, or of the job when None) must be bound
    # to exactly one hwthread, and no two to the same one
    expect_single_pu: bool = False
    single_pu_apps: tuple = None


def _expect_for(map_by, rank_by, bind_to):
    # binding above an object-level map is rejected.
    if not bind_compatible(map_by, bind_to):
        return ("reject", "lies above the mapping object")
    return ("map", None)


def matrix_cases(topo, layouts, ns):
    for layout in layouts:
        hostspec, pool = LAYOUTS[layout]
        for n in ns:
            for m in MAP_BY:
                for r in RANK_BY:
                    for b in BIND_TO:
                        expect, banner = _expect_for(m, r, b)
                        cid = "matrix.%s.%s.m-%s.r-%s.b-%s.n%d" % (
                            topo.name, layout, m, r, b, n)
                        yield Case(cid, "matrix", topo, layout, hostspec, pool,
                                   map_by=m, rank_by=r, bind_to=b, n=n,
                                   expect=expect, expect_banner=banner)


def negative_cases(topo):
    hostspec, pool = LAYOUTS["even"]
    bad = [
        ("badbind", dict(bind_to="bogus"), "Valid directives"),
        ("badmap", dict(map_by="bogus"), "Valid directives"),
        ("badrank", dict(rank_by="bogus"), "Valid directives"),
        ("rankcore", dict(rank_by="core"), "Valid directives"),
    ]
    for name, kw, banner in bad:
        cid = "negative.%s.%s" % (topo.name, name)
        yield Case(cid, "negative", topo, "even", hostspec, pool, n=4,
                   expect="reject", expect_banner=banner, **kw)

    # A qualifier whose effect spans the whole job may be written in one app's
    # spec - see perapp.jobqual below - but the apps have to agree about it.
    # One app cannot oversubscribe its nodes while its siblings refuse to.
    yield Case("negative.%s.perappmod" % topo.name, "negative", topo, "even",
               hostspec, pool,
               apps=[AppSpec(2, map_by="core:oversubscribe"),
                     AppSpec(2, map_by="node:nooversubscribe")],
               expect="reject", expect_banner="conflicting values")


def group_cases(topo):
    # oversubscribe: more procs than slots, permitted through the DVM default
    # mapping policy (pinned per-case, keeping the harness hermetic) rather
    # than the command line - perapp.jobqual covers the command-line form.
    hostspec, pool = LAYOUTS["uneven"]   # 12 slots
    total = sum(s for _, s in pool)
    yield Case("group.%s.oversub" % topo.name, "oversubscribe", topo,
               "uneven", hostspec, pool, map_by="core", rank_by="slot",
               bind_to="core", n=total + 4, expect="map",
               default_map_policy=":oversubscribe")

    # ppr: 2 procs per package on a single node (npkg packages -> 2*npkg procs)
    hostspec, pool = LAYOUTS["single"]
    npkg = topo.count("Package")
    yield Case("group.%s.ppr" % topo.name, "ppr", topo, "single", hostspec,
               pool, map_by="ppr:2:package", rank_by="slot", bind_to="package",
               n=2 * npkg, expect="map")

    # a pattern by object on a node that reaches its max_slots
    yield Case("group.%s.ppr-max" % topo.name, "ppr", topo, "single",
               "nodeA0:4", [("nodeA0", 4)], map_by="ppr:1:core:oversubscribe",
               n=3, expect="reject",
               expect_banner="more processes than the ppr",
               alloc_args=("--prtemca", "ras", "simulator",
                           "--prtemca", "ras_simulator_num_nodes", "1",
                           "--prtemca", "ras_simulator_slots", "2",
                           "--prtemca", "ras_simulator_max_slots", "2"))

    # several cpus per proc and no mapping named: placed by slot
    hostspec, pool = LAYOUTS["even"]
    if topo.count("Core") >= 4:
        yield Case("group.%s.pe-default" % topo.name, "pes", topo, "even",
                   hostspec, pool, map_by=":PE=2", n=2,
                   expect_counts={"node0": 2}, expect="map")

    # a hostfile used as the sequence: one proc per line, "slots=" or not
    seq = os.path.join(os.path.dirname(os.path.abspath(__file__)), "inputs",
                       "seq-slots.txt")
    yield Case("group.%s.seq-slots" % topo.name, "seq", topo, "even",
               hostspec, pool, map_by="seq:file=" + seq, n=2,
               expect_counts={"node0": 1, "node1": 1}, expect="map")

    # a range of cpus that runs backwards names none
    yield Case("group.%s.seq-backwards" % topo.name, "seq", topo, "even",
               hostspec, pool, n=1, expect="reject",
               map_by="seq:file=" + os.path.join(os.path.dirname(seq), "seq-backwards.txt"),
               expect_banner="could not be resolved against the node's topology")

    # nodes that are alike each have a binding limit of their own
    npkg = topo.count("Package")
    if npkg >= 1:
        yield Case("group.%s.bind-limit" % topo.name, "limit", topo, "even",
                   hostspec, pool, map_by="node", bind_to="package:limit=1",
                   n=3 * npkg, expect="map",
                   expect_counts={"node0": npkg, "node1": npkg, "node2": npkg})
        yield Case("group.%s.bind-limit-over" % topo.name, "limit", topo, "even",
                   hostspec, pool, map_by="node", bind_to="package:limit=1",
                   n=3 * npkg + 1, expect="reject",
                   expect_banner="no available cpus")

    # a host named more than once has a slot for each mention
    yield Case("group.%s.host-twice" % topo.name, "hosts", topo, "twice",
               "node0,node0,node1", [("node0", 2), ("node1", 1)], n=3,
               map_by="slot", expect="map")

    # multi-app: two app contexts sharing one job-level policy
    hostspec, pool = LAYOUTS["even"]
    yield Case("group.%s.multiapp" % topo.name, "multiapp", topo, "even",
               hostspec, pool, map_by="core", rank_by="slot", bind_to="core",
               apps=[AppSpec(2), AppSpec(3)], expect="map")


def hostcap_cases(topo):
    """A ":N" cap on a -H entry, applied to an allocation that already exists.

    Every other case in this harness hands -H to a prterun that has no
    allocation, so the spec builds one and each node's slot count *is* its
    -H count.  The interesting case is the other one: an allocation already
    in hand (here from ras/simulator, the only resource manager available
    offline) and a -H that selects within it.  Then the cap and the node's
    own slot count disagree, and the mapper has to place by the cap.

    That is exactly what it did not do: the by-object mappers - which is
    where the default mapping policy lands - filled the head of the list to
    its slot count and left the tail of the -H list empty.
    """
    nslots = 8
    alloc = ("--prtemca", "ras", "simulator",
             "--prtemca", "ras_simulator_num_nodes", "3",
             "--prtemca", "ras_simulator_slots", str(nslots),
             "--prtemca", "ras_simulator_max_slots", "0")
    nodes = ["nodeA0", "nodeA1", "nodeA2"]
    pool = [(nd, 1) for nd in nodes]
    hostspec = ",".join("%s:1" % nd for nd in nodes)
    one_each = dict((nd, 1) for nd in nodes)

    # one slot taken from each of three nodes: every policy has to put one
    # proc on each, whether or not the policy names an object
    for mb in (None, "core", "package", "node", "slot", "hwthread"):
        if mb in ("package",) and topo.count("Package") < 1:
            continue
        yield Case("hostcap.%s.cap1.m-%s" % (topo.name, mb or "default"),
                   "hostcap", topo, "capped", hostspec, pool,
                   map_by=mb, n=len(nodes), alloc_args=alloc,
                   expect_counts=dict(one_each), expect="map")

    # uneven caps: the map has to follow the caps the user wrote, not spread
    # the procs evenly and not fill the first node
    yield Case("hostcap.%s.cap-uneven" % topo.name, "hostcap", topo,
               "capped", "nodeA0:1,nodeA1:2", [("nodeA0", 1), ("nodeA1", 2)],
               map_by="core", n=3, alloc_args=alloc,
               expect_counts={"nodeA0": 1, "nodeA1": 2}, expect="map")

    # asking for more than the caps total is refused, even though the
    # allocation itself is big enough to hold the job
    yield Case("hostcap.%s.cap-exceeded" % topo.name, "hostcap", topo,
               "capped", hostspec, pool, map_by="core", n=len(nodes) + 1,
               alloc_args=alloc, expect="reject",
               expect_banner="not enough slots available")

    # permission to oversubscribe changes how many procs a node may end up
    # with, not how they are handed out: each node still gets what it was
    # given first, and the leftovers are then split evenly - the same answer
    # by-slot and by-node give for the same job
    yield Case("hostcap.%s.cap-oversub" % topo.name, "hostcap", topo,
               "capped", "nodeA0:2,nodeA1:2,nodeA2:2",
               [("nodeA0", 2), ("nodeA1", 2), ("nodeA2", 2)],
               map_by="core:oversubscribe", n=8, alloc_args=alloc,
               expect_counts={"nodeA0": 3, "nodeA1": 3, "nodeA2": 2},
               expect="map")

    # the same rule with no cap in play: the ":N" here is exactly what the
    # nodes hold, so what bounds the first pass is the node itself.  These
    # nodes have more cores than slots (the simulator sizes the slots, the
    # topology supplies the cores), which is the shape that tells a mapper
    # that respects slots from one that fills a node to its core count.
    small = ("--prtemca", "ras", "simulator",
             "--prtemca", "ras_simulator_num_nodes", "3",
             "--prtemca", "ras_simulator_slots", "2",
             "--prtemca", "ras_simulator_max_slots", "0")
    yield Case("hostcap.%s.slots-oversub" % topo.name, "hostcap", topo,
               "capped", "nodeA0:2,nodeA1:2,nodeA2:2",
               [("nodeA0", 2), ("nodeA1", 2), ("nodeA2", 2)],
               map_by="core:oversubscribe", n=8, alloc_args=small,
               expect_counts={"nodeA0": 3, "nodeA1": 3, "nodeA2": 2},
               expect="map")

    yield Case("hostcap.%s.slots-oversub-span" % topo.name, "hostcap", topo,
               "capped", "nodeA0:2,nodeA1:2,nodeA2:2",
               [("nodeA0", 2), ("nodeA1", 2), ("nodeA2", 2)],
               map_by="core:oversubscribe:span", n=8, alloc_args=small,
               expect_counts={"nodeA0": 3, "nodeA1": 3, "nodeA2": 2},
               expect="map")

    # :SPAN answers the same job the same way - it reaches the balance by
    # cycling the nodes rather than by splitting a remainder, so this is
    # worth pinning on both paths
    yield Case("hostcap.%s.cap-span" % topo.name, "hostcap", topo,
               "capped", "nodeA0:2,nodeA1:2,nodeA2:2",
               [("nodeA0", 2), ("nodeA1", 2), ("nodeA2", 2)],
               map_by="core:span", n=6, alloc_args=alloc,
               expect_counts={"nodeA0": 2, "nodeA1": 2, "nodeA2": 2},
               expect="map")

    yield Case("hostcap.%s.cap-span-oversub" % topo.name, "hostcap", topo,
               "capped", "nodeA0:2,nodeA1:2,nodeA2:2",
               [("nodeA0", 2), ("nodeA1", 2), ("nodeA2", 2)],
               map_by="core:oversubscribe:span", n=8, alloc_args=alloc,
               expect_counts={"nodeA0": 3, "nodeA1": 3, "nodeA2": 2},
               expect="map")

    # :SPAN treats the allocation as one big node, so it hands out one target
    # per node per trip round the list.  What that buys is a balanced job:
    # the same request without :SPAN fills each node in turn instead.  Pinned
    # against an allocation whose nodes have more cores than slots, since a
    # node-major walk and an interleaved one only differ once a node can hold
    # more than its share.
    four = ("--prtemca", "ras", "simulator",
            "--prtemca", "ras_simulator_num_nodes", "3",
            "--prtemca", "ras_simulator_slots", "4",
            "--prtemca", "ras_simulator_max_slots", "0")
    allfour = "nodeA0:4,nodeA1:4,nodeA2:4"
    fourpool = [("nodeA0", 4), ("nodeA1", 4), ("nodeA2", 4)]
    for cid, mb, n, cnt in (
            ("span-balance", "core:span", 8, {"nodeA0": 3, "nodeA1": 3, "nodeA2": 2}),
            ("span-fewer-than-nodes", "core:span", 2, {"nodeA0": 1, "nodeA1": 1}),
            ("span-exact", "core:span", 12, {"nodeA0": 4, "nodeA1": 4, "nodeA2": 4}),
            ("span-oversub", "core:oversubscribe:span", 14,
             {"nodeA0": 5, "nodeA1": 5, "nodeA2": 4}),
            # the contrast: no :SPAN, so the nodes are filled in turn
            ("nospan-fills", "core", 8, {"nodeA0": 4, "nodeA1": 4})):
        yield Case("hostcap.%s.%s" % (topo.name, cid), "hostcap", topo,
                   "capped", allfour, fourpool, map_by=mb, n=n,
                   alloc_args=four, expect_counts=cnt, expect="map")

    # A node with nothing left to give is what oversubscription is FOR, and it
    # is reached without a spawn: the second app of an MPMD job maps against
    # the slots the first one just consumed.  The first pass hands out what
    # the nodes offer, which here is nothing, and the pass after it places
    # them - so a mapper that reads "no node could take anything" as "this job
    # cannot be placed" fails the map.  That is what a PMIx_Spawn onto a node
    # its parent job has filled looked like.
    yield Case("hostcap.%s.oversub-full" % topo.name, "hostcap", topo,
               "capped", "nodeA0:2,nodeA1:2,nodeA2:2",
               [("nodeA0", 2), ("nodeA1", 2), ("nodeA2", 2)],
               map_by="core:oversubscribe",
               apps=[AppSpec(6), AppSpec(2)], alloc_args=small,
               expect_counts={"nodeA0": 3, "nodeA1": 3, "nodeA2": 2},
               expect="map")
    # a cap ABOVE what the node holds is a different question, and the answer
    # turns on who sized the node.  ras/simulator declares itself not
    # scheduler-owned, so here the ":N" re-describes the node and the job maps
    # against the larger count - the arm a scheduler would refuse instead is
    # only reachable where a real one is running (contrib/slurmswarm).
    yield Case("hostcap.%s.cap-over-node" % topo.name, "hostcap", topo,
               "capped", "nodeA0:4", [("nodeA0", 4)], map_by="core", n=4,
               alloc_args=small, expect_counts={"nodeA0": 4}, expect="map")

    # max_slots is a hard bound that permission to oversubscribe does not
    # lift, whichever mapper is placing.  The batch mappers - by-slot,
    # by-node and pe-list - checked it once before handing a node its whole
    # share, so they put four procs on nodes that may hold three; the object
    # mapper checks per proc and was already right.  Six fit exactly, and
    # eight do not fit at all.
    maxed = ("--prtemca", "ras", "simulator",
             "--prtemca", "ras_simulator_num_nodes", "2",
             "--prtemca", "ras_simulator_slots", "2",
             "--prtemca", "ras_simulator_max_slots", "3")
    twopool = [("nodeA0", 2), ("nodeA1", 2)]
    # pe-list takes its binding as an extra argument rather than as bind_to:
    # an unordered pe-list binds each proc to the whole list, which is not
    # the one-core span check_binding() holds "core" to.  Its third proc on a
    # node overloads the list, and used to be bound to an EMPTY cpuset -
    # which the map parser refuses, so the case still catches that.
    for tag, mb, bt, extra in (
            ("node", "node:oversubscribe", "none", ()),
            ("slot", "slot:oversubscribe", "none", ()),
            ("core", "core:oversubscribe", "none", ()),
            ("pelist", "pe-list=0,1:oversubscribe", None,
             ("--bind-to", "core:overload-allowed"))):
        yield Case("hostcap.%s.maxslots-oversub.m-%s" % (topo.name, tag),
                   "hostcap", topo, "capped", "nodeA0:2,nodeA1:2", twopool,
                   map_by=mb, bind_to=bt, extra_args=extra, n=6,
                   alloc_args=maxed,
                   expect_counts={"nodeA0": 3, "nodeA1": 3}, expect="map")
        yield Case("hostcap.%s.maxslots-exceeded.m-%s" % (topo.name, tag),
                   "hostcap", topo, "capped", "nodeA0:2,nodeA1:2", twopool,
                   map_by=mb, bind_to=bt, extra_args=extra, n=8,
                   alloc_args=maxed, expect="reject")

    # by-node offers every node the same even share, and a node that can
    # take less than its share has to leave the rest for the others.  The cap
    # used to be written over the share itself, so a one-slot node at the
    # head of the list shrank what every later node was offered, and a job
    # that exactly fits these nodes failed to map.
    for cid, spec, cnt in (
            ("bynode-uneven", "node0:1,node1:4,node2:4",
             {"node0": 1, "node1": 4, "node2": 4}),
            ("bynode-lopsided", "node0:1,node1:10",
             {"node0": 1, "node1": 10})):
        pool = [(h.split(":")[0], int(h.split(":")[1])) for h in spec.split(",")]
        yield Case("hostcap.%s.%s" % (topo.name, cid), "hostcap", topo,
                   "capped", spec, pool, map_by="node", bind_to="none",
                   n=sum(cnt.values()), expect_counts=cnt, expect="map")

    # An unordered pe-list binds each proc to the whole list, and once every
    # entry has a proc an overloading one simply shares it.  The third proc
    # here used to fail the map with nothing but an error log.  (The binding
    # is passed as an extra argument: check_binding() holds "core" to a
    # one-core span, which is not what a pe-list binding is.)
    yield Case("hostcap.%s.pelist-overload" % topo.name, "hostcap", topo,
               "capped", "node0:4", [("node0", 4)], map_by="pe-list=0,1",
               extra_args=("--bind-to", "core:overload-allowed"), n=3,
               expect_counts={"node0": 3}, expect="map")


def device_cases(topo):
    """--map-by device=, whose placement is pinned by golden snapshots.

    Only emitted for a topology that actually has GPUs: on one without any,
    the directive is correctly an error, and that negative is covered
    separately.  The plain and interleaved orders are both pinned because the
    difference between them IS the feature - one fills a package before
    moving on, the other alternates.

    A topology whose GPUs carry no vendor identity gets the refusal instead
    of the placements.  That is not a gap in the coverage, it IS the
    behavior: PRRTE will not map by a device it cannot name to the runtime
    that has to use it.  The two GPU topologies in test/topologies are the
    same machine seen by an hwloc with and without the vendor backends, so
    both arms are real rather than contrived.
    """
    if getattr(topo, "ngpus", 0) < 2:
        return
    n = topo.ngpus
    # Room for the largest case below, two procs per GPU, so that a case
    # meant to map is never refused for want of slots.  "single" has 8,
    # which is exactly that on a four-GPU node and too few on an eight-GPU
    # one; gpu-toomany is still refused, for want of devices.
    nslots = max(8, 2 * n)
    hostspec, pool = "node0:%d" % nslots, [("node0", nslots)]
    # Inherit the CPU policy without losing the application's choice
    # to manage devices. The map should show local CPUs and no Device.
    yield Case("device.%s.gpu-cpu-only" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="device=gpu", rank_by="slot",
               extra_args=("--prtemca", "bindto", "core", "--bind-to", ":cpu-only"),
               n=n, expect="map")
    if not getattr(topo, "gpus_nameable", True):
        yield Case("device.%s.gpu-unnameable" % topo.name, "device", topo,
                   "single", hostspec, pool, map_by="device=gpu",
                   rank_by="slot", bind_to="core", n=n, expect="reject",
                   expect_banner="carry no")
        return
    yield Case("device.%s.gpu" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="device=gpu", rank_by="slot",
               bind_to="core", n=n, expect="map")
    yield Case("device.%s.gpu-interleave" % topo.name, "device", topo,
               "single", hostspec, pool, map_by="device=gpu:interleave",
               rank_by="slot", bind_to="core", n=n, expect="map")
    # a device is assigned, not subdivided: more procs than devices is an
    # error unless the user says they meant it
    yield Case("device.%s.gpu-toomany" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="device=gpu", rank_by="slot",
               bind_to="core", n=2 * n, expect="reject",
               expect_banner="Processes placeable")
    # permission to oversubscribe reaches a device map too: with two slots
    # and a device per proc, placing one proc on each device is a map once
    # the user allows more procs than slots.  It used to get one pass, so
    # the permission changed nothing and the refusal said "Success".
    yield Case("device.%s.gpu-oversub" % topo.name, "device", topo, "single",
               "node0:2", [("node0", 2)], map_by="device=gpu:oversubscribe",
               rank_by="slot", bind_to="core", n=n, expect="map",
               expect_counts={"node0": n})
    yield Case("device.%s.gpu-shared" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="device=gpu:shared", rank_by="slot",
               bind_to="core", n=2 * n, expect="map")

    # a named device is "every process near this one", the old dist policy:
    # the processes share it by definition, so more of them than the one
    # device is a map and not the refusal a class would get
    if "mlx5_0" in getattr(topo, "osdev_names", ()):
        yield Case("device.%s.named" % topo.name, "device", topo, "single",
                   hostspec, pool, map_by="device=mlx5_0", rank_by="slot",
                   bind_to="core", n=n, expect="map")

    # each GPU with the NIC under its own root complex; the map shows both
    yield Case("device.%s.gpu-nic" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="device=gpu:nic", rank_by="slot",
               bind_to="core", n=n, expect="map")
    # more NICs than any GPU's complex holds: refused, naming the most that
    # can be given, rather than mapped with fewer or padded with Ethernet
    # ports no library is told about.  Every nameable GPU topology here has
    # a NIC beside its GPUs; one with none would map instead, with the
    # no-NIC-near-GPU warning.
    yield Case("device.%s.gpu-nic-toomany" % topo.name, "device", topo,
               "single", hostspec, pool, map_by="device=gpu:nic=64",
               rank_by="slot", bind_to="core", n=n, expect="reject",
               expect_banner="can provide")
    # nic adds NICs to GPUs: on a map by NICs there is nothing to add to
    yield Case("device.%s.nic-nic" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="device=nic:nic", rank_by="slot",
               bind_to="core", n=2, expect="reject",
               expect_banner="not being mapped against")

    # the reverse ratio: N procs on each device
    yield Case("device.%s.ppr2" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="ppr:2:device=gpu", rank_by="slot",
               bind_to="core", n=2 * n, expect="map")

    # several devices to each proc: the locality widens to whatever
    # contains them all, so a binding that would be refused with one device
    # per proc becomes legitimate
    if 0 == n % 2:
        yield Case("device.%s.gpu-ndev2" % topo.name, "device", topo, "single",
                   hostspec, pool, map_by="device=gpu:ndev=2", rank_by="slot",
                   bind_to="package", n=n // 2, expect="map")
        # ...but a binding finer than that container has to come from where
        # the devices are.  Taken from the container, it was its first core
        # or NUMA domain: on this machine, one with no GPU at all.
        yield Case("device.%s.gpu-ndev2-core" % topo.name, "device", topo,
                   "single", hostspec, pool, map_by="device=gpu:ndev=2",
                   rank_by="slot", bind_to="core", n=n // 2, expect="map")
        yield Case("device.%s.gpu-ndev2-numa" % topo.name, "device", topo,
                   "single", hostspec, pool, map_by="device=gpu:ndev=2",
                   rank_by="slot", bind_to="numa", n=n // 2, expect="map")
        # interleave decides the order the groups are taken from, so each
        # proc gets one GPU per package; that must not be reported as a
        # machine whose devices all hang off one place
        yield Case("device.%s.gpu-ndev2-interleave" % topo.name, "device",
                   topo, "single", hostspec, pool,
                   map_by="device=gpu:interleave:ndev=2", rank_by="slot",
                   bind_to="core", n=n // 2, expect="map")
        # a comma where the qualifier's ':' belongs is not a device
        yield Case("device.%s.gpu-comma" % topo.name, "device", topo,
                   "single", hostspec, pool, map_by="device=gpu,ndev=2",
                   rank_by="slot", bind_to="core", n=n // 2, expect="reject",
                   expect_banner="contains a comma")

    # fewer procs than devices is where the two orders visibly differ
    if 2 <= n // 2:
        yield Case("device.%s.gpu-half" % topo.name, "device", topo, "single",
                   hostspec, pool, map_by="device=gpu", rank_by="slot",
                   bind_to="core", n=n // 2, expect="map")
        yield Case("device.%s.gpu-half-interleave" % topo.name, "device", topo,
                   "single", hostspec, pool,
                   map_by="device=gpu:interleave", rank_by="slot",
                   bind_to="core", n=n // 2, expect="map")


def nic_cases(topo):
    """--map-by device=nic with several NICs per proc, whose groups must stay
    under one PCI root complex where the counts allow.

    Emitted only for a topology carrying the shape that tells the two rules
    apart: the turin machines have one NIC per host bridge except for the two
    ports of one card (mlx5_1, mlx5_2), which share one.  Cut into pairs in
    bus order every group spanned two complexes and that card was split
    across two processes; grouped by complex, it is the first pair.  No GPU
    identity is involved, so both turin topologies get these.

    The package binding is the case the grouping changes from a map to a
    refusal, deliberately: a group under one complex is local to less of
    the machine than a group spanning two, and a binding coarser than a
    group's locality is refused exactly as it is with one NIC per proc.
    """
    names = getattr(topo, "osdev_names", ())
    if "mlx5_1" not in names or "mlx5_2" not in names:
        return
    hostspec, pool = LAYOUTS["single"]
    yield Case("device.%s.nic-ndev2" % topo.name, "device", topo, "single",
               hostspec, pool, map_by="device=nic:ndev=2", rank_by="slot",
               bind_to="core", n=3, expect="map")
    yield Case("device.%s.nic-ndev2-package" % topo.name, "device", topo,
               "single", hostspec, pool, map_by="device=nic:ndev=2",
               rank_by="slot", bind_to="package", n=3, expect="reject",
               expect_banner="coarser than the devices")


def perapp_cases(topo):
    """MPMD lines carrying distinct per-app --map-by/--rank-by/--bind-to
    directives - the rmaps per-app dispatch path.  Placement/ranking/binding
    shapes are pinned by golden snapshots; apps that bind explicitly are also
    checked against the topology (see check_perapp_binding)."""
    hostspec, pool = LAYOUTS["even"]   # node0:8,node1:8,node2:8

    # distinct per-app map-by: each app ranks per its own map default, and a
    # node shared by both apps must appear in the job map exactly once (the
    # duplicate-node regression).
    yield Case("perapp.%s.map.node-slot" % topo.name, "perapp", topo, "even",
               hostspec, pool,
               apps=[AppSpec(3, map_by="node"), AppSpec(3, map_by="slot")],
               expect="map")

    # per-app map-by with explicit per-app bind-to: each app must bind to its
    # own object, not the job-level binding object (the stale-hwb regression).
    yield Case("perapp.%s.bind.numa-core" % topo.name, "perapp", topo, "even",
               hostspec, pool,
               apps=[AppSpec(2, map_by="numa", bind_to="numa"),
                     AppSpec(2, map_by="core", bind_to="core")],
               expect="map")

    # per-app rank-by over a shared default map.
    yield Case("perapp.%s.rank.node-slot" % topo.name, "perapp", topo, "even",
               hostspec, pool,
               apps=[AppSpec(4, rank_by="node"), AppSpec(4, rank_by="slot")],
               expect="map")

    # one app ranked by fill or span, mapped by node
    for r in ("fill", "span"):
        yield Case("perapp.%s.rank.core-node-%s" % (topo.name, r), "perapp",
                   topo, "even", hostspec, pool,
                   apps=[AppSpec(4, map_by="core"),
                         AppSpec(2, map_by="node", rank_by=r)],
                   expect="map")

    # A qualifier that describes the whole job, written in one app's spec.
    # Two mapping directives are what makes the mapping per-app, and once the
    # line is per-app there is no job-level directive left to hang
    # OVERSUBSCRIBE on - so it has to be legal here, and it has to apply to
    # the job: 28 procs onto 24 slots maps only if it did.  (It used to be
    # refused outright, leaving a multi-app command line with no way to ask
    # for oversubscription at all.)
    yield Case("perapp.%s.jobqual" % topo.name, "perapp", topo, "even",
               hostspec, pool,
               apps=[AppSpec(14, map_by="slot:oversubscribe"),
                     AppSpec(14, map_by="node")],
               expect="map")

    # three app contexts, three different object maps, default rank/bind each.
    yield Case("perapp.%s.map.three" % topo.name, "perapp", topo, "even",
               hostspec, pool,
               apps=[AppSpec(2, map_by="package"),
                     AppSpec(2, map_by="l3cache"),
                     AppSpec(2, map_by="core")],
               expect="map")

    # per-app pe-list: which cpus an app may use is as much its own business
    # as which object it maps by.  The two apps name disjoint cpu lists, so
    # each app's procs must be bound within its own list and nowhere else -
    # a per-app pe-list used to be rejected as an unrecognized policy.
    yield Case("perapp.%s.map.pelist" % topo.name, "perapp", topo, "even",
               hostspec, pool,
               apps=[AppSpec(2, map_by="pe-list=0-1"),
                     AppSpec(2, map_by="pe-list=4-5")],
               expect="map")


def hwtcpus_cases(topo):
    """A job that counts hwthreads as its cpus binds each proc to a cpu - its
    hwthread - by default, not to the whole core: it is owed the node's
    hwthreads as its slots, so a core binding would stack procs on the same
    cpus.  Only an SMT topology can tell the two bindings apart."""
    if topo.hwthread_eq_core:
        return
    hostspec, pool = LAYOUTS["even"]   # node0:8,node1:8,node2:8

    # job-level hwtcpus, mapped by core, no binding given
    yield Case("hwtcpus.%s.core" % topo.name, "hwtcpus", topo, "even",
               hostspec, pool, map_by="core:hwtcpus", n=12,
               expect="map", expect_single_pu=True)

    # ppr by core is the same question asked through the ppr mapper.  A ppr
    # pattern must fit a node whole, so give the one node room for it: one
    # proc per hwthread of every core
    npu = topo.count("PU")
    yield Case("hwtcpus.%s.ppr-core" % topo.name, "hwtcpus", topo, "ppr",
               "node0:%d" % npu, [("node0", npu)],
               map_by="ppr:%d:core:hwtcpus" % topo.pus_per_core, n=npu,
               expect="map", expect_single_pu=True)

    # per-app: only the app that asked for hwthreads binds to one; the app
    # that counts cores keeps its core binding (checked by golden-free
    # construction: its procs are simply not held to the one-PU rule)
    yield Case("hwtcpus.%s.perapp" % topo.name, "hwtcpus", topo, "even",
               hostspec, pool,
               apps=[AppSpec(4, map_by="core:hwtcpus"),
                     AppSpec(2, map_by="core")],
               expect="map", expect_single_pu=True, single_pu_apps=(0,))


def generate_cases(topos, layouts, ns, full):
    cases = []
    for topo in topos:
        cases.extend(matrix_cases(topo, layouts, ns))
        cases.extend(negative_cases(topo))
        cases.extend(group_cases(topo))
        cases.extend(hostcap_cases(topo))
        cases.extend(device_cases(topo))
        cases.extend(nic_cases(topo))
        cases.extend(perapp_cases(topo))
        cases.extend(hwtcpus_cases(topo))
    return cases


# ===========================================================================
# Invariants (Phase 5)
# ===========================================================================

def _flat_procs(pmap):
    out = []
    for node in pmap.nodes:
        for p in node.procs:
            out.append((node, p))
    return out


def _node_counts(pmap):
    return [(node.name, len(node.procs)) for node in pmap.nodes]


def _expected_block_fill(pool, n):
    """byslot/object placement: fill each node's slots in pool order."""
    counts = {}
    rem = n
    for name, slots in pool:
        take = min(slots, rem)
        if take > 0:
            counts[name] = take
            rem -= take
    return counts  # nodes that get 0 are omitted


def _expected_rr_nodes(pool, n):
    """bynode placement: round-robin across nodes in order."""
    counts = {name: 0 for name, _ in pool}
    i = 0
    for _ in range(n):
        counts[pool[i % len(pool)][0]] += 1
        i += 1
    return {k: v for k, v in counts.items() if v > 0}


def _expected_rank_by_node(node_order, counts_by_name, n):
    """Round-robin rank assignment across nodes honoring per-node capacity."""
    rem = dict(counts_by_name)
    sets = {name: set() for name in node_order}
    order = list(node_order)
    if not order:
        # no nodes to place onto - nothing to expect (a malformed parse
        # should already have been caught upstream; guard so we FAIL the
        # single case cleanly rather than dividing by zero)
        return sets
    r = 0
    idx = 0
    placed = 0
    guard = 0
    while placed < n and guard < n * (len(order) + 1) + 1:
        name = order[idx % len(order)]
        idx += 1
        guard += 1
        if rem.get(name, 0) > 0:
            sets[name].add(r)
            rem[name] -= 1
            r += 1
            placed += 1
    return sets


def check_universal(case, pmap):
    v = []
    n = case.n if not case.apps else sum(app.n for app in case.apps)
    flat = _flat_procs(pmap)

    # U1 policy strings
    if case.map_by and ":" not in case.map_by and case.map_by in MAP_DISPLAY:
        exp = MAP_DISPLAY[case.map_by]
        if pmap.map_base != exp:
            v.append(("U1", "map policy %s != expected %s"
                      % (pmap.map_base, exp)))
    if case.rank_by and case.rank_by in ("slot", "node", "fill", "span"):
        if pmap.rank_policy != case.rank_by.upper():
            v.append(("U1", "rank policy %s != %s"
                      % (pmap.rank_policy, case.rank_by.upper())))
    if case.bind_to and bind_object(case.bind_to) in BIND_DISPLAY:
        # the display carries the qualifiers too ("CORE:OVERLOAD-ALLOWED"),
        # so compare the object each side names, not the whole word
        shown = (pmap.bind_policy or "").split(":", 1)[0]
        if shown not in BIND_DISPLAY[bind_object(case.bind_to)]:
            v.append(("U1", "bind policy %s not in %s"
                      % (pmap.bind_policy, BIND_DISPLAY[bind_object(case.bind_to)])))

    # U2 total procs
    total = len(flat)
    if total != n:
        v.append(("U2", "placed %d procs, expected %d" % (total, n)))

    # U3 ranks are a permutation of 0..n-1
    ranks = sorted(p.rank for _, p in flat)
    if ranks != list(range(n)):
        v.append(("U3", "ranks %s != 0..%d" % (ranks, n - 1)))

    # U4 per-node Num procs matches listed
    for node in pmap.nodes:
        if node.numprocs != len(node.procs):
            v.append(("U4", "%s Num procs=%d but %d listed"
                      % (node.name, node.numprocs, len(node.procs))))

    # U5 app indices
    if case.apps:
        valid = set(range(len(case.apps)))
    else:
        valid = {0}
    for _, p in flat:
        if p.app not in valid:
            v.append(("U5", "rank %d has App %d not in %s"
                      % (p.rank, p.app, valid)))
            break

    # U7 bound references existing cores
    for _, p in flat:
        if p.bound is not None:
            cs = p.bound.core_set(case.topo)
            if not cs <= case.topo.all_cores:
                v.append(("U7", "rank %d bound to cores %s outside topology"
                          % (p.rank, sorted(cs))))
                break
    return v


def check_mapping(case, pmap):
    v = []
    if case.expect_counts is not None:
        actual = dict(_node_counts(pmap))
        if actual != case.expect_counts:
            v.append(("M-counts", "node counts %s != expected %s"
                      % (actual, case.expect_counts)))
        return v
    if case.apps:
        return v  # multi-app placement shape is pinned by golden snapshots
    if not case.map_by or ":" in case.map_by or case.map_by not in MAP_BY:
        return v
    n = case.n
    total_slots = sum(s for _, s in case.pool)
    actual = dict(_node_counts(pmap))
    if case.map_by == "node":
        # bynode: round-robin across nodes
        exp = _expected_rr_nodes(case.pool, n)
        if actual != exp:
            v.append(("M-node", "node counts %s != round-robin %s"
                      % (actual, exp)))
    elif case.map_by == "slot":
        # byslot: block-fill nodes in pool order (only checkable up to slots;
        # past total slots the oversubscribe spread is left to golden)
        if n <= total_slots:
            exp = _expected_block_fill(case.pool, n)
            if actual != exp:
                v.append(("M-slot",
                          "node counts %s != block-fill %s" % (actual, exp)))
    else:
        # object-level maps (non-span) are front-loaded like by-slot: each
        # node is filled with what it offers - round-robin across that node's
        # objects - before the mapper moves to the next one.  So while the job
        # fits in the allocation the shape is a block fill, which for the
        # common case of a job smaller than the first node is "everything on
        # the first node".  (--map-by node / :SPAN are the directives that
        # spread across nodes.)  Past the total slot count the procs left over
        # come back around to oversubscribe, and that spread is left to
        # golden, exactly as for by-slot.
        if n <= total_slots:
            exp = _expected_block_fill(case.pool, n)
            if actual != exp:
                v.append(("M-%s" % case.map_by,
                          "node counts %s != block-fill %s" % (actual, exp)))
    return v


def check_ranking(case, pmap):
    v = []
    if case.apps:
        return v  # multi-app ranking shape is pinned by golden snapshots
    if not case.rank_by or (case.map_by and ":" in case.map_by):
        return v
    n = case.n
    flat = _flat_procs(pmap)
    # mapped by node or slot, the object fill and span rank over is the node:
    # fill ranks each node in turn, span goes round them
    by = case.rank_by
    if case.map_by in ("node", "slot"):
        by = {"fill": "slot", "span": "node"}.get(by, by)
    if by == "slot":
        order = [p.rank for _, p in flat]
        if order != list(range(n)):
            v.append(("R-slot", "ranks in placement order %s != 0..%d"
                      % (order, n - 1)))
    elif by == "node":
        node_order = [node.name for node in pmap.nodes]
        counts = {node.name: len(node.procs) for node in pmap.nodes}
        exp = _expected_rank_by_node(node_order, counts, n)
        actual = {node.name: set(p.rank for p in node.procs)
                  for node in pmap.nodes}
        if actual != exp:
            v.append(("R-node", "rank sets %s != round-robin %s"
                      % (actual, exp)))
    # fill/span cross-node shape is pinned by golden snapshots, not asserted
    return v


def bind_object(bind_to):
    """The object named by a --bind-to spec, with any qualifiers dropped.

    "core:overload-allowed" binds to a core; the qualifier says what may
    happen when the cores run out, not what is bound to.  Looking the whole
    string up in BIND_LEVEL raised a KeyError and failed the case as a
    checker error - which reads like a defect in the mapper rather than a
    gap in the harness."""
    if not bind_to:
        return bind_to
    return bind_to.split(":", 1)[0]


def check_binding(case, pmap):
    v = []
    if not case.bind_to:
        return v
    flat = _flat_procs(pmap)
    if bind_object(case.bind_to) == "none":
        for _, p in flat:
            if p.bound is not None:
                v.append(("B-none", "rank %d is bound but bind-to none"
                          % p.rank))
                break
        return v
    level = BIND_LEVEL[bind_object(case.bind_to)]
    spans = case.topo.spans_at(level)
    for _, p in flat:
        if p.bound is None:
            v.append(("B-%s" % case.bind_to, "rank %d unbound" % p.rank))
            break
        if p.bound.core_set(case.topo) not in spans:
            v.append(("B-%s" % case.bind_to,
                      "rank %d bound to cores %s, not a %s span"
                      % (p.rank, sorted(p.bound.core_set(case.topo)), level)))
            break
    return v


def check_perapp_binding(case, pmap):
    """For MPMD cases that bind explicitly per app, verify each app's procs
    land on a span of the object that app asked to bind to.  An explicit
    per-app --bind-to takes effect regardless of the mapping policy, so this is
    asserted directly rather than left to golden."""
    v = []
    if not case.apps:
        return v
    flat = _flat_procs(pmap)
    for idx, app in enumerate(case.apps):
        if not app.bind_to:
            continue
        if app.bind_to == "none":
            for _, p in flat:
                if p.app == idx and p.bound is not None:
                    v.append(("PA-none", "app %d rank %d bound but bind-to none"
                              % (idx, p.rank)))
                    break
            continue
        level = BIND_LEVEL[bind_object(app.bind_to)]
        spans = case.topo.spans_at(level)
        for _, p in flat:
            if p.app != idx:
                continue
            if p.bound is None:
                v.append(("PA-%s" % app.bind_to,
                          "app %d rank %d unbound" % (idx, p.rank)))
                break
            if p.bound.core_set(case.topo) not in spans:
                v.append(("PA-%s" % app.bind_to,
                          "app %d rank %d bound to cores %s, not a %s span"
                          % (idx, p.rank, sorted(p.bound.core_set(case.topo)), level)))
                break
    return v


def check_single_pu(case, pmap):
    v = []
    if not case.expect_single_pu:
        return v
    seen = {}
    for node, p in _flat_procs(pmap):
        if case.single_pu_apps is not None and p.app not in case.single_pu_apps:
            continue
        b = p.bound
        if b is None:
            v.append(("B-hwt", "rank %d unbound" % p.rank))
            break
        if b.child_level not in ("hwt", "pu") or b.lo != b.hi:
            v.append(("B-hwt", "rank %d bound to %s:L%d-%d, not one hwthread"
                      % (p.rank, b.child_level, b.lo, b.hi)))
            break
        key = (node.name, b.lo)
        if key in seen:
            v.append(("B-hwt", "ranks %d and %d share hwthread %d on %s"
                      % (seen[key], p.rank, b.lo, node.name)))
            break
        seen[key] = p.rank
    return v


def check_case(case, pmap):
    violations = []
    violations += check_universal(case, pmap)
    violations += check_mapping(case, pmap)
    violations += check_ranking(case, pmap)
    violations += check_binding(case, pmap)
    violations += check_perapp_binding(case, pmap)
    violations += check_single_pu(case, pmap)
    return violations


# ===========================================================================
# Reporting and orchestration (Phase 6 / 7)
# ===========================================================================

def golden_path(golden_dir, case):
    return os.path.join(golden_dir, case.topo.name, case.id + ".map")


def is_curated_golden(c):
    """A small, human-reviewable subset pinned by golden snapshots."""
    if c.group in ("oversubscribe", "ppr", "multiapp", "perapp", "device"):
        return True
    if c.group == "matrix" and c.expect == "map":
        # one representative per map-by (even layout, rank slot, bind none)
        if (c.layout == "even" and c.n == 7 and c.rank_by == "slot"
                and c.bind_to == "none"):
            return True
        # ranking + binding variety on the core map
        if (c.layout == "even" and c.n == 7 and c.map_by == "core"
                and c.bind_to == "core"):
            return True
    return False


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--topo", action="append", default=[],
                    help="explicit topology XML (repeatable); overrides discovery")
    ap.add_argument("--topo-dir", default=None,
                    help="directory to discover *.xml topologies in")
    ap.add_argument("--filter", default=None,
                    help="glob over case ids to select a subset")
    ap.add_argument("--layouts", default=None,
                    help="comma list of layouts (default: even,uneven; full adds single)")
    ap.add_argument("--full", action="store_true",
                    help="run the full layout x N cross product")
    ap.add_argument("--list", action="store_true",
                    help="list case ids without running")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--golden", action="store_true",
                    help="compare normalized output to golden snapshots")
    ap.add_argument("--update-golden", action="store_true",
                    help="regenerate golden snapshots")
    ap.add_argument("--golden-dir", default=None)
    args = ap.parse_args(argv)

    here = os.path.dirname(os.path.abspath(__file__))
    # this script lives at <top_srcdir>/test/offline, so the source-tree root
    # is two levels up.  Automake's `make check` exports top_srcdir directly;
    # fall back to deriving it so a by-hand "./run_offline_maps.py" also finds
    # test/topologies (a one-level fallback yields test/test/topologies).
    top_srcdir = os.environ.get("top_srcdir") or os.path.dirname(os.path.dirname(here))
    top_builddir = os.environ.get("top_builddir")
    golden_dir = args.golden_dir or os.path.join(here, "golden")

    # discover topologies
    if args.topo:
        topo_paths = args.topo
    else:
        topo_dir = (args.topo_dir
                    or os.path.join(top_srcdir, "test", "topologies"))
        topo_paths = sorted(glob.glob(os.path.join(topo_dir, "*.xml")))
    if not topo_paths:
        print("SKIP: no topology XML files found", file=sys.stderr)
        return SKIP

    prterun = locate_prterun(top_builddir)
    if not prterun:
        print("SKIP: no prterun/prte executable found", file=sys.stderr)
        return SKIP
    prterun_exe = prterun[0]

    topos = []
    for p in topo_paths:
        try:
            topos.append(TopoModel.from_xml(p))
        except Exception as e:  # noqa
            print("SKIP: cannot parse topology %s: %s" % (p, e),
                  file=sys.stderr)
            return SKIP
    topo_path_by_name = {t.name: p for t, p in zip(topos, topo_paths)}

    if args.layouts:
        layouts = args.layouts.split(",")
        ns = [7, 12]
    elif args.full:
        layouts = ["single", "even", "uneven"]
        ns = [7, 12]
    else:
        layouts = ["even", "uneven"]
        ns = [7]

    cases = generate_cases(topos, layouts, ns, args.full)
    if args.filter:
        cases = [c for c in cases if fnmatch.fnmatch(c.id, args.filter)]

    if args.list:
        for c in cases:
            print(c.id)
        print("# %d cases" % len(cases))
        return 0

    print("prterun: %s" % prterun_exe)
    print("topologies: %s" % ", ".join(t.name for t in topos))
    print("cases: %d (layouts=%s, ns=%s)\n" % (len(cases), layouts, ns))

    n_pass = n_fail = n_skip = 0
    start = time.time()

    for c in cases:
        topo_path = topo_path_by_name[c.topo.name]
        try:
            res = run_case(prterun, topo_path, c)
        except Exception as e:  # noqa
            print("FAIL %s harness-error: %s" % (c.id, e))
            n_fail += 1
            continue

        if c.expect == "reject":
            if res.mapped:
                print("FAIL %s expected-reject but produced a map" % c.id)
                _dump(res)
                n_fail += 1
            elif c.expect_banner and (c.expect_banner not in res.out):
                print("FAIL %s rejected but banner %r not found"
                      % (c.id, c.expect_banner))
                _dump(res)
                n_fail += 1
            else:
                n_pass += 1
                if args.verbose:
                    print("PASS %s (rejected: %s)" % (c.id, res.banner))
            continue

        # expect a map
        if not res.mapped:
            print("FAIL %s expected a map but was rejected: %s"
                  % (c.id, res.banner))
            _dump(res)
            n_fail += 1
            continue

        try:
            pmap = parse_map(res.out)
        except ParseError as e:
            print("FAIL %s parse-error: %s" % (c.id, e))
            _dump(res)
            n_fail += 1
            continue

        try:
            violations = check_case(c, pmap)
        except Exception as e:  # noqa - one broken case must not abort the run
            print("FAIL %s checker-error: %s: %s"
                  % (c.id, type(e).__name__, e))
            _dump(res)
            n_fail += 1
            continue

        if (args.update_golden or args.golden) and is_curated_golden(c):
            gp = golden_path(golden_dir, c)
            if args.update_golden:
                os.makedirs(os.path.dirname(gp), exist_ok=True)
                with open(gp, "w") as f:
                    f.write(normalize(res.out))
            elif not os.path.exists(gp):
                violations.append(("golden", "no golden file %s" % gp))
            else:
                with open(gp) as f:
                    want = f.read()
                if normalize(res.out) != want:
                    violations.append(("golden", "output differs from golden"))

        if violations:
            for inv, msg in violations:
                print("FAIL %s %s: %s" % (c.id, inv, msg))
            _dump(res)
            n_fail += 1
        else:
            n_pass += 1
            if args.verbose:
                print("PASS %s" % c.id)

    elapsed = time.time() - start
    print("\n==== %d pass, %d fail, %d skip in %.1fs ===="
          % (n_pass, n_fail, n_skip, elapsed))
    return 1 if n_fail else 0


def _dump(res):
    print("    cmd: %s" % " ".join(res.argv))
    for line in normalize(res.out).splitlines():
        print("    | %s" % line)


if __name__ == "__main__":
    sys.exit(main())
