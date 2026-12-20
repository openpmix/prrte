/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Tests the node rank prte_rmaps_base_setup_proc() hands each proc.
 *
 * A node rank names a process among everything alive on its node, across
 * every job running there - that is the whole difference between it and
 * local_rank, which is numbered within one job.  So the property under test
 * is uniqueness across jobs, and the case that breaks it is the ordinary
 * life of a persistent DVM: a job ends while another is still running, and
 * a third is mapped into the space the first left behind.
 *
 * This used to be read off node->num_procs, a population count that goes
 * back *down* when any job's procs leave, so the third job was handed the
 * node ranks the second was still using and two live procs answered
 * PMIX_NODE_RANK with the same number.  Repeated PMIx_Spawn makes that the
 * common case rather than a corner.
 *
 * With bind-to-none there is no cpuset arithmetic, so setup_proc is
 * reachable here without a topology.
 */

#include "prte_config.h"
#include <stdio.h>
#include <string.h>

#include "constants.h"
#include "src/runtime/prte_globals.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/mca/rmaps/base/base.h"
#include "src/mca/rmaps/base/rmaps_private.h"
#include "src/mca/rmaps/rmaps_types.h"

int test_node_rank(void);
int test_node_proc_limit(void);

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

static prte_job_t *mkjob(const char *nspace, bool tool)
{
    prte_job_t *jdata;
    prte_app_context_t *app;

    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    jdata->map = PMIX_NEW(prte_job_map_t);
    app = PMIX_NEW(prte_app_context_t);
    app->app = strdup("hostname");
    if (tool) {
        PRTE_FLAG_SET(app, PRTE_APP_FLAG_TOOL);
    }
    app->idx = pmix_pointer_array_add(jdata->apps, app);
    jdata->num_apps++;
    return jdata;
}

static void opts_init(prte_rmaps_options_t *opts)
{
    memset(opts, 0, sizeof(*opts));
    opts->app_idx = -1;
    opts->bind = PRTE_BIND_TO_NONE;
    opts->cpus_per_rank = 1;
    opts->nprocs = 1;
}

/* Retire a job's procs from the node exactly as check_complete() does when
 * the job terminates: clear the node's slot, drop the counts, and give up
 * the map's reference. */
static void retire(prte_node_t *node, prte_job_t *jdata)
{
    prte_proc_t *proc;
    int i;

    for (i = 0; i < node->procs->size; i++) {
        proc = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, i);
        if (NULL == proc) {
            continue;
        }
        if (!PMIX_CHECK_NSPACE(proc->name.nspace, jdata->nspace)) {
            continue;
        }
        if (prte_app_is_tool(jdata, (prte_app_context_t *)
                             pmix_pointer_array_get_item(jdata->apps, proc->app_idx))) {
            node->num_tool_procs--;
        } else {
            node->slots_inuse--;
            node->num_procs--;
        }
        pmix_pointer_array_set_item(node->procs, i, NULL);
        PMIX_RELEASE(proc);
    }
}

int test_node_rank(void)
{
    int failures = 0;
    prte_job_t *jobA, *jobB, *jobC, *jtool;
    prte_node_t *node;
    prte_proc_t *a[2], *b[2], *c[2], *t;
    prte_rmaps_options_t opts;
    int i, j;

    node = PMIX_NEW(prte_node_t);
    node->name = strdup("node0");
    node->slots = 16;
    node->slots_available = 16;

    jobA = mkjob("nrtestA", false);
    jobB = mkjob("nrtestB", false);
    jobC = mkjob("nrtestC", false);
    jtool = mkjob("nrtestT", true);

    /* === job A takes the first two ranks on an empty node === */
    opts_init(&opts);
    for (i = 0; i < 2; i++) {
        a[i] = prte_rmaps_base_setup_proc(jobA, 0, node, NULL, &opts);
    }
    CHECK("A: both procs placed", NULL != a[0] && NULL != a[1]);
    CHECK("A: rank 0", 0 == a[0]->node_rank);
    CHECK("A: rank 1", 1 == a[1]->node_rank);

    /* === job B, mapped while A is still running, gets its own === */
    for (i = 0; i < 2; i++) {
        b[i] = prte_rmaps_base_setup_proc(jobB, 0, node, NULL, &opts);
    }
    CHECK("B: both procs placed", NULL != b[0] && NULL != b[1]);
    CHECK("B: distinct from A[0]",
          b[0]->node_rank != a[0]->node_rank && b[1]->node_rank != a[0]->node_rank);
    CHECK("B: distinct from A[1]",
          b[0]->node_rank != a[1]->node_rank && b[1]->node_rank != a[1]->node_rank);
    CHECK("B: distinct from each other", b[0]->node_rank != b[1]->node_rank);

    /* === A terminates; B is still running === */
    retire(node, jobA);

    /* === job C is mapped into the space A left.  It may reuse A's ranks -
     * nothing holds them now - but it must not collide with B, which is
     * still on the node.  This is the regression: read off num_procs, C
     * came back with B's ranks. === */
    for (i = 0; i < 2; i++) {
        c[i] = prte_rmaps_base_setup_proc(jobC, 0, node, NULL, &opts);
    }
    CHECK("C: both procs placed", NULL != c[0] && NULL != c[1]);
    CHECK("C: distinct from each other", c[0]->node_rank != c[1]->node_rank);
    for (i = 0; i < 2; i++) {
        for (j = 0; j < 2; j++) {
            CHECK("C: no collision with the live job",
                  c[i]->node_rank != b[j]->node_rank);
        }
    }

    /* === a tool proc occupies no rank at all, and does not disturb the
     * ranks of the procs mapped after it === */
    t = prte_rmaps_base_setup_proc(jtool, 0, node, NULL, &opts);
    CHECK("tool: placed", NULL != t);
    CHECK("tool: no node rank", PRTE_NODE_RANK_INVALID == t->node_rank);
    if (NULL != t) {
        prte_proc_t *after = prte_rmaps_base_setup_proc(jobC, 0, node, NULL, &opts);
        CHECK("after tool: placed", NULL != after);
        if (NULL != after) {
            CHECK("after tool: not the tool's slot value",
                  PRTE_NODE_RANK_INVALID != after->node_rank);
            for (j = 0; j < 2; j++) {
                CHECK("after tool: no collision with the live job",
                      after->node_rank != b[j]->node_rank);
                CHECK("after tool: no collision with its own job",
                      after->node_rank != c[j]->node_rank);
            }
            PMIX_RELEASE(after);
        }
        PMIX_RELEASE(t);
    }

    /* setup_proc retains each proc for the caller on top of the node's own
     * reference - drop ours, then let the node's teardown do the rest */
    for (i = 0; i < 2; i++) {
        PMIX_RELEASE(b[i]);
        PMIX_RELEASE(c[i]);
    }
    retire(node, jobB);
    retire(node, jobC);

    PMIX_RELEASE(jobA);
    PMIX_RELEASE(jobB);
    PMIX_RELEASE(jobC);
    PMIX_RELEASE(jtool);
    PMIX_RELEASE(node);

    if (0 == failures) {
        fprintf(stderr, "test_node_rank: PASS\n");
    }
    return failures;
}

/*
 * The most procs a node may hold.  With oversubscription allowed and
 * slots_max unlimited - the default - nothing else stopped a mapper placing
 * one proc per requested process, however many that was, and every daemon
 * builds the same objects again when it unpacks the job.  The limit is
 * prte_rmaps_base_max_procs_per_node, counting every job's procs and a
 * tool's too, and never more than a node rank can name; setup_proc refuses
 * a proc past it, which every mapper reads as "this node is full".  The
 * slot side is prte_rmaps_base_node_slots_max: a node's own max_slots, else
 * prte_rmaps_base_max_slots_per_node - and a tool takes no slot.
 */
int test_node_proc_limit(void)
{
    int failures = 0;
    unsigned int saved_procs = prte_rmaps_base.max_procs_per_node;
    unsigned int saved_slots = prte_rmaps_base.max_slots_per_node;
    prte_job_t *job, *jtool, *jflag;
    prte_node_t *node;
    prte_proc_t *p[5], *t, *t2;
    prte_rmaps_options_t opts;
    int i, inuse;

    node = PMIX_NEW(prte_node_t);
    node->name = strdup("node0");

    CHECK("the procs limit defaults to what a node rank can name",
          PRTE_NODE_RANK_MAX == saved_procs &&
          PRTE_NODE_RANK_MAX == prte_rmaps_base_node_proc_limit(node));
    CHECK("...and so does the slots limit", PRTE_NODE_RANK_MAX == saved_slots);
    prte_rmaps_base.max_procs_per_node = 0;
    CHECK("zero means only the node-rank bound",
          PRTE_NODE_RANK_MAX == prte_rmaps_base_node_proc_limit(node));
    prte_rmaps_base.max_procs_per_node = PRTE_NODE_RANK_MAX + 10;
    CHECK("never more than a node rank can name",
          PRTE_NODE_RANK_MAX == prte_rmaps_base_node_proc_limit(node));
    prte_rmaps_base.max_procs_per_node = 7;
    node->slots = 4000;
    CHECK("the limit is the parameter, whatever the node's slots",
          7 == prte_rmaps_base_node_proc_limit(node));

    /* the slots a node may have in use: its own max_slots, else the
     * parameter, 0 for none */
    node->slots_max = 3;
    CHECK("a node's own max_slots is its slot limit", 3 == prte_rmaps_base_node_slots_max(node));
    node->slots_max = 0;
    prte_rmaps_base.max_slots_per_node = 5;
    CHECK("a node with none takes the parameter", 5 == prte_rmaps_base_node_slots_max(node));
    prte_rmaps_base.max_slots_per_node = 0;
    CHECK("...and with the parameter 0 has no limit", 0 == prte_rmaps_base_node_slots_max(node));

    /* a limit of four: four procs fit, whatever the slots */
    prte_rmaps_base.max_procs_per_node = 4;
    node->slots = 2;
    node->slots_available = 2;
    job = mkjob("nplimit", false);
    jtool = mkjob("nplimitT", true);
    opts_init(&opts);
    for (i = 0; i < 5; i++) {
        p[i] = prte_rmaps_base_setup_proc(job, 0, node, NULL, &opts);
    }
    CHECK("procs up to the limit are placed",
          NULL != p[0] && NULL != p[1] && NULL != p[2] && NULL != p[3]);
    CHECK("the one past it is refused", NULL == p[4]);
    CHECK("...and nothing of it is left on the node", 4 == node->num_procs);
    /* a tool's procs take no slot, so the procs limit is all that bounds
     * them, and a spawn marks itself a tool's */
    t = prte_rmaps_base_setup_proc(jtool, 0, node, NULL, &opts);
    CHECK("a tool proc on a full node is refused as well", NULL == t);
    CHECK("...and nothing of it is left on the node", 4 == node->num_procs);
    if (NULL != t) {
        PMIX_RELEASE(t);
    }
    /* with room for one more, a tool proc is placed - and takes no slot */
    prte_rmaps_base.max_procs_per_node = 5;
    inuse = node->slots_inuse;
    t = prte_rmaps_base_setup_proc(jtool, 0, node, NULL, &opts);
    CHECK("a tool proc is placed where the procs limit has room", NULL != t);
    CHECK("...and takes no slot", inuse == node->slots_inuse);
    CHECK("...nor a place in num_procs", 4 == node->num_procs);
    CHECK("...but is counted as a tool's", 1 == node->num_tool_procs);
    /* and it is counted toward the limit: the node is now full for
     * everyone, the tool included */
    t2 = prte_rmaps_base_setup_proc(job, 0, node, NULL, &opts);
    CHECK("with the tool proc, the node is full for a job", NULL == t2);
    if (NULL != t2) {
        PMIX_RELEASE(t2);
    }
    t2 = prte_rmaps_base_setup_proc(jtool, 0, node, NULL, &opts);
    CHECK("...and for another tool proc", NULL == t2);
    if (NULL != t2) {
        PMIX_RELEASE(t2);
    }
    if (NULL != t) {
        PMIX_RELEASE(t);
    }

    for (i = 0; i < 4; i++) {
        if (NULL != p[i]) {
            PMIX_RELEASE(p[i]);
        }
    }
    retire(node, job);
    retire(node, jtool);
    CHECK("retiring both jobs leaves nothing counted",
          0 == node->num_procs && 0 == node->num_tool_procs && 0 == node->slots_inuse);

    /* tool procs alone fill the limit - nothing else on the mapping path
     * bounds them - and a job flagged a tool's counts as one whether or not
     * its apps are flagged */
    prte_rmaps_base.max_procs_per_node = 3;
    jflag = mkjob("nplimitJ", false);
    PRTE_FLAG_SET(jflag, PRTE_JOB_FLAG_TOOL);
    for (i = 0; i < 4; i++) {
        p[i] = prte_rmaps_base_setup_proc(i < 2 ? jtool : jflag, 0, node, NULL, &opts);
    }
    CHECK("tool procs are placed up to the limit",
          NULL != p[0] && NULL != p[1] && NULL != p[2]);
    CHECK("...the next tool proc is refused", NULL == p[3]);
    CHECK("...a job's tool flag counts as a tool's",
          3 == node->num_tool_procs && 0 == node->num_procs && 0 == node->slots_inuse);
    t = prte_rmaps_base_setup_proc(job, 0, node, NULL, &opts);
    CHECK("...and a job's proc is refused on a node tools filled", NULL == t);
    if (NULL != t) {
        PMIX_RELEASE(t);
    }
    for (i = 0; i < 4; i++) {
        if (NULL != p[i]) {
            PMIX_RELEASE(p[i]);
        }
    }
    retire(node, jtool);
    retire(node, jflag);
    CHECK("retiring them leaves nothing counted",
          0 == node->num_procs && 0 == node->num_tool_procs && 0 == node->slots_inuse);
    PMIX_RELEASE(jflag);
    PMIX_RELEASE(job);
    PMIX_RELEASE(jtool);
    PMIX_RELEASE(node);
    prte_rmaps_base.max_procs_per_node = saved_procs;
    prte_rmaps_base.max_slots_per_node = saved_slots;

    if (0 == failures) {
        fprintf(stderr, "test_node_proc_limit: PASS\n");
    }
    return failures;
}
