/*
 * Copyright (c) 2007-2011 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"

#include <stddef.h>

#include "src/class/pmix_bitmap.h"
#include "src/util/pmix_output.h"

#include "src/rml/radix.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"

#include "src/grpcomm/grpcomm.h"
#include "src/mca/filem/filem.h"
#include "src/mca/state/state.h"
#include "src/rml/relm/relm.h"
#include "src/prted/pmix/pmix_server_internal.h"


void prte_rml_resize_ranks(pmix_data_array_t* arr, size_t size)
{
    if (size == arr->size) {
        return;
    }
    pmix_data_array_t old_arr = *arr;

    PMIx_Data_array_init(arr, PMIX_PROC_RANK);
    PMIx_Data_array_construct(arr, size, PMIX_PROC_RANK);

    size_t min_size = arr->size < old_arr.size ? arr->size : old_arr.size;
    for (size_t i = 0; i < min_size; i++) {
        // Copy as much old data as fits
        ((pmix_rank_t*)arr->array)[i] = ((pmix_rank_t*)old_arr.array)[i];
    }
    for (size_t i = min_size; i < arr->size; i++) {
        // Fill any new data with invalids
        ((pmix_rank_t*)arr->array)[i] = PMIX_RANK_INVALID;
    }

    PMIx_Data_array_destruct(&old_arr);
}

// Shrink array to minimum size while maintaining valid entries at the same idx
void prte_rml_shrink_ranks(pmix_data_array_t* arr)
{
    size_t size = arr->size;
    for (size_t idx = 1; idx <= arr->size; idx++) {
        if (PMIX_RANK_INVALID != ((pmix_rank_t*)arr->array)[arr->size - idx]) {
            break;
        }
        size--;
    }
    prte_rml_resize_ranks(arr, size);
}

bool prte_rml_ranks_ok(const pmix_data_array_t* arr)
{
    const pmix_rank_t* ranks;

    if (NULL == arr) {
        return false;
    }
    if (0 == arr->size) {
        return true;
    }
    if (PMIX_PROC_RANK != arr->type || NULL == arr->array ||
        arr->size > prte_rml_base.n_dmns) {
        return false;
    }
    ranks = (const pmix_rank_t*) arr->array;
    for (size_t i = 0; i < arr->size; i++) {
        if (PMIX_RANK_INVALID != ranks[i] && ranks[i] >= prte_rml_base.n_dmns) {
            return false;
        }
    }
    return true;
}

pmix_rank_t prte_rml_get_route(pmix_rank_t target)
{
    pmix_rank_t ret = PMIX_RANK_INVALID;

    if (PRTE_PROC_MY_NAME->rank == target) {
        ret = target;
    } else if (!radix_subtree_contains(&prte_rml_base.cur_node, target)) {
        ret = PRTE_PROC_MY_PARENT->rank;
    } else {
        // This could still be an ancestor promoted up out of my current subtree
        pmix_rank_t* ancestors = (pmix_rank_t*)prte_rml_base.ancestors.array;
        for (size_t i = 0; i < prte_rml_base.ancestors.size; i++) {
            if (ancestors[i] == target) {
                ret = PRTE_PROC_MY_PARENT->rank;
                break;
            }
        }
    }

    if (PMIX_RANK_INVALID == ret) {
        pmix_rank_t idx = radix_subtree_index(&prte_rml_base.cur_node, target);
        if (idx >= prte_rml_base.children.size) {
            // this is a failed rank that we can't get any closer to
            ret = PMIX_RANK_INVALID;
        } else {
            ret = ((pmix_rank_t*)prte_rml_base.children.array)[idx];
        }
    }

    PMIX_OUTPUT_VERBOSE((1, prte_rml_base.routed_output,
                         "%s routed_radix_get(%s) --> %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         PRTE_VPID_PRINT(target),
                         PRTE_VPID_PRINT(ret)));

    return ret;
}

int prte_rml_get_subtree_index(pmix_rank_t target)
{
    const pmix_rank_t r = radix_subtree_index(&prte_rml_base.cur_node, target);
    return r < prte_rml_base.children.size ? (int)r : -1;
}

// Update list of ancestors after failures
void prte_rml_update_ancestors(pmix_data_array_t* ancestors_arr)
{
    pmix_rank_t* ancestors = (pmix_rank_t*) ancestors_arr->array;

    radix_node_t prev_anc = radix_node(0);
    for (size_t i = 1; i < ancestors_arr->size; i++) {
        radix_node_t anc = radix_node(ancestors[i]);

        if (PMIX_RANK_INVALID == anc.rank) {
            // If the previous ancestor was promoted up past this depth, this
            // ancestor is prev ancestor's next inheritor.
            anc = prev_anc;
            radix_to_next_living(&anc);
        } else if (!radix_is_living(&anc)) {
            // Otherwise replace with this ancestor's next inheritor if dead
            radix_to_next_living(&anc);
        }

        if (anc.rank == PRTE_PROC_MY_NAME->rank) {
            // I'm next in line, so I've been promoted and have fewer ancestors
            for (size_t j = i; j < ancestors_arr->size; j++) {
                ancestors[j] = PMIX_RANK_INVALID;
            }
            break;
        }
        if (anc.rank == ancestors[i]) {
            //No change to this ancestor
            prev_anc = anc;
            continue;
        }

        // Update ancestor to the new rank
        ancestors[i] = anc.rank;
        prev_anc = anc;

        // If this ancestor was promoted up my tree, mark anything along its
        // path as invalid
        for (size_t j = i+1; j < ancestors_arr->size; j++) {
            radix_node_t virt_anc = radix_at_depth(&prte_rml_base.cur_node, j);
            if (!radix_subtree_contains(&virt_anc, anc.rank)) {
                // This ancestor came from a higher depth's other subtree
                break;
            } else if (ancestors[j] == anc.rank) {
                ancestors[j] = PMIX_RANK_INVALID;
                break;
            }
            ancestors[j] = PMIX_RANK_INVALID;
        }
    }

    // Shrink out any now invalid ancestors at the end of the array
    prte_rml_shrink_ranks(ancestors_arr);

    if (ancestors_arr == &prte_rml_base.ancestors) {
        // Update lifeline/parent only if we're updating my actual ancestors
        ancestors = (pmix_rank_t*) ancestors_arr->array;
        pmix_rank_t lifeline = ancestors_arr->size > 0 ?
            ancestors[ancestors_arr->size-1] : PMIX_RANK_INVALID;
        PRTE_PROC_MY_PARENT->rank = prte_rml_base.lifeline = lifeline;
    }
}

// See if we need to promote ourselves after changing the ancestry list
static void handle_promotion(void)
{
    pmix_rank_t depth = prte_rml_base.ancestors.size;
    if (depth == prte_rml_base.cur_node.depth) {
        return;
    }

    // Make sure we can fit up to our max # children
    prte_rml_resize_ranks(&prte_rml_base.children, prte_rml_base.radix);
    pmix_rank_t* children = prte_rml_base.children.array;

    radix_to_depth(&prte_rml_base.cur_node, depth);
    radix_node_t old_subtree = radix_at_depth(&prte_rml_base.cur_node, depth+1);

    size_t idx = 0;
    radix_node_t iter;
    RADIX_CHILD_FOREACH(prte_rml_base.cur_node, iter) {
        if (iter.rank == old_subtree.rank) {
            radix_node_t me = radix_node(PRTE_PROC_MY_NAME->rank);
            children[idx++] =
                radix_rooted_get_next_living(&old_subtree, &me).rank;
            // No children after my subtree, or I wouldn't have been promoted
            break;
        } else {
            children[idx++] = iter.rank;
        }
    }
    for (; idx < prte_rml_base.children.size; idx++) {
        children[idx] = PMIX_RANK_INVALID;
    }
}

uint32_t prte_rml_tree_version(void)
{
    return prte_rml_base.tree_version;
}

static bool release_slot_taken(pmix_rank_t rank, const pmix_rank_t *taken,
                               size_t ntaken)
{
    size_t i;

    for (i = 0; i < ntaken; i++) {
        if (taken[i] == rank) {
            return true;
        }
    }
    return false;
}

/* The daemon standing in a release-tree slot: the first living daemon of the
 * slot's subtree, in the tree's own depth-first order, that no slot above it
 * has already taken.  `taken` holds the occupants of the slot's ancestors.
 * Answers PMIX_RANK_INVALID when the whole subtree is dead or taken, in which
 * case every slot below it is empty too. */
static pmix_rank_t release_slot_occupant(const radix_node_t *slot,
                                         const pmix_rank_t *taken, size_t ntaken)
{
    radix_node_t cand = *slot;

    if (radix_is_living(&cand) && !release_slot_taken(cand.rank, taken, ntaken)) {
        return cand.rank;
    }
    do {
        radix_rooted_to_next_living(slot, &cand);
    } while (PMIX_RANK_INVALID != cand.rank &&
             release_slot_taken(cand.rank, taken, ntaken));
    return cand.rank;
}

/* This daemon's place in the *release* tree - the low-radix one a collective
 * fans its release out over, beside the routing tree the rollup gathers on.
 *
 * It is the same radix machinery at a different radix, deliberately.  Sharing
 * it means the release tree inherits the promotion the routing tree already
 * does: a dead node is replaced by the next living one in its subtree, so a
 * failure moves the edges below it and leaves the rest of the tree alone.
 * The alternative - renumbering over the live daemons - is simpler to write
 * and much worse to run: on 64 daemons at radix 3, losing an early daemon
 * moves 43 edges rather than 3, and every moved edge is a lateral connection
 * to open at exactly the moment the DVM is recovering.
 *
 * Nothing here is agreed between daemons.  Every daemon derives the same tree
 * from the daemon count, the failed set and the radix, all of which they
 * already hold in step, so there is no protocol and no window in which two
 * daemons hold different shapes.  That is the same rule a fence lives under,
 * and for the same reason: there is no originator to settle a disagreement.
 *
 * The caller frees `children`. */
int prte_rml_release_tree(pmix_rank_t me, pmix_rank_t *parent,
                          pmix_rank_t **children, size_t *nchildren)
{
    /* one slot per level of the tree, and a radix of at least 2 cannot give a
     * rank more levels than it has bits */
    pmix_rank_t taken[8 * sizeof(pmix_rank_t)];
    radix_node_t node, iter, pos;
    pmix_rank_t *kids, occ = PMIX_RANK_INVALID, d;
    size_t ntaken = 0, n = 0;

    *parent = PMIX_RANK_INVALID;
    *children = NULL;
    *nchildren = 0;

    if (2 > prte_rml_base.radix2) {
        return PRTE_ERR_BAD_PARAM;
    }
    if (me >= prte_rml_base.n_dmns) {
        return PRTE_ERR_NOT_FOUND;
    }

    node = radix_node_in(me, (pmix_rank_t) prte_rml_base.radix2);
    if (node.depth >= sizeof(taken) / sizeof(taken[0])) {
        return PRTE_ERR_BAD_PARAM;
    }

    /* Find the slot this daemon actually occupies.
     *
     * Occupancy is decided from the root down, one rule at every slot: a slot
     * holds the first living daemon of its own subtree, in the tree's
     * depth-first order, that no slot above it already holds.  A living slot
     * nobody has taken holds itself, a dead one holds its next living
     * descendant - and a slot whose daemon has been promoted out of it, to
     * stand in a dead ancestor's place, holds that daemon's successor.  So a
     * daemon may climb any number of levels, and the only slots on its way
     * are the ones on its own path to the root: walk that path and stop where
     * the answer is us.
     *
     * The third case is the one that is easy to lose, because the vacated slot
     * is not dead.  Climbing only into dead slots does just that: with radix 4
     * over 38 daemons and only 0, 5, 21 and 37 alive, 5 climbs into dead slot
     * 1 and 37 succeeds it in slot 5 - but 37 never climbs, slot 5 being alive,
     * so 21 names 5 as its parent while 5 lists only 37.  21 is in no tree, and
     * a fence release never reaches it (#2850).
     *
     * Parent and children are both read off the same occupancy, which is what
     * makes them agree: a child slot's occupant is computed by this daemon from
     * exactly the ancestors' occupants the child's own walk computes, ending
     * with us. */
    for (d = 0; d <= node.depth; d++) {
        pos = radix_at_depth(&node, d);
        pos.base = pos.rank;
        occ = release_slot_occupant(&pos, taken, ntaken);
        if (occ == me) {
            break;
        }
        if (PMIX_RANK_INVALID == occ) {
            /* only reachable if we are not alive ourselves */
            break;
        }
        taken[ntaken++] = occ;
    }
    if (occ != me) {
        /* a failed daemon stands nowhere in the tree */
        return PRTE_ERR_NOT_FOUND;
    }

    /* Our parent is whoever occupies the slot above ours.  The root has no
     * parent, and is the only daemon allowed to be without one. */
    if (0 < ntaken) {
        *parent = taken[ntaken - 1];
    }
    taken[ntaken++] = me;

    kids = (pmix_rank_t *) malloc((size_t) prte_rml_base.radix2 * sizeof(pmix_rank_t));
    if (NULL == kids) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    /* ...and our children are whoever occupies each slot below ours.  That
     * includes the slot holding our own original subtree, whose occupant -
     * when we were promoted out of it - is whoever succeeds us there. */
    RADIX_CHILD_FOREACH(pos, iter) {
        pmix_rank_t c;
        iter.base = iter.rank;
        c = release_slot_occupant(&iter, taken, ntaken);
        if (PMIX_RANK_INVALID == c || c >= prte_rml_base.n_dmns) {
            continue;
        }
        kids[n++] = c;
    }

    if (0 == n) {
        free(kids);
        kids = NULL;
    }
    *children = kids;
    *nchildren = n;
    return PRTE_SUCCESS;
}

// Replace failed children after promotion or failures
static void update_descendants(void)
{
    pmix_rank_t* children = (pmix_rank_t*)prte_rml_base.children.array;
    size_t size = prte_rml_base.children.size;

    prte_rml_base.n_children = 0;
    for (size_t i = 0; i < size; i++) {
        if (PMIX_RANK_INVALID == children[i]) {
            continue;
        }
        if (pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, children[i])) {
            radix_node_t child = radix_node(children[i]);
            children[i] = radix_rooted_get_next_living(&child, &child).rank;
            if (PMIX_RANK_INVALID == children[i]) {
                continue;
            }
        }
        prte_rml_base.n_children++;
    }
    prte_rml_shrink_ranks(&prte_rml_base.children);
    return;
}

// Defined below, shared with prte_rml_compute_routing_tree.
static void build_tree_from_base(void);

void prte_rml_repair_routing_tree(pmix_data_array_t* failed_ranks, bool global,
                                  uint32_t epoch) {
    if (global) {
        // Make sure these are given local notice first, but mark as globally
        // failed just before, to avoid redundant failure notices up the tree
        pmix_rank_t* ranks = (pmix_rank_t*) failed_ranks->array;
        for (size_t i = 0; i < failed_ranks->size; i++) {
            if (PMIX_RANK_INVALID != ranks[i]) {
                pmix_bitmap_set_bit(&prte_rml_base.global_failed_dmns, ranks[i]);
            }
        }
        // the local pass never moves the epoch, so it needs no value
        prte_rml_repair_routing_tree(failed_ranks, false, 0);
    }

    prte_rml_recovery_status_t status;
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    if (global) {
        status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
        status.epoch = epoch;
    }

    prte_rml_resize_ranks(&status.failed_ranks, failed_ranks->size);
    size_t j = 0;
    for (size_t i = 0; i < failed_ranks->size; i++) {
        pmix_rank_t r = ((pmix_rank_t*)failed_ranks->array)[i];
        /* PMIX_RANK_INVALID is an unfilled slot, not a departure - skipped
         * here as report_new_departures skips it, so the two never disagree
         * about whether a list named a death */
        if (PMIX_RANK_INVALID == r) {
            continue;
        }
        if (!global) {
            if (pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, r)) {
                // Don't notify twice for the same rank
                continue;
            }
            pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, r);
            // Record the departure so it survives the recompute a DVM grow
            // triggers (compute_routing_tree re-inits failed_dmns; the
            // persistent set is restored there so the rebuilt tree keeps routing
            // around this rank rather than treating the stale vpid hole as a
            // live daemon -- #2491).
            //
            // In a bootstrapped DVM the departure may be temporary: the node can
            // reboot and its daemon return with the same rank. Record it as
            // absent (clearable by the unheal path) rather than dead. In a
            // launched/elastic DVM a departed vpid is permanent -- no launcher
            // can re-place a daemon at a specific existing vpid -- so it goes to
            // dead_dmns exactly as before.
            if (prte_bootstrap_setup) {
                pmix_bitmap_set_bit(&prte_rml_base.absent_dmns, r);
            } else {
                pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, r);
            }
            // A rank we are now recording as departed is no longer one whose
            // return has to be protected from being inferred away, so let the
            // mark go. It is re-set if the rank returns again.
            pmix_bitmap_clear_bit(&prte_rml_base.revived_dmns, r);
        }
        ((pmix_rank_t*)status.failed_ranks.array)[j++] = r;
    }
    prte_rml_shrink_ranks(&status.failed_ranks);

    //If no new information, just return
    if (status.failed_ranks.size == 0) {
        // the status carries heap copies of the previous ancestor/child arrays,
        // so even the do-nothing path has to destruct it - a duplicate failure
        // notice is the common case, not a rare one
        PMIX_DESTRUCT(&status);
        return;
    }

    if (!global) {
        /* Count the departures we have just learned of.  Only on the local
         * pass: a global notice runs the local one first, which screens the
         * ranks it already knew, and the global list is not screened at all -
         * counting there would count every rank twice. */
        prte_rml_base.tree_version += (uint32_t) status.failed_ranks.size;
        // Skip this work for global, since it will have already been done
        // in the local update
        prte_rml_update_ancestors(&prte_rml_base.ancestors);
        handle_promotion();
        update_descendants();
    }

    if (status.prev_ancestors.size != prte_rml_base.ancestors.size) {
        status.ancestors_changed = true;
        status.promoted = true;
    } else {
        for (size_t i = 0; i < status.prev_ancestors.size; i++) {
            pmix_rank_t prev = ((pmix_rank_t*)status.prev_ancestors.array)[i];
            pmix_rank_t cur = ((pmix_rank_t*)prte_rml_base.ancestors.array)[i];
            if (prev != cur) {
                status.ancestors_changed = true;
                break;
            }
        }
    }

    status.parent_changed = status.prev_parent != prte_rml_base.lifeline;

    if (status.prev_children.size != prte_rml_base.children.size) {
        status.children_changed = true;
        // A convenience for fault handlers that will be using this status,
        // so they can always safely iterate up to children.size
        if (status.prev_children.size < prte_rml_base.children.size) {
            prte_rml_resize_ranks(&status.prev_children, prte_rml_base.children.size);
        }
    } else {
        for (size_t i = 0; i < status.prev_children.size; i++) {
            pmix_rank_t prev = ((pmix_rank_t*)status.prev_children.array)[i];
            pmix_rank_t cur = ((pmix_rank_t*)prte_rml_base.children.array)[i];
            if (prev != cur) {
                status.children_changed = true;
                break;
            }
        }
    }

    if (status.parent_changed) {
        PMIX_OUTPUT_VERBOSE((1, prte_rml_base.routed_output,
                             "%s routed:radix: recovering with parent update"
                             " %s->%s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_VPID_PRINT(status.prev_parent),
                             PRTE_VPID_PRINT(prte_rml_base.lifeline)));
    }
    if (status.children_changed) {
        pmix_rank_t* c = (pmix_rank_t*) prte_rml_base.children.array;
        size_t n_c = prte_rml_base.children.size;
        pmix_rank_t* pc = (pmix_rank_t*) status.prev_children.array;
        size_t n_pc = status.prev_children.size;
        for (size_t i = 0; i < n_c; i++) {
            PMIX_OUTPUT_VERBOSE((1, prte_rml_base.routed_output,
                                 "%s routed:radix: recovering with child update"
                                 " %s->%s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 PRTE_VPID_PRINT(pc[i]),
                                 PRTE_VPID_PRINT(c[i])));
        }
        for (size_t i = n_c; i < n_pc; i++) {
            PMIX_OUTPUT_VERBOSE((1, prte_rml_base.routed_output,
                                 "%s routed:radix: recovering with child update"
                                 " %s->%s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 PRTE_VPID_PRINT(pc[i]),
                                 PRTE_VPID_PRINT(PMIX_RANK_INVALID)));
        }
    }
    if (status.promoted) {
        PMIX_OUTPUT_VERBOSE((1, prte_rml_base.routed_output,
                             "%s routed:radix: recovering with new depth"
                             " %lu->%lu", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             (unsigned long) status.prev_ancestors.size,
                             (unsigned long) prte_rml_base.ancestors.size));

    }

    // Notify components.
    //
    // Deliberately NOT the place that raises PRTE_PROC_STATE_COMM_FAILED for
    // the departed ranks, tempting though the symmetry is. Repairing the tree
    // and telling the errmgr a daemon is gone are not the same question, and
    // each happens without the other:
    //
    //  - A DVM shrink repairs in one batch for every target and must not raise
    //    it: the campaign tears the targets out of the DVM itself, and the
    //    errmgr's already-departed guard exists precisely to swallow the
    //    comm-failure their real departure produces later
    //    (ras_base_allocate.c, errmgr_dvm.c).
    //  - During an ordered teardown prte_rml_route_lost returns without
    //    repairing at all, yet the OOB still raises COMM_FAILED - and that
    //    raise is what drives "all my routes and children are gone, terminate"
    //    in both errmgr components. Moving the raise in here would break
    //    orderly shutdown.
    //  - errmgr/prted heals the tree around a peer it has given up connecting
    //    to from inside its own error handler; raising there would re-enter it.
    //
    // What must not diverge is the set of paths that DO report, because this
    // function's failed_dmns set is what they all use to tell a first report
    // from a duplicate. They are collected in rml_fault_handler.c behind
    // report_new_departures(); see the comment there.
    const prte_rml_recovery_status_t* s = &status;
    prte_rml_fault_handler(s);
    prte_grpcomm_fault_handler(s);
    prte_filem.fault_handler(s);
    prte_relm_fault_handler(s);
    /* The PMIx server's monitor collective fans out with an xcast and counts
     * direct replies, so it holds a set of daemons it is waiting on that
     * nothing else repairs.  It is not called on the revival path below: it
     * keys on deaths, not on the shape of the tree. */
    prte_pmix_server_fault_handler(s);

    PMIX_DESTRUCT(&status);
}

void prte_rml_revive_routing_tree(pmix_rank_t rank)
{
    // Only a bootstrap-absent rank can return. A rank that never failed, or one
    // that is permanently dead (a launched/elastic departure, which is never
    // recorded as absent), has nothing to revive -- treat it as a no-op so the
    // operation is idempotent under duplicate/late return notices.
    if (!pmix_bitmap_is_set_bit(&prte_rml_base.absent_dmns, rank)) {
        return;
    }

    // Snapshot the current (healed) tree before we change it: the recovery
    // status the fault handlers consume is a prev-vs-current delta, and the
    // constructor captures prev from prte_rml_base as it stands now.
    prte_rml_recovery_status_t status;
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);

    /* A return reshapes every derived tree exactly as a departure does, and
     * the version has to move for it, or a daemon that has processed this
     * revival reads every peer that has not as being ahead of it. */
    prte_rml_base.tree_version++;

    // The returned rank is live again. Clear every failure mark for it.
    // dead_dmns is deliberately left alone -- a revivable rank is never in it,
    // and the guard above already guaranteed that.
    pmix_bitmap_clear_bit(&prte_rml_base.failed_dmns, rank);
    pmix_bitmap_clear_bit(&prte_rml_base.global_failed_dmns, rank);
    pmix_bitmap_clear_bit(&prte_rml_base.absent_dmns, rank);
    // Remember that it came back. A lineage reported to us by a peer whose
    // view predates this xcast would otherwise let us infer the rank dead
    // again - see prte_rml_reconcile_ancestry.
    pmix_bitmap_set_bit(&prte_rml_base.revived_dmns, rank);

    // Rebuild from the base positions with the returned rank now living: it
    // re-takes its slot above us if it was our ancestor (demoting us), or
    // re-takes its subtree if it was our descendant (shrinking our children).
    // The repair helpers inside route around any daemons still failed.
    //
    // Partial returns are handled here for free. After the bit clear above, the
    // failed set is exactly what compute_routing_tree would hold for the same
    // set of still-absent ranks, and build_tree_from_base is the very helper
    // both routines share -- so a revival produces the identical tree a fresh
    // compute would, for any failed set. If the returned rank is itself below
    // another still-absent ancestor, or if several daemons in one subtree are
    // absent and only some return, update_ancestors simply starts from the
    // full-depth base list and drops whatever is still failed: the returned
    // rank reappears at its slot while the still-absent ones stay skipped. No
    // partial-return case needs special handling.
    build_tree_from_base();

    // Compute the delta. A revival can only *lengthen* our ancestor list -- the
    // returned rank re-inserts above us -- so a size change means we were
    // demoted, the mirror of the promotion a fault produces.
    if (status.prev_ancestors.size != prte_rml_base.ancestors.size) {
        status.ancestors_changed = true;
        status.demoted = true;
    } else {
        for (size_t i = 0; i < status.prev_ancestors.size; i++) {
            pmix_rank_t prev = ((pmix_rank_t*)status.prev_ancestors.array)[i];
            pmix_rank_t cur = ((pmix_rank_t*)prte_rml_base.ancestors.array)[i];
            if (prev != cur) {
                status.ancestors_changed = true;
                break;
            }
        }
    }

    status.parent_changed = status.prev_parent != prte_rml_base.lifeline;

    if (status.prev_children.size != prte_rml_base.children.size) {
        status.children_changed = true;
        // A convenience for fault handlers, so they can always safely iterate
        // up to the larger of the two child arrays.
        if (status.prev_children.size < prte_rml_base.children.size) {
            prte_rml_resize_ranks(&status.prev_children, prte_rml_base.children.size);
        }
    } else {
        for (size_t i = 0; i < status.prev_children.size; i++) {
            pmix_rank_t prev = ((pmix_rank_t*)status.prev_children.array)[i];
            pmix_rank_t cur = ((pmix_rank_t*)prte_rml_base.children.array)[i];
            if (prev != cur) {
                status.children_changed = true;
                break;
            }
        }
    }

    if (status.parent_changed) {
        PMIX_OUTPUT_VERBOSE((1, prte_rml_base.routed_output,
                             "%s routed:radix: reviving %s with parent update"
                             " %s->%s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_VPID_PRINT(rank),
                             PRTE_VPID_PRINT(status.prev_parent),
                             PRTE_VPID_PRINT(prte_rml_base.lifeline)));
    }
    if (status.demoted) {
        PMIX_OUTPUT_VERBOSE((1, prte_rml_base.routed_output,
                             "%s routed:radix: reviving %s with new depth"
                             " %lu->%lu", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_VPID_PRINT(rank),
                             (unsigned long) status.prev_ancestors.size,
                             (unsigned long) prte_rml_base.ancestors.size));
    }

    // Notify the components so their in-flight state re-drives over the
    // reshaped tree. We do NOT call prte_rml_fault_handler here: that is the
    // death path (it purges the "failed" ranks and emits adoption/failure
    // notices), all wrong for a return. The remaining handlers, however, key on
    // the structural delta -- parent_changed, children_changed -- and a revival
    // is pure shrinkage from every reshaping daemon's view: the returned rank's
    // former parent swaps orphans for the rank in its child list, the orphans
    // point their lifeline back at the rank, and daemons deeper down only gain
    // an ancestor. None of that trips the promotion-only paths (replay-pending,
    // op-id-at-promotion), which exist for the growth direction, so the existing
    // handlers do the right thing without a revival-specific branch.
    //
    // The topological re-home needs no separate RML notice: unlike a fault,
    // which is detected locally and raced against the global broadcast, a
    // revival is driven entirely by the one DAEMON_REVIVED xcast, so every
    // daemon recomputes from the same signal and the adoption-style ancestry
    // reconciliation is unnecessary.
    //
    // WATCH ITEM (needs Docker-harness validation, see unheal_plan.rst): RELM
    // link updates carry a depth stamp and update_link drops any whose depth is
    // not exactly parent/child +/- 1, and revival changes depths. Static
    // analysis says this is safe: each daemon recomputes synchronously in
    // process_msg right after forwarding the xcast to its children, and a
    // neighbor's link update is a separate message that only arrives a later
    // event-loop turn, by which point both ends have settled on their new
    // depths -- the sender because fault_handler runs after the rebuild here,
    // the receiver because it recomputed the moment it forwarded. The multi-hop
    // gating (the upstream/downstream "links updated" bitmaps) is subtle enough
    // that this ordering argument must still be confirmed on the harness, but no
    // change is expected.
    const prte_rml_recovery_status_t* s = &status;
    prte_grpcomm_fault_handler(s);
    prte_filem.fault_handler(s);
    prte_relm_fault_handler(s);

    PMIX_DESTRUCT(&status);
}

/* Is this rank one of our routing-tree neighbours - our parent, or one of our
 * children?  Those are the only connections whose loss says anything about the
 * shape of the tree. */
static bool is_tree_neighbor(pmix_rank_t rank)
{
    if (PMIX_RANK_INVALID == rank) {
        return false;
    }
    if (rank == prte_rml_base.lifeline) {
        return true;
    }
    pmix_rank_t idx = radix_subtree_index(&prte_rml_base.cur_node, rank);
    if (idx < prte_rml_base.children.size) {
        return rank == ((pmix_rank_t *) prte_rml_base.children.array)[idx];
    }
    return false;
}

void prte_rml_lateral_register(pmix_rank_t rank)
{
    if (PMIX_RANK_INVALID == rank || rank == PRTE_PROC_MY_NAME->rank) {
        return;
    }
    pmix_bitmap_set_bit(&prte_rml_base.lateral_links, rank);
}

void prte_rml_lateral_deregister(pmix_rank_t rank)
{
    if (PMIX_RANK_INVALID == rank) {
        return;
    }
    pmix_bitmap_clear_bit(&prte_rml_base.lateral_links, rank);
}

void prte_rml_lateral_set_lost_callback(prte_rml_lateral_lost_fn_t cbfunc)
{
    prte_rml_base.lateral_lost_cb = cbfunc;
}

bool prte_rml_is_lateral_only(pmix_rank_t rank)
{
    if (PMIX_RANK_INVALID == rank) {
        return false;
    }
    if (!pmix_bitmap_is_set_bit(&prte_rml_base.lateral_links, rank)) {
        return false;
    }
    /* A collective's exchange partner can happen to be our parent or one of
     * our children.  Losing THAT connection is a genuine tree fault and has to
     * take the normal path, so being in the tree wins over being registered. */
    return !is_tree_neighbor(rank);
}

int prte_rml_route_lost(pmix_rank_t route)
{
    /* If we have been named as a shrink target, depart now on the first lost
     * connection rather than trying to recover: the DVM has removed us on
     * purpose.  This fires only when prte_dvm_leaving is set, i.e., only after
     * we processed a shrink command naming our own rank, so a genuine
     * (unrelated) route loss still takes the normal recovery path below.  We
     * exit on *any* lost route, not just the lifeline: a child connection can
     * be detected as dropping before the lifeline does, and if we treated that
     * as a child failure we would emit an "adoption" notice for the promoted
     * rank, which — arriving before news of our own departure — could be
     * misread as a real failure and propagated up the tree.  Exiting
     * unconditionally keeps a leaving daemon's disconnects from ever being
     * mistaken for faults.  It is a fast path only — a bounded timer
     * (prted_comm.c) guarantees departure even if no connection ever drops. */
    if (prte_dvm_leaving) {
        PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_DAEMONS_TERMINATED);
        return PRTE_SUCCESS;
    }

    /* A lateral link is not part of the routing tree, so losing one says
     * nothing about the tree's shape and must not drive a repair.  Repairing
     * on the strength of it would mark a live daemon failed and end every
     * in-flight collective in the DVM - the connection we just lost is one
     * some collective opened for bandwidth, not a lifeline.
     *
     * Note this deliberately does NOT diagnose the peer as dead.  If it really
     * did die, the daemons for which it IS a tree neighbour will detect that
     * and the global fault notice will reach us the usual way; declaring it
     * from here would be both duplicative and, on a merely dropped socket,
     * wrong.  The collective is told so it can end or re-plan rather than wait
     * out a partner that is no longer answering. */
    if (prte_rml_is_lateral_only(route)) {
        PMIX_OUTPUT_VERBOSE((2, prte_rml_base.routed_output,
                             "%s routed:radix: lateral link to %s lost -"
                             " not a routing-tree fault",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_VPID_PRINT(route)));
        prte_rml_lateral_deregister(route);
        if (NULL != prte_rml_base.lateral_lost_cb) {
            prte_rml_base.lateral_lost_cb(route);
        }
        return PRTE_SUCCESS;
    }
    if (prte_finalizing || prte_prteds_term_ordered || prte_abnormal_term_ordered) {
        /* see if it is one of our children - if so, remove it */
        pmix_rank_t* children = (pmix_rank_t*)prte_rml_base.children.array;
        size_t size = prte_rml_base.children.size;

        pmix_rank_t idx = radix_subtree_index(&prte_rml_base.cur_node, route);
        if (idx < size && children[idx] == route) {
            PMIX_OUTPUT_VERBOSE((3, prte_rml_base.routed_output,
                                 "%s routed:radix: finalizing, connection to"
                                 " child daemon %s lost",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 PRTE_VPID_PRINT(route)));
            children[idx] = PMIX_RANK_INVALID;
            prte_rml_base.n_children--;
        }
        return PRTE_SUCCESS;
    }

    /* if we lose the connection to the HNP and we are NOT already in finalize,
     * tell the OOB to abort.
     * NOTE: we cannot call abort from here as the OOB needs to first release a
     * thread-lock - otherwise, we will hang!!
     */
    if (route == PRTE_PROC_MY_HNP->rank) {
        PMIX_OUTPUT_VERBOSE((2, prte_rml_base.routed_output,
                             "%s routed:radix: Connection to hnp %s lost",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_NAME_PRINT(PRTE_PROC_MY_HNP)));
        return PRTE_ERR_FATAL;
    }

    pmix_data_array_t failed_ranks = PMIX_DATA_ARRAY_STATIC_INIT;
    prte_rml_resize_ranks(&failed_ranks, 1);
    ((pmix_rank_t*)failed_ranks.array)[0] = route;

    prte_rml_repair_routing_tree(&failed_ranks, /* global = */ false, /* epoch = */ 0);

    PMIx_Data_array_destruct(&failed_ranks);
    return PRTE_SUCCESS;
}

// Derive our placement in the routing tree from the fault-free radix positions,
// then route around whatever is currently marked failed. Shared by the initial
// compute and by revival: both must rebuild from the base positions rather than
// mutate the current (already-healed) arrays. Rebuilding from base is what lets
// revival re-insert a returned ancestor -- update_ancestors only ever walks a
// dead ancestor forward to its next living inheritor, so it can shorten a list
// but never grow one; starting from the full-depth base list and dropping the
// still-failed ranks yields the correct list in either direction.
static void build_tree_from_base(void)
{
    prte_rml_base.cur_node = radix_node(PRTE_PROC_MY_NAME->rank);

    // Build array of ancestors
    size_t n_ancestors = prte_rml_base.cur_node.depth;
    prte_rml_resize_ranks(&prte_rml_base.ancestors, n_ancestors);
    pmix_rank_t* ancestors = (pmix_rank_t*) prte_rml_base.ancestors.array;
    for (size_t i = 0; i < n_ancestors; i++) {
        ancestors[i] = radix_at_depth(&prte_rml_base.cur_node, i).rank;
    }
    prte_rml_base.lifeline =
        n_ancestors == 0 ? PMIX_RANK_INVALID : ancestors[n_ancestors-1];
    PRTE_PROC_MY_PARENT->rank = prte_rml_base.lifeline;

    // Build array of children
    prte_rml_resize_ranks(&prte_rml_base.children, prte_rml_base.radix);
    pmix_rank_t* children = (pmix_rank_t*) prte_rml_base.children.array;
    radix_node_t child;
    size_t child_index = 0;
    RADIX_CHILD_FOREACH(prte_rml_base.cur_node, child) {
        children[child_index++] = child.rank;
    }
    // Clear the tail. resize_ranks only fills with INVALID the slots it newly
    // creates, and it is a no-op when the array is already radix long - so
    // without this any slot the walk above did not reach keeps whatever child
    // the *previous* computation put there. A recompute (which is what a DVM
    // grow, and a revival, both do) would then keep routing to children this
    // daemon no longer has.
    for (; child_index < prte_rml_base.children.size; child_index++) {
        children[child_index] = PMIX_RANK_INVALID;
    }
    prte_rml_shrink_ranks(&prte_rml_base.children);
    prte_rml_base.n_children = prte_rml_base.children.size;

    // Route the freshly-built base tree around any failed rank - the same
    // ancestry/child repair a fault would perform. These helpers consult
    // failed_dmns via radix_is_living and are no-ops when nothing is failed,
    // so it is safe to run them unconditionally.
    prte_rml_update_ancestors(&prte_rml_base.ancestors);
    handle_promotion();
    update_descendants();
}

void prte_rml_compute_routing_tree(void)
{
    // Save our state prior to any daemon failures
    prte_rml_base.n_dmns = prte_process_info.num_daemons;

    // Everything this routine wipes is re-derived below, with one exception:
    // which of the departures have been GLOBALLY confirmed. That is derivable
    // from nothing else, so hold it aside across the wipe and put it back.
    // Both sets must still be re-initialized rather than merely carried
    // forward: a grow widens the vpid span, and the difference these two are
    // used for (send_failures_notice) is a pmix_bitmap XOR, which silently
    // does nothing when the two operands are not the same number of words.
    pmix_bitmap_t prev_global;
    PMIX_CONSTRUCT(&prev_global, pmix_bitmap_t);
    pmix_bitmap_copy(&prev_global, &prte_rml_base.global_failed_dmns);

    pmix_bitmap_init(&prte_rml_base.failed_dmns, prte_rml_base.n_dmns);
    pmix_bitmap_init(&prte_rml_base.global_failed_dmns, prte_rml_base.n_dmns);

    // Restore any permanently-departed daemons into the freshly-initialized
    // failed set. This routine runs again whenever the DVM grows, and the
    // pmix_bitmap_init above wipes the failed marks; without restoring them the
    // rebuilt tree would treat a shrunk-out (or previously failed) rank as a
    // live daemon and route to that dead vpid, breaking wireup on the grow
    // (#2491). dead_dmns is maintained in prte_rml_repair_routing_tree and is
    // never re-initialized, so it carries the holes across the recompute.
    // absent_dmns (bootstrap daemons whose node is gone but may return) is
    // restored the same way: while the daemon is absent the tree must route
    // around its hole, so it counts as failed for this recompute. It differs
    // from dead_dmns only in that the unheal path can later clear it.
    for (pmix_rank_t r = 0; r < prte_rml_base.n_dmns; r++) {
        if (pmix_bitmap_is_set_bit(&prte_rml_base.dead_dmns, r) ||
           pmix_bitmap_is_set_bit(&prte_rml_base.absent_dmns, r)) {
            pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, r);
            // A departure the DVM has already broadcast stays broadcast: a
            // grow reshapes the tree, it does not un-tell anybody. This set
            // is what a re-homed daemon subtracts to work out which of its
            // subtree's failures a NEW parent has yet to hear about
            // (send_failures_notice); losing it made every recompute turn the
            // next parent change into a report of every departure the daemon
            // knows, which its parent then has to recognize and drop one by
            // one. Restored inside this arm, so the documented invariant
            // global_failed_dmns is a subset of failed_dmns holds by
            // construction rather than by the caller's good behavior.
            if (pmix_bitmap_is_set_bit(&prev_global, r)) {
                pmix_bitmap_set_bit(&prte_rml_base.global_failed_dmns, r);
            }
        }
    }
    PMIX_DESTRUCT(&prev_global);

    // Derive ancestors, lifeline, and children from the base radix positions
    // and route around whatever is currently failed (the restored holes above).
    build_tree_from_base();

    // Print verbose output
    if (1 > pmix_output_get_verbosity(prte_rml_base.routed_output)) {
        return;
    }

    pmix_output(
        0, "%s: parent %s num_children %d", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
        PRTE_VPID_PRINT(PRTE_PROC_MY_PARENT->rank), prte_rml_base.n_children
    );
    // the daemon job may not be registered yet the first time we compute the
    // tree, so this debug-only lookup has to tolerate its absence
    prte_job_t* dmns = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    for (size_t i = 0; i < prte_rml_base.children.size; i++) {
        pmix_rank_t child_rank = ((pmix_rank_t*) prte_rml_base.children.array)[i];

        prte_proc_t* d = (NULL == dmns || NULL == dmns->procs) ? NULL :
            (prte_proc_t*) pmix_pointer_array_get_item(dmns->procs, child_rank);
        bool has_name = NULL!=d && NULL!=d->node && NULL!=d->node->name;
        char* node_name = has_name ? d->node->name : "";
        pmix_output(
            0, "%s: \tchild %s%s%s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
            PRTE_VPID_PRINT(child_rank), has_name ? " node " : "", node_name
        );

        if (5 > pmix_output_get_verbosity(prte_rml_base.routed_output)) {
            continue;
        }
        radix_node_t node = radix_node(child_rank);
        pmix_rank_t r;
        RADIX_SUBTREE_FOREACH(node, r) {
            pmix_output(
                0, "%s: \t\trelation %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                PRTE_VPID_PRINT(r)
            );
        }
    }
}

int prte_rml_get_num_contributors(pmix_rank_t *dmns, size_t ndmns)
{
    pmix_bitmap_t contributors;
    PMIX_CONSTRUCT(&contributors, pmix_bitmap_t);
    pmix_bitmap_init(&contributors, prte_rml_base.children.size);
    for (size_t i = 0; i < ndmns; i++) {
        if (pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, dmns[i])) {
            continue;
        }
        pmix_rank_t child =
            radix_subtree_index(&prte_rml_base.cur_node, dmns[i]);
        if (PMIX_RANK_INVALID != child) {
            pmix_bitmap_set_bit(&contributors, child);
        }
    }
    int n_contributors =
        pmix_bitmap_num_set_bits(&contributors, prte_rml_base.children.size);
    PMIX_DESTRUCT(&contributors);
    return n_contributors;
}
