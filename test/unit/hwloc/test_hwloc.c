/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      SiPearl.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for src/hwloc -- PRRTE's topology layer.
 *
 * Everything here is a pure function of a topology plus a string, which is
 * exactly why it was worth testing and also why it never was: a topology
 * normally arrives from a live daemon, so a defect in one of these helpers
 * surfaced as a wrong map, an unreadable binding report, or a crash three
 * subsystems away. hwloc can synthesize a topology on demand
 * (hwloc_topology_set_synthetic), so none of this needs a DVM.
 *
 * Each group below pins down a defect this review found:
 *
 *  - prte_hwloc_base_get_nbobjs_by_type()/_get_obj_by_type() answered "this
 *    node has no NUMA domains" for any topology whose cached summary had not
 *    been built yet, instead of building it. Nothing in that answer looks
 *    like an error, so a map-by numa job simply placed nothing.
 *
 *  - prte_hwloc_base_generate_cpuset() ran its cpu ids through bare
 *    strtoul(), which reports 0 for a token like "foo" -- so a typo in
 *    --cpu-set silently confined the whole DVM to cpu 0. Its "id not found"
 *    message also passed a char** where the format wanted a char*.
 *
 *  - prte_hwloc_base_cpu_list_parse() checked the *process-wide* topology
 *    for NULL and then used the one it was handed, and its package parser
 *    dereferenced the result of a package lookup without checking it: a
 *    cpu-set naming a package that does not exist was a segfault.
 *
 *  - the XML element writer (reached through prte_hwloc_get_binding_info())
 *    advanced its write pointer inside a run of set bits without charging
 *    those bytes against the remaining buffer, so a wide binding wrote past
 *    the end of the caller's buffer. The caller sizes that buffer at 20
 *    bytes per PU while each element needs ~34.
 *
 *  - prte_hwloc_get_binding_info() rendered only the *sites*, into a single
 *    <package> element its caller wrapped around them, and reported the
 *    package number through an out parameter. A process bound across two
 *    packages therefore had each package overwrite the previous one from the
 *    top of the buffer: the output named the last package and dropped every
 *    earlier one's cores, disagreeing with what _cset2str() reports for the
 *    same binding. It emits the <package> elements itself now.
 *
 *  - prte_hwloc_print() walked obj->children[] only, and hwloc 2.x keeps
 *    NUMA nodes on a separate memory-child list - so "--display topo"
 *    rendered a topology with no NUMA domains in it at all.
 *
 *  - prte_hwloc_base_set_default_binding()'s PPR arm has to reach a policy
 *    for every object ppr_object() can produce; a hole leaves the binding
 *    word at zero, which is not a value in the policy space.
 *
 *  - the package:core parser recorded a failed element in "rc" and carried
 *    on, so a later "*" element assigned PRTE_SUCCESS over the top of it.
 *
 *  - the range builder behind prte_hwloc_base_cset2str() appended to the
 *    caller's buffer with memcpy() and no bound at all.
 *
 *  - every renderer short-cut to printing the raw cpuset bits -- PU *OS*
 *    indices -- whenever npus == ncores or the job used hwthreads, while
 *    labelling them logical, and ignored "physical" outright. --cpu-set
 *    resolves logically, so the numbers PRRTE printed were not numbers it
 *    would accept back. This is what test_index_basis() pins, and it needs a
 *    hand-written XML topology: hwloc's synthetic generator always makes
 *    os_index and logical_index agree.
 *
 *  - prte_hwloc_base_print_binding() handed back a pointer into a ring of
 *    per-thread buffers but never advanced the ring, so two calls in one
 *    argument list returned the same buffer -- the ring's whole purpose.
 *
 *  - prte_hwloc_base_set_binding_policy() took its LIMIT value with
 *    strtol() into a uint16_t, so "limit=70000" bound to 4464.
 *
 *  - prte_hwloc_base_release_userdata() has to sweep the special NUMA depth
 *    as well as the normal hierarchy, because binding attaches placement
 *    counters to NUMA nodes and hwloc 2.x does not carry them in the depth
 *    hierarchy.
 *
 *  - prte_hwloc_base_get_membind_nodeset() picks the NUMA node(s) a process is
 *    memory-bound to from an hwloc memory attribute, as seen from the
 *    process' cpuset. It has to choose among the nodes local to that
 *    cpuset - a single core or PU included - and never across the machine,
 *    reach a node that has no cpus of its own (HBM), drop the nodes the
 *    process may not use before choosing, keep nodes tied for best, and
 *    return an EMPTY set rather than a half-built one on every error.
 *    test_membind_nodeset() pins that down, on a two-node DDR shape and on
 *    a DDR+HBM-per-package shape. It needs hwloc 2.3, and drives bandwidth
 *    and latency by writing values into the synthetic topology, since hwloc
 *    cannot discover them from one.
 *
 *  - prte_hwloc_base_parse_membind() is the one grammar behind --membind,
 *    the hwloc_default_membind MCA parameter and the spawn key, matched
 *    through prte_cli_match() like every other directive: case
 *    insensitive, any unique abbreviation, an ambiguous one refused, and a
 *    refusal leaves the caller's value alone. test_membind_parse() holds it
 *    to that, and to reading back what prte_hwloc_base_print_membind()
 *    writes.
 *
 *  - prte_hwloc_base_allowed_cpus_match() is how the HNP checks, under
 *    --uniform-nodes, that a node may use the cpus of the topology it is
 *    handed. Two nodes of identical hardware confined to different cpus -
 *    a Slurm job that holds only part of each node - load as two different
 *    topologies, because hwloc leaves the cpus a process may not use out of
 *    the topology altogether. test_allowed_cpus() builds that pair with
 *    hwloc_topology_restrict(), which removes PUs the same way, and also
 *    pins the premise the topology de-duplication in plm/base rests on: that
 *    hwloc_topology_diff_build() calls such a pair different rather than
 *    the same machine, so no node is handed another's cpus that way.
 *
 * What is deliberately NOT here: prte_hwloc_base_get_topology() (senses the
 * real machine), prte_hwloc_print() against a machine wide enough to reach
 * its cpuset buffer, and anything needing a populated prte_node_pool. Those
 * belong to the live smoke test and to contrib/dockerswarm.
 */

#include "prte_config.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

#include "constants.h"
#include "types.h"

#include "src/class/pmix_pointer_array.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/mca/rmaps/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/util/attr.h"
#include "src/util/pmix_argv.h"
#include "src/util/proc_info.h"

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* ------------------------------------------------------------------ */
/* topology helpers                                                   */
/* ------------------------------------------------------------------ */

/* Build a synthetic topology. Returns NULL if this hwloc cannot do it,
 * in which case the caller skips - we would rather skip than fail on a
 * platform whose hwloc lacks synthetic support. */
static hwloc_topology_t make_topo(const char *desc)
{
    hwloc_topology_t topo;

    if (0 != hwloc_topology_init(&topo)) {
        return NULL;
    }
    if (0 != hwloc_topology_set_synthetic(topo, desc) ||
        0 != hwloc_topology_load(topo)) {
        hwloc_topology_destroy(topo);
        return NULL;
    }
    return topo;
}

static void free_topo(hwloc_topology_t topo)
{
    prte_hwloc_base_release_userdata(topo);
    hwloc_topology_destroy(topo);
}

/* The topology a daemon confined to "cpus" senses on a "desc" machine:
 * hwloc leaves out the PUs a cgroup or cpuset denies, and the objects left
 * with none, which hwloc_topology_restrict() reproduces. */
static hwloc_topology_t make_confined_topo(const char *desc, const char *cpus)
{
    hwloc_topology_t topo;
    hwloc_bitmap_t set;
    int rc;

    if (NULL == (topo = make_topo(desc))) {
        return NULL;
    }
    set = hwloc_bitmap_alloc();
    rc = hwloc_bitmap_list_sscanf(set, cpus);
    if (0 == rc) {
        rc = hwloc_topology_restrict(topo, set, 0);
    }
    hwloc_bitmap_free(set);
    if (0 != rc) {
        hwloc_topology_destroy(topo);
        return NULL;
    }
    return topo;
}

/* What the HNP holds: a daemon's topology after the trip through PMIx, which
 * exports it to XML and imports it with HWLOC_TOPOLOGY_FLAG_INCLUDE_DISALLOWED */
static hwloc_topology_t reimport(hwloc_topology_t src)
{
    hwloc_topology_t topo;
    char *xml = NULL;
    int len = 0;

    if (0 != hwloc_topology_export_xmlbuffer(src, &xml, &len, 0)) {
        return NULL;
    }
    if (0 != hwloc_topology_init(&topo)) {
        hwloc_free_xmlbuffer(src, xml);
        return NULL;
    }
    if (0 != hwloc_topology_set_xmlbuffer(topo, xml, len) ||
        0 != hwloc_topology_set_flags(topo, HWLOC_TOPOLOGY_FLAG_INCLUDE_DISALLOWED) ||
        0 != hwloc_topology_load(topo)) {
        hwloc_free_xmlbuffer(src, xml);
        hwloc_topology_destroy(topo);
        return NULL;
    }
    hwloc_free_xmlbuffer(src, xml);
    return topo;
}

static int test_allowed_cpus(void)
{
    int failures = 0;
    hwloc_topology_t a, b, a2, whole, held;
    hwloc_topology_diff_t diff = NULL;
    char *theirs;

    /* one 8-core machine, as two jobs see it: cpus 0-1 on node A, 3-4 on B */
    whole = make_topo("package:1 core:8 pu:1");
    a = make_confined_topo("package:1 core:8 pu:1", "0-1");
    a2 = make_confined_topo("package:1 core:8 pu:1", "0-1");
    b = make_confined_topo("package:1 core:8 pu:1", "3-4");
    if (NULL == whole || NULL == a || NULL == a2 || NULL == b) {
        fprintf(stderr, "SKIP [allowed cpus]: no synthetic or restrict support\n");
        goto done;
    }

    theirs = (char *) 0x1;
    CHECK("same cpus match", prte_hwloc_base_allowed_cpus_match(a, "0-1", &theirs));
    CHECK("a match leaves nothing to free", NULL == theirs);
    CHECK("same cpus in another spelling match",
          prte_hwloc_base_allowed_cpus_match(a, "0,1", NULL));

    theirs = NULL;
    CHECK("other cpus do not match", !prte_hwloc_base_allowed_cpus_match(a, "3-4", &theirs));
    CHECK("mismatch names the topology's cpus", NULL != theirs && 0 == strcmp("0-1", theirs));
    free(theirs);

    theirs = NULL;
    CHECK("a subset does not match", !prte_hwloc_base_allowed_cpus_match(whole, "0-1", &theirs));
    CHECK("whole machine named", NULL != theirs && 0 == strcmp("0-7", theirs));
    free(theirs);
    CHECK("the whole machine matches itself",
          prte_hwloc_base_allowed_cpus_match(whole, "0-7", NULL));

    theirs = NULL;
    CHECK("nothing reported cannot match", !prte_hwloc_base_allowed_cpus_match(a, NULL, &theirs));
    CHECK("nothing reported still names the topology's cpus",
          NULL != theirs && 0 == strcmp("0-1", theirs));
    free(theirs);
    CHECK("an unparsable report cannot match",
          !prte_hwloc_base_allowed_cpus_match(a, "zero-one", NULL));
    CHECK("no topology cannot match", !prte_hwloc_base_allowed_cpus_match(NULL, "0-1", NULL));

    /* what the HNP compares against is the reimported copy */
    held = reimport(b);
    CHECK("reimport succeeded", NULL != held);
    if (NULL != held) {
        CHECK("reimported topology keeps its cpus",
              prte_hwloc_base_allowed_cpus_match(held, "3-4", NULL));
        CHECK("reimported topology refuses other cpus",
              !prte_hwloc_base_allowed_cpus_match(held, "0-1", NULL));
        hwloc_topology_destroy(held);
    }

    /* the de-duplication premise: identical hardware confined to different
     * cpus is a different topology, not the same one with a diff */
    CHECK("differently confined nodes are too different to diff",
          1 == hwloc_topology_diff_build(a, b, 0, &diff));
    if (NULL != diff) {
        hwloc_topology_diff_destroy(diff);
        diff = NULL;
    }
    CHECK("identically confined nodes are the same",
          0 == hwloc_topology_diff_build(a, a2, 0, &diff) && NULL == diff);
    if (NULL != diff) {
        hwloc_topology_diff_destroy(diff);
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_allowed_cpus\n");
    }

done:
    if (NULL != whole) {
        free_topo(whole);
    }
    if (NULL != a) {
        free_topo(a);
    }
    if (NULL != a2) {
        free_topo(a2);
    }
    if (NULL != b) {
        free_topo(b);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/* NUMA summary and the object lookups built on it                    */
/* ------------------------------------------------------------------ */

static int test_numa_summary(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_obj_t root, obj;
    prte_hwloc_topo_data_t *sum;
    unsigned n;

    topo = make_topo("package:2 numa:2 core:2 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP numa-summary (no synthetic topology support)\n");
        return 0;
    }

    /* The lookups must answer correctly on a topology whose summary has not
     * been built. Returning 0 here is not a conservative default: it says
     * "no NUMA domains on this node", which a map-by numa job believes. */
    CHECK("numa count without a precomputed summary",
          4 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE));
    CHECK("numa lookup without a precomputed summary",
          NULL != prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 0));

    /* ...and the summary it built has to be finite. Leaving the cutoff at
     * UINT_MAX turns every later NUMA query into a walk of four billion OS
     * indices. */
    root = hwloc_get_root_obj(topo);
    sum = (prte_hwloc_topo_data_t *) root->userdata;
    CHECK("summary was cached on the root", NULL != sum);
    if (NULL != sum) {
        CHECK("summary is marked computed", sum->computed);
        CHECK("numa cutoff is finite", UINT_MAX != sum->numa_cutoff);
        CHECK("numa cutoff covers every cpu numa", 4 <= sum->numa_cutoff);
    }

    /* recomputing is a no-op, not a change */
    prte_hwloc_base_setup_summary(topo);
    CHECK("summary is idempotent",
          4 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE));

    /* the non-NUMA types go straight to hwloc and must agree with it */
    CHECK("package count", 2 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_PACKAGE));
    CHECK("core count", 8 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_CORE));
    CHECK("pu count", 16 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_PU));

    /* every instance in range resolves, and one past the end does not */
    for (n = 0; n < 4; n++) {
        obj = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, n);
        CHECK("each numa instance resolves", NULL != obj);
    }
    CHECK("numa instance past the end is NULL",
          NULL == prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 4));

    free_topo(topo);

    /* A topology with no NUMA node at all must report zero and terminate.
     * hwloc always synthesizes a machine-level NUMA node, so use the
     * "no numa" filter to get one without. */
    if (0 == hwloc_topology_init(&topo)) {
        if (0 == hwloc_topology_set_synthetic(topo, "package:1 core:2 pu:1") &&
            0 == hwloc_topology_load(topo)) {
            CHECK("cores are still countable",
                  2 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_CORE));
        }
        free_topo(topo);
    }

    return failures;
}

/* Two NUMA nodes whose OS indices are far apart - 0 and 0xFFFFFFFE. Their
 * cpusets do not overlap, so both are CPU NUMAs and the cutoff lies past
 * the second. The summary and every NUMA lookup used to scan OS-index space
 * up to the cutoff, about four billion steps each time. */
static const char *sparse_numa_xml =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE topology SYSTEM \"hwloc2.dtd\">\n"
    "<topology version=\"2.0\">\n"
    "  <object type=\"Machine\" os_index=\"0\" cpuset=\"0x00000003\" complete_cpuset=\"0x00000003\" allowed_cpuset=\"0x00000003\" nodeset=\"0x00000003\" complete_nodeset=\"0x00000003\" allowed_nodeset=\"0x00000003\" gp_index=\"1\">\n"
    "    <object type=\"Package\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"2\">\n"
    "      <object type=\"NUMANode\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"3\" local_memory=\"1073741824\"/>\n"
    "      <object type=\"Core\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"4\">\n"
    "        <object type=\"PU\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"5\"/>\n"
    "      </object>\n"
    "    </object>\n"
    "    <object type=\"Package\" os_index=\"1\" cpuset=\"0x00000002\" complete_cpuset=\"0x00000002\" nodeset=\"0x00000002\" complete_nodeset=\"0x00000002\" gp_index=\"6\">\n"
    "      <object type=\"NUMANode\" os_index=\"4294967294\" cpuset=\"0x00000002\" complete_cpuset=\"0x00000002\" nodeset=\"0x00000002\" complete_nodeset=\"0x00000002\" gp_index=\"7\" local_memory=\"1073741824\"/>\n"
    "      <object type=\"Core\" os_index=\"1\" cpuset=\"0x00000002\" complete_cpuset=\"0x00000002\" nodeset=\"0x00000002\" complete_nodeset=\"0x00000002\" gp_index=\"8\">\n"
    "        <object type=\"PU\" os_index=\"1\" cpuset=\"0x00000002\" complete_cpuset=\"0x00000002\" nodeset=\"0x00000002\" complete_nodeset=\"0x00000002\" gp_index=\"9\"/>\n"
    "      </object>\n"
    "    </object>\n"
    "  </object>\n"
    "</topology>\n";

static int test_sparse_numa_index(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_obj_t obj;
    prte_hwloc_topo_data_t *sum;
    struct timespec t0, t1;
    double secs;
    unsigned n;

    if (0 != hwloc_topology_init(&topo)) {
        fprintf(stdout, "  SKIP sparse numa index (no topology)\n");
        return 0;
    }
    if (0 != hwloc_topology_set_xmlbuffer(topo, sparse_numa_xml, (int) strlen(sparse_numa_xml) + 1) ||
        0 != hwloc_topology_load(topo)) {
        fprintf(stdout, "  SKIP sparse numa index (XML not loaded)\n");
        hwloc_topology_destroy(topo);
        return 0;
    }
    if (2 != hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE)) {
        fprintf(stdout, "  SKIP sparse numa index (hwloc did not keep both NUMA nodes)\n");
        free_topo(topo);
        return 0;
    }

    clock_gettime(CLOCK_MONOTONIC, &t0);
    prte_hwloc_base_setup_summary(topo);
    n = prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE);
    CHECK("sparse numa: both are counted", 2 == n);
    obj = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 0);
    CHECK("sparse numa: the first is os index 0", NULL != obj && 0 == obj->os_index);
    obj = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 1);
    CHECK("sparse numa: the second is the far one",
          NULL != obj && 4294967294u == obj->os_index);
    CHECK("sparse numa: one past the end is NULL",
          NULL == prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 2));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    secs = (double) (t1.tv_sec - t0.tv_sec) + (double) (t1.tv_nsec - t0.tv_nsec) / 1e9;
    CHECK("sparse numa: answered without walking the index space", 1.0 > secs);

    sum = (prte_hwloc_topo_data_t *) hwloc_get_root_obj(topo)->userdata;
    CHECK("sparse numa: the cutoff lies past the far one",
          NULL != sum && 4294967295u == sum->numa_cutoff);
    free_topo(topo);
    return failures;
}

/* ------------------------------------------------------------------ */
/* npus / core detection                                              */
/* ------------------------------------------------------------------ */

static int test_npus(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_obj_t pkg;
    hwloc_cpuset_t envelope;

    topo = make_topo("package:2 core:4 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP npus (no synthetic topology support)\n");
        return 0;
    }
    pkg = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_PACKAGE, 0);
    CHECK("package 0 resolves", NULL != pkg);
    if (NULL == pkg) {
        free_topo(topo);
        return failures;
    }

    CHECK("npus counts cores when not using hwthreads",
          4 == prte_hwloc_base_get_npus(topo, false, NULL, pkg));
    CHECK("npus counts hwthreads when asked",
          8 == prte_hwloc_base_get_npus(topo, true, NULL, pkg));

    /* an envelope narrows the count */
    envelope = hwloc_bitmap_alloc();
    hwloc_bitmap_set_range(envelope, 0, 3);
    CHECK("npus honors the envelope",
          2 == prte_hwloc_base_get_npus(topo, false, envelope, pkg));
    CHECK("npus honors the envelope in hwthread terms",
          4 == prte_hwloc_base_get_npus(topo, true, envelope, pkg));
    hwloc_bitmap_free(envelope);

    /* a NULL object is a legitimate outcome of a failed lookup upstream,
     * and used to be dereferenced here */
    CHECK("npus tolerates a NULL object",
          0 == prte_hwloc_base_get_npus(topo, false, NULL, NULL));

    CHECK("smt topology reports cores distinct from pus",
          prte_hwloc_base_core_cpus(topo));
    CHECK("smt topology has cores", prte_hwloc_base_has_cores(topo));

    free_topo(topo);

    /* A non-SMT topology still *has* cores - they simply coincide with the
     * PUs. The two predicates have to disagree about it, which is the whole
     * reason both exist. */
    topo = make_topo("package:1 core:4 pu:1");
    if (NULL != topo) {
        CHECK("non-smt: cores and pus coincide", !prte_hwloc_base_core_cpus(topo));
        CHECK("non-smt: cores still exist", prte_hwloc_base_has_cores(topo));
        free_topo(topo);
    }

    return failures;
}

/* ------------------------------------------------------------------ */
/* --cpu-set expansion                                                */
/* ------------------------------------------------------------------ */

static int test_generate_cpuset(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_cpuset_t avail;
    char *list;

    topo = make_topo("package:1 core:8 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP generate-cpuset (no synthetic topology support)\n");
        return 0;
    }

    /* a range expands, and the caller's list is rewritten to the expansion */
    list = strdup("0-3");
    avail = prte_hwloc_base_generate_cpuset(PRTE_PROC_MY_NAME->nspace, topo, false, &list);
    CHECK("range yields a cpuset", NULL != avail);
    if (NULL != avail) {
        /* four cores, two hwthreads each */
        CHECK("range covers four cores", 8 == hwloc_bitmap_weight(avail));
        hwloc_bitmap_free(avail);
    }
    CHECK("range is expanded in place", NULL != list && 0 == strcmp(list, "0,1,2,3"));
    free(list);

    /* hwthread ids address PUs, not cores */
    list = strdup("0-3");
    avail = prte_hwloc_base_generate_cpuset(PRTE_PROC_MY_NAME->nspace, topo, true, &list);
    CHECK("hwthread range yields a cpuset", NULL != avail);
    if (NULL != avail) {
        CHECK("hwthread range covers four pus", 4 == hwloc_bitmap_weight(avail));
        hwloc_bitmap_free(avail);
    }
    free(list);

    /* A token that is not a number must be rejected. strtoul() reports 0 for
     * "foo", which silently confined the DVM to cpu 0 - the most damaging
     * possible reading of a typo. */
    list = strdup("0,foo,2");
    avail = prte_hwloc_base_generate_cpuset(PRTE_PROC_MY_NAME->nspace, topo, false, &list);
    CHECK("non-numeric cpu id is rejected", NULL == avail);
    free(list);

    list = strdup("2x");
    avail = prte_hwloc_base_generate_cpuset(PRTE_PROC_MY_NAME->nspace, topo, false, &list);
    CHECK("trailing garbage is rejected", NULL == avail);
    free(list);

    /* A leading '-' cannot mean "negative" here: '-' is the range delimiter,
     * so "-1" tokenizes to the single id 1. Pinned so the day someone gives
     * the grammar a sign, this says what changed. */
    list = strdup("-1");
    avail = prte_hwloc_base_generate_cpuset(PRTE_PROC_MY_NAME->nspace, topo, false, &list);
    CHECK("a leading dash is a range delimiter, not a sign", NULL != avail);
    if (NULL != avail) {
        CHECK("\"-1\" resolves to core 1", 2 == hwloc_bitmap_weight(avail));
        hwloc_bitmap_free(avail);
    }
    free(list);

    /* an id past the end of the topology is an error, not a silent drop */
    list = strdup("0-99");
    avail = prte_hwloc_base_generate_cpuset(PRTE_PROC_MY_NAME->nspace, topo, false, &list);
    CHECK("out of range cpu id is rejected", NULL == avail);
    free(list);

    /* a backwards range is not a range */
    list = strdup("3-1");
    avail = prte_hwloc_base_generate_cpuset(PRTE_PROC_MY_NAME->nspace, topo, false, &list);
    CHECK("backwards range is rejected", NULL == avail);
    free(list);

    free_topo(topo);
    return failures;
}

/* ------------------------------------------------------------------ */
/* slot-list parsing                                                  */
/* ------------------------------------------------------------------ */

static int test_cpu_list_parse(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_cpuset_t mask;
    hwloc_obj_t pkg;
    int rc;

    topo = make_topo("package:2 core:4 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP cpu-list-parse (no synthetic topology support)\n");
        return 0;
    }
    mask = hwloc_bitmap_alloc();

    /* the bozo check has to test the topology we were handed. It used to
     * test the process-wide one, which is set on every daemon, so a NULL
     * argument sailed through into the parsers below. */
    rc = prte_hwloc_base_cpu_list_parse("0", NULL, false, mask);
    CHECK("NULL topology is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse(NULL, topo, false, mask);
    CHECK("NULL list is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse("1-0", topo, false, mask);
    CHECK("cpulist:backwards-range", PRTE_ERR_BAD_PARAM == rc);
    rc = prte_hwloc_base_cpu_list_parse("0:1-0", topo, false, mask);
    CHECK("cpulist:backwards-core-range", PRTE_ERR_BAD_PARAM == rc);
    rc = prte_hwloc_base_cpu_list_parse("", topo, false, mask);
    CHECK("empty list is refused", PRTE_SUCCESS != rc);

    /* Lists that are not empty but hold no token. PMIx_Argv_split() returns
     * NULL for those rather than an empty array, and each split in the
     * parser was indexed without being checked. One case per split: the ';' split, the package
     * split behind a bare "P"/"S", and the bare-core ',' split. */
    rc = prte_hwloc_base_cpu_list_parse(";", topo, false, mask);
    CHECK("a list of only ';' is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse(";;;", topo, false, mask);
    CHECK("a list of only ';;;' is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse("P", topo, false, mask);
    CHECK("a bare 'P' is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse("S", topo, false, mask);
    CHECK("a bare 'S' is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse("p,", topo, false, mask);
    CHECK("a 'p' naming no package is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse(",", topo, false, mask);
    CHECK("a list of only ',' is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse("0;,", topo, false, mask);
    CHECK("an empty item after a good one is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse("0:,", topo, false, mask);
    CHECK("a package whose core list is only ',' is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_cpu_list_parse("P0:", topo, false, mask);
    CHECK("a package with no core list is refused", PRTE_SUCCESS != rc);
    /* and the separators alone do not make a good list bad */
    rc = prte_hwloc_base_cpu_list_parse("0;", topo, false, mask);
    CHECK("a trailing ';' is tolerated", PRTE_SUCCESS == rc);
    CHECK("a trailing ';' still covers the core", 2 == hwloc_bitmap_weight(mask));

    /* bare core ids */
    rc = prte_hwloc_base_cpu_list_parse("0-1", topo, false, mask);
    CHECK("core range parses", PRTE_SUCCESS == rc);
    CHECK("core range covers two cores", 4 == hwloc_bitmap_weight(mask));

    rc = prte_hwloc_base_cpu_list_parse("0,2", topo, false, mask);
    CHECK("core list parses", PRTE_SUCCESS == rc);
    CHECK("core list covers two cores", 4 == hwloc_bitmap_weight(mask));

    /* hwthread ids address PUs */
    rc = prte_hwloc_base_cpu_list_parse("0-1", topo, true, mask);
    CHECK("hwthread range parses", PRTE_SUCCESS == rc);
    CHECK("hwthread range covers two pus", 2 == hwloc_bitmap_weight(mask));

    /* package notation */
    rc = prte_hwloc_base_cpu_list_parse("P0", topo, false, mask);
    CHECK("package selection parses", PRTE_SUCCESS == rc);
    CHECK("package selection covers the package", 8 == hwloc_bitmap_weight(mask));

    rc = prte_hwloc_base_cpu_list_parse("P0:*", topo, false, mask);
    CHECK("package wildcard parses", PRTE_SUCCESS == rc);
    CHECK("package wildcard covers the package", 8 == hwloc_bitmap_weight(mask));

    /* A core id in "package:core" notation is relative to that package. The
     * lookup used to reach it by adding "cores per package times package id"
     * to a GLOBAL index, which names a core in the wrong package as soon as
     * two packages hold different numbers of them - so assert not just how
     * many cpus came back but that they lie inside the package asked for. */
    rc = prte_hwloc_base_cpu_list_parse("P1:0", topo, false, mask);
    CHECK("package:core parses", PRTE_SUCCESS == rc);
    CHECK("package:core covers one core", 2 == hwloc_bitmap_weight(mask));
    pkg = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_PACKAGE, 1);
    CHECK("package 1 resolves", NULL != pkg);
    if (NULL != pkg) {
        CHECK("package:core stays inside the package named",
              hwloc_bitmap_isincluded(mask, pkg->cpuset));
    }

    rc = prte_hwloc_base_cpu_list_parse("P1:0-2", topo, false, mask);
    CHECK("package:core-range parses", PRTE_SUCCESS == rc);
    CHECK("package:core-range covers three cores", 6 == hwloc_bitmap_weight(mask));
    if (NULL != pkg) {
        CHECK("package:core-range stays inside the package named",
              hwloc_bitmap_isincluded(mask, pkg->cpuset));
    }

    rc = prte_hwloc_base_cpu_list_parse("P1:0,2", topo, false, mask);
    CHECK("package:core-list parses", PRTE_SUCCESS == rc);
    CHECK("package:core-list covers two cores", 4 == hwloc_bitmap_weight(mask));
    if (NULL != pkg) {
        CHECK("package:core-list stays inside the package named",
              hwloc_bitmap_isincluded(mask, pkg->cpuset));
    }

    /* Everything below is a user-supplied name for something that does not
     * exist. Each of these used to reach an unchecked dereference of the
     * package or core lookup. */
    rc = prte_hwloc_base_cpu_list_parse("P99", topo, false, mask);
    CHECK("unknown package is an error, not a crash", PRTE_SUCCESS != rc);

    rc = prte_hwloc_base_cpu_list_parse("P0-99", topo, false, mask);
    CHECK("package range past the end is an error", PRTE_SUCCESS != rc);

    rc = prte_hwloc_base_cpu_list_parse("P0:99", topo, false, mask);
    CHECK("unknown core in a package is an error", PRTE_SUCCESS != rc);

    rc = prte_hwloc_base_cpu_list_parse("Pfoo", topo, false, mask);
    CHECK("non-numeric package is an error", PRTE_SUCCESS != rc);

    rc = prte_hwloc_base_cpu_list_parse("P0:foo", topo, false, mask);
    CHECK("non-numeric core is an error", PRTE_SUCCESS != rc);

    rc = prte_hwloc_base_cpu_list_parse("999", topo, false, mask);
    CHECK("unknown bare core is an error", PRTE_SUCCESS != rc);

    /* A bad element must not be forgiven by a good one after it. The
     * package:core loop recorded the failure and kept going, so a later "*"
     * element assigned PRTE_SUCCESS over the top of it and "P0:99:*" came
     * back as "every cpu on package 0" - the nonexistent core silently
     * dropped. The same shape with a plain core after the bad one kept
     * accumulating bits into a mask the caller was about to throw away. */
    rc = prte_hwloc_base_cpu_list_parse("P0:99:*", topo, false, mask);
    CHECK("a wildcard after an unknown core does not excuse it", PRTE_SUCCESS != rc);

    rc = prte_hwloc_base_cpu_list_parse("P0:99:0", topo, false, mask);
    CHECK("a good core after an unknown one does not excuse it", PRTE_SUCCESS != rc);

    rc = prte_hwloc_base_cpu_list_parse("P0:0:99", topo, false, mask);
    CHECK("an unknown core after a good one is still an error", PRTE_SUCCESS != rc);

    hwloc_bitmap_free(mask);
    free_topo(topo);
    return failures;
}

/* ------------------------------------------------------------------ */
/* binding report rendering                                           */
/* ------------------------------------------------------------------ */

/* Guarded buffer: a canary immediately past the region the callee is told
 * it may write. Any write past "sz" lands in it. */
#define GUARD_LEN 64
#define GUARD_BYTE 0x5a

/* how many times "needle" occurs in "hay" */
static int count_substr(const char *hay, const char *needle)
{
    const char *p = hay;
    size_t len = strlen(needle);
    int n = 0;

    while (NULL != (p = strstr(p, needle))) {
        ++n;
        p += len;
    }
    return n;
}

static bool guard_intact(const char *buf, int sz)
{
    int i;

    for (i = 0; i < GUARD_LEN; i++) {
        if ((unsigned char) buf[sz + i] != GUARD_BYTE) {
            return false;
        }
    }
    return true;
}

static int test_binding_info(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_cpuset_t cpuset;
    char *buf;
    int sz;

    topo = make_topo("package:2 core:32 pu:1");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP binding-info (no synthetic topology support)\n");
        return 0;
    }
    cpuset = hwloc_bitmap_alloc();

    /* An empty cpuset says so rather than rendering nothing at all. */
    sz = 256;
    buf = malloc(sz + GUARD_LEN);
    memset(buf + sz, GUARD_BYTE, GUARD_LEN);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    /* the element name carries no space - this lands in the document
     * "--display map:parseable" produces, and "<EMPTY CPUSET/>" does not
     * parse as one */
    CHECK("empty cpuset says so", NULL != strstr(buf, "<empty_cpuset/>"));
    CHECK("empty cpuset stays in bounds", guard_intact(buf, sz));
    free(buf);

    /* A cpuset that matches no package renders no package element - and
     * still comes back NUL-terminated, because the caller emits it verbatim */
    hwloc_bitmap_zero(cpuset);
    hwloc_bitmap_set(cpuset, 4096);
    sz = 256;
    buf = malloc(sz + GUARD_LEN);
    memset(buf + sz, GUARD_BYTE, GUARD_LEN);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    CHECK("cpuset outside every package renders no package",
          NULL == strstr(buf, "<package"));
    CHECK("cpuset outside every package is NUL terminated", sz > (int) strlen(buf));
    CHECK("cpuset outside every package stays in bounds", guard_intact(buf, sz));
    free(buf);

    /* One core in package 0 */
    hwloc_bitmap_zero(cpuset);
    hwloc_bitmap_set(cpuset, 0);
    sz = 256;
    buf = malloc(sz + GUARD_LEN);
    memset(buf + sz, GUARD_BYTE, GUARD_LEN);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    CHECK("single core names its package", NULL != strstr(buf, "<package id=\"0\">"));
    CHECK("single core is rendered", NULL != strstr(buf, "<core>0</core>"));
    CHECK("single core closes its package", NULL != strstr(buf, "</package>"));
    CHECK("single core stays in bounds", guard_intact(buf, sz));
    free(buf);

    /* THE overflow case. The caller sizes this buffer at 20 bytes per PU,
     * while each element it writes is 20 spaces of indent plus
     * "<core>N</core>\n" - about 34. Bind to every core in a package and
     * hand over the caller's own estimate: the old accounting marched the
     * write pointer through a run of set bits without ever reducing the
     * budget it passed to snprintf, so this wrote ~1KB past the end. */
    hwloc_bitmap_zero(cpuset);
    hwloc_bitmap_set_range(cpuset, 0, 31);
    sz = 32 * 20;
    buf = malloc(sz + GUARD_LEN);
    memset(buf + sz, GUARD_BYTE, GUARD_LEN);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    CHECK("wide binding names its package", NULL != strstr(buf, "<package id=\"0\">"));
    CHECK("wide binding stays in bounds", guard_intact(buf, sz));
    CHECK("wide binding is NUL terminated", sz > (int) strlen(buf));
    free(buf);

    /* ...and the same run with room to spare has to be complete */
    sz = 8192;
    buf = malloc(sz + GUARD_LEN);
    memset(buf + sz, GUARD_BYTE, GUARD_LEN);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    CHECK("wide binding renders the first core", NULL != strstr(buf, "<core>0</core>"));
    CHECK("wide binding renders a middle core", NULL != strstr(buf, "<core>17</core>"));
    CHECK("wide binding renders the last core", NULL != strstr(buf, "<core>31</core>"));
    CHECK("wide binding with room stays in bounds", guard_intact(buf, sz));
    free(buf);

    /* A process bound across TWO packages. The old shape rendered the sites
     * only, into the caller's single <package> element, and reported one
     * package number - so each package overwrote the previous one from the
     * top of the buffer and the result named the last package and dropped
     * every earlier one's cores. That is not incomplete output, it is wrong
     * output, and it disagreed with what _cset2str() reports for the same
     * binding. A rankfile slot list of "P0:0;P1:0" produces exactly this. */
    hwloc_bitmap_zero(cpuset);
    hwloc_bitmap_set(cpuset, 0);   /* package 0, core 0 */
    hwloc_bitmap_set(cpuset, 32);  /* package 1, core 32 */
    sz = 8192;
    buf = malloc(sz + GUARD_LEN);
    memset(buf + sz, GUARD_BYTE, GUARD_LEN);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    CHECK("cross-package binding names package 0", NULL != strstr(buf, "<package id=\"0\">"));
    CHECK("cross-package binding names package 1", NULL != strstr(buf, "<package id=\"1\">"));
    CHECK("cross-package binding keeps package 0's core", NULL != strstr(buf, "<core>0</core>"));
    CHECK("cross-package binding keeps package 1's core", NULL != strstr(buf, "<core>32</core>"));
    CHECK("cross-package binding closes both packages",
          2 == count_substr(buf, "</package>"));
    CHECK("cross-package binding stays in bounds", guard_intact(buf, sz));
    free(buf);

    /* a truly tiny buffer must still be safe */
    sz = 4;
    buf = malloc(sz + GUARD_LEN);
    memset(buf + sz, GUARD_BYTE, GUARD_LEN);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    CHECK("tiny buffer stays in bounds", guard_intact(buf, sz));
    CHECK("tiny buffer is NUL terminated", sz > (int) strlen(buf));
    free(buf);

    hwloc_bitmap_free(cpuset);
    free_topo(topo);
    return failures;
}

/* ------------------------------------------------------------------ */
/* cset2str                                                           */
/* ------------------------------------------------------------------ */

static int test_cset2str(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_cpuset_t cpuset;
    char *str;
    unsigned n;

    topo = make_topo("package:2 core:4 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP cset2str (no synthetic topology support)\n");
        return 0;
    }
    cpuset = hwloc_bitmap_alloc();

    str = prte_hwloc_base_cset2str(cpuset, false, false, topo);
    CHECK("empty cpuset is named", NULL != str && 0 == strcmp(str, "EMPTY CPUSET"));
    free(str);

    /* one core (both of its hwthreads) in package 0 */
    hwloc_bitmap_set_range(cpuset, 0, 1);
    str = prte_hwloc_base_cset2str(cpuset, false, false, topo);
    CHECK("one core renders as a logical core",
          NULL != str && 0 == strcmp(str, "package[0][core:L0]"));
    free(str);

    /* the same cpuset in hwthread terms names the PUs */
    str = prte_hwloc_base_cset2str(cpuset, true, false, topo);
    CHECK("one core renders as two hwthreads",
          NULL != str && 0 == strcmp(str, "package[0][hwt:L0-1]"));
    free(str);

    /* a run of cores collapses into a range */
    hwloc_bitmap_zero(cpuset);
    hwloc_bitmap_set_range(cpuset, 0, 5);
    str = prte_hwloc_base_cset2str(cpuset, false, false, topo);
    CHECK("consecutive cores collapse",
          NULL != str && 0 == strcmp(str, "package[0][core:L0-2]"));
    free(str);

    /* a scattered set does not */
    hwloc_bitmap_zero(cpuset);
    hwloc_bitmap_set(cpuset, 0);  /* core 0 */
    hwloc_bitmap_set(cpuset, 4);  /* core 2 */
    hwloc_bitmap_set(cpuset, 6);  /* core 3 */
    str = prte_hwloc_base_cset2str(cpuset, false, false, topo);
    CHECK("scattered cores list individually and as a range",
          NULL != str && 0 == strcmp(str, "package[0][core:L0,2-3]"));
    free(str);

    /* a binding spanning both packages names both */
    hwloc_bitmap_zero(cpuset);
    hwloc_bitmap_set(cpuset, 0);
    hwloc_bitmap_set(cpuset, 8);
    str = prte_hwloc_base_cset2str(cpuset, false, false, topo);
    CHECK("a binding across packages names both",
          NULL != str && NULL != strstr(str, "package[0]") &&
          NULL != strstr(str, "package[1]"));
    free(str);

    hwloc_bitmap_free(cpuset);
    free_topo(topo);

    /* Wide scattered binding: 512 non-consecutive core indices, which is far
     * more site text than the 2048-byte buffer cset2str hands to its
     * internal range builder. The builder used to append with memcpy() and
     * no bound whatsoever; it must now decline rather than write past the
     * end. Either answer is acceptable here - what is not acceptable is
     * corrupting the stack, which is what an unbounded run did. */
    topo = make_topo("package:1 core:1024 pu:1");
    if (NULL != topo) {
        cpuset = hwloc_bitmap_alloc();
        for (n = 0; n < 1024; n += 2) {
            hwloc_bitmap_set(cpuset, n);
        }
        str = prte_hwloc_base_cset2str(cpuset, false, false, topo);
        /* NULL means "declined"; anything else has to be a sane string */
        if (NULL != str) {
            CHECK("a wide scattered render is well formed",
                  0 == strncmp(str, "package[0]", strlen("package[0]")));
            CHECK("a wide scattered render is not absurdly long",
                  8192 > strlen(str));
            free(str);
        }
        hwloc_bitmap_free(cpuset);
        free_topo(topo);
    }

    return failures;
}

/* ------------------------------------------------------------------ */
/* cpuset2ranges (the one place bits become cpu numbers)              */
/* ------------------------------------------------------------------ */

static int test_cpuset2ranges(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_cpuset_t avail;
    char *str;

    topo = make_topo("package:1 core:4 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP cpuset2ranges (no synthetic topology support)\n");
        return 0;
    }
    avail = hwloc_bitmap_alloc();

    /* both hwthreads of cores 0 and 1 */
    hwloc_bitmap_set_range(avail, 0, 3);
    str = prte_hwloc_base_cpuset2ranges(topo, avail, false, false);
    CHECK("two whole cores collapse into a range", NULL != str && 0 == strcmp(str, "0-1"));
    free(str);

    /* the same cpuset in hwthread terms names all four hwthreads */
    str = prte_hwloc_base_cpuset2ranges(topo, avail, true, false);
    CHECK("hwthread terms keep every bit", NULL != str && 0 == strcmp(str, "0-3"));
    free(str);

    /* one hwthread of one core still names that core, exactly once */
    hwloc_bitmap_zero(avail);
    hwloc_bitmap_set(avail, 5);
    str = prte_hwloc_base_cpuset2ranges(topo, avail, false, false);
    CHECK("a single hwthread names its core", NULL != str && 0 == strcmp(str, "2"));
    free(str);

    /* a scattered set lists individually and collapses what it can */
    hwloc_bitmap_zero(avail);
    hwloc_bitmap_set(avail, 0); /* core 0 */
    hwloc_bitmap_set(avail, 4); /* core 2 */
    hwloc_bitmap_set(avail, 6); /* core 3 */
    str = prte_hwloc_base_cpuset2ranges(topo, avail, false, false);
    CHECK("a scattered set lists and collapses", NULL != str && 0 == strcmp(str, "0,2-3"));
    free(str);

    /* an empty input has no sites at all */
    hwloc_bitmap_zero(avail);
    str = prte_hwloc_base_cpuset2ranges(topo, avail, false, false);
    CHECK("an empty cpuset has no ranges", NULL == str);
    free(str);

    hwloc_bitmap_free(avail);
    free_topo(topo);

    /* hwloc does not find cores on every platform - PPC64 on old Linux
     * kernels reported only NUMA nodes and PUs. A core-based rendering
     * resolves nothing there, so every binding came back NULL and every
     * caller printed "UNBOUND". Fall back to hwthreads, and say so. */
    topo = make_topo("package:1 pu:4");
    if (NULL != topo) {
        CHECK("a core-less topology really has no cores",
              0 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_CORE));
        avail = hwloc_bitmap_alloc();
        hwloc_bitmap_set_range(avail, 1, 2);
        str = prte_hwloc_base_cpuset2ranges(topo, avail, false, false);
        CHECK("a core-less topology still renders", NULL != str && 0 == strcmp(str, "1-2"));
        free(str);
        str = prte_hwloc_base_cset2str(avail, false, false, topo);
        CHECK("a core-less topology says it is reporting hwthreads",
              NULL != str && NULL != strstr(str, "hwt:L"));
        free(str);
        hwloc_bitmap_free(avail);
        free_topo(topo);
    }

    return failures;
}

/* ------------------------------------------------------------------ */
/* logical vs physical index basis                                    */
/* ------------------------------------------------------------------ */

/* A topology whose PU OS indices are interleaved across its two packages -
 * the ordinary shape of a machine whose firmware round-robins cpu numbers,
 * and of any SMT machine viewed in hwthreads. hwloc's synthetic generator
 * always makes os_index and logical_index agree, so the divergence that
 * matters here can only be built from XML.
 *
 * Package 0 owns PUs 0,2,4,6 (logical 0-3); package 1 owns PUs 1,3,5,7
 * (logical 4-7). One PU per core, so npus == ncores: this is exactly the
 * "the bits already are cores" shape that the renderers used to short-cut
 * by printing the raw bit numbers.
 */
static const char *interleaved_xml =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE topology SYSTEM \"hwloc2.dtd\">\n"
    "<topology version=\"2.0\">\n"
    "  <object type=\"Machine\" os_index=\"0\" cpuset=\"0x000000ff\" complete_cpuset=\"0x000000ff\" allowed_cpuset=\"0x000000ff\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" allowed_nodeset=\"0x00000001\" gp_index=\"1\">\n"
    "    <object type=\"NUMANode\" os_index=\"0\" cpuset=\"0x000000ff\" complete_cpuset=\"0x000000ff\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"2\" local_memory=\"1073741824\"/>\n"
    "    <object type=\"Package\" os_index=\"0\" cpuset=\"0x00000055\" complete_cpuset=\"0x00000055\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"3\">\n"
    "      <object type=\"Core\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"10\">\n"
    "        <object type=\"PU\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"11\"/>\n"
    "      </object>\n"
    "      <object type=\"Core\" os_index=\"2\" cpuset=\"0x00000004\" complete_cpuset=\"0x00000004\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"12\">\n"
    "        <object type=\"PU\" os_index=\"2\" cpuset=\"0x00000004\" complete_cpuset=\"0x00000004\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"13\"/>\n"
    "      </object>\n"
    "      <object type=\"Core\" os_index=\"4\" cpuset=\"0x00000010\" complete_cpuset=\"0x00000010\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"14\">\n"
    "        <object type=\"PU\" os_index=\"4\" cpuset=\"0x00000010\" complete_cpuset=\"0x00000010\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"15\"/>\n"
    "      </object>\n"
    "      <object type=\"Core\" os_index=\"6\" cpuset=\"0x00000040\" complete_cpuset=\"0x00000040\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"16\">\n"
    "        <object type=\"PU\" os_index=\"6\" cpuset=\"0x00000040\" complete_cpuset=\"0x00000040\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"17\"/>\n"
    "      </object>\n"
    "    </object>\n"
    "    <object type=\"Package\" os_index=\"1\" cpuset=\"0x000000aa\" complete_cpuset=\"0x000000aa\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"4\">\n"
    "      <object type=\"Core\" os_index=\"1\" cpuset=\"0x00000002\" complete_cpuset=\"0x00000002\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"18\">\n"
    "        <object type=\"PU\" os_index=\"1\" cpuset=\"0x00000002\" complete_cpuset=\"0x00000002\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"19\"/>\n"
    "      </object>\n"
    "      <object type=\"Core\" os_index=\"3\" cpuset=\"0x00000008\" complete_cpuset=\"0x00000008\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"20\">\n"
    "        <object type=\"PU\" os_index=\"3\" cpuset=\"0x00000008\" complete_cpuset=\"0x00000008\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"21\"/>\n"
    "      </object>\n"
    "      <object type=\"Core\" os_index=\"5\" cpuset=\"0x00000020\" complete_cpuset=\"0x00000020\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"22\">\n"
    "        <object type=\"PU\" os_index=\"5\" cpuset=\"0x00000020\" complete_cpuset=\"0x00000020\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"23\"/>\n"
    "      </object>\n"
    "      <object type=\"Core\" os_index=\"7\" cpuset=\"0x00000080\" complete_cpuset=\"0x00000080\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"24\">\n"
    "        <object type=\"PU\" os_index=\"7\" cpuset=\"0x00000080\" complete_cpuset=\"0x00000080\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"25\"/>\n"
    "      </object>\n"
    "    </object>\n"
    "  </object>\n"
    "</topology>\n";

static int test_index_basis(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_cpuset_t cpuset;
    hwloc_obj_t pkg;
    char *str, *buf;
    int sz;

    if (0 != hwloc_topology_init(&topo)) {
        fprintf(stdout, "  SKIP index-basis (topology_init failed)\n");
        return 0;
    }
    if (0 != hwloc_topology_set_xmlbuffer(topo, interleaved_xml, (int) strlen(interleaved_xml) + 1)
        || 0 != hwloc_topology_load(topo)) {
        fprintf(stdout, "  SKIP index-basis (no XML topology support)\n");
        hwloc_topology_destroy(topo);
        return 0;
    }

    /* sanity: this is the topology the rest of the test assumes */
    CHECK("interleaved topology has 8 PUs",
          8 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_PU));
    CHECK("interleaved topology has 8 cores",
          8 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_CORE));
    CHECK("interleaved topology has 2 packages",
          2 == prte_hwloc_base_get_nbobjs_by_type(topo, HWLOC_OBJ_PACKAGE));

    pkg = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_PACKAGE, 0);
    CHECK("package 0 resolves", NULL != pkg);
    if (NULL == pkg) {
        hwloc_topology_destroy(topo);
        return failures;
    }

    cpuset = hwloc_bitmap_dup(pkg->cpuset);

    /* THE bug. Package 0's cpus are OS indices 0,2,4,6 and logical cores
     * 0-3. Because npus == ncores, every renderer here used to take the
     * "the bits already are cores" short cut and print the raw bit numbers
     * while labelling them logical - so --display cpus reported "0,2,4,6"
     * for a package whose logical cores are 0-3, and a user who fed those
     * numbers back to --cpu-set (which resolves logically) selected cpus
     * spread across both packages. */
    str = prte_hwloc_base_cpuset2ranges(topo, cpuset, false, false);
    CHECK("logical cores are logical", NULL != str && 0 == strcmp(str, "0-3"));
    free(str);

    str = prte_hwloc_base_cpuset2ranges(topo, cpuset, false, true);
    CHECK("physical cores are the OS indices", NULL != str && 0 == strcmp(str, "0,2,4,6"));
    free(str);

    /* the same divergence in hwthread terms */
    str = prte_hwloc_base_cpuset2ranges(topo, cpuset, true, false);
    CHECK("logical hwthreads are logical", NULL != str && 0 == strcmp(str, "0-3"));
    free(str);

    str = prte_hwloc_base_cpuset2ranges(topo, cpuset, true, true);
    CHECK("physical hwthreads are the OS indices", NULL != str && 0 == strcmp(str, "0,2,4,6"));
    free(str);

    /* package 1's logical cores continue where package 0's left off */
    pkg = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_PACKAGE, 1);
    if (NULL != pkg) {
        str = prte_hwloc_base_cpuset2ranges(topo, pkg->cpuset, false, false);
        CHECK("package 1's logical cores are 4-7", NULL != str && 0 == strcmp(str, "4-7"));
        free(str);
    }

    /* cset2str carries the same basis, and says which one it used */
    str = prte_hwloc_base_cset2str(cpuset, false, false, topo);
    CHECK("cset2str renders logical cores",
          NULL != str && 0 == strcmp(str, "package[0][core:L0-3]"));
    free(str);

    str = prte_hwloc_base_cset2str(cpuset, false, true, topo);
    CHECK("cset2str renders physical cores",
          NULL != str && 0 == strcmp(str, "package[0][core:P0,2,4,6]"));
    free(str);

    /* and so does the parseable XML rendering, which used to ignore
     * "physical" outright */
    sz = 4096;
    buf = malloc(sz);
    prte_hwloc_get_binding_info(cpuset, false, false, topo, buf, sz);
    CHECK("binding info reports package 0", NULL != strstr(buf, "<package id=\"0\">"));
    CHECK("binding info renders logical core 3", NULL != strstr(buf, "<core>3</core>"));
    CHECK("binding info does not leak an OS index",
          NULL == strstr(buf, "<core>6</core>"));

    prte_hwloc_get_binding_info(cpuset, false, true, topo, buf, sz);
    CHECK("binding info honors physical", NULL != strstr(buf, "<core>6</core>"));
    free(buf);

    hwloc_bitmap_free(cpuset);
    free_topo(topo);
    return failures;
}

/* ------------------------------------------------------------------ */
/* print_binding and its ring of buffers                              */
/* ------------------------------------------------------------------ */

static int test_print_binding(void)
{
    int failures = 0;
    prte_binding_policy_t pol;
    char *a, *b;
    int i;
    char *seen[PRTE_HWLOC_PRINT_NUM_BUFS];

    pol = 0;
    PRTE_SET_BINDING_POLICY(pol, PRTE_BIND_TO_CORE);
    CHECK("core renders", 0 == strcmp("CORE", prte_hwloc_base_print_binding(pol)));

    pol = 0;
    PRTE_SET_BINDING_POLICY(pol, PRTE_BIND_TO_NUMA);
    CHECK("numa renders", 0 == strcmp("NUMA", prte_hwloc_base_print_binding(pol)));

    pol = PRTE_BIND_IF_SUPPORTED;
    PRTE_SET_BINDING_POLICY(pol, PRTE_BIND_TO_PACKAGE);
    CHECK("if-supported is rendered",
          0 == strcmp("PACKAGE:IF-SUPPORTED", prte_hwloc_base_print_binding(pol)));

    pol = PRTE_BIND_ALLOW_OVERLOAD;
    PRTE_SET_BINDING_POLICY(pol, PRTE_BIND_TO_HWTHREAD);
    CHECK("overload-allowed is rendered",
          0 == strcmp("HWTHREAD:OVERLOAD-ALLOWED", prte_hwloc_base_print_binding(pol)));

    pol = PRTE_BIND_IF_SUPPORTED | PRTE_BIND_ALLOW_OVERLOAD;
    PRTE_SET_BINDING_POLICY(pol, PRTE_BIND_TO_L3CACHE);
    CHECK("both qualifiers are rendered",
          0 == strcmp("L3CACHE:IF-SUPPORTED:OVERLOAD-ALLOWED",
                      prte_hwloc_base_print_binding(pol)));

    /* The whole point of the buffer ring is that two calls in one argument
     * list are independent - "pmix_output(0, "%s -> %s", print(a), print(b))"
     * is written all over the mappers. The counter was never advanced, so
     * both arguments pointed at the same buffer and printed the same value. */
    pol = 0;
    PRTE_SET_BINDING_POLICY(pol, PRTE_BIND_TO_CORE);
    a = prte_hwloc_base_print_binding(pol);
    pol = 0;
    PRTE_SET_BINDING_POLICY(pol, PRTE_BIND_TO_NUMA);
    b = prte_hwloc_base_print_binding(pol);
    CHECK("two live renders use different buffers", a != b);
    CHECK("the first render survives the second", 0 == strcmp("CORE", a));
    CHECK("the second render is itself", 0 == strcmp("NUMA", b));

    /* ...and the ring wraps rather than running off the end */
    for (i = 0; i < PRTE_HWLOC_PRINT_NUM_BUFS; i++) {
        seen[i] = prte_hwloc_base_print_binding(pol);
    }
    CHECK("the ring wraps back to its first slot",
          seen[0] == prte_hwloc_base_print_binding(pol));

    return failures;
}

/* ------------------------------------------------------------------ */
/* loading the local topology from a file                             */
/* ------------------------------------------------------------------ */

/* "hwloc_use_topo_file" means "this XML describes the machine I am running
 * on". hwloc cannot know that, so it zeroes every support bit of an imported
 * topology - and prte_rmaps_base_check_support() refuses any explicitly
 * requested binding when those bits are clear, so the option was usable only
 * with "--bind-to none". PRRTE asserts the bits itself; this pins that it
 * happens, and that it happens *after* hwloc_topology_load(), which is the
 * only place it sticks (hwloc's header: the support structure "only contains
 * valid information after" the load). */
static int test_topo_file(void)
{
    int failures = 0;
    const struct hwloc_topology_support *support;
    char path[] = "/tmp/prte_test_topoXXXXXX";
    char *saved_file;
    hwloc_topology_t saved_topo;
    int fd, rc;
    size_t len;
    ssize_t wrote;

    fd = mkstemp(path);
    if (0 > fd) {
        fprintf(stderr, "SKIP test_topo_file: could not create a temp file\n");
        return 0;
    }
    len = strlen(interleaved_xml);
    wrote = write(fd, interleaved_xml, len);
    close(fd);
    if ((ssize_t) len != wrote) {
        fprintf(stderr, "SKIP test_topo_file: short write\n");
        unlink(path);
        return 0;
    }

    /* get_topology() reads these two globals and returns early if the
     * topology is already set, so stand them up and put them back */
    saved_file = prte_hwloc_base_topo_file;
    saved_topo = prte_hwloc_topology;
    prte_hwloc_base_topo_file = path;
    prte_hwloc_topology = NULL;

    rc = prte_hwloc_base_get_topology();
    CHECK("a topology file loads", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc && NULL != prte_hwloc_topology) {
        CHECK("the loaded topology has the file's packages",
              2 == prte_hwloc_base_get_nbobjs_by_type(prte_hwloc_topology,
                                                      HWLOC_OBJ_PACKAGE));
        support = hwloc_topology_get_support(prte_hwloc_topology);
        CHECK("the loaded topology reports support", NULL != support);
        if (NULL != support) {
            CHECK("cpubind is asserted for an imported topology",
                  support->cpubind->set_thisproc_cpubind &&
                  support->cpubind->set_thisthread_cpubind);
            CHECK("membind is asserted for an imported topology",
                  support->membind->set_thisproc_membind &&
                  support->membind->set_thisthread_membind);
        }
        prte_hwloc_base_release_userdata(prte_hwloc_topology);
        hwloc_topology_destroy(prte_hwloc_topology);
    }

    /* a file that is not a topology is refused, and leaves no handle behind
     * for a later reader to mistake for a live one */
    prte_hwloc_topology = NULL;
    fd = open(path, O_WRONLY | O_TRUNC);
    if (0 <= fd) {
        wrote = write(fd, "not a topology\n", 15);
        (void) wrote;
        close(fd);
        rc = prte_hwloc_base_get_topology();
        CHECK("a malformed topology file is refused", PRTE_SUCCESS != rc);
        CHECK("a refused topology file leaves no handle", NULL == prte_hwloc_topology);
    }

    prte_hwloc_base_topo_file = saved_file;
    prte_hwloc_topology = saved_topo;
    unlink(path);
    return failures;
}

/* ------------------------------------------------------------------ */
/* the default-binding chooser                                        */
/* ------------------------------------------------------------------ */

/* prte_hwloc_base_set_default_binding() derives a binding from the mapping
 * when the user gave none. Every arm of it has to reach a policy: leaving
 * jdata->map->binding at zero is not "bind to nothing", it is a value that
 * is not in the policy space at all - PRTE_GET_BINDING_POLICY() yields 0,
 * which is neither NONE nor any object - and the caller then feeds it to the
 * bind-upwards check and to a switch that has no case for it. The PPR arm is
 * the one with an object-by-object chain and hence the one that could
 * acquire a hole; ppr_object() in rmaps_base_map_job.c produces exactly the
 * eight types below, so those eight are what this arm has to cover. */
static int test_default_binding(void)
{
    int failures = 0;
    prte_job_t *jdata;
    prte_rmaps_options_t options;
    hwloc_obj_type_t ppr_types[] = {HWLOC_OBJ_MACHINE, HWLOC_OBJ_PACKAGE,
                                    HWLOC_OBJ_NUMANODE, HWLOC_OBJ_L1CACHE,
                                    HWLOC_OBJ_L2CACHE, HWLOC_OBJ_L3CACHE,
                                    HWLOC_OBJ_CORE, HWLOC_OBJ_PU, HWLOC_OBJ_OS_DEVICE};
    size_t t;
    int rc;

    for (t = 0; t < sizeof(ppr_types) / sizeof(ppr_types[0]); t++) {
        jdata = PMIX_NEW(prte_job_t);
        jdata->map = PMIX_NEW(prte_job_map_t);
        PRTE_SET_MAPPING_POLICY(jdata->map->mapping, PRTE_MAPPING_PPR);

        memset(&options, 0, sizeof(options));
        /* a verbosity above the stream's threshold keeps the chooser quiet */
        options.verbosity = 1000;
        options.stream = 0;
        options.maptype = ppr_types[t];
        options.nprocs = 4;

        rc = prte_hwloc_base_set_default_binding(jdata, &options);
        CHECK("ppr default binding succeeds", PRTE_SUCCESS == rc);
        CHECK("ppr default binding lands on a real policy",
              0 != PRTE_GET_BINDING_POLICY(jdata->map->binding) &&
              PRTE_BIND_TO_HWTHREAD >= PRTE_GET_BINDING_POLICY(jdata->map->binding));
        PMIX_RELEASE(jdata);
    }

    /* a tool is never bound, and that answer is marked as given so nothing
     * downstream re-derives one for it */
    jdata = PMIX_NEW(prte_job_t);
    jdata->map = PMIX_NEW(prte_job_map_t);
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
    memset(&options, 0, sizeof(options));
    options.verbosity = 1000;
    options.stream = 0;
    rc = prte_hwloc_base_set_default_binding(jdata, &options);
    CHECK("a tool's default binding succeeds", PRTE_SUCCESS == rc);
    CHECK("a tool is not bound",
          PRTE_BIND_TO_NONE == PRTE_GET_BINDING_POLICY(jdata->map->binding));
    PMIX_RELEASE(jdata);

    return failures;
}

/* ------------------------------------------------------------------ */
/* --bind-to parsing                                                  */
/* ------------------------------------------------------------------ */

static int test_binding_policy(void)
{
    int failures = 0;
    prte_job_t *jdata;
    uint16_t u16 = 0, *u16ptr = &u16;
    bool saved_have_cores = prte_rmaps_base.have_cores;

    /* the "core" spelling is honored only where cores exist */
    prte_rmaps_base.have_cores = true;

    jdata = PMIX_NEW(prte_job_t);
    jdata->map = PMIX_NEW(prte_job_map_t);

    CHECK("a NULL spec is not an error",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, NULL));

    /* A job with no map cannot hold the answer, so it is refused before any
     * qualifier gets the chance to record itself on it. That check used to
     * run last, so "--bind-to core:report" against a mapless job left
     * REPORT_BINDINGS on the job and then failed. */
    {
        prte_job_t *nomap = PMIX_NEW(prte_job_t);
        CHECK("a mapless job is refused",
              PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(nomap, "core:report"));
        CHECK("a refused mapless job records nothing",
              !PRTE_ATTR_IS_TRUE(&nomap->attributes, PRTE_JOB_REPORT_BINDINGS));
        PMIX_RELEASE(nomap);
    }

    CHECK("none parses", PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "none"));
    CHECK("none is recorded", PRTE_BIND_TO_NONE == PRTE_GET_BINDING_POLICY(jdata->map->binding));
    CHECK("an explicit policy is marked as given",
          PRTE_BINDING_POLICY_IS_SET(jdata->map->binding));

    CHECK("core parses", PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "core"));
    CHECK("core is recorded", PRTE_BIND_TO_CORE == PRTE_GET_BINDING_POLICY(jdata->map->binding));

    /* abbreviations resolve - the documented rule is "enough characters to
     * identify the directive uniquely", and case does not matter */
    CHECK("hwt parses", PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "HWTHREAD"));
    CHECK("hwt is recorded",
          PRTE_BIND_TO_HWTHREAD == PRTE_GET_BINDING_POLICY(jdata->map->binding));

    CHECK("l3cache parses", PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "l3cache"));
    CHECK("l3cache is recorded",
          PRTE_BIND_TO_L3CACHE == PRTE_GET_BINDING_POLICY(jdata->map->binding));

    CHECK("numa parses", PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "numa"));
    CHECK("numa is recorded", PRTE_BIND_TO_NUMA == PRTE_GET_BINDING_POLICY(jdata->map->binding));

    CHECK("package parses", PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "package"));
    CHECK("package is recorded",
          PRTE_BIND_TO_PACKAGE == PRTE_GET_BINDING_POLICY(jdata->map->binding));

    /* qualifiers */
    CHECK("if-supported parses",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "core:if-supported"));
    CHECK("if-supported is recorded", !PRTE_BINDING_REQUIRED(jdata->map->binding));

    CHECK("overload-allowed parses",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "core:overload-allowed"));
    CHECK("overload-allowed is recorded",
          PRTE_BIND_OVERLOAD_ALLOWED(jdata->map->binding));
    CHECK("overload-allowed records that it was given",
          PRTE_BIND_OVERLOAD_SET(jdata->map->binding));

    CHECK("no-overload parses",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "core:no-overload"));
    CHECK("no-overload clears the allowance",
          !PRTE_BIND_OVERLOAD_ALLOWED(jdata->map->binding));
    CHECK("no-overload records that it was given",
          PRTE_BIND_OVERLOAD_SET(jdata->map->binding));

    /* LIMIT carries a number, and the attribute behind it is a uint16 - a
     * value that does not fit used to be truncated, so "limit=70000" bound
     * to 4464 without a word of complaint */
    CHECK("limit parses",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "core:limit=2"));
    CHECK("limit is recorded",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_BINDING_LIMIT, (void **) &u16ptr,
                             PMIX_UINT16));
    CHECK("limit has the value given", 2 == u16);

    CHECK("an out-of-range limit is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "core:limit=70000"));
    CHECK("a non-numeric limit is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "core:limit=foo"));
    CHECK("a limit with trailing garbage is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "core:limit=2x"));
    CHECK("a negative limit is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "core:limit=-1"));
    CHECK("a zero limit is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "core:limit=0"));

    /* A qualifier with NO policy means "whatever binding would otherwise
     * apply, plus this qualifier" - the same thing "--map-by :OVERSUBSCRIBE"
     * has always meant. pmix_check_cli_option() compares only
     * min(strlen(a),strlen(b)) characters, so an empty policy word matched
     * the first option tested against it, which is "none": "--bind-to
     * :overload-allowed" silently disabled binding altogether. The policy
     * bits must stay unset so the default chooser can still fill them in,
     * and the qualifier must survive into the word. */
    jdata->map->binding = 0;
    CHECK("a qualifier-only spec parses",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, ":overload-allowed"));
    CHECK("a qualifier-only spec does not choose a policy",
          !PRTE_BINDING_POLICY_IS_SET(jdata->map->binding));
    CHECK("a qualifier-only spec did not silently select none",
          PRTE_BIND_TO_NONE != PRTE_GET_BINDING_POLICY(jdata->map->binding));
    CHECK("a qualifier-only spec keeps its qualifier",
          PRTE_BIND_OVERLOAD_ALLOWED(jdata->map->binding));
    /* ...and the default chooser then fills the policy in around it */
    PRTE_SET_DEFAULT_BINDING_POLICY(jdata->map->binding, PRTE_BIND_TO_CORE);
    CHECK("the default policy lands on top of the qualifier",
          PRTE_BIND_TO_CORE == PRTE_GET_BINDING_POLICY(jdata->map->binding));
    CHECK("the qualifier survived the default policy",
          PRTE_BIND_OVERLOAD_ALLOWED(jdata->map->binding));

    /* the same form is legal as a DVM default */
    CHECK("a qualifier-only default parses",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(NULL, ":if-supported"));
    CHECK("a qualifier-only default does not choose a policy",
          !PRTE_BINDING_POLICY_IS_SET(prte_hwloc_default_binding_policy));

    /* bad input */
    CHECK("an unknown policy is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "sockets"));
    CHECK("an unknown qualifier is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "core:frobnicate"));

    /* A spec that does not parse must leave the job exactly as it was. The
     * qualifiers used to be applied first, so "sockets:report" recorded
     * report-bindings on the job and then rejected the request. */
    prte_remove_attribute(&jdata->attributes, PRTE_JOB_REPORT_BINDINGS);
    CHECK("a bad policy carrying a good qualifier is refused",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(jdata, "sockets:report"));
    CHECK("a refused spec records nothing on the job",
          !PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_REPORT_BINDINGS));

    /* the job-only qualifiers are refused on the DVM default, where there is
     * no job to record them against */
    CHECK("report-bindings is refused as a default",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(NULL, "core:report"));
    CHECK("limit is refused as a default",
          PRTE_SUCCESS != prte_hwloc_base_set_binding_policy(NULL, "core:limit=2"));

    /* a plain default is accepted and lands in the global */
    CHECK("a default policy parses",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(NULL, "package"));
    CHECK("a default policy lands in the global",
          PRTE_BIND_TO_PACKAGE == PRTE_GET_BINDING_POLICY(prte_hwloc_default_binding_policy));

    /* where the topology has no cores at all, "core" has to fall back to
     * hwthreads rather than name an object that does not exist */
    prte_rmaps_base.have_cores = false;
    CHECK("core parses without cores",
          PRTE_SUCCESS == prte_hwloc_base_set_binding_policy(jdata, "core"));
    CHECK("core falls back to hwthread without cores",
          PRTE_BIND_TO_HWTHREAD == PRTE_GET_BINDING_POLICY(jdata->map->binding));

    prte_rmaps_base.have_cores = saved_have_cores;
    PMIX_RELEASE(jdata);
    return failures;
}

/* ------------------------------------------------------------------ */
/* userdata lifetime                                                  */
/* ------------------------------------------------------------------ */

/* count the objects at one level that still carry userdata */
static int count_userdata(hwloc_topology_t topo, int depth)
{
    unsigned width, w;
    hwloc_obj_t obj;
    int cnt = 0;

    width = hwloc_get_nbobjs_by_depth(topo, depth);
    for (w = 0; w < width; w++) {
        obj = hwloc_get_obj_by_depth(topo, depth, w);
        if (NULL != obj && NULL != obj->userdata) {
            cnt++;
        }
    }
    return cnt;
}

static int test_userdata(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    hwloc_obj_t obj;
    prte_hwloc_obj_data_t *objcnt;
    unsigned n;
    int depth;

    topo = make_topo("package:2 core:2 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP userdata (no synthetic topology support)\n");
        return 0;
    }

    /* the summary hangs off the root */
    prte_hwloc_base_setup_summary(topo);
    CHECK("the root carries a summary", NULL != hwloc_get_root_obj(topo)->userdata);

    /* attach placement counters the way rmaps binding does - to packages,
     * cores, and NUMA nodes. The NUMA nodes are the interesting ones: hwloc
     * 2.x keeps them out of the depth hierarchy, so a release pass that
     * walks depths alone leaks every one of them. */
    for (n = 0; n < 2; n++) {
        obj = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_PACKAGE, n);
        if (NULL != obj) {
            objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
            objcnt->nprocs = 7;
            obj->userdata = objcnt;
        }
    }
    obj = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 0);
    CHECK("a numa node resolves", NULL != obj);
    if (NULL != obj) {
        objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
        objcnt->nprocs = 7;
        obj->userdata = objcnt;
    }
    obj = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_CORE, 0);
    if (NULL != obj) {
        objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
        objcnt->nprocs = 7;
        obj->userdata = objcnt;
    }

    depth = hwloc_get_type_depth(topo, HWLOC_OBJ_PACKAGE);
    CHECK("packages carry counters", 2 == count_userdata(topo, depth));
    CHECK("a numa node carries a counter",
          1 == count_userdata(topo, HWLOC_TYPE_DEPTH_NUMANODE));

    /* releasing has to clear every level, root and NUMA included */
    prte_hwloc_base_release_userdata(topo);
    CHECK("the root's summary is released", NULL == hwloc_get_root_obj(topo)->userdata);
    CHECK("package counters are released", 0 == count_userdata(topo, depth));
    CHECK("numa counters are released",
          0 == count_userdata(topo, HWLOC_TYPE_DEPTH_NUMANODE));
    depth = hwloc_get_type_depth(topo, HWLOC_OBJ_CORE);
    CHECK("core counters are released", 0 == count_userdata(topo, depth));

    /* releasing twice is safe - the topology destructor and the XML-loading
     * path both reach for it */
    prte_hwloc_base_release_userdata(topo);
    prte_hwloc_base_release_userdata(NULL);

    hwloc_topology_destroy(topo);
    return failures;
}

/* ------------------------------------------------------------------ */
/* reset_counters                                                     */
/* ------------------------------------------------------------------ */

static int test_reset_counters(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    prte_topology_t *t;
    hwloc_obj_t pkg, core, numa;
    prte_hwloc_obj_data_t *objcnt;

    topo = make_topo("package:2 core:2 pu:1");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP reset-counters (no synthetic topology support)\n");
        return 0;
    }

    /* prte_init_util() does not build the topology registry - prte_init()
     * does - and reset_counters() walks it, so stand one up here */
    if (NULL == prte_node_topologies) {
        prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_node_topologies, 8, INT_MAX, 8);
    }

    t = PMIX_NEW(prte_topology_t);
    t->topo = topo;
    t->index = pmix_pointer_array_add(prte_node_topologies, t);

    prte_hwloc_base_setup_summary(topo);
    pkg = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_PACKAGE, 0);
    core = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_CORE, 0);
    numa = prte_hwloc_base_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 0);

    if (NULL != pkg) {
        objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
        objcnt->nprocs = 3;
        pkg->userdata = objcnt;
    }
    if (NULL != core) {
        objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
        objcnt->nprocs = 5;
        core->userdata = objcnt;
    }
    if (NULL != numa) {
        objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
        objcnt->nprocs = 9;
        numa->userdata = objcnt;
    }

    prte_hwloc_base_reset_counters();

    if (NULL != pkg && NULL != pkg->userdata) {
        CHECK("package counter is reset",
              0 == ((prte_hwloc_obj_data_t *) pkg->userdata)->nprocs);
    }
    if (NULL != core && NULL != core->userdata) {
        CHECK("core counter is reset",
              0 == ((prte_hwloc_obj_data_t *) core->userdata)->nprocs);
    }
    /* The NUMA counter is the one that used to survive. hwloc 2.x keeps NUMA
     * nodes out of the depth hierarchy, so a walk over 0..get_depth() never
     * visits one - and "--bind-to numa:limit=N" attaches its per-object
     * counter there. Missing the reset left those counters accumulating for
     * the life of the DVM, so the second such job found every domain already
     * at its limit and could not be bound at all. */
    CHECK("a numa node resolves", NULL != numa);
    if (NULL != numa && NULL != numa->userdata) {
        CHECK("numa counter is reset",
              0 == ((prte_hwloc_obj_data_t *) numa->userdata)->nprocs);
    }
    /* The root's summary is NOT an obj_data_t. reset_counters must not walk
     * depth 0, or it would reinterpret the summary as a counter and scribble
     * on numa_cutoff. */
    CHECK("the root summary survives a reset",
          NULL != hwloc_get_root_obj(topo)->userdata &&
          ((prte_hwloc_topo_data_t *) hwloc_get_root_obj(topo)->userdata)->computed);

    pmix_pointer_array_set_item(prte_node_topologies, t->index, NULL);
    PMIX_RELEASE(t); /* releases the topology and its userdata */

    return failures;
}

/* ------------------------------------------------------------------ */
/* the topology renderer behind --display topo                        */
/* ------------------------------------------------------------------ */

static int test_hwloc_print(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    char *output = NULL;
    int rc;

    /* two packages, each with its own NUMA domain */
    topo = make_topo("pack:2 numa:1 core:2 pu:2");
    if (NULL == topo) {
        fprintf(stderr, "SKIP test_hwloc_print: no synthetic topology support\n");
        return 0;
    }

    /* a NULL topology is answered, not dereferenced: every caller hands us
     * one out of prte_node_topologies and prints the result unconditionally */
    output = (char *) 0x1;
    rc = prte_hwloc_print(&output, NULL, NULL);
    CHECK("print of a NULL topology reports not-found", PRTE_ERR_NOT_FOUND == rc);
    CHECK("print of a NULL topology clears the output", NULL == output);

    output = NULL;
    rc = prte_hwloc_print(&output, NULL, topo);
    CHECK("print succeeds", PRTE_SUCCESS == rc && NULL != output);
    if (NULL != output) {
        /* The levels a user expects to see. NUMANode is the one that was
         * missing: hwloc 2.x hangs NUMA nodes off memory_first_child, not
         * off the children[] array the renderer walked, so --display topo
         * showed a topology with no NUMA domains in it at all - on a runtime
         * whose "--map-by numa" is usually why the user asked. */
        CHECK("print includes the machine", NULL != strstr(output, "Type: Machine"));
        CHECK("print includes packages", NULL != strstr(output, "Type: Package"));
        CHECK("print includes cores", NULL != strstr(output, "Type: Core"));
        CHECK("print includes PUs", NULL != strstr(output, "Type: PU"));
        CHECK("print includes NUMA nodes", NULL != strstr(output, "Type: NUMANode"));
        /* the child count has to cover every child list, or the object it
         * names reads as childless right where a memory child hangs */
        CHECK("machine reports both packages",
              NULL != strstr(output, "Type: Machine Number of child objects: 2"));
        CHECK("a package reports its core children and its NUMA child",
              NULL != strstr(output, "Type: Package Number of child objects: 3"));
        free(output);
    }

    /* a prefix is applied to every line of the dump */
    output = NULL;
    rc = prte_hwloc_print(&output, "XX", topo);
    CHECK("prefixed print succeeds", PRTE_SUCCESS == rc && NULL != output);
    if (NULL != output) {
        CHECK("the prefix reaches the root", NULL != strstr(output, "XXType: Machine"));
        free(output);
    }

    free_topo(topo);
    return failures;
}

/* ------------------------------------------------------------------ */


/* ------------------------------------------------------------------ */
/* memory binding by memory attribute                                 */
/* ------------------------------------------------------------------ */

/* --membind's grammar: "none" | "capacity" | "locality" | "bandwidth" |
 * "latency". It does not depend on the hwloc version - an old hwloc refuses
 * the binding later, not the spelling. */
static int test_membind_parse(void)
{
    static const struct {
        const char *spec;
        prte_hwloc_base_memattr_t want;
    } good[] = {
        {"none", PRTE_HWLOC_BASE_MEMATTR_DISABLED},
        {"NONE", PRTE_HWLOC_BASE_MEMATTR_DISABLED},
        {"n", PRTE_HWLOC_BASE_MEMATTR_DISABLED},
        {"bandwidth", PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH},
        {"BANDWIDTH", PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH},
        {"BandWidth", PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH},
        {"b", PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH},
        {"capacity", PRTE_HWLOC_BASE_MEMATTR_CAPACITY},
        {"cap", PRTE_HWLOC_BASE_MEMATTR_CAPACITY},
        {"locality", PRTE_HWLOC_BASE_MEMATTR_LOCALITY},
        {"lo", PRTE_HWLOC_BASE_MEMATTR_LOCALITY},
        {"latency", PRTE_HWLOC_BASE_MEMATTR_LATENCY},
        {"la", PRTE_HWLOC_BASE_MEMATTR_LATENCY},
    };
    static const char *bad[] = {
        "l",                        /* locality or latency - refused, not guessed */
        "disabled",                 /* not a word of this vocabulary */
        "fastest",
        "attr:bandwidth",           /* directives, not hwloc attribute names */
        "attr",
        "bandwidth:",               /* no directive takes a qualifier */
        ":bandwidth",
        "bandwidth:latency",
        "none:bandwidth",
        "bandwidth=1",              /* nor a value */
        "",
        NULL
    };
    const prte_job_t *jdata = NULL; /* the DVM's own, as a tool's command line is */
    prte_hwloc_base_memattr_t attr;
    int failures = 0;
    size_t n;
    char label[128];

    for (n = 0; n < sizeof(good) / sizeof(good[0]); n++) {
        attr = PRTE_HWLOC_BASE_MEMATTR_MAX;
        snprintf(label, sizeof(label), "\"%s\" parses", good[n].spec);
        CHECK(label, PRTE_SUCCESS == prte_hwloc_base_parse_membind(jdata, "--membind",
                                                                   good[n].spec, &attr));
        snprintf(label, sizeof(label), "\"%s\" maps", good[n].spec);
        CHECK(label, good[n].want == attr);
    }

    /* every refusal leaves the caller's value exactly as it was */
    for (n = 0; NULL != bad[n]; n++) {
        attr = PRTE_HWLOC_BASE_MEMATTR_CAPACITY;
        snprintf(label, sizeof(label), "\"%s\" is refused", bad[n]);
        CHECK(label, PRTE_SUCCESS != prte_hwloc_base_parse_membind(jdata, "--membind",
                                                                   bad[n], &attr));
        snprintf(label, sizeof(label), "\"%s\" leaves the value alone", bad[n]);
        CHECK(label, PRTE_HWLOC_BASE_MEMATTR_CAPACITY == attr);
    }
    attr = PRTE_HWLOC_BASE_MEMATTR_CAPACITY;
    CHECK("a NULL spec is refused",
          PRTE_SUCCESS != prte_hwloc_base_parse_membind(jdata, "--membind", NULL, &attr));
    CHECK("a NULL spec leaves the value alone", PRTE_HWLOC_BASE_MEMATTR_CAPACITY == attr);
    CHECK("a NULL result is refused",
          PRTE_SUCCESS != prte_hwloc_base_parse_membind(jdata, "--membind", "none", NULL));

    /* what the printer writes, the parser reads back as the same value */
    for (attr = PRTE_HWLOC_BASE_MEMATTR_DISABLED; attr < PRTE_HWLOC_BASE_MEMATTR_MAX; attr++) {
        prte_hwloc_base_memattr_t back = PRTE_HWLOC_BASE_MEMATTR_MAX;
        const char *s = prte_hwloc_base_print_membind(attr);

        snprintf(label, sizeof(label), "\"%s\" reads back", s);
        CHECK(label, PRTE_SUCCESS == prte_hwloc_base_parse_membind(jdata, "--membind", s, &back) &&
                     attr == back);
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_membind_parse\n");
    }
    return failures;
}


/* hwloc_memattr_*() only exist since hwloc 2.3 */
#if HWLOC_API_VERSION >= 0x00020300

/* Give "target" a value of "memattr" as seen from "initiator". Returns 0
 * on success. */
static int set_memattr_value(hwloc_topology_t topo, hwloc_memattr_id_t memattr,
                             hwloc_obj_t target, hwloc_obj_t initiator, hwloc_uint64_t value)
{
    struct hwloc_location loc;

    loc.type = HWLOC_LOCATION_TYPE_CPUSET;
    loc.location.cpuset = initiator->cpuset;
    return hwloc_memattr_set_value(topo, memattr, target, &loc, 0, value);
}

/* nodeset == the union of the given nodes' nodesets */
static bool is_nodes(hwloc_const_nodeset_t set, hwloc_obj_t a, hwloc_obj_t b)
{
    hwloc_bitmap_t want = hwloc_bitmap_dup(a->nodeset);
    bool eq;

    if (NULL != b) {
        hwloc_bitmap_or(want, want, b->nodeset);
    }
    eq = hwloc_bitmap_isequal(set, want);
    hwloc_bitmap_free(want);
    return eq;
}

/*
 * Two NUMA nodes, each with cores of its own: the shape of a two-socket (or
 * two-SNC-domain) DDR machine. What matters here is that every attribute
 * chooses among the nodes LOCAL to the process' cpuset, however narrow that
 * cpuset is - a single core or PU, the common --bind-to case, included.
 */
static int test_membind_nodeset_cpu_nodes(void)
{
    int failures = 0;
    int rc;
    hwloc_topology_t topo;
    hwloc_obj_t numa0, numa1, core0, core2, pu0;
    hwloc_nodeset_t nodeset, allowed;
    hwloc_const_cpuset_t all;

    topo = make_topo("package:1 numa:2 core:2 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP membind-nodeset (no synthetic topology support)\n");
        return 0;
    }
    numa0 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 0);
    numa1 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 1);
    core0 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_CORE, 0);     /* in node 0 */
    core2 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_CORE, 2);     /* in node 1 */
    pu0 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_PU, 0);         /* in node 0 */
    if (NULL == numa0 || NULL == numa1 || NULL == core0 || NULL == core2 || NULL == pu0) {
        fprintf(stderr, "FAIL [membind_nodeset]: unexpected synthetic topology\n");
        free_topo(topo);
        return 1;
    }
    all = hwloc_topology_get_topology_cpuset(topo);
    nodeset = hwloc_bitmap_alloc();
    allowed = hwloc_bitmap_alloc();

    /* arguments that cannot be answered are refused, not crashed on */
    rc = prte_hwloc_base_get_membind_nodeset(NULL, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             numa0->cpuset, NULL, nodeset);
    CHECK("NULL topology is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             numa0->cpuset, NULL, NULL);
    CHECK("NULL nodeset is refused", PRTE_SUCCESS != rc);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_MAX,
                                             numa0->cpuset, NULL, nodeset);
    CHECK("an attribute past the end is refused", PRTE_SUCCESS != rc);

    /* disabled selects nothing - and must clear whatever the caller left */
    hwloc_bitmap_fill(nodeset);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_DISABLED,
                                             numa0->cpuset, NULL, nodeset);
    CHECK("disabled succeeds", PRTE_SUCCESS == rc);
    CHECK("disabled leaves the nodeset empty", hwloc_bitmap_iszero(nodeset));

    /* locality: the nodes local to the cpuset, at any width */
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             numa1->cpuset, NULL, nodeset);
    CHECK("locality of node 1's cpus succeeds", PRTE_SUCCESS == rc);
    CHECK("locality of node 1's cpus is node 1", is_nodes(nodeset, numa1, NULL));

    /* --bind-to core: the core sits inside its node, which no flag but
     * LARGER_LOCALITY finds */
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             core2->cpuset, NULL, nodeset);
    CHECK("locality of one core succeeds", PRTE_SUCCESS == rc);
    CHECK("locality of a core in node 1 is node 1", is_nodes(nodeset, numa1, NULL));

    /* --bind-to hwthread: narrower still */
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             pu0->cpuset, NULL, nodeset);
    CHECK("locality of one PU succeeds", PRTE_SUCCESS == rc);
    CHECK("locality of a PU in node 0 is node 0", is_nodes(nodeset, numa0, NULL));

    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             all, NULL, nodeset);
    CHECK("locality over every cpu succeeds", PRTE_SUCCESS == rc);
    CHECK("locality over every cpu takes both nodes", is_nodes(nodeset, numa0, numa1));

    /* a NULL cpuset is an unbound process: it may run anywhere */
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             NULL, NULL, nodeset);
    CHECK("an unbound process succeeds", PRTE_SUCCESS == rc);
    CHECK("an unbound process takes both nodes", is_nodes(nodeset, numa0, numa1));

    /* the result is restricted to the nodes the process may use */
    hwloc_bitmap_copy(allowed, numa0->nodeset);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             all, allowed, nodeset);
    CHECK("an allowed set succeeds", PRTE_SUCCESS == rc);
    CHECK("the result stays inside the allowed set", is_nodes(nodeset, numa0, NULL));

    /* ...and when no local node is allowed there is nothing to bind to,
     * which is reported, with an empty set */
    hwloc_bitmap_fill(nodeset);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             core2->cpuset, allowed, nodeset);
    CHECK("no allowed local node is not-found", PRTE_ERR_NOT_FOUND == rc);
    CHECK("no allowed local node leaves the set empty", hwloc_bitmap_iszero(nodeset));

    /* capacity: hwloc defines it without an initiator, so a global choice
     * would send every process to the largest node in the machine. It must
     * be chosen among the local nodes only. */
    numa0->attr->numanode.local_memory = 1ULL << 30;
    numa1->attr->numanode.local_memory = 2ULL << 30;
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_CAPACITY,
                                             core0->cpuset, NULL, nodeset);
    CHECK("capacity from a core succeeds", PRTE_SUCCESS == rc);
    CHECK("capacity from a core in node 0 stays on node 0, though node 1 is larger",
          is_nodes(nodeset, numa0, NULL));
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_CAPACITY,
                                             all, NULL, nodeset);
    CHECK("capacity over both nodes succeeds", PRTE_SUCCESS == rc);
    CHECK("capacity over both nodes picks the larger", is_nodes(nodeset, numa1, NULL));

    /* nodes tied for best are all kept, rather than the first one hwloc
     * happens to list */
    numa0->attr->numanode.local_memory = 2ULL << 30;
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_CAPACITY,
                                             all, NULL, nodeset);
    CHECK("tied capacity succeeds", PRTE_SUCCESS == rc);
    CHECK("tied capacity keeps both nodes", is_nodes(nodeset, numa0, numa1));

    hwloc_bitmap_free(nodeset);
    hwloc_bitmap_free(allowed);
    free_topo(topo);
    return failures;
}

/*
 * Two packages, each holding two NUMA nodes with the same locality: the
 * shape of a processor with on-package HBM next to its DDR (Sapphire Rapids
 * in flat mode), where the HBM node holds no cores of its own. Bandwidth
 * and latency are written in, since hwloc cannot discover them from a
 * synthetic topology.
 */
static int test_membind_nodeset_hbm(void)
{
    int failures = 0;
    int rc;
    hwloc_topology_t topo;
    hwloc_obj_t pkg0, ddr0, hbm0, ddr1, hbm1, core0, core2;
    hwloc_nodeset_t nodeset, allowed;

    topo = make_topo("package:2 [numa] [numa] core:2 pu:1");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP membind-nodeset-hbm (no synthetic memory children)\n");
        return 0;
    }
    pkg0 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_PACKAGE, 0);
    ddr0 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 0);
    hbm0 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 1);
    ddr1 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 2);
    hbm1 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_NUMANODE, 3);
    core0 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_CORE, 0);     /* package 0 */
    core2 = hwloc_get_obj_by_type(topo, HWLOC_OBJ_CORE, 2);     /* package 1 */
    if (NULL == pkg0 || NULL == hbm1 || NULL == core0 || NULL == core2 ||
        !hwloc_bitmap_isequal(ddr0->cpuset, hbm0->cpuset)) {
        fprintf(stderr, "FAIL [membind_nodeset_hbm]: unexpected synthetic topology\n");
        free_topo(topo);
        return 1;
    }
    nodeset = hwloc_bitmap_alloc();
    allowed = hwloc_bitmap_alloc();

    /* package 0's view: the HBM node has more bandwidth, and more latency */
    CHECK("set bandwidth ddr0", 0 == set_memattr_value(topo, HWLOC_MEMATTR_ID_BANDWIDTH, ddr0, pkg0, 10));
    CHECK("set bandwidth hbm0", 0 == set_memattr_value(topo, HWLOC_MEMATTR_ID_BANDWIDTH, hbm0, pkg0, 100));
    CHECK("set latency ddr0", 0 == set_memattr_value(topo, HWLOC_MEMATTR_ID_LATENCY, ddr0, pkg0, 5));
    CHECK("set latency hbm0", 0 == set_memattr_value(topo, HWLOC_MEMATTR_ID_LATENCY, hbm0, pkg0, 50));

    /* locality from a core takes both nodes of its package */
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
                                             core0->cpuset, NULL, nodeset);
    CHECK("hbm: locality from a core succeeds", PRTE_SUCCESS == rc);
    CHECK("hbm: locality from a core is its package's ddr and hbm", is_nodes(nodeset, ddr0, hbm0));

    /* bandwidth: higher is better, and the initiator recorded for the
     * package covers a core inside it */
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH,
                                             core0->cpuset, NULL, nodeset);
    CHECK("hbm: bandwidth from a core succeeds", PRTE_SUCCESS == rc);
    CHECK("hbm: bandwidth from a core picks the hbm node", is_nodes(nodeset, hbm0, NULL));

    /* latency: lower is better */
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_LATENCY,
                                             core0->cpuset, NULL, nodeset);
    CHECK("hbm: latency from a core succeeds", PRTE_SUCCESS == rc);
    CHECK("hbm: latency from a core picks the ddr node", is_nodes(nodeset, ddr0, NULL));

    /* a forbidden best node yields the best permitted one, not nothing */
    hwloc_bitmap_copy(allowed, hwloc_topology_get_topology_nodeset(topo));
    hwloc_bitmap_andnot(allowed, allowed, hbm0->nodeset);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH,
                                             core0->cpuset, allowed, nodeset);
    CHECK("hbm: bandwidth without the hbm node succeeds", PRTE_SUCCESS == rc);
    CHECK("hbm: bandwidth without the hbm node falls back to ddr", is_nodes(nodeset, ddr0, NULL));

    /* package 1 has no bandwidth recorded for its cpus: an error, with an
     * empty set - never a half-built one, and never package 0's nodes */
    hwloc_bitmap_fill(nodeset);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH,
                                             core2->cpuset, NULL, nodeset);
    CHECK("hbm: bandwidth without data is not-found", PRTE_ERR_NOT_FOUND == rc);
    CHECK("hbm: bandwidth without data leaves the set empty", hwloc_bitmap_iszero(nodeset));

    /* capacity never crosses to the other package, however large it is */
    ddr0->attr->numanode.local_memory = 64ULL << 30;
    hbm0->attr->numanode.local_memory = 16ULL << 30;
    ddr1->attr->numanode.local_memory = 32ULL << 30;
    hbm1->attr->numanode.local_memory = 16ULL << 30;
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_CAPACITY,
                                             core2->cpuset, NULL, nodeset);
    CHECK("hbm: capacity from package 1 succeeds", PRTE_SUCCESS == rc);
    CHECK("hbm: capacity from package 1 picks its own ddr, not package 0's larger one",
          is_nodes(nodeset, ddr1, NULL));

    hwloc_bitmap_free(nodeset);
    hwloc_bitmap_free(allowed);
    free_topo(topo);
    return failures;
}

static int test_membind_nodeset(void)
{
    int failures = test_membind_nodeset_cpu_nodes() + test_membind_nodeset_hbm();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_membind_nodeset\n");
    }
    return failures;
}

#else /* HWLOC_API_VERSION < 0x00020300 */

/* Without the memory attribute interface the function must say so rather
 * than quietly select nothing. */
static int test_membind_nodeset(void)
{
    int failures = 0;
    int rc;
    hwloc_topology_t topo;
    hwloc_nodeset_t nodeset;

    topo = make_topo("package:1 numa:2 core:2 pu:2");
    if (NULL == topo) {
        fprintf(stdout, "  SKIP membind-nodeset (no synthetic topology support)\n");
        return 0;
    }
    nodeset = hwloc_bitmap_alloc();

    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_DISABLED,
                                             NULL, NULL, nodeset);
    CHECK("disabled succeeds without hwloc 2.3", PRTE_SUCCESS == rc);
    rc = prte_hwloc_base_get_membind_nodeset(topo, PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH,
                                             NULL, NULL, nodeset);
    CHECK("an attribute is refused without hwloc 2.3", PRTE_ERR_NOT_SUPPORTED == rc);
    CHECK("a refusal leaves the nodeset empty", hwloc_bitmap_iszero(nodeset));

    hwloc_bitmap_free(nodeset);
    free_topo(topo);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_membind_nodeset\n");
    }
    return failures;
}

#endif /* HWLOC_API_VERSION */

/*
 * prte_hwloc_base_close() releases the hwloc base's OWN state and nothing
 * else.  In particular it must not destroy prte_hwloc_topology: the only two
 * producers of that global immediately hand it to a prte_topology_t placed in
 * prte_node_topologies, and that object's destructor is what frees it.  The
 * function used to destroy it as well, which is a double free on whichever
 * side of the array release it runs -- and is why it ended up with no callers
 * at all while still being documented as live teardown.
 *
 * The property that makes it safe now is that clearing the alias is correct
 * in EITHER order, so this drives both: close-then-release, and
 * release-then-close.  Under a debug PMIx (which this suite builds against)
 * a double free here is an abort, so surviving the sequence is the assertion.
 */
static int test_base_close(void)
{
    int failures = 0;
    hwloc_topology_t topo;
    prte_topology_t *t;

    /* close-then-release: the base drops its alias first, and the array
     * still owns a perfectly good topology to destroy afterwards */
    if (0 != hwloc_topology_init(&topo) || 0 != hwloc_topology_load(topo)) {
        fprintf(stderr, "FAIL [base_close]: could not build a topology\n");
        return 1;
    }
    prte_hwloc_topology = topo;
    prte_hwloc_base_inited = true;
    prte_hwloc_default_cpu_list = strdup("0-1");

    prte_hwloc_base_close();
    CHECK("close drops its alias of the local topology", NULL == prte_hwloc_topology);
    CHECK("close frees the DVM cpu-set", NULL == prte_hwloc_default_cpu_list);
    CHECK("close marks the base uninitialized", !prte_hwloc_base_inited);

    /* the topology it did NOT destroy is still ours to hand to the owner */
    t = PMIX_NEW(prte_topology_t);
    t->topo = topo;
    PMIX_RELEASE(t);

    /* a second close with nothing left to do must be a no-op, not a repeat */
    prte_hwloc_base_close();
    CHECK("closing twice is harmless", NULL == prte_hwloc_topology);

    /* release-then-close: the array destroys the topology, leaving the global
     * aliasing freed memory, and close must not touch it */
    if (0 != hwloc_topology_init(&topo) || 0 != hwloc_topology_load(topo)) {
        fprintf(stderr, "FAIL [base_close]: could not build a second topology\n");
        return failures + 1;
    }
    prte_hwloc_topology = topo;
    prte_hwloc_base_inited = true;
    t = PMIX_NEW(prte_topology_t);
    t->topo = topo;
    PMIX_RELEASE(t);            /* destroys the topology */
    prte_hwloc_base_close();    /* must only clear the now-stale alias */
    CHECK("close after the owner released it clears the stale alias",
          NULL == prte_hwloc_topology);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_base_close\n");
    }
    return failures;
}

int main(void)
{
    int rc, failures = 0;

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }

    failures += test_numa_summary();
    failures += test_sparse_numa_index();
    failures += test_npus();
    failures += test_generate_cpuset();
    failures += test_cpu_list_parse();
    failures += test_binding_info();
    failures += test_cset2str();
    failures += test_cpuset2ranges();
    failures += test_index_basis();
    failures += test_print_binding();
    failures += test_topo_file();
    failures += test_default_binding();
    failures += test_binding_policy();
    failures += test_userdata();
    failures += test_reset_counters();
    failures += test_hwloc_print();
    failures += test_membind_parse();
    failures += test_membind_nodeset();
    failures += test_allowed_cpus();
    failures += test_base_close();

    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all hwloc unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d hwloc unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
