/*
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/**
 * @file
 *
 * Internal-only rml interface for interacting with radix tree nodes
 */

#ifndef PRTE_RML_RADIX_H_
#define PRTE_RML_RADIX_H_

#include "math.h"
#include "constants.h"

#include "src/rml/rml.h"

#define RADIX_SUBTREE_FOREACH(root, child_rank) \
    for(                                        \
        child_rank = root.rank;                 \
        child_rank < prte_rml_base.n_dmns;      \
        child_rank += root.width                \
    )

#define RADIX_CHILD_FOREACH(root, child)    \
    for(                                    \
        child = radix_child(&root, 0);      \
        PMIX_RANK_INVALID != child.rank;    \
        child = radix_right_sibling(&child) \
    )

typedef prte_rml_routed_tree_node_t radix_node_t;

/* Obtain a radix node configured for this rank */
static radix_node_t radix_node(const pmix_rank_t rank);

/* As radix_node, but in a tree of the given radix rather than the routing
 * tree's.  There is more than one radix tree over the daemons - see the radix
 * member of prte_rml_routed_tree_node_t. */
static radix_node_t radix_node_in(const pmix_rank_t rank, const pmix_rank_t radix);

/**
 * Raise the node's rank up the tree, to represent its parent
 *
 * No change if the node's rank is 0
 */
static void radix_to_parent(radix_node_t* node);

/* As radix_to_parent, but return a new node instead of updating in place */
static radix_node_t radix_parent(const radix_node_t* node);

/**
 * Get the nth child of this node, where subsequent children have a higher rank
 *
 * Returned node's rank may be PMIX_RANK_INVALID, indicating no such child
 */
static radix_node_t radix_child(const radix_node_t* node, pmix_rank_t n);

/**
 * Given the nth child of a node, get the n+1th child
 *
 * If the returned node's rank is PMIX_RANK_INVALID, no such sibling
 */
static radix_node_t radix_right_sibling(const radix_node_t* node);

/**
 * Raise/lower the node to a given depth in the tree.
 *
 * Fails if depth > this node's base_rank's depth
 *  (meaning rank will be PMIX_RANK_INVALID)
 */
static void radix_to_depth(radix_node_t* node, const pmix_rank_t depth);
static radix_node_t radix_at_depth(
    const radix_node_t* node, const pmix_rank_t depth
);

/* Returns node to base_rank after a depth change */
static void radix_to_base(radix_node_t* node);

/**
 * The daemon holding a slot of the tree: the lowest living rank in the slot's
 * subtree that is above `above`, the rank holding the slot's parent.  Pass
 * PMIX_RANK_INVALID as `above` for the root.
 *
 * One rule answers for every slot, live or dead.  A parent holds the lowest
 * living rank of a subtree this one is part of, so every daemon standing
 * higher up has a lower rank than any left to stand here, and comparing with
 * the parent's holder alone is enough to pass over all of them.
 *
 * PMIX_RANK_INVALID if there is no such daemon, in which case every slot below
 * this one is empty too.
 */
static pmix_rank_t radix_slot_holder(const radix_node_t* slot,
                                     pmix_rank_t above);

/* Returns true if root is a direct ancestor of rank */
static bool radix_subtree_contains(
    const radix_node_t* root, const pmix_rank_t rank
);

/**
 * Returns index of node's child subtrees that contains n, or PMIX_RANK_INVALID
 */
static pmix_rank_t radix_subtree_index(
    const radix_node_t* node, const pmix_rank_t n
);

/* Debug helper */
__prte_attribute_unused__
static bool radix_node_is_valid(const radix_node_t* node){
    if(node->base >= (pmix_rank_t) prte_rml_base.n_dmns) return false;

    bool rank_invalid = false;
    rank_invalid  = node->rank >= prte_rml_base.n_dmns;
    rank_invalid |= node->rank > node->base;
    rank_invalid |= node->rank >= node->count;
    if(rank_invalid) return false;

    if(node->depth > prte_rml_base.n_dmns) return false;
    if(node->width == 0) return false;
    if(node->count == 0) return false;
    if(node->count/node->radix > prte_rml_base.n_dmns) return false;
    if(node->count < node->width) return false;

    pmix_rank_t layer_offset = node->count - node->width;
    pmix_rank_t exp_rank =
        (node->base - layer_offset)%node->width + layer_offset;
    if(node->rank != exp_rank) return false;

    pmix_rank_t exp_count =
        (node->width*node->radix-1)/(node->radix-1);
    if(node->count != exp_count) return false;

    pmix_rank_t depth = node->depth;
    pmix_rank_t width = node->width;
    while(width >= (pmix_rank_t) node->radix && depth > 0){
        if(width % node->radix != 0) return false;
        width = width / node->radix;
        depth--;
    }
    if(depth != 0 || width != 1) return false;

    return true;
}

/* Helper: update rank based on base_rank and current depth/width/count */
static inline void radix_update_rank(radix_node_t* node){
    node->rank = PMIX_RANK_INVALID;
    if(node->base >= prte_rml_base.n_dmns) return;
    if(node->width == 0 || node->count < node->width) return;

    pmix_rank_t layer_offset = node->count - node->width;
    if(node->base < layer_offset) return;

    node->rank = (node->base - layer_offset)%node->width + layer_offset;
    if(node->rank > node->base) node->rank = PMIX_RANK_INVALID;
}

/* Helper: increment depth and update width/count without changing rank */
static inline void radix_incr_depth(radix_node_t* node){
    if(node->depth > prte_rml_base.n_dmns+1 ||
        node->width/node->radix > prte_rml_base.n_dmns
    ) {
        // Avoid overflows leading to undefined behaviour
        node->depth = PMIX_RANK_INVALID;
        node->width = PMIX_RANK_INVALID;
        node->count = PMIX_RANK_INVALID;
    }
    node->depth++;
    node->width *= node->radix;
    node->count += node->width;
}
/* Helper: decrement depth and update width/count without changing rank */
static inline void radix_decr_depth(radix_node_t* node){
    if(node->depth == 0 || !PMIX_RANK_IS_VALID(node->depth)){
        // Avoid underflows leading to undefined behaviour
        node->depth = PMIX_RANK_INVALID;
        node->width = PMIX_RANK_INVALID;
        node->count = PMIX_RANK_INVALID;
    }
    node->depth--;
    node->count -= node->width;
    node->width /= node->radix;
}

__prte_attribute_unused__
/* Build a node in a tree of the given radix.  Every other operation here
 * derives from an existing node and copies it, so the radix travels with the
 * node and this is the only place a tree is chosen. */
static radix_node_t radix_node_in(const pmix_rank_t rank, const pmix_rank_t radix){
    radix_node_t node = {.base = rank, .radix = radix};
    radix_to_base(&node);
    return node;
}

/* ...and in the routing tree, which is what almost every caller wants. */
__prte_attribute_unused__
static radix_node_t radix_node(const pmix_rank_t rank){
    return radix_node_in(rank, (pmix_rank_t) prte_rml_base.radix);
}

static void radix_to_parent(radix_node_t* node){
    radix_decr_depth(node);
    radix_update_rank(node);
}
__prte_attribute_unused__
static radix_node_t radix_parent(const radix_node_t* node){
    radix_node_t parent = *node;
    radix_to_parent(&parent);
    parent.base = parent.rank;
    return parent;
}

__prte_attribute_unused__
static radix_node_t radix_child(const radix_node_t* node, pmix_rank_t idx){
    radix_node_t child = *node;
    radix_incr_depth(&child);
    if(idx >= (pmix_rank_t) node->radix) child.rank = PMIX_RANK_INVALID;
    if(node->rank >= prte_rml_base.n_dmns){
        child.base = PMIX_RANK_INVALID;
    } else {
        child.base = node->rank + node->width * (idx+1);
    }
    radix_update_rank(&child);
    return child;
}

__prte_attribute_unused__
static radix_node_t radix_right_sibling(const radix_node_t* node){
    radix_node_t sibling = *node;
    if(node->rank >= prte_rml_base.n_dmns){
        sibling.base = PMIX_RANK_INVALID;
    } else {
        sibling.base = node->rank + node->width/node->radix;
        if(sibling.base >= node->count) sibling.base = PMIX_RANK_INVALID;
    }
    radix_update_rank(&sibling);
    return sibling;
}

static void radix_to_depth(radix_node_t* node, const pmix_rank_t depth){
    double width = pow(node->radix, depth);
    double count = (width*node->radix-1)/(node->radix-1);
    if(count/node->radix > prte_rml_base.n_dmns){
        node->rank  = PMIX_RANK_INVALID;
        node->depth = PMIX_RANK_INVALID;
        node->width = PMIX_RANK_INVALID;
        node->count = PMIX_RANK_INVALID;
        return;
    }

    node->depth = depth;
    node->width = width;
    node->count = count;
    radix_update_rank(node);
}

__prte_attribute_unused__
static radix_node_t radix_at_depth(
    const radix_node_t* node, const pmix_rank_t depth
) {
    radix_node_t ret = *node;
    radix_to_depth(&ret, depth);
    return ret;
}

static void radix_to_base(radix_node_t* node){
    if(node->base >= prte_rml_base.n_dmns){
        node->base = node->rank = PMIX_RANK_INVALID;
        return;
    }

    double radix = node->radix;
    node->depth = log(node->base*(radix-1) + 1) / log(radix);
    node->width = pow(node->radix, node->depth);
    node->count = (node->width*node->radix-1)/(node->radix-1);

    // Floating point logic and integer truncation could mean we're slightly off
    // with our chosen depth
    while(node->count <= node->base) radix_incr_depth(node);
    while(node->count-node->width > node->base) radix_decr_depth(node);
    node->rank = node->base;
}

__prte_attribute_unused__
static pmix_rank_t radix_slot_holder(const radix_node_t* slot,
                                     pmix_rank_t above){
    // wide enough that stepping past the last daemon cannot wrap
    uint64_t rank = slot->rank;

    if(PMIX_RANK_INVALID != above && above >= slot->rank){
        // the first rank of this subtree past `above`
        rank += ((uint64_t)(above - slot->rank)/slot->width + 1)*slot->width;
    }
    for(; rank < prte_rml_base.n_dmns; rank += slot->width){
        if(!pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, (int) rank)){
            return (pmix_rank_t) rank;
        }
    }
    return PMIX_RANK_INVALID;
}

static bool radix_subtree_contains(
    const radix_node_t* root, const pmix_rank_t rank
) {
    if(rank >= prte_rml_base.n_dmns) return false;
    if(rank < root->rank) return false;
    pmix_rank_t layer_offset = root->count - root->width;
    return root->rank == (rank-layer_offset)%root->width + layer_offset;
}

__prte_attribute_unused__
static pmix_rank_t radix_subtree_index(
    const radix_node_t* node, const pmix_rank_t n
) {
    if(n == node->rank || !radix_subtree_contains(node, n)){
        return PMIX_RANK_INVALID;
    }
    pmix_rank_t child_width = node->width*node->radix;
    // Return simplified from:
    // child_rank = (n - node->count)%child_width + node->count
    // child_index = ( child_rank - node->count ) / node->width
    return ((n - node->count)%child_width) / node->width;
}

#endif
