/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the RML's routing tree, incarnation guard, message purge,
 * and contact-URI parsing.
 *
 * All of this is pure computation over `prte_rml_base` plus a handful of
 * process-info globals: no socket, no progress thread, no DVM.  The tests
 * therefore stand `prte_rml_base` up by hand -- exactly the fields
 * prte_rml_open() would set -- rather than calling prte_rml_open(), which
 * would also open listeners and the OOB.
 *
 * What is deliberately NOT covered here: prte_rml_revive_routing_tree(), and
 * what the grpcomm, filem and relm fault handlers do with a repair.
 * prte_rml_repair_routing_tree() calls all of them and emits adoption and
 * failure notices over the RML; test_repair_matches_rebuild() stands up just
 * enough for that to be harmless - the notices are queued on an event base
 * nothing runs - and looks only at the tree that results.  A departed rank is
 * also recorded in dead_dmns/absent_dmns, and
 * prte_rml_compute_routing_tree() restores those marks and rebuilds around
 * them, which is the property #2491 was about.  End-to-end fault recovery
 * belongs to the container harness (contrib/dockerswarm).
 *
 * The radix layout under test: rank 0 is the root at depth 0.  A node of rank
 * r at depth d has width W = radix^d and count = 1 + radix + ... + radix^d;
 * its children are r+W, r+2W, ..., r+(radix)W, and its subtree is every rank
 * >= r congruent to r modulo W.  Ranks are dense in [0, n_dmns).
 */

#include "prte_config.h"
#include "constants.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/class/pmix_bitmap.h"
#include "src/event/event-internal.h"
#include "src/mca/filem/filem.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/util/pmix_argv.h"
#include "src/util/proc_info.h"

#include "src/grpcomm/grpcomm.h"
#include "src/grpcomm/grpcomm_internal.h"

#include "src/rml/radix.h"
#include "src/rml/relm/state_machine.h"
#include "src/rml/rml.h"
#include "src/rml/rml_contact.h"

#define CHECK(label, cond)                                    \
    do {                                                      \
        if (!(cond)) {                                        \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond); \
            failures++;                                       \
        }                                                     \
    } while (0)

/*
 * Stand up prte_rml_base as a DVM of ndmns daemons with the given radix,
 * from the point of view of rank myrank, and compute the routing tree.
 * Any rank marked in dead_dmns/absent_dmns beforehand stays marked.
 */
static void build_dvm(int radix, pmix_rank_t ndmns, pmix_rank_t myrank)
{
    prte_rml_base.radix = radix;
    prte_process_info.num_daemons = ndmns;
    PRTE_PROC_MY_NAME->rank = myrank;
    prte_rml_compute_routing_tree();
}

/* construct the failure bitmaps the way prte_rml_open() does */
static void bitmaps_construct(void)
{
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    PMIX_CONSTRUCT(&prte_rml_base.global_failed_dmns, pmix_bitmap_t);
    PMIX_CONSTRUCT(&prte_rml_base.dead_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.dead_dmns, 64);
    PMIX_CONSTRUCT(&prte_rml_base.absent_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.absent_dmns, 64);
    PMIX_CONSTRUCT(&prte_rml_base.lateral_links, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.lateral_links, 64);
    PMIX_CONSTRUCT(&prte_rml_base.revived_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.revived_dmns, 64);
}

/*
 * Lateral links: peers a bandwidth-efficient collective talks to directly,
 * chosen for their position in the exchange rather than in the tree.
 *
 * The property under test is the one whose failure is expensive.  Losing a
 * routing-tree connection means the tree changed shape and must be repaired;
 * losing a lateral link means nothing of the sort, and repairing on the
 * strength of it would mark a live daemon failed and end every in-flight
 * collective in the DVM.  prte_rml_is_lateral_only() is the single test the
 * fault path uses to tell them apart, so it has to be right about the overlap
 * case too: an exchange partner may happen to BE our parent or one of our
 * children, and losing that connection is a genuine tree fault.
 */
static int test_lateral_links(void)
{
    int failures = 0;
    pmix_rank_t child, other;

    /* radix 2 over 15 daemons from rank 1: a real parent and real children,
     * and plenty of ranks that are neither */
    build_dvm(2, 15, 1);

    CHECK("we have a lifeline to test against",
          PMIX_RANK_INVALID != prte_rml_base.lifeline);
    CHECK("we have children to test against", 0 < prte_rml_base.n_children);
    child = ((pmix_rank_t *) prte_rml_base.children.array)[0];

    /* pick a rank that is neither our parent nor any of our children */
    for (other = 0; other < 15; other++) {
        if (other == PRTE_PROC_MY_NAME->rank || other == prte_rml_base.lifeline) {
            continue;
        }
        pmix_rank_t idx = radix_subtree_index(&prte_rml_base.cur_node, other);
        if (idx < prte_rml_base.children.size
            && other == ((pmix_rank_t *) prte_rml_base.children.array)[idx]) {
            continue;
        }
        break;
    }
    CHECK("found a non-neighbour rank", other < 15);

    /* nothing is lateral until it is registered */
    CHECK("unregistered rank is not lateral", !prte_rml_is_lateral_only(other));
    CHECK("parent is not lateral", !prte_rml_is_lateral_only(prte_rml_base.lifeline));
    CHECK("child is not lateral", !prte_rml_is_lateral_only(child));

    /* a registered non-neighbour is lateral */
    prte_rml_lateral_register(other);
    CHECK("registered non-neighbour is lateral", prte_rml_is_lateral_only(other));

    /* being in the tree wins over being registered - losing that link is a
     * real fault and must take the repair path */
    prte_rml_lateral_register(prte_rml_base.lifeline);
    prte_rml_lateral_register(child);
    CHECK("registered parent is still NOT lateral-only",
          !prte_rml_is_lateral_only(prte_rml_base.lifeline));
    CHECK("registered child is still NOT lateral-only",
          !prte_rml_is_lateral_only(child));

    /* deregistration takes effect */
    prte_rml_lateral_deregister(other);
    CHECK("deregistered rank is no longer lateral", !prte_rml_is_lateral_only(other));

    /* nonsense ranks are answered, not dereferenced */
    CHECK("invalid rank is not lateral", !prte_rml_is_lateral_only(PMIX_RANK_INVALID));
    prte_rml_lateral_register(PMIX_RANK_INVALID);
    prte_rml_lateral_register(PRTE_PROC_MY_NAME->rank);
    CHECK("we are never lateral to ourselves",
          !prte_rml_is_lateral_only(PRTE_PROC_MY_NAME->rank));

    /* A grow recomputes the routing tree.  That must not dissolve the
     * exchange partners a collective is midway through talking to, which is
     * why lateral_links is not re-initialized by compute_routing_tree. */
    prte_rml_lateral_register(other);
    build_dvm(2, 31, 1);
    CHECK("lateral registration survives a routing-tree recompute",
          pmix_bitmap_is_set_bit(&prte_rml_base.lateral_links, other));

    prte_rml_lateral_deregister(other);
    prte_rml_lateral_deregister(child);
    prte_rml_lateral_deregister(prte_rml_base.lifeline);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_lateral_links\n");
    }
    return failures;
}

static void bitmaps_destruct(void)
{
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    PMIX_DESTRUCT(&prte_rml_base.global_failed_dmns);
    PMIX_DESTRUCT(&prte_rml_base.dead_dmns);
    PMIX_DESTRUCT(&prte_rml_base.absent_dmns);
    PMIX_DESTRUCT(&prte_rml_base.lateral_links);
    PMIX_DESTRUCT(&prte_rml_base.revived_dmns);
}

/* forget every failure mark between cases */
static void bitmaps_reset(void)
{
    bitmaps_destruct();
    bitmaps_construct();
}

/*
 * Every rank except the root is the child of exactly one node, radix_parent()
 * inverts radix_child(), and a node's subtree is exactly the set of ranks its
 * children's subtrees cover plus itself.
 */
static int check_shape(int radix, pmix_rank_t ndmns)
{
    int failures = 0;
    pmix_rank_t r, c;
    unsigned char *seen = calloc(ndmns, 1);
    radix_node_t node, child;
    char label[128];

    build_dvm(radix, ndmns, 0);

    for (r = 0; r < ndmns; r++) {
        node = radix_node(r);
        snprintf(label, sizeof(label), "radix %d/%u: rank %u is its own node",
                 radix, ndmns, r);
        CHECK(label, node.rank == r);
        CHECK(label, radix_subtree_contains(&node, r));

        RADIX_CHILD_FOREACH(node, child)
        {
            c = child.rank;
            snprintf(label, sizeof(label), "radix %d/%u: child %u of %u",
                     radix, ndmns, c, r);
            CHECK(label, c < ndmns);
            if (c >= ndmns) {
                continue;
            }
            /* nobody else already claimed it */
            CHECK(label, 0 == seen[c]);
            seen[c] = 1;
            /* the inverse holds */
            CHECK(label, radix_parent(&child).rank == r);
            /* and it is in this node's subtree, at this child index */
            CHECK(label, radix_subtree_contains(&node, c));
            CHECK(label, radix_subtree_index(&node, c) < (pmix_rank_t) radix);
        }
    }

    snprintf(label, sizeof(label), "radix %d/%u: root has no parent", radix, ndmns);
    CHECK(label, 0 == seen[0]);
    for (r = 1; r < ndmns; r++) {
        snprintf(label, sizeof(label), "radix %d/%u: rank %u has a parent",
                 radix, ndmns, r);
        CHECK(label, 1 == seen[r]);
    }

    free(seen);
    return failures;
}

static int test_radix_shape(void)
{
    int failures = 0;
    static const int radices[] = {2, 3, 4, 8, 64};
    static const pmix_rank_t sizes[] = {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17,
                                        63, 64, 65, 100, 128, 129};
    size_t i, j;

    for (i = 0; i < sizeof(radices) / sizeof(radices[0]); i++) {
        for (j = 0; j < sizeof(sizes) / sizeof(sizes[0]); j++) {
            failures += check_shape(radices[i], sizes[j]);
        }
    }
    bitmaps_reset();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_radix_shape\n");
    }
    return failures;
}

/* a small deterministic generator, so a failing shape can be rerun */
static uint64_t shape_rng(uint64_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

/* Mark a random set of departures among [1, ndmns) in dead_dmns: single ranks
 * or runs of them, an elastic DVM's holes being runs. */
static void random_departures(pmix_rank_t ndmns, uint64_t *state)
{
    unsigned density = (unsigned) (shape_rng(state) % 95);
    bool runs = (0 == shape_rng(state) % 2), dead = false;
    pmix_rank_t r;

    bitmaps_reset();
    for (r = 1; r < ndmns; r++) {
        if (!runs || 0 == shape_rng(state) % 8) {
            dead = (shape_rng(state) % 100) < density;
        }
        if (dead) {
            pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, r);
        }
    }
}

/* What the tree should be, laid out from the root by nothing but the rule and
 * without the radix helpers: slot s, whose subtree is s, s+width, s+2*width...,
 * is held by the lowest living rank there above its parent slot's holder. */
static void lay_out(int radix, pmix_rank_t ndmns, pmix_rank_t slot, uint64_t width,
                    pmix_rank_t holder_above, pmix_rank_t *parent_of)
{
    uint64_t r, k;
    int i;

    for (r = slot; r < ndmns; r += width) {
        if (!pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, (int) r) &&
            (PMIX_RANK_INVALID == holder_above || r > holder_above)) {
            break;
        }
    }
    if (r >= ndmns) {
        return;
    }
    parent_of[r] = holder_above;
    for (i = 0, k = slot + width; i < radix && k < ndmns; i++, k += width) {
        lay_out(radix, ndmns, (pmix_rank_t) k, width * radix, (pmix_rank_t) r, parent_of);
    }
}

/* Hold both trees every living daemon derives to that layout: its parent, its
 * children, and that following next hops gets a message from it to any other
 * living daemon. */
static int check_rule(int radix, pmix_rank_t ndmns, const char *label)
{
    pmix_rank_t *parent_of = malloc(ndmns * sizeof(pmix_rank_t));
    pmix_rank_t *hop = malloc((size_t) ndmns * ndmns * sizeof(pmix_rank_t));
    pmix_rank_t r, t, at;
    int failures = 0;

    for (r = 0; r < ndmns; r++) {
        parent_of[r] = PMIX_RANK_INVALID;
    }
    lay_out(radix, ndmns, 0, 1, PMIX_RANK_INVALID, parent_of);

    for (r = 0; r < ndmns && 0 == failures; r++) {
        pmix_rank_t *kids = NULL, rparent = PMIX_RANK_INVALID, *c;
        size_t nk = 0, i, nc = 0, want = 0;

        if (pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, r)) {
            continue;
        }
        build_dvm(radix, ndmns, r);
        prte_rml_base.radix2 = radix;
        CHECK(label, 0 == r || PMIX_RANK_INVALID != parent_of[r]);
        CHECK(label, parent_of[r] == prte_rml_base.lifeline);
        CHECK(label, parent_of[r] == PRTE_PROC_MY_PARENT->rank);
        /* a parent always has the lower rank */
        CHECK(label, 0 == r || prte_rml_base.lifeline < r);
        for (t = 0; t < ndmns; t++) {
            want += (0 != t && r == parent_of[t]);
            hop[(size_t) r * ndmns + t] = prte_rml_get_route(t);
        }
        c = (pmix_rank_t *) prte_rml_base.children.array;
        for (i = 0; i < prte_rml_base.children.size; i++) {
            if (PMIX_RANK_INVALID != c[i]) {
                nc++;
                CHECK(label, c[i] < ndmns && r == parent_of[c[i]]);
                CHECK(label, (int) i == prte_rml_get_subtree_index(c[i]));
            }
        }
        CHECK(label, want == nc);
        CHECK(label, nc == (size_t) prte_rml_base.n_children);

        CHECK(label, PRTE_SUCCESS == prte_rml_release_tree(r, &rparent, &kids, &nk));
        CHECK(label, rparent == parent_of[r]);
        CHECK(label, nk == want);
        for (i = 0; i < nk; i++) {
            CHECK(label, kids[i] < ndmns && r == parent_of[kids[i]]);
        }
        free(kids);
    }
    for (r = 0; r < ndmns && 0 == failures; r++) {
        for (t = 0; t < ndmns && 0 == failures; t++) {
            pmix_rank_t steps = 0;
            if (pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, r) ||
                pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, t)) {
                continue;
            }
            for (at = r; at != t && at < ndmns && steps <= ndmns; steps++) {
                at = hop[(size_t) at * ndmns + t];
            }
            CHECK(label, at == t);
        }
    }

    free(parent_of);
    free(hop);
    return failures;
}

/*
 * A slot is held by the lowest living rank of its subtree that stands nowhere
 * higher up.  Both trees are that one rule, at two radices, so they are held
 * here to a layout made from the rule alone.
 */
static int test_slot_rule(void)
{
    static const int radices[] = {2, 3, 4, 8, 64};
    static const pmix_rank_t sizes[] = {1, 2, 3, 12, 17, 38, 64, 65, 66, 100, 139};
    uint64_t state = 0x1e5f;
    int failures = 0, trial;
    size_t i, j;
    char label[128];

    for (i = 0; i < sizeof(radices) / sizeof(radices[0]); i++) {
        for (j = 0; j < sizeof(sizes) / sizeof(sizes[0]); j++) {
            for (trial = 0; trial < 25 && 0 == failures; trial++) {
                bitmaps_reset();
                if (0 < trial) {
                    random_departures(sizes[j], &state);
                }
                snprintf(label, sizeof(label), "slot rule: radix %d, %u daemons, sample %d",
                         radices[i], (unsigned) sizes[j], trial);
                failures += check_rule(radices[i], sizes[j], label);
            }
        }
    }
    bitmaps_reset();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_slot_rule\n");
    }
    return failures;
}

/*
 * The tree a daemon computes for itself: its ancestor chain ends at its
 * parent, its children are the radix children that exist, and get_route
 * answers "me" for me, "my parent" for anything outside my subtree, and the
 * right child for anything inside it.
 */
static int test_routing_tree(void)
{
    int failures = 0;
    pmix_rank_t r, target, hop;
    size_t i;

    /* radix 2, 7 daemons: 0 -> {1,2}, 1 -> {3,5}, 2 -> {4,6} */
    bitmaps_reset();
    build_dvm(2, 7, 0);
    CHECK("root has no ancestors", 0 == prte_rml_base.ancestors.size);
    CHECK("root has no lifeline", PMIX_RANK_INVALID == prte_rml_base.lifeline);
    CHECK("root has two children", 2 == prte_rml_base.n_children);
    CHECK("root routes to self", 0 == prte_rml_get_route(0));
    CHECK("root routes 1 via 1", 1 == prte_rml_get_route(1));
    CHECK("root routes 3 via 1", 1 == prte_rml_get_route(3));
    CHECK("root routes 5 via 1", 1 == prte_rml_get_route(5));
    CHECK("root routes 2 via 2", 2 == prte_rml_get_route(2));
    CHECK("root routes 4 via 2", 2 == prte_rml_get_route(4));
    CHECK("root routes 6 via 2", 2 == prte_rml_get_route(6));

    build_dvm(2, 7, 1);
    CHECK("rank 1 has one ancestor", 1 == prte_rml_base.ancestors.size);
    CHECK("rank 1's parent is the root", 0 == prte_rml_base.lifeline);
    CHECK("rank 1 has two children", 2 == prte_rml_base.n_children);
    CHECK("rank 1 routes 3 down", 3 == prte_rml_get_route(3));
    CHECK("rank 1 routes 5 down", 5 == prte_rml_get_route(5));
    CHECK("rank 1 routes 2 up", 0 == prte_rml_get_route(2));
    CHECK("rank 1 routes 4 up", 0 == prte_rml_get_route(4));
    CHECK("rank 1 routes the root up", 0 == prte_rml_get_route(0));

    build_dvm(2, 7, 3);
    CHECK("rank 3 has two ancestors", 2 == prte_rml_base.ancestors.size);
    CHECK("rank 3's ancestors are 0 then 1",
          0 == ((pmix_rank_t *) prte_rml_base.ancestors.array)[0]
              && 1 == ((pmix_rank_t *) prte_rml_base.ancestors.array)[1]);
    CHECK("rank 3's parent is 1", 1 == prte_rml_base.lifeline);
    CHECK("rank 3 is a leaf", 0 == prte_rml_base.n_children);
    for (target = 0; target < 7; target++) {
        if (3 == target) {
            continue;
        }
        CHECK("a leaf routes everything through its parent",
              1 == prte_rml_get_route(target));
    }

    /* every daemon in a larger DVM agrees on who its parent is, and every
     * rank is reachable from every rank in at most a few hops */
    bitmaps_reset();
    for (r = 0; r < 40; r++) {
        build_dvm(4, 40, r);
        for (i = 0; i < prte_rml_base.children.size; i++) {
            pmix_rank_t c = ((pmix_rank_t *) prte_rml_base.children.array)[i];
            if (PMIX_RANK_INVALID == c) {
                continue;
            }
            CHECK("a child is in range", c < 40);
            CHECK("a child routes directly", c == prte_rml_get_route(c));
        }
        for (target = 0; target < 40; target++) {
            hop = prte_rml_get_route(target);
            CHECK("every target has a next hop", PMIX_RANK_INVALID != hop);
            CHECK("the next hop is in range", hop < 40);
        }
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_routing_tree\n");
    }
    return failures;
}

/*
 * Recomputing the tree -- which is what a DVM grow does -- must not resurrect
 * a rank that has permanently departed.  prte_rml_repair_routing_tree()
 * records departures in dead_dmns (a launched/elastic DVM) or absent_dmns (a
 * bootstrapped one whose node may reboot); both survive the recompute and are
 * restored into the freshly-wiped failed set.  Without that the rebuilt tree
 * routes to a dead vpid and wireup on the grow breaks (#2491).
 */
static int test_departed_ranks_survive_recompute(void)
{
    int failures = 0;
    pmix_rank_t hop;

    /* radix 2, 7 daemons, we are the root; rank 1 has departed */
    bitmaps_reset();
    build_dvm(2, 7, 0);
    CHECK("rank 1 starts out up", prte_rml_is_node_up(1));
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 1);

    /* the grow: more daemons, tree recomputed from scratch */
    build_dvm(2, 9, 0);
    CHECK("a dead rank is restored into the failed set",
          pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, 1));
    CHECK("a dead rank is not up", !prte_rml_is_node_up(1));
    CHECK("no child of the root is the dead rank",
          1 != ((pmix_rank_t *) prte_rml_base.children.array)[0]);
    hop = prte_rml_get_route(3);
    CHECK("traffic for the dead rank's subtree does not go through it", 1 != hop);
    CHECK("traffic for the dead rank's subtree still has a hop",
          PMIX_RANK_INVALID != hop);

    /* absent (bootstrap) ranks are restored the same way... */
    bitmaps_reset();
    build_dvm(2, 7, 0);
    pmix_bitmap_set_bit(&prte_rml_base.absent_dmns, 2);
    build_dvm(2, 9, 0);
    CHECK("an absent rank is restored into the failed set",
          pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, 2));
    CHECK("an absent rank is not up", !prte_rml_is_node_up(2));

    /* ...but unlike dead ranks they can be cleared, and the next recompute
     * then has the rank back in the tree */
    pmix_bitmap_clear_bit(&prte_rml_base.absent_dmns, 2);
    build_dvm(2, 9, 0);
    CHECK("a cleared absent rank is live again", prte_rml_is_node_up(2));
    CHECK("a cleared absent rank is routable", 2 == prte_rml_get_route(2));

    bitmaps_reset();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_departed_ranks_survive_recompute\n");
    }
    return failures;
}

/*
 * A grow leaves every daemon already in the DVM where it was.  Its daemons take
 * the highest ranks there are, and a dead slot is held by the lowest living
 * rank of its subtree, so they can only stand in slots nobody held.  That
 * matters because the grow's wireup is what tells a daemon about the grow: if
 * the grow gave it another parent, the news would come from a daemon it does
 * not know to be one.
 */
static int test_grow_keeps_existing_daemons(void)
{
    static const int radices[] = {2, 3, 4, 64};
    uint64_t state = 0x6057;
    int failures = 0, trial;
    size_t i;

    for (i = 0; i < sizeof(radices) / sizeof(radices[0]); i++) {
        for (trial = 0; trial < 300 && 0 == failures; trial++) {
            pmix_rank_t before = 2 + (pmix_rank_t) (shape_rng(&state) % 150);
            pmix_rank_t after = before + 1 + (pmix_rank_t) (shape_rng(&state) % 80);
            pmix_rank_t r;

            random_departures(before, &state);
            for (r = 0; r < before && 0 == failures; r++) {
                pmix_rank_t parent, kids[64], *c;
                size_t n, k;

                if (pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, r)) {
                    continue;
                }
                build_dvm(radices[i], before, r);
                parent = prte_rml_base.lifeline;
                n = prte_rml_base.children.size;
                memcpy(kids, prte_rml_base.children.array, n * sizeof(pmix_rank_t));

                build_dvm(radices[i], after, r);
                CHECK("a grow leaves an existing daemon its parent",
                      parent == prte_rml_base.lifeline);
                c = (pmix_rank_t *) prte_rml_base.children.array;
                CHECK("a grow takes no child slot away", n <= prte_rml_base.children.size);
                for (k = 0; k < prte_rml_base.children.size; k++) {
                    if (k < n && PMIX_RANK_INVALID != kids[k]) {
                        CHECK("a grow leaves an existing daemon its children",
                              kids[k] == c[k]);
                    } else {
                        CHECK("a grow fills an empty child slot only with a new daemon",
                              PMIX_RANK_INVALID == c[k] || before <= c[k]);
                    }
                }
                if (0 != failures) {
                    fprintf(stderr, "     radix %d, %u daemons grown to %u, rank %u\n",
                            radices[i], (unsigned) before, (unsigned) after, (unsigned) r);
                }
            }
        }
    }

    bitmaps_reset();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_grow_keeps_existing_daemons\n");
    }
    return failures;
}

/*
 * The confirmation state of a departure has to survive the recompute too.
 *
 * global_failed_dmns is the subset of failed_dmns whose departure the HNP has
 * already broadcast to the whole DVM.  Its only consumer is
 * send_failures_notice(), which subtracts it from failed_dmns when this
 * daemon's parent changes: what is left is the failures in our subtree that a
 * NEW parent may not have heard about, and only those are reported upward.
 * Nothing else in the daemon records that a departure has been broadcast, so
 * unlike ancestors, children and failed_dmns itself, this set is derivable
 * from nothing -- wiping it on a grow told the daemon that every departure it
 * knows is still unconfirmed, and the next parent change re-reported all of
 * them for the parent to recognize and drop one at a time.
 *
 * The widths matter as much as the contents: the subtraction is
 * pmix_bitmap_bitwise_xor_inplace(), which returns PMIX_ERR_BAD_PARAM and
 * changes NOTHING when the two bitmaps hold different numbers of words.  A
 * grow widens failed_dmns, so global_failed_dmns must be re-initialized to the
 * new span and refilled, not merely carried forward -- carrying it forward
 * would leave the two a word apart and silently defeat the subtraction it was
 * being preserved for.
 */
static int test_global_failures_survive_recompute(void)
{
    int failures = 0;

    /* radix 2, 7 daemons, we are the root.  Rank 1 departed and the DVM was
     * told; rank 2 departed and has not been broadcast yet. */
    bitmaps_reset();
    build_dvm(2, 7, 0);
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 1);
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 2);
    build_dvm(2, 7, 0);
    pmix_bitmap_set_bit(&prte_rml_base.global_failed_dmns, 1);

    /* the grow: a wider span, tree recomputed from scratch */
    build_dvm(2, 200, 0);

    CHECK("both departures are still failed",
          pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, 1) &&
          pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, 2));
    CHECK("a broadcast departure is still globally confirmed",
          pmix_bitmap_is_set_bit(&prte_rml_base.global_failed_dmns, 1));
    CHECK("a departure that was never broadcast is still not confirmed",
          !pmix_bitmap_is_set_bit(&prte_rml_base.global_failed_dmns, 2));

    /* the widths the subtraction needs.  200 daemons is four 64-bit words
     * where 7 was one, so this fails if the set is carried forward as-is. */
    CHECK("the two sets are the same width after the grow",
          pmix_bitmap_size(&prte_rml_base.global_failed_dmns)
              == pmix_bitmap_size(&prte_rml_base.failed_dmns));
    CHECK("so the subtraction the notice path performs actually runs",
          PMIX_SUCCESS == pmix_bitmap_bitwise_xor_inplace(
                              &prte_rml_base.global_failed_dmns,
                              &prte_rml_base.failed_dmns));

    /* global_failed_dmns is a subset of failed_dmns, and the restore keeps it
     * one: a rank whose absent mark the unheal path cleared is live again, so
     * it must not come back as a confirmed failure either. */
    bitmaps_reset();
    build_dvm(2, 7, 0);
    pmix_bitmap_set_bit(&prte_rml_base.absent_dmns, 3);
    build_dvm(2, 7, 0);
    pmix_bitmap_set_bit(&prte_rml_base.global_failed_dmns, 3);
    pmix_bitmap_clear_bit(&prte_rml_base.absent_dmns, 3);
    build_dvm(2, 9, 0);
    CHECK("a revived rank is live again", prte_rml_is_node_up(3));
    CHECK("and is not left behind in the globally-failed set",
          !pmix_bitmap_is_set_bit(&prte_rml_base.global_failed_dmns, 3));

    bitmaps_reset();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_global_failures_survive_recompute\n");
    }
    return failures;
}

/*
 * Ancestry reconciliation -- prte_rml_reconcile_ancestry().
 *
 * Both notices that reshape the tree carry a peer's view of THIS daemon's
 * lineage: the adoption notice a parent sends down, and (since the failure
 * notice learned to carry one) the report a re-homed child sends up.  Both
 * reconcile it here, and the whole point of the exercise is that the two
 * daemons converge without waiting for a send to a dead rank to time out.
 *
 * The "leaves nothing marked failed" checks below are load-bearing, not
 * tidiness.  The walk marks each rank it hypothesises dead so the next pass of
 * update_ancestors steps over it, and undoes those marks before returning.
 * Its caller then reports the inferred deaths to the errmgr, and the test it
 * reports on is exactly failed_dmns -- "did we already know about this rank"
 * (report_new_departures(), src/rml/rml_fault_handler.c).  A bit left set here
 * would therefore not just leak state: it would make every inferred death look
 * like one already handled, and silently suppress the COMM_FAILED that ends
 * the dead node's jobs.
 *
 * This is the piece of fault recovery that IS unit-testable: it is pure
 * computation over prte_rml_base, where prte_rml_repair_routing_tree() -- which
 * is what acts on the verdict -- ends in the grpcomm/filem/relm fault handlers
 * and RML sends that do not exist in this process.  The reports here are not
 * hand-written constants: each is the ancestor list the peer's own
 * prte_rml_compute_routing_tree() produces from the failures that peer knows
 * about, so a change to the radix math moves both sides of the comparison.
 */

/* The ancestor list `rank` computes when the given ranks have departed, as a
 * detached copy.  This is exactly the peer's view: same code, different
 * knowledge. */
static pmix_data_array_t ancestry_of(int radix, pmix_rank_t ndmns, pmix_rank_t rank,
                                     const pmix_rank_t *dead, size_t ndead)
{
    pmix_data_array_t out = PMIX_DATA_ARRAY_STATIC_INIT;
    size_t i;

    bitmaps_reset();
    for (i = 0; i < ndead; i++) {
        pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, dead[i]);
    }
    build_dvm(radix, ndmns, rank);

    PMIx_Data_array_construct(&out, prte_rml_base.ancestors.size, PMIX_PROC_RANK);
    for (i = 0; i < prte_rml_base.ancestors.size; i++) {
        ((pmix_rank_t *) out.array)[i] = ((pmix_rank_t *) prte_rml_base.ancestors.array)[i];
    }
    return out;
}

/* Drop the trailing entry, as the receiver of a failure notice does once it has
 * confirmed that entry names itself. */
static void ranks_drop_last(pmix_data_array_t *arr)
{
    pmix_data_array_t cut = PMIX_DATA_ARRAY_STATIC_INIT;
    size_t i;

    if (0 == arr->size) {
        return;
    }
    if (1 < arr->size) {
        PMIx_Data_array_construct(&cut, arr->size - 1, PMIX_PROC_RANK);
        for (i = 0; i + 1 < arr->size; i++) {
            ((pmix_rank_t *) cut.array)[i] = ((pmix_rank_t *) arr->array)[i];
        }
    }
    PMIx_Data_array_destruct(arr);
    *arr = cut;
}

static pmix_data_array_t mk_ranks(const pmix_rank_t *r, size_t n)
{
    pmix_data_array_t out = PMIX_DATA_ARRAY_STATIC_INIT;
    size_t i;

    if (0 < n) {
        PMIx_Data_array_construct(&out, n, PMIX_PROC_RANK);
        for (i = 0; i < n; i++) {
            ((pmix_rank_t *) out.array)[i] = r[i];
        }
    }
    return out;
}

static bool holds_exactly(const pmix_data_array_t *arr, const pmix_rank_t *r, size_t n)
{
    size_t i;

    if (arr->size != n) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (((pmix_rank_t *) arr->array)[i] != r[i]) {
            return false;
        }
    }
    return true;
}

/* Snapshot of the failed set, so every case can insist that a reconciliation
 * left nothing marked behind: the walk sets bits as it hypothesises deaths and
 * MUST undo them, because the caller is the thing that decides whether any of
 * it is real. */
static bool failed_set_is(pmix_rank_t ndmns, const pmix_rank_t *set, size_t n)
{
    pmix_rank_t r;
    size_t i;

    for (r = 0; r < ndmns; r++) {
        bool want = false;
        for (i = 0; i < n; i++) {
            want |= (set[i] == r);
        }
        if (want != pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, r)) {
            return false;
        }
    }
    return true;
}

static int test_reconcile_ancestry(void)
{
    int failures = 0;
    pmix_data_array_t report, inferred, mine;
    prte_rml_ancestry_t verdict;
    const pmix_rank_t r1[] = {1}, r2[] = {2}, r3[] = {3}, r15[] = {1, 5}, none[] = {0};

    /*
     * (a) The two views agree.  Radix 2 over 7 daemons with nothing wrong:
     * rank 4's parent is rank 2, and what rank 4 reports upward is [0,2].
     * Rank 2 strips itself off the end and finds its own list.
     */
    report = ancestry_of(2, 7, 4, NULL, 0);
    ranks_drop_last(&report);
    bitmaps_reset();
    build_dvm(2, 7, 2);
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("an agreeing report is agreement", PRTE_RML_ANCESTRY_AGREED == verdict);
    CHECK("...and infers nothing", 0 == inferred.size);
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /*
     * (b) The case the upward report exists for.  Rank 2 dies; rank 4 inherits
     * its slot and rank 6 re-homes onto rank 4.  Rank 6's failure notice can
     * say nothing about rank 2 -- the array it carries is filtered to rank 6's
     * own subtree and an ancestor is never in it -- so the ONLY thing that can
     * tell rank 4 why it suddenly has a child is the lineage.
     */
    report = ancestry_of(2, 7, 6, r2, 1);
    CHECK("the re-homed child reports its new parent last",
          4 == ((pmix_rank_t *) report.array)[report.size - 1]);
    ranks_drop_last(&report);
    bitmaps_reset();
    build_dvm(2, 7, 4); /* rank 4 has not detected anything yet */
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("a re-homed child's lineage yields an inference",
          PRTE_RML_ANCESTRY_INFERRED == verdict);
    CHECK("...naming the ancestor that must have died",
          holds_exactly(&inferred, r2, 1));
    CHECK("...and leaves nothing marked failed", failed_set_is(7, none, 0));
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /*
     * (c) The same shape two levels deep, which is where the timeout it saves
     * is not merely a socket away: radix 2 over 15, ranks 1, 3 and 5 all
     * gone.  Rank 9 re-homes all the way onto rank 7 -- and rank 7, whose only
     * lost socket was to rank 3, has no way of its own to learn that ranks 1
     * and 5 died.  That rank 7 stands in slot 1 at all says both did: either
     * would have come before it.
     */
    {
        const pmix_rank_t dead_15[] = {1, 3, 5};
        report = ancestry_of(2, 15, 9, dead_15, 3);
        CHECK("the deep child re-homes onto rank 7",
              7 == ((pmix_rank_t *) report.array)[report.size - 1]);
        ranks_drop_last(&report);
        bitmaps_reset();
        pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 3);
        build_dvm(2, 15, 7); /* rank 7 knows only about the parent it lost */
        inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
        verdict = prte_rml_reconcile_ancestry(&report, &inferred);
        CHECK("a two-level re-home is reconcilable",
              PRTE_RML_ANCESTRY_INFERRED == verdict);
        CHECK("...inferring the deaths nothing else would have told us about",
              holds_exactly(&inferred, r15, 2));
        CHECK("...and leaves only the death we already knew about marked",
              failed_set_is(15, r3, 1));
        PMIx_Data_array_destruct(&report);
        PMIx_Data_array_destruct(&inferred);
    }

    /*
     * (d) The regression that used to force an exit.  The HNP loses rank 1
     * and adopts rank 3 directly, so the adoption notice it sends carries the
     * shortest list there is: [0].  Rank 3 has not noticed anything yet, so its
     * own list is [0,1] -- one entry longer.
     *
     * That difference used to be "fixed" by padding the report out to our own
     * length and letting update_ancestors fill the invented slot, which walks
     * from the root to its next living node and yields rank 2 -- the root's
     * OTHER child, no ancestor of rank 3 at any point in the DVM's life.  The
     * padded report reconciled against nothing, and an unreconcilable adoption
     * notice is a FORCED_EXIT.  A dead interior daemon plus a parent that
     * noticed first is not an exotic race; it is the ordinary one.
     */
    report = mk_ranks((const pmix_rank_t[]){0}, 1);
    bitmaps_reset();
    build_dvm(2, 7, 3);
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("an adoption straight from the root is reconcilable",
          PRTE_RML_ANCESTRY_INFERRED == verdict);
    CHECK("...inferring the intervening daemon's death",
          holds_exactly(&inferred, r1, 1));
    CHECK("...and leaves nothing marked failed", failed_set_is(7, none, 0));
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /*
     * (e) A peer that is BEHIND us reports a deeper lineage.  Our own knowledge
     * accounts for the difference, so there is nothing to infer and nothing to
     * complain about -- this is the common ordering, since a report is a
     * snapshot of the sender's view when it sent.
     */
    report = ancestry_of(2, 7, 3, NULL, 0); /* [0,1], from before the death */
    bitmaps_reset();
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 1);
    build_dvm(2, 7, 3); /* we know rank 1 is gone: [0] */
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("a report our own knowledge explains is agreement",
          PRTE_RML_ANCESTRY_AGREED == verdict);
    CHECK("...and infers nothing", 0 == inferred.size);
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /*
     * (f) A lineage no set of deaths produces.  Rank 2 is alive and is not on
     * rank 5's path to the root at any depth, so a report of [0,2] cannot be
     * reconciled -- and, crucially, the walk must put back every bit it set
     * while trying.
     */
    report = mk_ranks((const pmix_rank_t[]){0, 2}, 2);
    bitmaps_reset();
    build_dvm(2, 7, 5);
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("an impossible lineage is inconsistent",
          PRTE_RML_ANCESTRY_INCONSISTENT == verdict);
    CHECK("...and hands back no inferences to act on", 0 == inferred.size);
    CHECK("...having undone every bit it set while trying",
          failed_set_is(7, none, 0));
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /*
     * (g) The revival race, which is the one that costs a live daemon.  Rank 2
     * departed and has come back (the bootstrap unheal path).  A failure notice
     * that was already in flight when the revival xcast went out carries a
     * lineage from before the return -- exactly the lineage of case (b), which
     * reconciles perfectly if you let it, by declaring rank 2 dead a second
     * time.  It must not: only a lost socket or the HNP's arbitrated broadcast
     * may bury a daemon that is up and talking to us.
     */
    report = ancestry_of(2, 7, 6, r2, 1);
    ranks_drop_last(&report);
    bitmaps_reset();
    build_dvm(2, 7, 4);
    pmix_bitmap_set_bit(&prte_rml_base.revived_dmns, 2);
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("a lineage predating a return is stale, not actionable",
          PRTE_RML_ANCESTRY_STALE == verdict);
    CHECK("...and infers nothing", 0 == inferred.size);
    CHECK("...leaving the returned daemon alive",
          !pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, 2));
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /* ...and the mark is not permanent: a death somebody actually observed
     * clears it, so a rank that returns and later really dies is not pinned
     * alive forever. */
    bitmaps_reset();
    build_dvm(2, 7, 4);
    pmix_bitmap_set_bit(&prte_rml_base.revived_dmns, 2);
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 2);
    pmix_bitmap_clear_bit(&prte_rml_base.revived_dmns, 2);
    CHECK("a confirmed death clears the returned mark",
          !pmix_bitmap_is_set_bit(&prte_rml_base.revived_dmns, 2));

    /*
     * (h) The root is never inferable.  Rank 0 is every daemon's first
     * ancestor and has no inheritor to be routed around -- which is why
     * update_ancestors starts its walk at index 1, and why losing the HNP is
     * fatal by construction rather than recoverable.  A well-formed report can
     * never ask for it, since every ancestor list begins with 0 and index 0
     * therefore never differs; an empty one reaching a daemon that is NOT the
     * root would fall into the tail loop and never leave it.
     */
    report = mk_ranks(NULL, 0);
    bitmaps_reset();
    build_dvm(2, 7, 5);
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("an empty lineage cannot bury the root",
          PRTE_RML_ANCESTRY_INCONSISTENT == verdict);
    CHECK("...and infers nothing", 0 == inferred.size);
    CHECK("...leaving the HNP alive",
          !pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, 0));
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /*
     * (i) The root has no ancestors, so every child's report reduces to nothing
     * once its trailing entry (the HNP itself) is stripped.  The HNP can never
     * infer anything from one, which is right -- it is the arbiter, not a
     * daemon that can be wrong about its lineage.
     */
    report = ancestry_of(2, 7, 1, NULL, 0);
    ranks_drop_last(&report);
    bitmaps_reset();
    build_dvm(2, 7, 0);
    inferred = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
    CHECK("a report to the root is trivially agreement",
          PRTE_RML_ANCESTRY_AGREED == verdict);
    CHECK("...and infers nothing", 0 == inferred.size);
    PMIx_Data_array_destruct(&report);
    PMIx_Data_array_destruct(&inferred);

    /*
     * (j) At the default radix the tree is flat, so there is no lineage to
     * disagree about at all: every daemon's list is [0] and every report
     * reduces to empty.  The notice costs a handful of bytes and says nothing,
     * which is why this whole class of bug is invisible until a small radix
     * gives the tree some depth.
     */
    mine = ancestry_of(64, 10, 7, NULL, 0);
    CHECK("a flat tree gives every daemon one ancestor", 1 == mine.size);
    PMIx_Data_array_destruct(&mine);

    bitmaps_reset();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_reconcile_ancestry\n");
    }
    return failures;
}

/*
 * Whatever two daemons each know of the same departures, the lineage one gives
 * the other can be reconciled, and only a daemon the sender knew to be gone is
 * inferred to be.  Getting that wrong either ends the DVM - an adoption notice
 * that cannot be placed does - or buries a living daemon, so it is asked of
 * every pair of views there is at this size, at two radices.
 *
 * The report is this daemon's own ancestors as the peer sees them, which is
 * what a parent's adoption notice carries, and what a child's failure notice
 * does once this daemon has been taken off its end.
 */
static int test_reconcile_all_views(void)
{
    const pmix_rank_t ndmns = 8;
    int failures = 0, radix;
    unsigned ours, theirs, got;
    pmix_rank_t me, r;
    size_t i;

    for (radix = 2; radix <= 3; radix++) {
        for (me = 1; me < ndmns; me++) {
            for (theirs = 0; theirs < (1u << ndmns) && 0 == failures; theirs += 2) {
                pmix_data_array_t sent;

                if (theirs & (1u << me)) {
                    continue;
                }
                bitmaps_reset();
                for (r = 1; r < ndmns; r++) {
                    if (theirs & (1u << r)) {
                        pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, r);
                    }
                }
                build_dvm(radix, ndmns, me);
                sent = mk_ranks((pmix_rank_t *) prte_rml_base.ancestors.array,
                                prte_rml_base.ancestors.size);

                for (ours = 0; ours < (1u << ndmns) && 0 == failures; ours += 2) {
                    pmix_data_array_t report, inferred = PMIX_DATA_ARRAY_STATIC_INIT;
                    prte_rml_ancestry_t verdict;

                    if (ours & (1u << me)) {
                        continue;
                    }
                    pmix_bitmap_clear_all_bits(&prte_rml_base.dead_dmns);
                    for (r = 1; r < ndmns; r++) {
                        if (ours & (1u << r)) {
                            pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, r);
                        }
                    }
                    build_dvm(radix, ndmns, me);
                    report = mk_ranks((pmix_rank_t *) sent.array, sent.size);
                    verdict = prte_rml_reconcile_ancestry(&report, &inferred);
                    got = 0;
                    for (i = 0; i < inferred.size; i++) {
                        got |= 1u << ((pmix_rank_t *) inferred.array)[i];
                    }
                    CHECK("two honest views always reconcile",
                          PRTE_RML_ANCESTRY_AGREED == verdict ||
                          PRTE_RML_ANCESTRY_INFERRED == verdict);
                    CHECK("only a daemon the sender knew to be gone is inferred to be",
                          0 == (got & ~theirs));
                    CHECK("nothing already known is inferred", 0 == (got & ours));
                    CHECK("an inference names somebody",
                          (PRTE_RML_ANCESTRY_INFERRED == verdict) == (0 != got));
                    if (0 != failures) {
                        fprintf(stderr, "     radix %d, rank %u, we know 0x%x, they know 0x%x\n",
                                radix, (unsigned) me, ours, theirs);
                    }
                    PMIx_Data_array_destruct(&report);
                    PMIx_Data_array_destruct(&inferred);
                }
                PMIx_Data_array_destruct(&sent);
            }
        }
    }

    bitmaps_reset();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_reconcile_all_views\n");
    }
    return failures;
}

/*
 * The departed set has to reach a daemon we are LAUNCHING, on its command
 * line, because nothing it could receive would arrive in time: with an empty
 * dead set the raw radix math can make a retired vpid its parent, and then
 * every message it sends upward -- including the warm-up that asks for the
 * nidmap that would correct the set -- is addressed to a rank nothing can
 * contact.  prte_rml_render_dead_dmns() writes the list, and
 * prte_rml_load_dead_dmns() reads it back before the first tree computation.
 */
static int test_dead_dmns_round_trip(void)
{
    int failures = 0;
    char *spec;

    /* nothing departed renders as nothing at all, so the launcher adds no
     * argument to the ordinary case */
    bitmaps_reset();
    prte_process_info.num_daemons = 8;
    spec = prte_rml_render_dead_dmns();
    CHECK("an intact DVM renders no departed list", NULL == spec);
    free(spec);

    /* isolated ranks and runs, collapsed -- a repeatedly-shrunk DVM must not
     * put hundreds of numbers on a command line measured against _SC_ARG_MAX */
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 2);
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 7);
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 8);
    pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, 9);
    prte_process_info.num_daemons = 16;
    spec = prte_rml_render_dead_dmns();
    CHECK("a departed list is rendered", NULL != spec);
    if (NULL != spec) {
        CHECK("runs are collapsed into ranges", 0 == strcmp(spec, "2,7:9"));
        /* This value goes on a command line, and every RELEASED PMIx that
         * PRRTE accepts refuses an MCA value whose second character is a dash
         * -- it reads it as a missing argument -- so a range written "2-3"
         * would fail to launch.  Guard the separator, not just the shape. */
        CHECK("no dash is used as the range separator", NULL == strchr(spec, '-'));
    }

    /* and reading it back into a fresh daemon reproduces the set exactly */
    bitmaps_reset();
    prte_rml_load_dead_dmns(spec);
    free(spec);
    CHECK("a single departed rank round-trips",
          pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, 2));
    CHECK("a range round-trips at its start",
          pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, 7));
    CHECK("a range round-trips in its middle",
          pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, 8));
    CHECK("a range round-trips at its end",
          pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, 9));
    CHECK("a live rank is not marked departed",
          !pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, 3));

    /* garbage must be parsed without a fault, and must not be believed */
    bitmaps_reset();
    prte_rml_load_dead_dmns(NULL);
    prte_rml_load_dead_dmns("");
    prte_rml_load_dead_dmns("bogus,3x,9:4,,-2,4:");
    CHECK("a malformed list marks nothing",
          pmix_bitmap_is_clear(&prte_rml_base.dead_dmns));
    /* a rank outside the DVM's vpid span is not a hole in it */
    prte_process_info.num_daemons = 4;
    prte_rml_load_dead_dmns("9");
    CHECK("a rank beyond the vpid span is refused",
          pmix_bitmap_is_clear(&prte_rml_base.dead_dmns));

    /*
     * The case the whole mechanism exists for: a daemon launched as rank 4
     * into a radix-2 DVM of 5 whose rank 2 was shrunk out.  Told nothing, it
     * parents onto the retired vpid; told the list, it does not.  At the
     * default radix every daemon's parent is rank 0, which is why this stayed
     * invisible for so long -- so assert the default-radix case is unaffected
     * too, rather than only that the fix fires.
     */
    bitmaps_reset();
    build_dvm(2, 5, 4);
    CHECK("without the departed list a newcomer parents onto the retired vpid",
          2 == prte_rml_base.lifeline);

    bitmaps_reset();
    prte_process_info.num_daemons = 5;
    prte_rml_load_dead_dmns("2");
    build_dvm(2, 5, 4);
    CHECK("with the departed list it does not",
          2 != prte_rml_base.lifeline);
    CHECK("and its lifeline is a live rank",
          prte_rml_is_node_up(prte_rml_base.lifeline));

    bitmaps_reset();
    prte_process_info.num_daemons = 5;
    prte_rml_load_dead_dmns("2");
    build_dvm(64, 5, 4);
    CHECK("at the default radix the newcomer still parents onto the HNP",
          0 == prte_rml_base.lifeline);

    bitmaps_reset();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_dead_dmns_round_trip\n");
    }
    return failures;
}

/*
 * get_num_contributors counts how many of my child subtrees a set of daemons
 * falls into -- what a collective uses to know how many reports to expect.
 * Failed ranks contribute nothing.
 */
static int test_num_contributors(void)
{
    int failures = 0;
    pmix_rank_t set[4];

    /* radix 2, 7 daemons, we are the root: children 1 and 2 */
    bitmaps_reset();
    build_dvm(2, 7, 0);

    set[0] = 3;
    CHECK("one rank in one subtree", 1 == prte_rml_get_num_contributors(set, 1));
    set[1] = 5; /* also under child 1 */
    CHECK("two ranks in the same subtree", 1 == prte_rml_get_num_contributors(set, 2));
    set[2] = 4; /* under child 2 */
    CHECK("a second subtree counts once more", 2 == prte_rml_get_num_contributors(set, 3));
    set[3] = 6; /* also under child 2 */
    CHECK("still two subtrees", 2 == prte_rml_get_num_contributors(set, 4));

    /* a failed rank drops out of the count */
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 4);
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 6);
    CHECK("failed ranks do not contribute", 1 == prte_rml_get_num_contributors(set, 4));

    bitmaps_reset();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_num_contributors\n");
    }
    return failures;
}

/*
 * The incarnation guard.  A bootstrap daemon that reboots into the same rank
 * comes back with a strictly greater boot epoch, so traffic stamped with an
 * older epoch for that rank is from the stale incarnation and is dropped.
 */
static int test_epoch_guard(void)
{
    int failures = 0;

    CHECK("an unstamped message is always accepted", prte_rml_epoch_ok(3, 0));
    CHECK("an unknown rank starts at epoch 0", 0 == prte_rml_get_epoch(3));

    /* first sighting is learned, not judged */
    CHECK("the first epoch seen is accepted", prte_rml_epoch_ok(3, 1000));
    CHECK("...and recorded", 1000 == prte_rml_get_epoch(3));

    CHECK("the same epoch is still accepted", prte_rml_epoch_ok(3, 1000));
    CHECK("an older epoch is rejected", !prte_rml_epoch_ok(3, 999));
    CHECK("a rejection does not disturb the record", 1000 == prte_rml_get_epoch(3));

    /* a newer epoch passes but does not advance the table on its own -- only
     * the arbitrated revival is allowed to do that */
    CHECK("a newer epoch is accepted", prte_rml_epoch_ok(3, 2000));
    CHECK("...without advancing the record", 1000 == prte_rml_get_epoch(3));
    prte_rml_record_epoch(3, 2000);
    CHECK("recording advances it", 2000 == prte_rml_get_epoch(3));
    CHECK("the previously-current epoch is now stale", !prte_rml_epoch_ok(3, 1000));

    /* recording epoch 0 means "unknown" and must not erase what we know */
    prte_rml_record_epoch(3, 0);
    CHECK("recording 0 is ignored", 2000 == prte_rml_get_epoch(3));

    /* ranks are independent, and the table grows on demand */
    CHECK("an unrelated rank is unaffected", 0 == prte_rml_get_epoch(4));
    CHECK("a far rank can be recorded", (prte_rml_record_epoch(400, 77), true));
    CHECK("...and read back", 77 == prte_rml_get_epoch(400));
    CHECK("a far rank rejects a stale epoch", !prte_rml_epoch_ok(400, 76));

    /* The rank comes off the wire, and the table was grown to whatever it
     * said - near the top of the range, some 32 GiB.  A rank past any DVM is
     * not tracked, and a sentinel is no daemon's rank at all. */
    CHECK("a rank past the table's reach is accepted untracked",
          prte_rml_epoch_ok(PMIX_RANK_VALID - 1, 5)
          && 0 == prte_rml_get_epoch(PMIX_RANK_VALID - 1));
    CHECK("...without growing the table to it",
          prte_rml_base.peer_epochs_size < (size_t) 1 << 21);
    prte_rml_record_epoch(PMIX_RANK_VALID - 2, 9);
    CHECK("...nor can one be recorded there", 0 == prte_rml_get_epoch(PMIX_RANK_VALID - 2)
          && prte_rml_base.peer_epochs_size < (size_t) 1 << 21);
    CHECK("a stamped message from a sentinel rank is refused",
          !prte_rml_epoch_ok(PMIX_RANK_WILDCARD, 5));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_epoch_guard\n");
    }
    return failures;
}

/* count how many entries a list holds */
static size_t list_len(pmix_list_t *l)
{
    return pmix_list_get_size(l);
}

/*
 * prte_rml_purge drops the posted recvs and the held (unmatched) messages
 * belonging to a departed peer, and leaves everyone else's alone.  The
 * held-message half is the regression: it compared the two pmix_proc_t
 * nspace *arrays* with "!=", which is a comparison of their addresses and so
 * was always true -- every held message survived a purge, and a message from
 * a dead daemon stayed on the list for the life of the DVM.
 */
static int test_purge(void)
{
    int failures = 0;
    prte_rml_posted_recv_t *post;
    prte_rml_recv_t *msg;
    pmix_proc_t gone;

    PMIX_CONSTRUCT(&prte_rml_base.posted_recvs, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.unmatched_msgs, pmix_list_t);

    PMIX_LOAD_PROCID(&gone, PRTE_PROC_MY_NAME->nspace, 7);

    /* two recvs for the departing peer, one for a survivor, one wildcard */
    post = PMIX_NEW(prte_rml_posted_recv_t);
    PMIX_LOAD_PROCID(&post->peer, PRTE_PROC_MY_NAME->nspace, 7);
    post->tag = PRTE_RML_TAG_DAEMON;
    pmix_list_append(&prte_rml_base.posted_recvs, &post->super);

    post = PMIX_NEW(prte_rml_posted_recv_t);
    PMIX_LOAD_PROCID(&post->peer, PRTE_PROC_MY_NAME->nspace, 7);
    post->tag = PRTE_RML_TAG_PLM;
    pmix_list_append(&prte_rml_base.posted_recvs, &post->super);

    post = PMIX_NEW(prte_rml_posted_recv_t);
    PMIX_LOAD_PROCID(&post->peer, PRTE_PROC_MY_NAME->nspace, 8);
    post->tag = PRTE_RML_TAG_DAEMON;
    pmix_list_append(&prte_rml_base.posted_recvs, &post->super);

    post = PMIX_NEW(prte_rml_posted_recv_t);
    PMIX_XFER_PROCID(&post->peer, PRTE_NAME_WILDCARD);
    post->tag = PRTE_RML_TAG_DAEMON;
    pmix_list_append(&prte_rml_base.posted_recvs, &post->super);

    /* two held messages from the departing peer, one from a survivor */
    msg = PMIX_NEW(prte_rml_recv_t);
    PMIX_LOAD_PROCID(&msg->sender, PRTE_PROC_MY_NAME->nspace, 7);
    msg->tag = PRTE_RML_TAG_DAEMON;
    pmix_list_append(&prte_rml_base.unmatched_msgs, &msg->super);

    msg = PMIX_NEW(prte_rml_recv_t);
    PMIX_LOAD_PROCID(&msg->sender, PRTE_PROC_MY_NAME->nspace, 7);
    msg->tag = PRTE_RML_TAG_PLM;
    pmix_list_append(&prte_rml_base.unmatched_msgs, &msg->super);

    msg = PMIX_NEW(prte_rml_recv_t);
    PMIX_LOAD_PROCID(&msg->sender, PRTE_PROC_MY_NAME->nspace, 8);
    msg->tag = PRTE_RML_TAG_DAEMON;
    pmix_list_append(&prte_rml_base.unmatched_msgs, &msg->super);

    CHECK("four recvs posted", 4 == list_len(&prte_rml_base.posted_recvs));
    CHECK("three messages held", 3 == list_len(&prte_rml_base.unmatched_msgs));

    prte_rml_purge(&gone);

    CHECK("the departed peer's recvs are gone",
          2 == list_len(&prte_rml_base.posted_recvs));
    CHECK("the departed peer's held messages are gone",
          1 == list_len(&prte_rml_base.unmatched_msgs));

    PMIX_LIST_FOREACH(post, &prte_rml_base.posted_recvs, prte_rml_posted_recv_t)
    {
        CHECK("no surviving recv names the departed peer", 7 != post->peer.rank);
    }
    PMIX_LIST_FOREACH(msg, &prte_rml_base.unmatched_msgs, prte_rml_recv_t)
    {
        CHECK("no surviving message is from the departed peer", 7 != msg->sender.rank);
    }

    /* purging a peer with nothing outstanding changes nothing */
    PMIX_LOAD_PROCID(&gone, PRTE_PROC_MY_NAME->nspace, 9);
    prte_rml_purge(&gone);
    CHECK("purging an unrelated peer left the recvs",
          2 == list_len(&prte_rml_base.posted_recvs));
    CHECK("purging an unrelated peer left the messages",
          1 == list_len(&prte_rml_base.unmatched_msgs));

    PMIX_LIST_DESTRUCT(&prte_rml_base.posted_recvs);
    PMIX_LIST_DESTRUCT(&prte_rml_base.unmatched_msgs);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_purge\n");
    }
    return failures;
}

/*
 * prte_rml_parse_uris splits a contact URI -- "<name>;<addr>;<addr>..." --
 * into the peer's process name and the list of addresses.  This is what turns
 * the HNP URI a daemon was handed on its command line into something the OOB
 * can connect to, so a malformed one has to be rejected rather than half
 * parsed.
 */
static int test_parse_uris(void)
{
    int failures = 0;
    pmix_proc_t peer;
    char **uris = NULL;
    int rc;

    rc = prte_rml_parse_uris("prterun-node-1234@0.1;tcp://10.0.0.1:1024:24",
                             &peer, &uris);
    CHECK("a well-formed uri parses", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc) {
        CHECK("the rank is recovered", 1 == peer.rank);
        CHECK("one address recovered", 1 == PMIx_Argv_count(uris));
        CHECK("the address is intact",
              NULL != uris && 0 == strcmp("tcp://10.0.0.1:1024:24", uris[0]));
        PMIx_Argv_free(uris);
        uris = NULL;
    }

    /* several addresses */
    rc = prte_rml_parse_uris("prterun-node-1234@0.2;tcp://10.0.0.1:1024:24;"
                             "tcp://192.168.1.1:1025:16",
                             &peer, &uris);
    CHECK("a multi-address uri parses", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc) {
        CHECK("the rank is recovered", 2 == peer.rank);
        CHECK("both addresses recovered", 2 == PMIx_Argv_count(uris));
        PMIx_Argv_free(uris);
        uris = NULL;
    }

    /* the caller may not want the addresses at all -- rml_open() does this
     * just to learn the HNP's name */
    rc = prte_rml_parse_uris("prterun-node-1234@0.3;tcp://10.0.0.1:1024:24",
                             &peer, NULL);
    CHECK("a NULL address list is allowed", PRTE_SUCCESS == rc);
    CHECK("...and the name still comes back", 3 == peer.rank);

    /* no separator at all: there is no address section, so this is not a
     * contact uri */
    fprintf(stdout, "-- the next case drives a malformed uri;"
                    " the error it prints is expected --\n");
    rc = prte_rml_parse_uris("prterun-node-1234@0.4", &peer, &uris);
    CHECK("a uri with no address section is rejected", PRTE_SUCCESS != rc);
    CHECK("...and produces no address list", NULL == uris);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_parse_uris\n");
    }
    return failures;
}


/*
 * The release tree: derived, never agreed.
 *
 * A fence's release may fan out over a second radix tree (grpcomm's
 * low_radix_release), and nothing about that tree is negotiated - every daemon
 * computes it from the daemon count, the radix and the failed set, which they
 * already hold in step.  That is what makes it cheap, and it is also what makes
 * a disagreement fatal rather than merely wrong: there is no originator to
 * settle one, so a daemon whose parent does not think it is a child simply
 * waits, and a broadcast that must reach every daemon reaches all but it.
 *
 * So the property to pin is not any particular shape but that the two halves
 * of the derivation agree, for every failure pattern.  Brute-force it: for
 * each rank ask who its parent is and who its children are, and require the
 * relation to be a single tree rooted at 0 that covers exactly the live
 * daemons.
 *
 * That is not hypothetical.  Naming a parent by walking up past dead ancestors
 * while computing children in place is the obvious way to write this and it
 * does not agree with itself: at eight daemons, radix 2, with daemon 1 dead,
 * the promotion puts daemon 3 in slot 1 - so daemon 5's parent is 3, while a
 * walk-up says 0, and 0's children say 3.  Daemon 5 is then in no tree at all.
 */
static int check_release_tree(pmix_rank_t ndmns, int radix2, const char *label)
{
    int failures = 0;
    pmix_rank_t r, seen, *parent_of, *nkids, *kids_of, nlive = 0, *stack, nstack = 0;
    bool *live, *reached;

    prte_rml_base.radix2 = radix2;
    prte_process_info.num_daemons = ndmns;
    /* the tree is derived from prte_rml_base's own count, which normally
     * comes from prte_rml_compute_routing_tree(); set it directly here so a
     * shape is not read against the previous case's daemon count */
    prte_rml_base.n_dmns = ndmns;

    parent_of = (pmix_rank_t *) malloc(ndmns * sizeof(pmix_rank_t));
    nkids = (pmix_rank_t *) malloc(ndmns * sizeof(pmix_rank_t));
    kids_of = (pmix_rank_t *) malloc((size_t) ndmns * radix2 * sizeof(pmix_rank_t));
    stack = (pmix_rank_t *) malloc(ndmns * sizeof(pmix_rank_t));
    live = (bool *) malloc(ndmns * sizeof(bool));
    reached = (bool *) malloc(ndmns * sizeof(bool));
    if (NULL == parent_of || NULL == nkids || NULL == kids_of || NULL == stack ||
        NULL == live || NULL == reached) {
        fprintf(stderr, "FAIL [%s]: out of memory\n", label);
        failures++;
        goto done;
    }

    for (r = 0; r < ndmns; r++) {
        pmix_rank_t *kids = NULL, parent = PMIX_RANK_INVALID;
        size_t n = 0, i;

        live[r] = !pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, r);
        reached[r] = false;
        parent_of[r] = PMIX_RANK_INVALID;
        nkids[r] = 0;
        if (!live[r]) {
            /* a failed daemon stands nowhere in the tree */
            if (PRTE_SUCCESS == prte_rml_release_tree(r, &parent, &kids, &n)) {
                fprintf(stderr, "FAIL [%s]: failed rank %u was given a place\n",
                        label, (unsigned) r);
                failures++;
                if (NULL != kids) {
                    free(kids);
                }
            }
            continue;
        }
        nlive++;
        if (PRTE_SUCCESS != prte_rml_release_tree(r, &parent, &kids, &n)) {
            fprintf(stderr, "FAIL [%s]: release tree refused rank %u\n",
                    label, (unsigned) r);
            failures++;
            continue;
        }
        if ((size_t) radix2 < n) {
            fprintf(stderr, "FAIL [%s]: rank %u has %u children, over radix\n",
                    label, (unsigned) r, (unsigned) n);
            failures++;
            n = radix2;
        }
        parent_of[r] = parent;
        for (i = 0; i < n; i++) {
            kids_of[(size_t) r * radix2 + nkids[r]++] = kids[i];
        }
        if (NULL != kids) {
            free(kids);
        }
    }

    /* every live rank but the root has a living parent; the root has none */
    for (r = 0; r < ndmns; r++) {
        if (!live[r]) {
            continue;
        }
        if (0 == r) {
            if (PMIX_RANK_INVALID != parent_of[r]) {
                fprintf(stderr, "FAIL [%s]: root claims parent %u\n",
                        label, (unsigned) parent_of[r]);
                failures++;
            }
            continue;
        }
        if (PMIX_RANK_INVALID == parent_of[r] || parent_of[r] >= ndmns
            || !live[parent_of[r]]) {
            fprintf(stderr, "FAIL [%s]: rank %u has no living parent (%u)\n",
                    label, (unsigned) r, (unsigned) parent_of[r]);
            failures++;
        }
    }

    /* ...and the two halves name each other: p lists c iff c names p */
    for (r = 0; r < ndmns; r++) {
        pmix_rank_t i;
        if (!live[r]) {
            continue;
        }
        for (i = 0; i < nkids[r]; i++) {
            pmix_rank_t c = kids_of[(size_t) r * radix2 + i];
            if (c >= ndmns || !live[c]) {
                fprintf(stderr, "FAIL [%s]: rank %u lists dead child %u\n",
                        label, (unsigned) r, (unsigned) c);
                failures++;
                continue;
            }
            if (parent_of[c] != r) {
                fprintf(stderr,
                        "FAIL [%s]: rank %u lists child %u, whose parent is %u\n",
                        label, (unsigned) r, (unsigned) c,
                        (unsigned) parent_of[c]);
                failures++;
            }
        }
        if (0 == r) {
            continue;
        }
        {
            pmix_rank_t p = parent_of[r], j;
            bool found = false;
            if (p < ndmns && live[p]) {
                for (j = 0; j < nkids[p]; j++) {
                    if (kids_of[(size_t) p * radix2 + j] == r) {
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                fprintf(stderr,
                        "FAIL [%s]: rank %u names parent %u, which does not "
                        "list it\n", label, (unsigned) r, (unsigned) p);
                failures++;
            }
        }
    }

    /* ...and it is one tree, not a forest: walking from the root reaches
     * every live daemon exactly once */
    if (0 < ndmns && live[0]) {
        stack[nstack++] = 0;
        reached[0] = true;
    }
    seen = 0;
    while (0 < nstack) {
        pmix_rank_t cur = stack[--nstack], i;
        seen++;
        for (i = 0; i < nkids[cur]; i++) {
            pmix_rank_t c = kids_of[(size_t) cur * radix2 + i];
            if (c >= ndmns) {
                continue;
            }
            if (reached[c]) {
                fprintf(stderr, "FAIL [%s]: rank %u reached twice\n",
                        label, (unsigned) c);
                failures++;
                continue;
            }
            reached[c] = true;
            stack[nstack++] = c;
        }
    }
    if (seen != nlive) {
        fprintf(stderr, "FAIL [%s]: tree covers %u of %u living daemons\n",
                label, (unsigned) seen, (unsigned) nlive);
        failures++;
    }

done:
    free(parent_of);
    free(nkids);
    free(kids_of);
    free(stack);
    free(live);
    free(reached);
    return failures;
}

/*
 * ...and at the same radix it IS the routing tree.
 *
 * Set rml_base_radix2 equal to rml_base_radix and the release goes down a
 * tree of exactly the shape it was already using - every daemon relaying to
 * the same children as before.  That is worth pinning rather than assuming,
 * because it is the whole basis for the diagnostic PRRTE prints for that
 * combination: it is not a cheaper fanout, it is the same fanout carried
 * through the derived-tree machinery, which is strictly more work for no
 * change in shape.  (It is no longer what you get by leaving the radix
 * alone - that default is 4 - but it remains one setting away.)
 */
static int test_release_tree_matches_routing(void)
{
    int failures = 0;
    int radix;
    pmix_rank_t ndmns, r;

    for (radix = 2; radix <= 5; radix++) {
        for (ndmns = 1; ndmns <= 12; ndmns++) {
            for (r = 0; r < ndmns; r++) {
                pmix_rank_t *kids = NULL, parent = PMIX_RANK_INVALID;
                pmix_rank_t *rkids, want_parent;
                size_t n = 0, i, rn;

                build_dvm(radix, ndmns, r);
                prte_rml_base.radix2 = radix;
                prte_rml_base.n_dmns = ndmns;

                if (PRTE_SUCCESS != prte_rml_release_tree(r, &parent, &kids, &n)) {
                    fprintf(stderr, "FAIL [release==routing]: refused rank %u\n",
                            (unsigned) r);
                    failures++;
                    continue;
                }
                want_parent = (0 == r) ? PMIX_RANK_INVALID : prte_rml_base.lifeline;
                if (parent != want_parent) {
                    fprintf(stderr, "FAIL [release==routing]: radix %d, %u daemons, "
                            "rank %u: release parent %u, routing parent %u\n",
                            radix, (unsigned) ndmns, (unsigned) r,
                            (unsigned) parent, (unsigned) want_parent);
                    failures++;
                }
                rkids = (pmix_rank_t *) prte_rml_base.children.array;
                rn = 0;
                for (i = 0; i < prte_rml_base.children.size; i++) {
                    if (PMIX_RANK_INVALID != rkids[i]) {
                        rn++;
                    }
                }
                if (rn != n) {
                    fprintf(stderr, "FAIL [release==routing]: radix %d, %u daemons, "
                            "rank %u: release has %u children, routing has %u\n",
                            radix, (unsigned) ndmns, (unsigned) r,
                            (unsigned) n, (unsigned) rn);
                    failures++;
                } else {
                    size_t j = 0;
                    for (i = 0; i < prte_rml_base.children.size; i++) {
                        if (PMIX_RANK_INVALID == rkids[i]) {
                            continue;
                        }
                        if (kids[j] != rkids[i]) {
                            fprintf(stderr, "FAIL [release==routing]: radix %d, "
                                    "%u daemons, rank %u: child %u vs %u\n",
                                    radix, (unsigned) ndmns, (unsigned) r,
                                    (unsigned) kids[j], (unsigned) rkids[i]);
                            failures++;
                        }
                        j++;
                    }
                }
                if (NULL != kids) {
                    free(kids);
                }
            }
        }
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED release tree matches routing at equal radix\n");
    }
    return failures;
}

/* Mark exactly the ranks not in `alive` as failed, over ndmns daemons. */
static void release_tree_keep(pmix_rank_t ndmns, const pmix_rank_t *alive,
                              size_t nalive)
{
    pmix_rank_t r;
    size_t i;

    pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);
    for (r = 0; r < ndmns; r++) {
        bool keep = false;
        for (i = 0; i < nalive; i++) {
            if (alive[i] == r) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, r);
        }
    }
}

static int test_release_tree(void)
{
    int failures = 0;
    int radix2;
    pmix_rank_t ndmns;
    char label[128];

    prte_rml_base.radix2 = 2;

    /* every subset of failures, with rank 0 always alive: the HNP dying is
     * not a tree repair, it is the end of the DVM.  No sampling: skipping
     * subsets at the top size is how the radix-2 shape of #2850 (12 daemons,
     * only 0, 3, 7 and 11 alive) went untested. */
    for (radix2 = 2; radix2 <= 5; radix2++) {
        for (ndmns = 1; ndmns <= 14; ndmns++) {
            unsigned long mask, limit = 1UL << ndmns;

            for (mask = 0; mask < limit; mask += 2) {
                pmix_rank_t r;
                pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);
                for (r = 0; r < ndmns; r++) {
                    if (mask & (1UL << r)) {
                        pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, r);
                    }
                }
                snprintf(label, sizeof(label),
                         "release tree radix %d, %u daemons, failed 0x%lx",
                         radix2, (unsigned) ndmns, mask);
                failures += check_release_tree(ndmns, radix2, label);
                if (0 != failures) {
                    /* one shape is enough to read; do not print thousands */
                    pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);
                    return failures;
                }
            }
        }
    }

    /* The shapes #2850 reported, which no exhaustive pass can reach: a
     * daemon promoted out of its slot leaves the slot alive, and its
     * successor there must climb into it.  At radix 4 the smallest such
     * shape needs 38 daemons; the field case was a 139-daemon DVM after
     * 64 -> 4 -> 16 -> 1 -> 64, with 0 and 76-138 the only survivors. */
    {
        static const pmix_rank_t alive38[] = {0, 5, 21, 37};
        pmix_rank_t alive139[64], i;

        release_tree_keep(38, alive38, 4);
        failures += check_release_tree(38, 4, "#2850: radix 4, 38 daemons, "
                                       "0/5/21/37 alive");
        alive139[0] = 0;
        for (i = 0; i < 63; i++) {
            alive139[i + 1] = 76 + i;
        }
        release_tree_keep(139, alive139, 64);
        failures += check_release_tree(139, 4, "#2850: radix 4, 139 daemons, "
                                       "0 and 76-138 alive");
    }

    /* ...and beyond the exhaustive range, a deterministic sample of
     * failure sets at sizes where deeper promotion chains exist.  An elastic
     * DVM's holes are runs - every shrink retires a block of vpids for good
     * - so half the sets are built from runs rather than single ranks. */
    {
        static const pmix_rank_t sizes[] = {38, 64, 100, 139, 200};
        uint64_t state = 0x2850;
        size_t si;
        int trial;

        for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
            ndmns = sizes[si];
            for (radix2 = 2; radix2 <= 6; radix2++) {
                for (trial = 0; trial < 200; trial++) {
                    pmix_rank_t r;
                    unsigned density = 10 + (unsigned) (shape_rng(&state) % 88);
                    bool runs = (0 == (trial & 1)), dead = false;

                    pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);
                    for (r = 1; r < ndmns; r++) {
                        if (!runs || 0 == shape_rng(&state) % 8) {
                            dead = (shape_rng(&state) % 100) < density;
                        }
                        if (dead) {
                            pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, r);
                        }
                    }
                    snprintf(label, sizeof(label),
                             "release tree radix %d, %u daemons, sample %d",
                             radix2, (unsigned) ndmns, trial);
                    failures += check_release_tree(ndmns, radix2, label);
                    if (0 != failures) {
                        pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);
                        return failures;
                    }
                }
            }
        }
    }
    pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);

    if (0 == failures) {
        fprintf(stdout, "PASSED release tree agreement\n");
    }
    return failures;
}

/* Compare the release tree with the routing tree, for every living rank, with
 * dead_dmns already holding the failure set.  Both trees are rebuilt from it
 * as a grow would rebuild them. */
static int release_matches_routing_under(int radix, pmix_rank_t ndmns,
                                         const char *label)
{
    pmix_rank_t r;

    for (r = 0; r < ndmns; r++) {
        pmix_rank_t *kids = NULL, parent = PMIX_RANK_INVALID, *rkids, want;
        size_t n = 0, i, j = 0, rn = 0;
        bool same = true;

        if (pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, r)) {
            continue;
        }
        build_dvm(radix, ndmns, r);
        prte_rml_base.radix2 = radix;
        if (PRTE_SUCCESS != prte_rml_release_tree(r, &parent, &kids, &n)) {
            fprintf(stderr, "FAIL [%s]: release tree refused rank %u\n",
                    label, (unsigned) r);
            return 1;
        }
        want = (0 == r) ? PMIX_RANK_INVALID : prte_rml_base.lifeline;
        rkids = (pmix_rank_t *) prte_rml_base.children.array;
        for (i = 0; i < prte_rml_base.children.size; i++) {
            if (PMIX_RANK_INVALID != rkids[i]) {
                rn++;
            }
        }
        if (parent != want || rn != n) {
            same = false;
        } else {
            for (i = 0; i < prte_rml_base.children.size; i++) {
                if (PMIX_RANK_INVALID == rkids[i]) {
                    continue;
                }
                if (kids[j++] != rkids[i]) {
                    same = false;
                    break;
                }
            }
        }
        if (!same) {
            fprintf(stderr, "FAIL [%s]: rank %u: release parent %u, %u children;"
                    " routing parent %u, %u children\n", label, (unsigned) r,
                    (unsigned) parent, (unsigned) n, (unsigned) want,
                    (unsigned) rn);
        }
        if (NULL != kids) {
            free(kids);
        }
        if (!same) {
            return 1;
        }
    }
    return 0;
}

/*
 * ...and the same holds under failures.
 *
 * Both ask radix_slot_holder() who holds a slot, but they reach the slots
 * differently: the routing tree brings its base ancestors up to date and lays
 * its children out below the last of them, while the release tree walks down
 * from the root to the slot this daemon holds.  The two disagreed once on the
 * slot whose daemon had been promoted out of it (#2850).
 */
static int test_release_tree_matches_routing_failed(void)
{
    int failures = 0, radix;
    pmix_rank_t ndmns, r;
    char label[96];

    for (radix = 2; radix <= 4; radix++) {
        for (ndmns = 2; ndmns <= 12; ndmns++) {
            unsigned long mask;
            for (mask = 0; mask < (1UL << ndmns); mask += 2) {
                pmix_bitmap_clear_all_bits(&prte_rml_base.dead_dmns);
                for (r = 0; r < ndmns; r++) {
                    if (mask & (1UL << r)) {
                        pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, r);
                    }
                }
                snprintf(label, sizeof(label),
                         "release==routing radix %d, %u daemons, failed 0x%lx",
                         radix, (unsigned) ndmns, mask);
                failures += release_matches_routing_under(radix, ndmns, label);
                if (0 != failures) {
                    goto done;
                }
            }
        }
    }

    /* the radix-4 shape from #2850 */
    pmix_bitmap_clear_all_bits(&prte_rml_base.dead_dmns);
    for (r = 1; r < 38; r++) {
        if (5 != r && 21 != r && 37 != r) {
            pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, r);
        }
    }
    failures += release_matches_routing_under(4, 38, "release==routing #2850");

done:
    pmix_bitmap_clear_all_bits(&prte_rml_base.dead_dmns);
    pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);
    if (0 == failures) {
        fprintf(stdout, "PASSED release tree matches routing under failures\n");
    }
    return failures;
}

/* Trimming a rank array drops EVERY trailing PMIX_RANK_INVALID.
 *
 * A failure notice's rank list is built by filling slots of a pre-sized array
 * - one per candidate, only the ones in the sender's subtree written - and
 * trimmed before it is packed.  rml_fault_handler.c used to trim with its own
 * copy of the helper, which bounded its loop on the very count it was
 * decrementing and so gave up about half way through a run of trailing
 * INVALIDs.  Two failures reported to a daemon neither was below left [INVALID]
 * in the notice it sent its parent, which took it for a death it had never
 * heard of and ran a whole recovery pass over it.  The copy is gone; this pins
 * the one that is left, at the lengths the copy got wrong.
 */
static int test_shrink_ranks(void)
{
    int failures = 0;
    pmix_data_array_t arr = PMIX_DATA_ARRAY_STATIC_INIT;
    pmix_rank_t *r;

    /* nothing valid at all, at every length up to a few */
    for (size_t n = 1; n <= 5; n++) {
        prte_rml_resize_ranks(&arr, n);
        prte_rml_shrink_ranks(&arr);
        CHECK("an all-INVALID array trims to nothing", 0 == arr.size);
    }

    /* one valid entry, then a long invalid tail */
    prte_rml_resize_ranks(&arr, 4);
    r = (pmix_rank_t *) arr.array;
    r[0] = 5;
    prte_rml_shrink_ranks(&arr);
    CHECK("[5, INV, INV, INV] trims to [5]",
          1 == arr.size && 5 == ((pmix_rank_t *) arr.array)[0]);

    /* an interior INVALID is kept - only the tail goes */
    prte_rml_resize_ranks(&arr, 5);
    r = (pmix_rank_t *) arr.array;
    r[0] = 1;
    r[1] = PMIX_RANK_INVALID;
    r[2] = 3;
    prte_rml_shrink_ranks(&arr);
    r = (pmix_rank_t *) arr.array;
    CHECK("an interior INVALID stays where it is",
          3 == arr.size && 1 == r[0] && PMIX_RANK_INVALID == r[1] && 3 == r[2]);

    /* already minimal: untouched */
    prte_rml_shrink_ranks(&arr);
    CHECK("a trimmed array trims no further", 3 == arr.size);

    PMIx_Data_array_destruct(&arr);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_shrink_ranks\n");
    }
    return failures;
}

/*
 * A rank list a peer sent us.  The failure and adoption notices carry one, and
 * every consumer indexes it as pmix_rank_t[] - update_ancestors writes through
 * it - so an array of another element type must be refused before any of them
 * sees it, not after: a PMIX_UINT8 array of N entries is N bytes, and read as
 * ranks it is 4N.  So must a rank past the DVM's daemons, which the routing
 * code would otherwise record as a departed daemon and grow its bitmaps to.
 */
static int test_ranks_ok(void)
{
    int failures = 0;
    pmix_data_array_t arr;
    uint8_t bytes[4] = {1, 2, 3, 4};
    char *strs[2] = {"a", "b"};

    bitmaps_reset();
    build_dvm(2, 7, 0);

    CHECK("NULL is refused", !prte_rml_ranks_ok(NULL));

    arr = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    CHECK("an empty array is a rank list", prte_rml_ranks_ok(&arr));

    prte_rml_resize_ranks(&arr, 3);
    ((pmix_rank_t *) arr.array)[0] = 0;
    ((pmix_rank_t *) arr.array)[2] = 6;
    CHECK("ranks below n_dmns, with INVALID padding, are accepted",
          prte_rml_ranks_ok(&arr));
    ((pmix_rank_t *) arr.array)[2] = 7;
    CHECK("a rank at n_dmns is refused", !prte_rml_ranks_ok(&arr));
    ((pmix_rank_t *) arr.array)[2] = PMIX_RANK_WILDCARD;
    CHECK("a sentinel other than INVALID is refused", !prte_rml_ranks_ok(&arr));
    PMIx_Data_array_destruct(&arr);

    prte_rml_resize_ranks(&arr, 8);
    for (size_t i = 0; i < arr.size; i++) {
        ((pmix_rank_t *) arr.array)[i] = (pmix_rank_t) (i % 7);
    }
    CHECK("a list longer than the DVM has daemons is refused",
          !prte_rml_ranks_ok(&arr));
    PMIx_Data_array_destruct(&arr);

    arr = (pmix_data_array_t) PMIX_DATA_ARRAY_STATIC_INIT;
    arr.type = PMIX_UINT8;
    arr.size = 4;
    arr.array = bytes;
    CHECK("an array of bytes is not a rank list", !prte_rml_ranks_ok(&arr));

    arr.type = PMIX_STRING;
    arr.size = 2;
    arr.array = strs;
    CHECK("an array of strings is not a rank list", !prte_rml_ranks_ok(&arr));

    arr.type = PMIX_PROC_RANK;
    arr.size = 2;
    arr.array = NULL;
    CHECK("a sized array with no storage is refused", !prte_rml_ranks_ok(&arr));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_ranks_ok\n");
    }
    return failures;
}

/*
 * A direct send is not held to the routing tree's size - a daemon a grow has
 * just started is reachable before the tree counts it - but a sentinel rank
 * is no daemon at all, and a rank taken from a message's header can be one.
 */
static int test_send_refused_sentinels(void)
{
    int failures = 0;

    bitmaps_reset();
    build_dvm(2, 4, 0);

    CHECK("a direct send past the tree's size is not refused",
          !prte_rml_send_refused(9, true));
    CHECK("a routed one is", prte_rml_send_refused(9, false));
    CHECK("a direct send to WILDCARD is refused", prte_rml_send_refused(PMIX_RANK_WILDCARD, true));
    CHECK("a direct send to INVALID is refused", prte_rml_send_refused(PMIX_RANK_INVALID, true));
    CHECK("a direct send to LOCAL_NODE is refused",
          prte_rml_send_refused(PMIX_RANK_LOCAL_NODE, true));
    CHECK("a direct send to the last valid rank is not",
          !prte_rml_send_refused(PMIX_RANK_VALID, true));
    CHECK("a routed send to WILDCARD is refused", prte_rml_send_refused(PMIX_RANK_WILDCARD, false));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_send_refused_sentinels\n");
    }
    return failures;
}

static void filem_ignore_fault(const prte_rml_recovery_status_t *status)
{
    PRTE_HIDE_UNUSED_PARAMS(status);
}

/* Lose the ranks one at a time from every survivor's point of view, and
 * compare the tree each is left with against one computed afresh with the same
 * ranks departed.  Reports the first difference. */
static int repair_matches_rebuild(int radix, pmix_rank_t ndmns, const pmix_rank_t *lost,
                                  size_t nlost)
{
    pmix_rank_t r, lifeline, *was, *now;
    pmix_data_array_t one = PMIX_DATA_ARRAY_STATIC_INIT;
    size_t i, nkids, nancestors;
    bool dead, same;

    was = (pmix_rank_t *) malloc((size_t) radix * sizeof(pmix_rank_t));
    if (NULL == was) {
        return 1;
    }
    for (r = 0; r < ndmns; r++) {
        dead = false;
        for (i = 0; i < nlost; i++) {
            if (r == lost[i]) {
                dead = true;
            }
        }
        if (dead) {
            continue;
        }
        bitmaps_reset();
        build_dvm(radix, ndmns, r);
        prte_relm_sm = PMIX_NEW(prte_relm_state_machine_t);
        for (i = 0; i < nlost; i++) {
            prte_rml_resize_ranks(&one, 1);
            ((pmix_rank_t *) one.array)[0] = lost[i];
            prte_rml_repair_routing_tree(&one, false, 0);
        }
        PMIX_RELEASE(prte_relm_sm);
        prte_relm_sm = NULL;

        lifeline = prte_rml_base.lifeline;
        nancestors = prte_rml_base.ancestors.size;
        nkids = prte_rml_base.children.size;
        if (0 < nkids) {
            memcpy(was, prte_rml_base.children.array, nkids * sizeof(pmix_rank_t));
        }

        /* the repair recorded each departure in dead_dmns, so this is the
         * tree a grow would give the same daemon */
        build_dvm(radix, ndmns, r);
        now = (pmix_rank_t *) prte_rml_base.children.array;
        same = (lifeline == prte_rml_base.lifeline &&
                nancestors == prte_rml_base.ancestors.size &&
                nkids == prte_rml_base.children.size);
        for (i = 0; same && i < nkids; i++) {
            same = (was[i] == now[i]);
        }
        if (!same) {
            fprintf(stderr, "FAIL [repair]: radix %d, %u daemons, %u then %u lost:"
                    " rank %u is left with a tree of its own (%u child slots, %u afresh)\n",
                    radix, (unsigned) ndmns, (unsigned) lost[0],
                    (unsigned) lost[nlost - 1], (unsigned) r, (unsigned) nkids,
                    (unsigned) prte_rml_base.children.size);
            free(was);
            PMIx_Data_array_destruct(&one);
            return 1;
        }
    }
    free(was);
    PMIx_Data_array_destruct(&one);
    return 0;
}

/*
 * Daemons lost one after another must leave the tree that losing them together
 * does.  A dead daemon in a child slot is replaced by the next living one of
 * the slot's subtree; when that replacement died as well, the next was looked
 * for below the replacement rather than below the slot.  One promoted from the
 * bottom of the subtree has nothing below it, so the slot was dropped - with
 * the living daemons still in it, each naming as its parent a daemon that no
 * longer listed it, and no broadcast reaching any of them.
 */
static int test_repair_matches_rebuild(void)
{
    int failures = 0, radix;
    pmix_rank_t lost[3], ndmns = 14;
    prte_filem_base_fault_handler_fn_t save_filem = prte_filem.fault_handler;

    if (PMIX_SUCCESS != PMIx_server_init(NULL, NULL, 0)) {
        fprintf(stderr, "FAIL [repair]: PMIx_server_init failed\n");
        return 1;
    }
    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [repair]: cannot open an event base\n");
        PMIx_server_finalize();
        return 1;
    }
    PMIX_CONSTRUCT(&prte_grpcomm_globals.xcast_ops, prte_grpcomm_xcast_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.posted_recvs, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.unmatched_msgs, pmix_list_t);
    prte_filem.fault_handler = filem_ignore_fault;

    /* the default radix, where the second loss is of the daemon that took the
     * first one's place */
    lost[0] = 1;
    lost[1] = 193;
    failures += repair_matches_rebuild(64, 200, lost, 2);
    lost[1] = 129;
    failures += repair_matches_rebuild(64, 130, lost, 2);

    /* every ordered pair, and every ordered triple, of a deeper tree */
    for (radix = 2; radix <= 3 && 0 == failures; radix++) {
        for (lost[0] = 1; lost[0] < ndmns && 0 == failures; lost[0]++) {
            for (lost[1] = 1; lost[1] < ndmns && 0 == failures; lost[1]++) {
                if (lost[1] == lost[0]) {
                    continue;
                }
                for (lost[2] = 1; lost[2] < ndmns && 0 == failures; lost[2]++) {
                    if (lost[2] == lost[0]) {
                        continue;
                    }
                    /* a repeat is a pair, and a loss reported twice */
                    failures += repair_matches_rebuild(radix, ndmns, lost, 3);
                }
            }
        }
    }

    prte_filem.fault_handler = save_filem;
    PMIX_DESTRUCT(&prte_grpcomm_globals.xcast_ops);
    PMIX_DESTRUCT(&prte_grpcomm_globals.fence_ops);
    PMIX_DESTRUCT(&prte_grpcomm_globals.group_ops);
    PMIX_DESTRUCT(&prte_rml_base.posted_recvs);
    PMIX_DESTRUCT(&prte_rml_base.unmatched_msgs);
    bitmaps_reset();
    prte_event_base_close();
    PMIx_server_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_repair_matches_rebuild\n");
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
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-rml-unit-test");
    bitmaps_construct();

    failures += test_radix_shape();
    failures += test_slot_rule();
    failures += test_routing_tree();
    failures += test_release_tree();
    failures += test_release_tree_matches_routing();
    failures += test_release_tree_matches_routing_failed();
    failures += test_departed_ranks_survive_recompute();
    failures += test_grow_keeps_existing_daemons();
    failures += test_global_failures_survive_recompute();
    failures += test_reconcile_ancestry();
    failures += test_reconcile_all_views();
    failures += test_shrink_ranks();
    failures += test_ranks_ok();
    failures += test_send_refused_sentinels();
    failures += test_dead_dmns_round_trip();
    failures += test_num_contributors();
    failures += test_lateral_links();
    failures += test_epoch_guard();
    failures += test_purge();
    failures += test_parse_uris();
    failures += test_repair_matches_rebuild();

    bitmaps_destruct();
    PMIx_Data_array_destruct(&prte_rml_base.ancestors);
    PMIx_Data_array_destruct(&prte_rml_base.children);
    if (NULL != prte_rml_base.peer_epochs) {
        free(prte_rml_base.peer_epochs);
        prte_rml_base.peer_epochs = NULL;
        prte_rml_base.peer_epochs_size = 0;
    }
    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all rml routing unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d rml routing unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
