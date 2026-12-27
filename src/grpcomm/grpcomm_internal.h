/* -*- C -*-
 *
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2014-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */
#ifndef PRTE_GRPCOMM_INTERNAL_H
#define PRTE_GRPCOMM_INTERNAL_H

#include "prte_config.h"

#include "src/class/pmix_bitmap.h"
#include "src/class/pmix_hash_table.h"

#include "src/grpcomm/grpcomm.h"

BEGIN_C_DECLS

/* Which tree a broadcast travels.
 *
 * There is more than one: the routing tree, at a high radix, which everything
 * has always used; and the release tree, at a low one, which a collective's
 * fan-out will use because the two want opposite radices - fanout is free on
 * the way up a rollup and is the entire cost on the way down a release. See
 * docs/plans/scalable_collectives/two-radix-release.rst.
 *
 * The topology is part of a broadcast's identity, not a routing hint. Two
 * trees cannot share reliability accounting: a completion count is a
 * statement about one tree's shape, and acks rolled up tree A say nothing
 * about coverage of a message that travelled tree B. So each topology gets
 * its own op-id sequence, its own completion state, and its own idea of who
 * its parent and children are - and a message names which it belongs to.
 *
 * Keep PRTE_GRPCOMM_TOPO_ROUTING at zero: it is the value a zeroed structure
 * or an unstamped message lands on, and it is the one that has always been
 * meant. */
typedef enum {
    PRTE_GRPCOMM_TOPO_ROUTING = 0,
    PRTE_GRPCOMM_TOPO_RELEASE,
    PRTE_GRPCOMM_TOPO_COUNT
} prte_grpcomm_topology_t;

/* The per-tree reliability state.  One of these per topology: the sequence is
 * what orders ops within a tree, and two trees ordering against one counter
 * would have each raising out-of-order on the other's traffic. */
typedef struct {
    // ID of the last known completed (in our subtree) operation
    size_t op_id_completed;
    // op_id_completed when we were last promoted
    // (our subtree grew, so we can't assume completion in our new subtree)
    size_t op_id_completed_at_promotion;
    // ID of the last known initiated operation
    size_t op_id_inited;
} prte_grpcomm_tree_state_t;

/* Tracks ongoing xcast operations to ensure all messages are delivered exactly
 * once to all daemons even in the presence of daemon failures */
typedef struct {
    pmix_object_t super;
    // list of ongoing operations, defined in grpcomm_xcast.c
    pmix_list_t ops;
    // FIFO of completion callbacks for master-originated broadcasts awaiting
    // relay back to the master (see grpcomm_xcast.c)
    pmix_list_t pending_completions;
    // reliability state, one set per tree
    prte_grpcomm_tree_state_t tree[PRTE_GRPCOMM_TOPO_COUNT];
} prte_grpcomm_xcast_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_grpcomm_xcast_t);

/*
 * grpcomm's own global state.  This was two structs - the MCA framework's
 * "base" and the component's own - until grpcomm stopped being a framework;
 * they were always one thing.
 */
typedef struct {
    // verbosity stream, from the grpcomm_base_verbose MCA parameter (the
    // parameter keeps its old name so existing debug recipes still work)
    int output;
    // The group context-id pool.  A construct asking for
    // PMIX_GROUP_ASSIGN_CONTEXT_ID gets this value, and it *decrements* -
    // it counts down from UINT32_MAX so DVM-assigned context ids cannot
    // collide with ids assigned from the bottom of the range elsewhere.
    uint32_t context_id;
    prte_grpcomm_xcast_t xcast_ops;
    // track ongoing fence operations - list of prte_grpcomm_fence_t
    pmix_list_t fence_ops;
    // track ongoiong group operations - list of prte_grpcomm_group_t
    pmix_list_t group_ops;
    // How many group operations of each (groupID, op) this daemon has
    // released - list of prte_grpcomm_group_memo_t, capped at
    // PRTE_GRPCOMM_GROUP_MEMO_MAX. A contribution can arrive after the
    // release that retired its tracker has already been processed here;
    // without this, get_tracker() would take it as the first contribution to
    // a brand-new operation and build a tracker that nothing will ever
    // complete or delete.
    //
    // This was a boolean memo of "already released", forgotten again when a
    // local client started another operation of the same name. That could
    // not work, for the reason the fence commentary gives for not copying it
    // (see grpcomm_fence.c): a daemon relaying for its subtree has no local
    // client to do the forgetting. And a group rollup routinely has such
    // daemons - get_tracker() says so itself, in the comment on testing
    // whether this daemon is among the participants at all. On one of those
    // the entry was never dropped, so every contribution to the NEXT
    // operation of that name was discarded, which hangs it. So this counts
    // releases, like the fence's, and the number rides the wire in the
    // signature.
    pmix_list_t completed_group_ops;
    // The highest count dropped from completed_group_ops to keep it within
    // its cap, 0 if none has been. See prte_grpcomm_group_gen_record().
    uint32_t group_gen_floor;
    // How many fences over each signature this daemon has released - list of
    // prte_grpcomm_fence_memo_t, each kept until a job in its signature ends
    // (prte_grpcomm_fence_gen_purge). This is what tells a straggler from the next round: a fence signature is
    // only its participant list, so without a per-round number on the wire a
    // contribution that outlived the release which ended its fence is
    // indistinguishable from the first contribution to the next fence over
    // the same procs. Unlike completed_group_ops this is a counter rather
    // than a memo of "already done", because a fence has no local client
    // whose arrival could forget the entry - see the commentary in
    // grpcomm_fence.c.
    pmix_list_t fence_generations;
    // The groups the controller has formed and not yet seen destructed -
    // list of prte_grpcomm_live_group_t, kept on the master alone, which
    // completes every construct and destruct. What the daemons hold
    // (prte_pmix_server_globals.groups) cannot serve: a release reaches
    // only the daemons taking part, so the master learns only of groups it
    // hosts a member of, and it learns of a destruct only when its own copy
    // of the release is processed - after the daemons it forwarded it to
    // may already have started the next construct of that ID. See
    // prte_grpcomm_group_id_taken().
    pmix_list_t live_groups;
    // The processes of survivable jobs (PRTE_JOB_RECOVERABLE or
    // PRTE_JOB_CONTINUOUS) known to have terminated - one
    // prte_grpcomm_departed_t per job. A daemon learns of its own
    // children's terminations and of everything its subtree reports up the
    // routing tree (PRTE_RML_TAG_FENCE_DEPARTED), so the master learns of
    // all of them. A fence's rollup consults it so that a subtree whose
    // participants have all departed is not waited for: a daemon whose
    // processes of a job are gone has no PMIx server left to contribute for
    // them. Empty in a DVM where nothing has died, and then costs nothing.
    // See grpcomm_departed.c.
    pmix_list_t departed;
    // The collective recovery epoch for this daemon. A daemon failure
    // invalidates every in-flight rollup, because how many contributions each
    // daemon expects is derived from the routing tree. Recovery is a
    // simultaneous restart across the DVM, and this counter is what tells one
    // round from the next, so a contribution still in flight from before the
    // failure can be recognized as stale. Shared by fence and group: one
    // failure, one restart, one epoch.
    uint32_t recovery_epoch;
    // Measure and report how long the collectives spend in the operations
    // worth timing - today, the deflate an xcast performs on its payload.
    // Off by default: it is a measurement aid, not production instrumentation,
    // and the clock reads it needs sit directly in the broadcast path.
    // Set with the grpcomm_enable_timing MCA parameter.
    bool enable_timing;
    // Fault injection: hold this daemon's own fence contribution back by
    // delay_ms before sending it, on the daemon whose vpid is delay_vpid.
    //
    // This exists to make a race reachable that no test can otherwise
    // provoke: abort_fence_op() ends a fence while contributions are still
    // climbing the tree, and what arrives afterwards must be recognized as
    // belonging to a round that is over rather than absorbed into the next
    // one. Without a way to hold a contribution back, the window is a timing
    // accident nobody can arrange.
    //
    // It ships, and is deliberately not compiled out of an optimized build:
    // a race hook that only exists under PRTE_ENABLE_DEBUG cannot be used to
    // reproduce a race on the build that shows it. Off unless asked for -
    // delay_ms 0 costs one compare per fence.
    int fence_delay_ms;
    int fence_delay_vpid;
    // Fault injection, the other half: hold this daemon's own *processing* of
    // a fence release back, without holding up the forward to its children.
    //
    // That is the shape of the one window the round number has to cover and
    // grpcomm_fence_delay_ms cannot reach. xcast forwards a release before
    // processing it, so a child is released while its parent still has the
    // previous round open; the child's clients start the next round and their
    // contribution arrives at a parent that has not caught up. Delaying the
    // parent's processing widens that gap from microseconds to whatever is
    // asked for, which is what makes it testable at all.
    //
    // Ships for the same reason its sibling does.
    int release_delay_ms;
    int release_delay_vpid;
    // The same pair again, for the group collective.
    //
    // Separate knobs rather than shared ones because the two collectives are
    // delayed at different places and a test wants to hold one back without
    // disturbing the other - a group construct's rollup runs over its own
    // participating daemons, and a DVM-wide fence delay would stall
    // everything else those daemons are doing at the same time.
    //
    // The windows they open are the group equivalents of the fence's. The
    // contribution delay puts a contribution on the wire for an operation
    // that abort_group_op() has already ended, which is the straggler the
    // generation has to recognize. The release delay holds this daemon's own
    // processing back while its children get theirs on time, so a
    // contribution to the NEXT operation of a reused group ID arrives while
    // this daemon still has the previous one open - the window that the
    // boolean memo got wrong, and the reason the memo became a counter.
    //
    // Ship for the same reason the fence's do: a race hook that only exists
    // under PRTE_ENABLE_DEBUG cannot reproduce a race on the build that
    // shows it. Off unless asked for - delay_ms 0 costs one compare.
    int group_delay_ms;
    int group_delay_vpid;
    int group_release_delay_ms;
    int group_release_delay_vpid;
    // Fault injection, the third: hold this daemon's *forward* of a broadcast
    // back, so the op stays in flight on the tree for as long as is asked
    // for.
    //
    // Its two siblings both act on a release that has already been forwarded,
    // which is the right shape for the round-number window and the wrong one
    // for the fault path: repairing a tree only means anything while an op is
    // still travelling it, and on eight daemons a release is over in
    // microseconds. Widening that to seconds is what makes it possible to
    // kill a daemon in the middle of a broadcast on purpose rather than by
    // luck.
    //
    // Deliberately confined to the trees that are NOT the routing tree. The
    // routing tree carries the daemon command channel - the halt, the wireup,
    // the launch - and a knob that stalls those does not inject a fault, it
    // wedges the DVM, which is a different experiment and a worse one.
    //
    // Ships for the same reason its siblings do.
    int xcast_delay_ms;
    int xcast_delay_vpid;
    // Did this daemon join a DVM that had already been running collectives?
    //
    // It decides what "I have no round number for this signature" means, and
    // the two readings are opposites. For a daemon present from the start it
    // means round 0 has not happened yet, so it stamps 0 and the counter
    // bootstraps. For one added by a grow it means the round is genuinely
    // unknown - every daemon that has been present is at some k, and a 0 from
    // this one would be read as ancient and dropped, hanging the fence.
    //
    // Told, not derived, because only the master can tell the two apart; and
    // told as a *flag* rather than as a count, because a count would be stale
    // by the time it arrived - the master goes on answering fences while the
    // grow completes. A flag cannot go stale: it stays true exactly as long
    // as it is true, and stops mattering the moment this daemon sees its
    // first release for a signature and learns that signature's real number.
    //
    // Set from the first wireup this daemon receives and never revised: a
    // later wireup describes a DVM this daemon is already part of.
    bool joined_late;
    bool joined_late_known;
    // Send a fence's release down the low-radix tree rather than the routing
    // tree. On by default; turning it off restores the single-tree behaviour
    // exactly - see "Turning the release onto its own tree" in AGENTS.md.
    bool low_radix_release;
} prte_grpcomm_globals_t;

#define PRTE_GRPCOMM_GROUP_MEMO_MAX 1024

/* "No round number is known here", for groups. Distinct from generation 0,
 * which is a real round: a daemon grown into a running DVM has released none
 * of the operations everyone else has counted, and a 0 from it would be read
 * as long since released and its contribution dropped. The fence twin is
 * PRTE_GRPCOMM_FENCE_GEN_UNKNOWN, and the two are deliberately the same
 * value - they answer the same question about the same daemon. */
#define PRTE_GRPCOMM_GROUP_GEN_UNKNOWN UINT32_MAX

/* "No round number is known here." Distinct from generation 0, which is a
 * real round: a daemon that has never taken part in a fence over a signature
 * must be able to say so, because 0 would be read as a round already long
 * released and its contribution dropped. */
#define PRTE_GRPCOMM_FENCE_GEN_UNKNOWN UINT32_MAX

/* Whose contribution a tracker is being looked up for, where it is not a child
 * subtree's slot: our own participants', or nobody's in particular.  A round
 * that has the contribution already is not the one it belongs to, which is how
 * a daemon that does not know a round's number tells it from the next. */
#define PRTE_GRPCOMM_FROM_SELF (-1)
#define PRTE_GRPCOMM_FROM_ANY  (-2)

/* The step a tree rollup runs at.  A rollup has exactly one - every
 * participant contributes once and one release ends it - so this is the only
 * value in use today.  A dissemination exchange numbers its steps from here
 * and stamps them on the wire; see the tracker identity commentary below. */
#define PRTE_GRPCOMM_FENCE_STEP_ROLLUP 0

/* What this daemon remembers about a (groupID, op) once that operation is
 * over: the number of the NEXT operation of that name and type, one past the
 * last generation released here. It has to outlive the tracker, because the
 * whole point is to recognize something that arrives after the tracker is
 * gone. The fence twin is prte_grpcomm_fence_memo_t. */
typedef struct {
    pmix_list_item_t super;
    char *groupID;
    pmix_group_operation_t op;
    uint32_t next_generation;
} prte_grpcomm_group_memo_t;
PMIX_CLASS_DECLARATION(prte_grpcomm_group_memo_t);

/* The terminated processes of one survivable job - see
 * prte_grpcomm_globals.departed */
typedef struct {
    pmix_list_item_t super;
    pmix_nspace_t nspace;
    pmix_bitmap_t ranks;
} prte_grpcomm_departed_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_grpcomm_departed_t);

/* Record that these processes of nspace have terminated, without telling
 * anyone. Returns how many were not already recorded, and copies their
 * ranks into fresh (which must hold nranks) when it is non-NULL. Exported
 * so the unit test can stand a departed set up by hand. */
PRTE_EXPORT size_t prte_grpcomm_departed_add(const pmix_nspace_t nspace,
                                             const pmix_rank_t *ranks, size_t nranks,
                                             pmix_rank_t *fresh);

/* Take these processes of nspace off the departed set, without telling
 * anyone. Returns how many were on it, copying their ranks into cleared
 * (which must hold nranks) when it is non-NULL. Exported for the unit test. */
PRTE_EXPORT size_t prte_grpcomm_departed_remove(const pmix_nspace_t nspace,
                                                const pmix_rank_t *ranks, size_t nranks,
                                                pmix_rank_t *cleared);

/* Has this process been recorded as departed? */
PRTE_EXPORT bool prte_grpcomm_departed_has(const pmix_nspace_t nspace, pmix_rank_t rank);

/* Has any process of this namespace been recorded as departed? */
PRTE_EXPORT bool prte_grpcomm_departed_any(const pmix_nspace_t nspace);

/* Departure notices from our children */
PRTE_EXPORT void prte_grpcomm_departed_recv(int status, pmix_proc_t *sender,
                                            pmix_data_buffer_t *buffer,
                                            prte_rml_tag_t tag, void *cbdata);

/* Rebuild the departed set after a recovery: keep only the departures of
 * processes we host, and report those to our (possibly new) parent - see
 * grpcomm_departed.c for why topping it up is not enough. Exported for the
 * unit test. */
PRTE_EXPORT void prte_grpcomm_departed_resend(void);

/* Re-test every fence in flight against the departed set, which has just
 * grown. Exported so the unit test can drive it. */
PRTE_EXPORT void prte_grpcomm_fence_departed_recheck(void);

/* A group the controller formed - see prte_grpcomm_globals.live_groups */
typedef struct {
    pmix_list_item_t super;
    char *groupID;
    pmix_proc_t *members;
    size_t nmembers;
} prte_grpcomm_live_group_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_grpcomm_live_group_t);

/* Was this process hosted by a daemon that has since failed? A wildcard rank
 * names a whole namespace rather than one process and so is never answered
 * here - use prte_grpcomm_procs_lost() for a set that may contain one.
 * Exported so the unit test can drive it against a synthetic failed set. */
PRTE_EXPORT bool prte_grpcomm_proc_departed(const pmix_proc_t *proc);

/* Is this group ID one a construct may not take? It is when it names a job
 * this DVM knows - a group ID must never be a namespace - or a group the
 * controller formed and has not seen destructed, while any of its members'
 * jobs still runs. A group whose jobs have all ended is not held against
 * its ID: a program that never destructs its group can be run again. The
 * controller asks this when a construct completes, the one place that sees
 * every participant. Master only, as live_groups is. */
PRTE_EXPORT bool prte_grpcomm_group_id_taken(const char *grpid);

/* The controller formed a group of these members (master only). Groups
 * whose jobs have all ended are let go first, and any earlier one of this
 * ID with them */
PRTE_EXPORT void prte_grpcomm_group_formed(const char *grpid, const pmix_proc_t *members,
                                           size_t nmembers);

/* The controller completed a destruct of this ID (master only) */
PRTE_EXPORT void prte_grpcomm_group_ended(const char *grpid);

/* Do two lists name the same procs? Order and repeats do not matter, and a
 * namespace's wildcard rank stands for every proc of that job, so it
 * matches a list of each of them - the comparison the PMIx server makes
 * between two local calls of one group ID (grp_lists_match). Exported for
 * the unit test. */
PRTE_EXPORT bool prte_grpcomm_same_members(const pmix_proc_t *a, size_t na,
                                           const pmix_proc_t *b, size_t nb);

/* Who took part in a collective that ran out of time.
 *
 * A PMIx server hands an operation up with a success status only once every
 * local member has called, so then there is nothing to say. Only one handed
 * up timed out - its own timer, or the controller's expiry - is partial, and
 * then its PMIX_LOCAL_PARTICIPANTS names the local procs that had called, a
 * namespace all of whose procs on that node had given once as
 * PMIX_RANK_LOCAL_PEERS. A daemon packs that list, with its own rank so the
 * controller knows which node "local" was, into a blob; the blobs travel up
 * the tree unopened, and only the controller reads them. Ordinary operations
 * carry none, which keeps this off the fence's hot path.
 *
 * Hence the controller's rule: a member did not take part if, and only if,
 * its daemon sent a blob and the blob does not name it. */

/* The blob for this daemon from an upcall's directives. bo is left empty
 * unless the local status is PMIX_ERR_TIMEOUT - or the call is a bootstrap
 * leader's or a follower's (solo), each one proc, which the controller
 * counts by who it is, or a construct's that lost a member, which the
 * controller has to leave out; *known is false when a blob was wanted and the
 * server sent no list. */
PRTE_EXPORT pmix_status_t prte_grpcomm_participant_blob(const pmix_info_t *dirs, size_t ndirs,
                                                        bool solo, pmix_byte_object_t *bo,
                                                        bool *known);

/* An index of a proc array, for asking which entry PMIX_CHECK_PROCID
 * matches first without comparing against every one.
 *
 * Membership lists are merged and deduplicated under PMIX_CHECK_PROCID's
 * rules - an empty namespace matches any namespace, and a WILDCARD rank any
 * rank - and an entry matched by a WILDCARD is widened to one. Searching the
 * array end to end for each proc made a merge quadratic in the members,
 * which a bootstrap of N leaders pays N times over. The index answers the
 * same question - the lowest index matched - from four lookups: see
 * prte_grpcomm_procidx_find(). It indexes entries in array order, as they
 * are added, and must be told of every entry widened to WILDCARD. */
typedef struct {
    pmix_object_t super;
    pmix_hash_table_t exact;   // {nspace, rank}: 1 + the first entry with both
    pmix_hash_table_t byns;    // {nspace}: 1 + the first entry with it
    pmix_hash_table_t byrank;  // rank: 1 + the first entry with it
    size_t firstwild;          // 1 + the first entry ranked WILDCARD, or 0
    size_t n;                  // entries indexed
} prte_grpcomm_procidx_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_grpcomm_procidx_t);

/* index p as entry idx->n of the array */
PRTE_EXPORT pmix_status_t prte_grpcomm_procidx_add(prte_grpcomm_procidx_t *idx,
                                                   const pmix_proc_t *p);
/* 1 + the lowest index of an entry PMIX_CHECK_PROCID(entry, p) holds for,
 * or 0 if none */
PRTE_EXPORT size_t prte_grpcomm_procidx_find(prte_grpcomm_procidx_t *idx, const pmix_proc_t *p);
/* entry i, whose name is e, has just been ranked WILDCARD */
PRTE_EXPORT void prte_grpcomm_procidx_widen(prte_grpcomm_procidx_t *idx, const pmix_proc_t *e,
                                            size_t i);
/* Merge in[] into the array *have of *nhave procs, as a group's membership
 * is merged: a proc already matched is not added again, an entry an
 * incoming WILDCARD matches is widened to WILDCARD, and the rest are
 * appended in order. *idxp indexes *have, and is made from it if NULL. The
 * procs of in[] are matched against *have as it stood, not against one
 * another. */
PRTE_EXPORT pmix_status_t prte_grpcomm_merge_procs(pmix_proc_t **have, size_t *nhave,
                                                   prte_grpcomm_procidx_t **idxp,
                                                   const pmix_proc_t *in, size_t nin);

/* The procs the blob of a solo call names - the caller frees *procs. There
 * is one, and where it is its job's only proc on its node the PMIx server
 * gives it as PMIX_RANK_LOCAL_PEERS, as it does any job all of whose procs
 * there took part. That says who it is only along with the node, so it is
 * given its own rank here: two such callers on two nodes are not one. None
 * are returned if that cannot be told. */
PRTE_EXPORT pmix_status_t prte_grpcomm_blob_procs(const pmix_byte_object_t *bo,
                                                  pmix_proc_t **procs, size_t *nprocs);

/* A fence carries its participant blobs in its directives, under this key,
 * as one byte object holding [known][count][blobs]: its payload is the rest
 * of the message, so nothing can follow it. */
#define PRTE_GRPCOMM_PARTICIPANTS "prte.coll.parts"

/* Pack known and the blobs into one byte object, and merge one back into a
 * tracker's blobs - a byte object that cannot be read leaves who took part
 * unknown. */
PRTE_EXPORT pmix_status_t prte_grpcomm_parts_to_bo(bool known, pmix_data_buffer_t *blobs,
                                                   size_t nblobs, pmix_byte_object_t *bo);
PRTE_EXPORT void prte_grpcomm_parts_merge(const pmix_value_t *val, pmix_data_buffer_t *blobs,
                                          size_t *nblobs, bool *unknown);

/* A blob for this daemon naming nobody - a daemon whose PMIx server held
 * no part of an operation that ran out of time. */
PRTE_EXPORT pmix_status_t prte_grpcomm_empty_participant_blob(pmix_byte_object_t *bo);

/* The members - the procs a collective names, a namespace's wildcard
 * standing for its procs, and any added members - that were alive, run under
 * a daemon that sent one of the nblobs blobs packed one after another in
 * blobs, and are not named in it.
 * *out is NULL and *nout 0 when every live member took part; the caller
 * frees *out. Exported for the unit test. */
PRTE_EXPORT pmix_status_t prte_grpcomm_nonparticipants(const pmix_proc_t *members, size_t nmembers,
                                                       const pmix_proc_t *added, size_t nadded,
                                                       pmix_data_buffer_t *blobs, size_t nblobs,
                                                       pmix_proc_t **out, size_t *nout);
/* The members lost before they took part, from the blobs of daemons whose
 * PMIx server reported a loss (PMIX_ERR_LOST_CONNECTION): each such daemon's
 * members, less those its blob names. The caller frees *out. */
PRTE_EXPORT pmix_status_t prte_grpcomm_lost_members(const pmix_proc_t *members, size_t nmembers,
                                                    pmix_data_buffer_t *blobs, size_t nblobs,
                                                    pmix_proc_t **out, size_t *nout);

/* "ns:r, ns:r, ... and N more", naming at most max of them, for a message;
 * the caller frees it */
PRTE_EXPORT char *prte_grpcomm_procs_string(const pmix_proc_t *procs, size_t nprocs, size_t max);

/* Does the controller hold a live group of this ID whose members are not
 * these? A destruct must name the group's own members. */
PRTE_EXPORT bool prte_grpcomm_group_members_differ(const char *grpid,
                                                   const pmix_proc_t *members,
                                                   size_t nmembers);

/* Did this set of participants lose anyone to a failed daemon? Unlike the
 * single-process test, a wildcard entry is expanded through the job map, so
 * a collective whose membership is written as a whole namespace is answered
 * correctly. */
PRTE_EXPORT bool prte_grpcomm_procs_lost(const pmix_proc_t *procs, size_t nprocs);

/* Advance the recovery epoch and restart every in-flight collective at it.
 * Idempotent: an epoch at or below the current one does nothing. */
PRTE_EXPORT void prte_grpcomm_advance_epoch(uint32_t to);

/* Per-collective halves of the restart, called only by the above. */
void prte_grpcomm_group_restart(void);
void prte_grpcomm_fence_restart(void);

PRTE_EXPORT extern prte_grpcomm_globals_t prte_grpcomm_globals;

/* Broadcast on a named tree. prte_grpcomm_xcast_nb is this with the routing
 * tree, which is what almost every caller wants. */
PRTE_EXPORT
int prte_grpcomm_xcast_topo(prte_rml_tag_t tag, pmix_data_buffer_t *msg,
                            prte_grpcomm_topology_t topology,
                            prte_grpcomm_xcast_complete_fn_t cbfunc,
                            void *cbdata);

/* How a completed collective is released to every daemon that took part.
 * Today that is always a broadcast of the gathered result, because fence and
 * group both roll up to the controller and only the controller has the
 * answer.  It is indirected because that is precisely the part a different
 * release changes - an allgather would leave every daemon already holding
 * the result, with nothing to release - and because it is the only way the
 * unit test can see the release a controller would emit without standing up
 * an RML.  Production code sets this once, at startup, and never again.
 *
 * It is the one seam every collective's release goes through - two sites in
 * the fence, two in the group. Putting the tree choice here rather than at
 * each of them is what stops the two collectives drifting into different
 * methods for the same job. */
typedef int (*prte_grpcomm_release_bcast_fn_t)(prte_rml_tag_t tag, pmix_data_buffer_t *msg);
PRTE_EXPORT extern prte_grpcomm_release_bcast_fn_t prte_grpcomm_release_bcast;

/* Whether a message reached its tag as a broadcast: xcast delivers each one
 * to the tag as a message from the receiving daemon itself, and only the
 * master's broadcast reaches the tags that take nothing else - the
 * collective releases and the expiry orders (see relay_permitted() in
 * grpcomm_xcast.c).  No daemon sends to those tags directly. */
static inline bool prte_grpcomm_from_broadcast(const pmix_proc_t *sender)
{
    return PMIX_CHECK_PROCID_STRICT(sender, PRTE_PROC_MY_NAME);
}

/* Whether `proc` is a daemon of this DVM that has not failed: of the DVM's
 * namespace exactly, holding a proc in the daemon job, and not in
 * failed_dmns.  Asked on the master of what a daemon asks of it. */
PRTE_EXPORT bool prte_grpcomm_live_daemon(const pmix_proc_t *proc);

/* The two kinds of expiry message, for a fence and a group alike: a daemon
 * whose participant's deadline passed asks the master, and the master orders
 * every daemon by broadcast. */
#define PRTE_GRPCOMM_EXPIRE_REQUEST 0
#define PRTE_GRPCOMM_EXPIRE_ORDER   1
/* a daemon asking the master to end an operation in flight because a job
 * taking part in it has ended - see "A job that ends" in AGENTS.md */
#define PRTE_GRPCOMM_ENDED_REQUEST  2

/* Has this job ended, as far as this daemon has been told? False for one it
 * has never heard of - except on the master, which has heard of every one. */
PRTE_EXPORT bool prte_grpcomm_job_ended(const pmix_nspace_t nspace);

/* Has the job of any of these procs ended, or of every one? Adds to what the
 * two flags say already, so that several lists can be asked about as one:
 * start with *any false and *all true. */
PRTE_EXPORT void prte_grpcomm_procs_ended(const pmix_proc_t *procs, size_t nprocs,
                                          bool *any, bool *all);

/* is one of these procs in this job? */
PRTE_EXPORT bool prte_grpcomm_procs_name_job(const pmix_proc_t *procs, size_t nprocs,
                                             const pmix_nspace_t nspace);

/* The two halves of prte_grpcomm_job_done() for operations in flight */
PRTE_EXPORT void prte_grpcomm_fence_job_done(const pmix_nspace_t nspace);
PRTE_EXPORT void prte_grpcomm_group_job_done(const pmix_nspace_t nspace);

/* Whether this daemon acts on an expiry of this kind from `sender`: a
 * request only on the master, from the master itself or a live daemon; an
 * order only by broadcast; nothing of any other kind. */
PRTE_EXPORT bool prte_grpcomm_expire_permitted(uint8_t kind, const pmix_proc_t *sender);

/* Told by the RML that a lateral link died - see the definition for why a
 * derived tree needs this and the routing tree does not. */
PRTE_EXPORT void prte_grpcomm_xcast_lateral_lost(pmix_rank_t rank);

/* Which tree a release for this tag travels - the decision alone, so it can
 * be asserted without a DVM to send over. */
PRTE_EXPORT prte_grpcomm_topology_t prte_grpcomm_release_topology(prte_rml_tag_t tag);
PRTE_EXPORT int prte_grpcomm_release_bcast_select(prte_rml_tag_t tag,
                                                  pmix_data_buffer_t *msg);


/* Define collective signatures so we don't need to
 * track global collective id's. We provide a unique
 * signature struct for each collective type so that
 * they can be customized for that collective without
 * interfering with other collectives */
typedef struct {
    pmix_object_t super;
    pmix_proc_t *signature;
    size_t sz;
} prte_grpcomm_fence_signature_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_grpcomm_fence_signature_t);

/* What this daemon remembers about a signature once its fence is over: the
 * number of the NEXT fence over those participants, which is one past the
 * last generation released here. It has to outlive the tracker, because the
 * whole point is to recognize something that arrives after the tracker is
 * gone. */
typedef struct {
    pmix_list_item_t super;
    prte_grpcomm_fence_signature_t *sig;
    uint32_t next_generation;
} prte_grpcomm_fence_memo_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_grpcomm_fence_memo_t);

typedef struct {
    pmix_object_t super;
    pmix_group_operation_t op;
    char *groupID;
    bool assignID;
    size_t ctxid;
    bool ctxid_assigned;
    pmix_proc_t *members; // initially supplied procs
    size_t nmembers;
    size_t bootstrap;
    bool follower;
    pmix_proc_t *addmembers;  // procs supplied as add-members
    size_t naddmembers;
    // Set when a participant asked for PMIX_GROUP_FT_COLLECTIVE: a construct
    // that loses a member should complete on the survivors rather than abort.
    // Accumulated by sticky-OR as contributions merge, so it means "some
    // surviving participant asked for it" - a participant that requested it
    // and then died before its contribution rolled up cannot be seen here.
    bool ft_collective;
    // Which round over this (groupID, op) the contribution belongs to. It
    // lives in the signature rather than beside it - as the fence's does -
    // because the signature is what every hop packs and unpacks, so putting
    // it here is what carries it up the rollup and back down the release
    // with no site having to remember to. It is also part of the tracker's
    // identity: see get_tracker().
    uint32_t generation;
} prte_grpcomm_group_signature_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_grpcomm_group_signature_t);

/* Whether the master cancels the group construct `sig` for `sender`: a
 * cancel comes from the daemon of a participant - so from a live daemon (or
 * the master itself), and where the construct lists its members, from one
 * hosting a member. */
PRTE_EXPORT bool prte_grpcomm_group_cancel_permitted(const pmix_proc_t *sender,
                                                     prte_grpcomm_group_signature_t *sig);

/* Which of the two operations a fence is running.
 *
 * PMIX_COLLECT_DATA names it, and nothing else may: the directive is a
 * property of the *call*, so every participant passes the same value, while
 * the payload is a property of what the local procs happened to publish and
 * differs from daemon to daemon.  Deriving the operation from the bytes would
 * therefore have daemons disagree about which collective they are in, and a
 * fence has no originator to settle it - which is the failure class that
 * withdrew the lateral movements (see docs/plans/scalable_collectives/).
 *
 * That distinction stopped being academic when PMIx learned to contribute
 * only what changed: a participant with nothing new to say contributes zero
 * bytes to an allgather it is fully a member of.
 *
 * UNKNOWN is "no contribution has said yet", not a third operation. */
typedef enum {
    PRTE_GRPCOMM_FENCE_OP_UNKNOWN = 0,
    PRTE_GRPCOMM_FENCE_OP_BARRIER,
    PRTE_GRPCOMM_FENCE_OP_ALLGATHER
} prte_grpcomm_fence_op_t;

/* Internal component object for tracking ongoing
 * allgather operations */
typedef struct {
    pmix_list_item_t super;
    /* collective's signature */
    prte_grpcomm_fence_signature_t *sig;
    pmix_status_t status;
    // Which operation this is. Carried on the wire by every contribution
    // rather than re-derived, so that a participant that disagrees can be
    // caught saying so instead of quietly running the other collective.
    prte_grpcomm_fence_op_t op;
    // What it is for, carried and checked the same way - see
    // prte_grpcomm_fence_purpose_t.
    prte_grpcomm_fence_purpose_t purpose;
    // ---- the tracker's identity ----
    //
    // A tracker is identified by its signature AND its generation, not by the
    // signature alone. Two rounds over the same participants can legitimately
    // be live on one daemon at the same time: xcast forwards a release to a
    // daemon's children before that daemon processes it, so a child can be
    // released, start the next round, and have its contribution arrive while
    // its parent is still in the previous one. Keyed by signature alone that
    // contribution joins the wrong collective; keyed by both it gets a
    // tracker of its own and each round accumulates separately.
    //
    // `step` is the third level, and is 0 everywhere today. A tree rollup has
    // no steps - one contribution per participant, one release - so the pair
    // is enough for it. A dissemination exchange (Bruck, recursive doubling,
    // a ring) has log2(N) or N-1 *steps within one collective*, each carrying
    // a different block, and a message from step i is not interchangeable
    // with one from step j even at the same generation. Whoever adds such a
    // movement stamps the step on the wire beside the generation and keys its
    // trackers on all three; nothing else here has to change to accommodate
    // it, which is the reason the field is here rather than added later.
    uint32_t generation;
    uint32_t step;
    /* collection bucket */
    pmix_data_buffer_t bucket;
    /* participating daemons */
    pmix_rank_t *dmns;
    /** number of participating daemons */
    size_t ndmns;
    /* number of buckets expected */
    size_t nexpected;
    /* number reported in */
    size_t nreported;
    // Which child subtrees have reported, keyed the same way the group
    // tracker does it - see the note there. A fence replays its
    // contributions on a fault too, so the same duplicate-proofing applies.
    pmix_bitmap_t reported_slots;
    bool self_reported;
    bool converged;
    bool aborting;
    // this daemon's own contribution, saved so a fault can replay it
    pmix_data_buffer_t *my_contribution;
    /* controls values */
    int timeout;
    // the controller arms a timer for "timeout" seconds once a participant
    // has asked for one. Nothing else bounds a fence: the PMIx server library
    // deletes its own timeout the moment it hands the request to us, so that
    // a late answer cannot come back to a tracker it already released.
    prte_event_t tev;
    bool tev_active;
    /* who took part, from the contributions that ran out of time - see
     * prte_grpcomm_participant_blob() - and whether the operation has been
     * expired (on the controller) or the expiry asked for (elsewhere) */
    pmix_data_buffer_t *pblobs;
    size_t npblobs;
    bool punknown;
    bool expired;
    /* callback function */
    pmix_modex_cbfunc_t cbfunc;
    /* user-provided callback data */
    void *cbdata;
} prte_grpcomm_fence_t;
PMIX_CLASS_DECLARATION(prte_grpcomm_fence_t);

/* Internal component object for tracking ongoing
 * group operations */
typedef struct {
    pmix_list_item_t super;
    /* collective's signature */
    prte_grpcomm_group_signature_t *sig;
    pmix_status_t status;
    /* participating daemons */
    pmix_rank_t *dmns;
    /** number of participating daemons */
    size_t ndmns;
    /* type of collective */
    bool bootstrap;

    /*** NON-BOOTSTRAP TRACKERS ***/
    size_t nexpected;  // number of buckets expected
    size_t nreported;  // number reported in
    // A contribution is identified by which of our routing-tree child
    // subtrees it arrived from, not merely counted: a bare counter cannot
    // tell two messages from one child apart from one message from each of
    // two, which is exactly what a replay after a fault produces. The slot
    // index is prte_rml_get_subtree_index() of the sender, the same mapping
    // prte_rml_get_num_contributors() uses to compute nexpected, so the two
    // agree by construction. Our own contribution has no subtree index and
    // is tracked separately.
    pmix_bitmap_t reported_slots;
    bool self_reported;
    // set once the rollup has been answered (released by the controller, or
    // rolled up to our parent) so a straggler cannot drive it a second time
    bool converged;
    // set when the job of a member has ended. The daemons of its procs may
    // have nothing to contribute, so the rollup is complete when the members
    // that are left are accounted for, however many contributions that takes
    bool job_ended;
    // set when an abort has been broadcast for this op but the tracker has
    // not yet been deleted by the returning release
    bool aborting;
    // set when contributions naming different members reached this tracker
    // under one ID - see prte_grpcomm_same_members(). The operation then
    // fails for every participant of either membership
    bool conflict;
    // who took part: one packed blob per daemon whose PMIx server reported
    // its local participants (prte_grpcomm_participant_blob()), gathered up
    // the tree; punknown once any contribution arrived without a list
    pmix_data_buffer_t *pblobs;
    size_t npblobs;
    bool punknown;
    // the operation ran out of time: on the controller, the expiry has been
    // ordered; elsewhere, the controller has been asked for it - each once
    bool expired;
    // the bootstrap leaders and followers counted so far, by who they are,
    // so a repeated call does not count twice - keyed by solo_key(), and
    // made when the first is counted
    pmix_hash_table_t *solo_seen;
    // indexes of sig->members and sig->addmembers, kept as contributions
    // are merged into them - made at the first merge
    prte_grpcomm_procidx_t *members_idx;
    prte_grpcomm_procidx_t *addmembers_idx;

    /*** ADDED MEMBERS ***/
    // a construct's added members each call on their own, naming nobody, and
    // their daemon passes the call straight to the controller. "rollup" says
    // that a call naming the members has been seen, and so that dmns and
    // nexpected are set: until one is, or a bootstrap leader's, the tracker
    // holds only calls from added members and cannot complete
    bool rollup;
    // on the controller, for a construct that is not a bootstrap: the added
    // members yet to call - keyed as solo_seen is - and how many calls came
    // from a server that did not say whose they were
    pmix_hash_table_t *added_due;
    size_t nunnamed;
    // on the controller: what the added members' calls carried. Kept apart,
    // as no daemon sends it again when a fault restarts the rollup, and put
    // with the rest when the operation completes
    void *added_grpinfo;
    void *added_endpts;

    /*** BOOTSTRAP TRACKERS ***/
    // "leaders" are group members reporting as
    // themselves for bootstrap - they know how
    // many leaders there are (which is in the bootstrap
    // parameter), but not who they are. Bootstrap is
    // complete when nleaders_reported == bootstrap
    // AND naddmembers_reported == naddmembers
    size_t nleaders;  // number of leaders expected
    size_t nleaders_reported;  // number reported in
    // "add-members" are procs that report with NULL
    // for the proc parameter - thereby indicating that
    // they don't know the other procs in the group
    size_t nfollowers;  // number of add-member procs expected to participate
    size_t nfollowers_reported;  // number reported in

    /* controls values */
    int timeout;
    // the controller arms a timer for "timeout" seconds once a participant
    // has asked for one, so a collective that can no longer converge fails
    // its participants instead of hanging them
    prte_event_t tev;
    bool tev_active;
    // This daemon's own contribution, kept so a fault can replay it: recovery
    // resets every tracker and each daemon re-injects what it originally
    // contributed. NULL on a daemon that is only relaying for its subtree.
    pmix_data_buffer_t *my_contribution;
    // Members lost with a failed daemon, filled in by the controller when a
    // fault-tolerant construct completes on the survivors, and carried in the
    // release so each daemon can tell its own clients who went missing.
    pmix_proc_t *departed;
    size_t ndeparted;
    // Members lost by themselves, on a daemon that lives on, before they took
    // part. The controller leaves them out of the final membership; they are
    // not in the release, as the PMIx server that lost one tells the survivors.
    pmix_proc_t *lost;
    size_t nlost;
    void *grpinfo;  // info list of group info
    void *endpts;   // info list of endpts
    /* Every completion this tracker still owes, one per up-call the PMIx
     * server made for it - see prte_grpcomm_grp_pending_t. A single pair
     * here was wrong: get_tracker() keys on {groupID, op}, and a bootstrap
     * group produces one up-call per participating proc, so each new
     * participant overwrote the previous one's callback and every client
     * but the last was left blocked in PMIx_Group_construct. */
    pmix_list_t pending;
} prte_grpcomm_group_t;
PMIX_CLASS_DECLARATION(prte_grpcomm_group_t);

/* Whether a bootstrap leader's or follower's participant blob names a
 * proc not yet counted by coll - noting it if so. See grpcomm_group.c. */
PRTE_EXPORT bool prte_grpcomm_solo_is_new(prte_grpcomm_group_t *coll, pmix_byte_object_t *bo);

/* One completion owed to the PMIx server library.
 *
 * pmix_server_grp_fn_t promises the host will invoke the callback it was
 * given, with the cbdata it was given, exactly once per call. Several calls
 * can land on one tracker (a bootstrap group's leaders and followers all
 * name the same {groupID, op}), so the tracker holds a list of them rather
 * than a single pair, and completion walks the whole list. */
typedef struct {
    pmix_list_item_t super;
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
    // this call named members other than the tracker's, and reached it too
    // late to fail the operation: it is answered PMIX_ERR_BAD_PARAM, and
    // never with the group the tracker forms
    bool conflict;
} prte_grpcomm_grp_pending_t;
PMIX_CLASS_DECLARATION(prte_grpcomm_grp_pending_t);

typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    pmix_proc_t *procs;
    size_t nprocs;
    pmix_info_t *info;
    size_t ninfo;
    char *data;
    size_t ndata;
    prte_grpcomm_fence_purpose_t purpose;
    pmix_modex_cbfunc_t cbfunc;
    void *cbdata;
    /* PMIX_LOCAL_PARTICIPANTS from the upcall, packed before the
     * thread-shift - see prte_grpcomm_participant_blob() */
    pmix_byte_object_t pbo;
    bool pknown;
} prte_pmix_fence_caddy_t;
PMIX_CLASS_DECLARATION(prte_pmix_fence_caddy_t);


/* xcast functions */
PRTE_EXPORT extern
int prte_grpcomm_xcast(prte_rml_tag_t tag,
                              pmix_data_buffer_t *msg);

PRTE_EXPORT extern
int prte_grpcomm_xcast_nb(prte_rml_tag_t tag,
                                 pmix_data_buffer_t *msg,
                                 prte_grpcomm_xcast_complete_fn_t cbfunc,
                                 void *cbdata);

PRTE_EXPORT extern
void prte_grpcomm_xcast_recv(int status, pmix_proc_t *sender,
                                    pmix_data_buffer_t *buffer,
                                    prte_rml_tag_t tg, void *cbdata);

PRTE_EXPORT extern
void prte_grpcomm_xcast_fault_handler(const prte_rml_recovery_status_t* status);

PRTE_EXPORT extern
void prte_grpcomm_xcast_ack(int status, pmix_proc_t *sender,
                                   pmix_data_buffer_t *buffer,
                                   prte_rml_tag_t tg, void *cbdata);

PRTE_EXPORT extern
void prte_grpcomm_fence_recv(int status, pmix_proc_t *sender,
                                    pmix_data_buffer_t *buffer,
                                    prte_rml_tag_t tag, void *cbdata);

PRTE_EXPORT extern
void prte_grpcomm_fence_release(int status, pmix_proc_t *sender,
                                	   pmix_data_buffer_t *buffer,
                                	   prte_rml_tag_t tag, void *cbdata);

PRTE_EXPORT extern
void prte_grpcomm_fence_fault_handler(const prte_rml_recovery_status_t* status);

/* Find the tracker for this fence signature, optionally creating it. A new
 * tracker resolves the signature to its participating daemons and sizes the
 * rollup accordingly, and comes back NULL - with nothing left on the tracker
 * list - if that cannot be done.  `from` says whose contribution the tracker is
 * wanted for, which matters only where a round's number is not known. Exported so the unit test can drive it. */
PRTE_EXPORT
prte_grpcomm_fence_t *prte_grpcomm_fence_get_tracker(prte_grpcomm_fence_signature_t *sig,
                                                            uint32_t generation,
                                                            uint32_t step,
                                                            int from,
                                                            bool create);

/* Pack the directives a fence contribution carries upward: the caller's own,
 * less PMIX_LOCAL_PARTICIPANTS and any PRTE_GRPCOMM_PARTICIPANTS the caller
 * brought, plus this daemon's own PRTE_GRPCOMM_PARTICIPANTS when what it knows
 * of its participants is partial.  Exported so the unit test can drive it. */
PRTE_EXPORT
pmix_status_t prte_grpcomm_fence_pack_info(pmix_data_buffer_t *relay,
                                           prte_pmix_fence_caddy_t *cd);

/* Which operation this fence's directives ask for.  Only PMIX_COLLECT_DATA is
 * consulted: true is an allgather, false is a barrier, and so is its absence -
 * a caller that said nothing asked for synchronization and nothing else.
 * Never answers UNKNOWN.  Exported so the unit test can drive it. */
PRTE_EXPORT
prte_grpcomm_fence_op_t prte_grpcomm_fence_op_from_info(const pmix_info_t info[],
                                                        size_t ninfo);

/* Fold an arriving contribution's operation into the tracker's, adopting it if
 * the tracker has not heard one yet.  Returns false if the two disagree, which
 * means the participants asked for different collectives - a user error the
 * fence cannot resolve, and one that has to be caught here because it is
 * otherwise invisible: a barrier now puts nothing on the wire for PMIx's own
 * per-blob collect-flag check to compare.  Exported so the unit test can drive
 * it; the caller is what reports the disagreement. */
PRTE_EXPORT
bool prte_grpcomm_fence_op_merge(prte_grpcomm_fence_t *coll,
                                 prte_grpcomm_fence_op_t incoming);

/* The same for the fence's purpose: a connect, a disconnect and a plain fence
 * over the same participants are different collectives, and participants
 * that ask for two of them at once are refused the same way.  Exported so the
 * unit test can drive it. */
PRTE_EXPORT
bool prte_grpcomm_fence_purpose_merge(prte_grpcomm_fence_t *coll,
                                      prte_grpcomm_fence_purpose_t incoming);

/* The number of the next fence over this signature - one past the last
 * generation released here - or PRTE_GRPCOMM_FENCE_GEN_UNKNOWN if this daemon
 * has never released one. Exported so the unit test can drive it. */
PRTE_EXPORT
uint32_t prte_grpcomm_fence_gen_next(prte_grpcomm_fence_signature_t *sig);

/* What this daemon stamps on a contribution for a signature it has no entry
 * for: round 0 if it has been here since the start, UNKNOWN if it joined a
 * DVM that was already running collectives. Exported so the unit test can
 * drive both readings. */
PRTE_EXPORT
uint32_t prte_grpcomm_fence_gen_baseline(void);

/* Record whether this daemon joined an already-running DVM. Called once, from
 * the first wireup; later calls are ignored. Exported for the unit test. */
PRTE_EXPORT
void prte_grpcomm_fence_note_join(bool late);

/* Record that generation `gen` over this signature has been released here, so
 * the next one is gen+1. Adopts rather than increments, which is what puts a
 * daemon that joined the DVM late - and so counted none of the earlier rounds
 * - in step with everyone else after its first fence. Exported for the test. */
PRTE_EXPORT
void prte_grpcomm_fence_gen_record(prte_grpcomm_fence_signature_t *sig, uint32_t gen);

/* This job has ended: forget the rounds of every signature that names it. No
 * fence over such a signature can follow, as a participant is gone. Exported
 * for the test. */
PRTE_EXPORT
void prte_grpcomm_fence_gen_purge(const pmix_nspace_t nspace);

/* Is a contribution stamped `gen` one this daemon has already released?  Only
 * a stamp strictly below what we are expecting is stale; UNKNOWN never is,
 * because it carries no claim about a round at all.  Exported for the test. */
PRTE_EXPORT
bool prte_grpcomm_fence_gen_is_stale(prte_grpcomm_fence_signature_t *sig, uint32_t gen);

/* The number of the next group operation over this (groupID, op) - one past
 * the last generation released here - or PRTE_GRPCOMM_GROUP_GEN_UNKNOWN if
 * this daemon cannot say (prte_grpcomm_group_gen_baseline()). Exported so the
 * unit test can drive it. */
PRTE_EXPORT
uint32_t prte_grpcomm_group_gen_next(prte_grpcomm_group_signature_t *sig);

/* What this daemon stamps on a contribution for a (groupID, op) it has no
 * entry for: round 0 if it has been here since the start and has dropped no
 * entry, UNKNOWN if it joined a running DVM or has dropped one. Exported so the unit test can drive both readings. */
PRTE_EXPORT
uint32_t prte_grpcomm_group_gen_baseline(void);

/* Record that generation `gen` of this (groupID, op) has been released here,
 * so the next one is gen+1. Adopts rather than increments, which is what puts
 * a daemon that joined the DVM late - and so counted none of the earlier
 * rounds - in step with everyone else after its first one. Exported for the
 * unit test. */
PRTE_EXPORT
void prte_grpcomm_group_gen_record(prte_grpcomm_group_signature_t *sig, uint32_t gen);

/* Is a contribution stamped `gen` one this daemon has already released? Only
 * a stamp strictly below what we are expecting is stale; UNKNOWN never is,
 * because it carries no claim about a round at all. Exported for the test. */
PRTE_EXPORT
bool prte_grpcomm_group_gen_is_stale(prte_grpcomm_group_signature_t *sig, uint32_t gen);

/* group functions */
PRTE_EXPORT extern
int prte_grpcomm_group(pmix_group_operation_t op, char *grpid,
                              const pmix_proc_t procs[], size_t nprocs,
                              const pmix_info_t directives[], size_t ndirs,
                              pmix_info_cbfunc_t cbfunc, void *cbdata);

PRTE_EXPORT extern
void prte_grpcomm_group_fault_handler(const prte_rml_recovery_status_t* status);

/* Fill in a group signature from the directives a participant supplied,
 * along with the timeout, local status, group info and endpoint data that
 * ride alongside it. The signature takes a COPY of every array a directive
 * carries - the directives belong to the PMIx server that handed them to us.
 * Exported so the unit test can drive it against a synthetic directive set. */
PRTE_EXPORT
pmix_status_t prte_grpcomm_group_parse_directives(prte_grpcomm_group_signature_t *sig,
                                                         const pmix_info_t *directives, size_t ndirs,
                                                         int *timeout, pmix_status_t *st,
                                                         void *grpinfo, void *endpts);

PRTE_EXPORT extern
void prte_grpcomm_grp_recv(int status, pmix_proc_t *sender,
                                  pmix_data_buffer_t *buffer,
                                  prte_rml_tag_t tag, void *cbdata);


PRTE_EXPORT extern
void prte_grpcomm_grp_release(int status, pmix_proc_t *sender,
                                	 pmix_data_buffer_t *buffer,
                                	 prte_rml_tag_t tag, void *cbdata);

/* a fence, connect or disconnect that ran out of time - see "One deadline" */
PRTE_EXPORT void prte_grpcomm_fence_expire(int status, pmix_proc_t *sender,
                                           pmix_data_buffer_t *buffer, prte_rml_tag_t tag,
                                           void *cbdata);

/* A broadcast's payload is compressed in pieces - see "Compressed in
 * pieces" in AGENTS.md.  prte_grpcomm_xcast_compress() makes the piece list
 * and says whether it did; false leaves `out` untouched, and the payload goes
 * as it is.  prte_grpcomm_xcast_decompress() turns a piece list back into the
 * payload, into `out`, refusing one whose pieces do not make up the length
 * it records.  The piece size is the smaller of 64 MiB and PMIx's
 * pcompress_base_max_size, unless a test has set
 * prte_grpcomm_xcast_piece_size. */
PRTE_EXPORT extern size_t prte_grpcomm_xcast_piece_size;
PRTE_EXPORT bool prte_grpcomm_xcast_compress(const uint8_t *raw, size_t len,
                                             pmix_byte_object_t *out);
PRTE_EXPORT int prte_grpcomm_xcast_decompress(const pmix_byte_object_t *in,
                                              pmix_byte_object_t *out);

/* a group operation that ran out of time - see "One deadline" in AGENTS.md */
PRTE_EXPORT void prte_grpcomm_grp_expire(int status, pmix_proc_t *sender,
                                         pmix_data_buffer_t *buffer, prte_rml_tag_t tag,
                                         void *cbdata);

END_C_DECLS

#endif
