/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the grpcomm framework.
 *
 * The substantive work of grpcomm -- the reliable xcast broadcast, the
 * up-tree fence allgather, and the PMIx group construct/destruct/cancel
 * collectives -- all rides the RML radix routing tree across a live DVM
 * and cannot run without one; it is covered by the integration and
 * dockerswarm harnesses.
 *
 * What *can* be exercised in isolation is the structural contract and the
 * constructor/destructor invariants that the collective code relies on:
 *
 *   1. The release path.  grpcomm hands a completed collective back through
 *      prte_grpcomm_release_bcast, which must default to the real broadcast.
 *      Nothing else establishes that, and a NULL or wrongly-aimed default
 *      would silently drop every release a controller emits -- a DVM-wide
 *      hang with no diagnostic.
 *
 *   3. The globals: prte_grpcomm_globals.context_id must start at
 *      UINT32_MAX -- group construct hands it out and *decrements*, so a
 *      wrong initial value would collide with bottom-up context ids.
 *
 *   4. The reference-counted signature/tracker/caddy classes: their
 *      constructors must establish the documented defaults (the group
 *      tracker in particular must open its grpinfo/endpts info-lists, and
 *      every counter must start at zero so a rollup cannot complete
 *      early), and their destructors must free their owned members --
 *      including the NULL case -- without crashing.
 *
 *   5. The daemon-failure decisions.  Recovering a collective needs the
 *      routing tree, but *deciding* what to recover does not: it reads
 *      only the failed-daemon set and the job map, both of which can be
 *      stood up by hand here.  So the departed-member predicate and the
 *      fence fault handler's choice -- re-converge a fence that merely
 *      lost a message path, end one that lost a participant -- are pinned
 *      down away from a live DVM, with the release broadcast stubbed.
 *
 *   7. A survivable job's fence stops waiting for a subtree whose processes
 *      have all departed, and only then: that decision reads the departed
 *      set, the job map and which subtrees have reported, all stood up here
 *      over a routing tree computed by hand.
 *
 *   8. What a job's end does to the operations in flight that name it: which
 *      are dropped, which the controller ends, and which go on without it.
 *
 *   6. Which group IDs a construct may not take.  The controller refuses
 *      one that names a job, or a group it formed and has not seen
 *      destructed while any of its jobs runs; a group whose jobs have all
 *      ended frees its ID.  That reads only the job table and the
 *      controller's own record of its groups, both stood up here.
 */

#include "prte_config.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "constants.h"
#include "src/mca/base/pmix_base.h"
#include "src/pmix/pmix-internal.h"
#include "src/runtime/runtime.h"
#include "src/util/proc_info.h"

#include "src/class/pmix_bitmap.h"
#include "src/event/event-internal.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/rml/rml.h"
#include "src/rml/oob/oob.h"
#include "src/rml/oob/oob_tcp_connection.h"
#include "src/rml/oob/oob_tcp_peer.h"
#include "src/mca/prtereachable/base/base.h"
#include "src/runtime/prte_globals.h"

#include "src/grpcomm/grpcomm.h"
#include "src/grpcomm/grpcomm_internal.h"
#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/mca/state/state.h"

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

/*
 * grpcomm releases a completed collective through prte_grpcomm_release_bcast,
 * which must default to the real broadcast.  Nothing else establishes that,
 * and a NULL or wrongly-aimed default would silently drop every release a
 * controller emits - a DVM-wide hang with no diagnostic.
 */
static int test_release_bcast_default(void)
{
    int failures = 0;

    CHECK("release path is wired to the selector",
          prte_grpcomm_release_bcast == prte_grpcomm_release_bcast_select);

    /* ...and the selector routes by tag.  A fence release is the whole modex,
     * so it is the one that moves onto the low-radix tree when that is asked
     * for; a group release is small, where a low radix buys nothing and costs
     * depth, so it stays on the routing tree either way.  With the knob off,
     * nothing moves at all - which is the assertion that keeps the default
     * being the tree we know works. */
    prte_grpcomm_globals.low_radix_release = false;
    CHECK("knob off: a fence release travels the routing tree",
          PRTE_GRPCOMM_TOPO_ROUTING
              == prte_grpcomm_release_topology(PRTE_RML_TAG_FENCE_RELEASE));
    CHECK("knob off: a group release travels the routing tree",
          PRTE_GRPCOMM_TOPO_ROUTING
              == prte_grpcomm_release_topology(PRTE_RML_TAG_GROUP_RELEASE));

    prte_grpcomm_globals.low_radix_release = true;
    CHECK("knob on: a fence release travels the release tree",
          PRTE_GRPCOMM_TOPO_RELEASE
              == prte_grpcomm_release_topology(PRTE_RML_TAG_FENCE_RELEASE));
    CHECK("knob on: a group release still travels the routing tree",
          PRTE_GRPCOMM_TOPO_ROUTING
              == prte_grpcomm_release_topology(PRTE_RML_TAG_GROUP_RELEASE));
    prte_grpcomm_globals.low_radix_release = false;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_release_bcast_default\n");
    }
    return failures;
}

/*
 * The group context-id pool counts DOWN from UINT32_MAX so DVM-assigned
 * ids never collide with ids handed out from the bottom of the range.
 * The static initializer in grpcomm_base_frame.c must establish that.
 */
static int test_base_context_id(void)
{
    int failures = 0;

    CHECK("context_id pool start", UINT32_MAX == prte_grpcomm_globals.context_id);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_base_context_id\n");
    }
    return failures;
}

/*
 * Constructor defaults and destructor safety for every reference-counted
 * class the component defines.  The defaults are load-bearing: a rollup
 * completes when nreported == nexpected, so a non-zero counter default
 * would let a collective finish before anyone reported.
 */
static int test_classes(void)
{
    int failures = 0;

    /* Everything from here to the group caddy constructs a class the
     * component defines.  Those classes are reachable only where the
     * component's symbols are linkable - not from a DSO build, and not
     * once the library hides its internals - so they are compiled in
     * only when this directory's Makefile.am says so. */
#if PRTE_TEST_GRPCOMM_INTERNALS
    /* fence signature: empty proc set */
    prte_grpcomm_fence_signature_t *fsig =
        PMIX_NEW(prte_grpcomm_fence_signature_t);
    CHECK("fence sig signature NULL", NULL == fsig->signature);
    CHECK("fence sig sz 0", 0 == fsig->sz);
    /* exercise the destructor's free(signature) path */
    fsig->sz = 2;
    fsig->signature = (pmix_proc_t *) malloc(fsig->sz * sizeof(pmix_proc_t));
    PMIX_RELEASE(fsig);

    /* group signature: NONE op, no members, all flags clear */
    prte_grpcomm_group_signature_t *gsig =
        PMIX_NEW(prte_grpcomm_group_signature_t);
    CHECK("grp sig op NONE", PMIX_GROUP_NONE == gsig->op);
    CHECK("grp sig groupID NULL", NULL == gsig->groupID);
    CHECK("grp sig assignID false", !gsig->assignID);
    CHECK("grp sig ctxid_assigned false", !gsig->ctxid_assigned);
    CHECK("grp sig members NULL", NULL == gsig->members);
    CHECK("grp sig nmembers 0", 0 == gsig->nmembers);
    CHECK("grp sig bootstrap 0", 0 == gsig->bootstrap);
    CHECK("grp sig follower false", !gsig->follower);
    CHECK("grp sig addmembers NULL", NULL == gsig->addmembers);
    CHECK("grp sig naddmembers 0", 0 == gsig->naddmembers);
    /* a group is not fault tolerant unless somebody asks for it */
    CHECK("grp sig ft_collective false", !gsig->ft_collective);
    /* exercise the destructor's free of groupID/members/addmembers */
    gsig->groupID = strdup("test-group");
    gsig->nmembers = 1;
    gsig->members = (pmix_proc_t *) malloc(sizeof(pmix_proc_t));
    gsig->naddmembers = 1;
    gsig->addmembers = (pmix_proc_t *) malloc(sizeof(pmix_proc_t));
    PMIX_RELEASE(gsig);

    /* fence tracker: clean rollup counters, constructed bucket */
    prte_grpcomm_fence_t *fc = PMIX_NEW(prte_grpcomm_fence_t);
    CHECK("fence trk sig NULL", NULL == fc->sig);
    CHECK("fence trk status SUCCESS", PMIX_SUCCESS == fc->status);
    /* a fresh tracker has not been told which collective it is in - and
     * UNKNOWN has to be distinct from "barrier", or the first contribution
     * to arrive would find its operation already decided for it */
    CHECK("fence trk op UNKNOWN", PRTE_GRPCOMM_FENCE_OP_UNKNOWN == fc->op);
    CHECK("fence trk purpose UNKNOWN", PRTE_GRPCOMM_FENCE_FOR_UNKNOWN == fc->purpose);
    CHECK("fence trk dmns NULL", NULL == fc->dmns);
    CHECK("fence trk ndmns 0", 0 == fc->ndmns);
    CHECK("fence trk nexpected 0", 0 == fc->nexpected);
    CHECK("fence trk nreported 0", 0 == fc->nreported);
    CHECK("fence trk timeout 0", 0 == fc->timeout);
    CHECK("fence trk cbfunc NULL", NULL == fc->cbfunc);
    PMIX_RELEASE(fc);

    /* group tracker: every counter zero, both info-lists opened */
    prte_grpcomm_group_t *gc = PMIX_NEW(prte_grpcomm_group_t);
    CHECK("grp trk sig NULL", NULL == gc->sig);
    CHECK("grp trk status SUCCESS", PMIX_SUCCESS == gc->status);
    CHECK("grp trk dmns NULL", NULL == gc->dmns);
    CHECK("grp trk ndmns 0", 0 == gc->ndmns);
    CHECK("grp trk bootstrap false", !gc->bootstrap);
    CHECK("grp trk nexpected 0", 0 == gc->nexpected);
    CHECK("grp trk nreported 0", 0 == gc->nreported);
    CHECK("grp trk nleaders 0", 0 == gc->nleaders);
    CHECK("grp trk nleaders_reported 0", 0 == gc->nleaders_reported);
    CHECK("grp trk nfollowers 0", 0 == gc->nfollowers);
    CHECK("grp trk nfollowers_reported 0", 0 == gc->nfollowers_reported);
    CHECK("grp trk grpinfo opened", NULL != gc->grpinfo);
    CHECK("grp trk endpts opened", NULL != gc->endpts);
    /* the rollup must start with nothing reported from anywhere: a set slot
     * bit or a raised self_reported would silently subtract a contribution
     * from what the collective waits for */
    CHECK("grp trk no slots reported",
          0 == pmix_bitmap_num_set_bits(&gc->reported_slots,
                                        pmix_bitmap_size(&gc->reported_slots)));
    CHECK("grp trk self_reported false", !gc->self_reported);
    CHECK("grp trk converged false", !gc->converged);
    CHECK("grp trk aborting false", !gc->aborting);
    CHECK("grp trk timeout 0", 0 == gc->timeout);
    CHECK("grp trk tev inactive", !gc->tev_active);
    PMIX_RELEASE(gc);

    /* fence caddy: all borrowed pointers NULL, sizes zero */
    prte_pmix_fence_caddy_t *fcd = PMIX_NEW(prte_pmix_fence_caddy_t);
    CHECK("fence caddy procs NULL", NULL == fcd->procs);
    CHECK("fence caddy nprocs 0", 0 == fcd->nprocs);
    CHECK("fence caddy data NULL", NULL == fcd->data);
    CHECK("fence caddy cbfunc NULL", NULL == fcd->cbfunc);
    PMIX_RELEASE(fcd);

#endif

    /* group caddy (lives in the framework header): NONE op, empty */
    prte_pmix_grp_caddy_t *gcd = PMIX_NEW(prte_pmix_grp_caddy_t);
    CHECK("grp caddy op NONE", PMIX_GROUP_NONE == gcd->op);
    CHECK("grp caddy grpid NULL", NULL == gcd->grpid);
    CHECK("grp caddy procs NULL", NULL == gcd->procs);
    CHECK("grp caddy nprocs 0", 0 == gcd->nprocs);
    CHECK("grp caddy directives NULL", NULL == gcd->directives);
    CHECK("grp caddy cbfunc NULL", NULL == gcd->cbfunc);
    /* exercise the destructor's free(grpid) path */
    gcd->grpid = strdup("test-group");
    PMIX_RELEASE(gcd);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_classes\n");
    }
    return failures;
}

/* The departed-member predicate decides whether a construct that lost a
 * daemon may complete on the survivors, so it is worth pinning down away from
 * a live DVM.  It reads only the failed-daemon set and the job data, both of
 * which can be stood up by hand here. */
/* add a job of this namespace and state to the table */
static prte_job_t *add_job(const char *nspace, prte_job_state_t state)
{
    prte_job_t *jdata = PMIX_NEW(prte_job_t);

    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    jdata->state = state;
    prte_set_job_data_object(jdata);
    return jdata;
}

static int test_group_id_taken(void)
{
    int failures = 0;
    prte_job_t *running, *ended;
    pmix_proc_t members[2];
    char longid[PMIX_MAX_NSLEN + 8];

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }

    running = add_job("gid-running", PRTE_JOB_STATE_RUNNING);
    ended = add_job("gid-ended", PRTE_JOB_STATE_TERMINATED);

    CHECK("group ID: a new ID is free", !prte_grpcomm_group_id_taken("gid-fresh"));
    CHECK("group ID: no ID at all is free", !prte_grpcomm_group_id_taken(NULL));
    CHECK("group ID: a running job's namespace is taken",
          prte_grpcomm_group_id_taken("gid-running"));
    CHECK("group ID: ...and an ended job's still in the table",
          prte_grpcomm_group_id_taken("gid-ended"));

    /* the lookup compares PMIX_MAX_NSLEN characters: an ID that long plus
     * more is no job's, whatever its first characters */
    memset(longid, 'x', sizeof(longid) - 1);
    longid[sizeof(longid) - 1] = '\0';
    memcpy(longid, "gid-running", strlen("gid-running"));
    CHECK("group ID: one longer than any namespace is no job's",
          !prte_grpcomm_group_id_taken(longid));

    /* a group with a member whose job runs holds its ID until destructed */
    PMIX_LOAD_PROCID(&members[0], "gid-ended", 0);
    PMIX_LOAD_PROCID(&members[1], "gid-running", PMIX_RANK_WILDCARD);
    prte_grpcomm_group_formed("gid-live", members, 2);
    CHECK("group ID: a formed group with a running member is taken",
          prte_grpcomm_group_id_taken("gid-live"));
    prte_grpcomm_group_ended("gid-live");
    CHECK("group ID: ...and free once destructed",
          !prte_grpcomm_group_id_taken("gid-live"));

    /* one whose jobs have all ended - or gone from the table - does not */
    PMIX_LOAD_PROCID(&members[0], "gid-ended", 0);
    PMIX_LOAD_PROCID(&members[1], "gid-gone", 1);
    prte_grpcomm_group_formed("gid-stale", members, 2);
    CHECK("group ID: a group whose jobs have all ended is free",
          !prte_grpcomm_group_id_taken("gid-stale"));
    prte_grpcomm_group_formed("gid-empty", NULL, 0);
    CHECK("group ID: a group of no members is free",
          !prte_grpcomm_group_id_taken("gid-empty"));

    /* forming another lets go of those, and of an earlier one of its ID */
    PMIX_LOAD_PROCID(&members[0], "gid-running", 0);
    prte_grpcomm_group_formed("gid-again", members, 1);
    prte_grpcomm_group_formed("gid-again", members, 1);
    CHECK("group ID: a group formed again is held once, ended groups let go",
          1 == pmix_list_get_size(&prte_grpcomm_globals.live_groups));

    /* a job that ends frees its group's ID */
    running->state = PRTE_JOB_STATE_TERMINATED;
    CHECK("group ID: ...and its ID is free once its job ends",
          !prte_grpcomm_group_id_taken("gid-again"));

    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.live_groups);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.live_groups, pmix_list_t);
    pmix_pointer_array_set_item(prte_job_data, running->index, NULL);
    pmix_pointer_array_set_item(prte_job_data, ended->index, NULL);
    PMIX_RELEASE(running);
    PMIX_RELEASE(ended);
    return failures;
}

/*
 * Two contributions of one group ID must name the same members - one job's
 * group and another's that happen to share an ID are two groups, not one
 * (prte_grpcomm_same_members()) - and a destruct must name the members of
 * the group it ends (prte_grpcomm_group_members_differ()).
 */
static int test_group_members(void)
{
    int failures = 0;
    prte_job_t *ja, *jb;
    pmix_proc_t a[4], b[4];

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    ja = add_job("sm-a", PRTE_JOB_STATE_RUNNING);
    ja->num_procs = 3;
    jb = add_job("sm-b", PRTE_JOB_STATE_RUNNING);
    jb->num_procs = 2;

    PMIX_LOAD_PROCID(&a[0], "sm-a", 0);
    PMIX_LOAD_PROCID(&a[1], "sm-a", 1);
    PMIX_LOAD_PROCID(&a[2], "sm-a", 2);
    CHECK("members: the same array matches", prte_grpcomm_same_members(a, 3, a, 3));
    PMIX_LOAD_PROCID(&b[0], "sm-a", 2);
    PMIX_LOAD_PROCID(&b[1], "sm-a", 0);
    PMIX_LOAD_PROCID(&b[2], "sm-a", 1);
    PMIX_LOAD_PROCID(&b[3], "sm-a", 0);
    CHECK("members: order and repeats do not matter", prte_grpcomm_same_members(a, 3, b, 4));
    CHECK("members: a subset does not match", !prte_grpcomm_same_members(a, 3, b, 2));
    CHECK("members: nobody matches nobody only", !prte_grpcomm_same_members(a, 3, NULL, 0));

    /* a wildcard is the whole job - every rank listed, and only that */
    PMIX_LOAD_PROCID(&b[0], "sm-a", PMIX_RANK_WILDCARD);
    CHECK("members: a job's wildcard matches all its ranks",
          prte_grpcomm_same_members(a, 3, b, 1));
    CHECK("members: ...and they the wildcard", prte_grpcomm_same_members(b, 1, a, 3));
    CHECK("members: ...but not some of them", !prte_grpcomm_same_members(a, 2, b, 1));

    /* another job's procs are other members, whatever the ID */
    PMIX_LOAD_PROCID(&b[0], "sm-b", 0);
    PMIX_LOAD_PROCID(&b[1], "sm-b", 1);
    CHECK("members: another job's procs do not match", !prte_grpcomm_same_members(a, 2, b, 2));
    PMIX_LOAD_PROCID(&b[2], "sm-a", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&a[3], "sm-b", PMIX_RANK_WILDCARD);
    CHECK("members: two jobs, each named either way, match",
          prte_grpcomm_same_members(a, 4, b, 3));
    CHECK("members: ...not when one names only one of them",
          !prte_grpcomm_same_members(a, 3, b, 3));

    /* a job we do not know: a wildcard is only itself */
    PMIX_LOAD_PROCID(&a[0], "sm-unknown", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&b[0], "sm-unknown", 0);
    CHECK("members: an unknown job's wildcard matches its wildcard",
          prte_grpcomm_same_members(a, 1, a, 1));
    CHECK("members: ...but not a list it cannot check", !prte_grpcomm_same_members(a, 1, b, 1));

    /* a destruct must name the group's members */
    PMIX_LOAD_PROCID(&a[0], "sm-a", PMIX_RANK_WILDCARD);
    prte_grpcomm_group_formed("sm-group", a, 1);
    PMIX_LOAD_PROCID(&b[0], "sm-a", 0);
    PMIX_LOAD_PROCID(&b[1], "sm-a", 1);
    PMIX_LOAD_PROCID(&b[2], "sm-a", 2);
    CHECK("members: a destruct naming the group's members may end it",
          !prte_grpcomm_group_members_differ("sm-group", b, 3));
    PMIX_LOAD_PROCID(&b[0], "sm-b", 0);
    CHECK("members: one naming other procs may not",
          prte_grpcomm_group_members_differ("sm-group", b, 1));
    CHECK("members: ...nor one naming some of them",
          prte_grpcomm_group_members_differ("sm-group", &b[1], 2));
    CHECK("members: a group the controller does not hold is not checked here",
          !prte_grpcomm_group_members_differ("sm-nogroup", b, 1));

    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.live_groups);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.live_groups, pmix_list_t);
    pmix_pointer_array_set_item(prte_job_data, ja->index, NULL);
    pmix_pointer_array_set_item(prte_job_data, jb->index, NULL);
    PMIX_RELEASE(ja);
    PMIX_RELEASE(jb);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_group_members\n");
    }
    return failures;
}

/*
 * Who took part: each daemon packs its PMIx server's PMIX_LOCAL_PARTICIPANTS
 * into a blob with its own rank, and the controller reads every blob to name
 * the members that were alive and never called - expanding a namespace given
 * as PMIX_RANK_LOCAL_PEERS to that job's procs on the daemon that sent it.
 */
static int add_blob(pmix_data_buffer_t *blobs, pmix_rank_t vpid, const pmix_proc_t *procs,
                    size_t nprocs)
{
    pmix_info_t info[2];
    pmix_data_array_t darray;
    pmix_byte_object_t bo;
    pmix_rank_t me = PRTE_PROC_MY_NAME->rank;
    pmix_status_t st = PMIX_ERR_TIMEOUT;
    bool known = false;
    pmix_status_t rc;

    /* only a server that ran out of time sends a partial list */
    darray.type = PMIX_PROC;
    darray.array = (void *) procs;
    darray.size = nprocs;
    PMIX_INFO_LOAD(&info[0], PMIX_LOCAL_PARTICIPANTS, &darray, PMIX_DATA_ARRAY);
    PMIX_INFO_LOAD(&info[1], PMIX_LOCAL_COLLECTIVE_STATUS, &st, PMIX_STATUS);
    PRTE_PROC_MY_NAME->rank = vpid;
    rc = prte_grpcomm_participant_blob(info, 2, false, &bo, &known);
    PRTE_PROC_MY_NAME->rank = me;
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    if (PMIX_SUCCESS != rc || !known || NULL == bo.bytes) {
        return 1;
    }
    rc = PMIx_Data_pack(NULL, blobs, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    return (PMIX_SUCCESS == rc) ? 0 : 1;
}

static int test_group_participants(void)
{
    int failures = 0;
    prte_job_t *jdata;
    prte_proc_t *proc, *dmn[2];
    prte_node_t *node[2];
    pmix_proc_t wild, peers, two, three, *np = NULL;
    pmix_proc_t list[2];
    pmix_data_buffer_t *blobs;
    pmix_byte_object_t bo;
    bool known = true;
    size_t nnp = 0;
    pmix_status_t rc;
    char *s;
    int r;

    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    /* four procs: 0 and 1 on daemon 1's node, 2 and 3 on daemon 2's */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "np-a");
    prte_set_job_data_object(jdata);
    for (r = 0; r < 2; r++) {
        node[r] = PMIX_NEW(prte_node_t);
        dmn[r] = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn[r]->name, PRTE_PROC_MY_NAME->nspace, (pmix_rank_t) (r + 1));
        node[r]->daemon = dmn[r];
    }
    for (r = 0; r < 4; r++) {
        proc = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&proc->name, jdata->nspace, (pmix_rank_t) r);
        proc->node = node[r / 2];
        proc->state = PRTE_PROC_STATE_RUNNING;
        pmix_pointer_array_set_item(jdata->procs, r, proc);
    }
    jdata->num_procs = 4;
    PMIX_LOAD_PROCID(&wild, "np-a", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&peers, "np-a", PMIX_RANK_LOCAL_PEERS);
    PMIX_LOAD_PROCID(&two, "np-a", 2);
    PMIX_LOAD_PROCID(&three, "np-a", 3);

    /* a daemon that sent no blob had all its members take part */
    PMIX_DATA_BUFFER_CREATE(blobs);
    rc = prte_grpcomm_nonparticipants(&wild, 1, NULL, 0, blobs, 0, &np, &nnp);
    CHECK("participants: with no daemon short of members, nobody is missing",
          PMIX_SUCCESS == rc && 0 == nnp && NULL == np);
    CHECK("participants: daemon 2's blob alone", 0 == add_blob(blobs, 2, &two, 1));
    rc = prte_grpcomm_nonparticipants(&wild, 1, NULL, 0, blobs, 1, &np, &nnp);
    CHECK("participants: only the daemon that sent a blob can be short - daemon 1's took part",
          PMIX_SUCCESS == rc && 1 == nnp && NULL != np && PMIX_CHECK_PROCID(&np[0], &three));
    free(np);
    np = NULL;
    PMIX_DATA_BUFFER_RELEASE(blobs);

    /* daemon 1: both its procs, as PMIX_RANK_LOCAL_PEERS; daemon 2: rank 2 */
    PMIX_DATA_BUFFER_CREATE(blobs);
    CHECK("participants: daemon 1's blob", 0 == add_blob(blobs, 1, &peers, 1));
    CHECK("participants: daemon 2's blob", 0 == add_blob(blobs, 2, &two, 1));
    rc = prte_grpcomm_nonparticipants(&wild, 1, NULL, 0, blobs, 2, &np, &nnp);
    CHECK("participants: of the whole job, only the proc nobody named did not take part",
          PMIX_SUCCESS == rc && 1 == nnp && NULL != np && PMIX_CHECK_PROCID(&np[0], &three));
    free(np);
    np = NULL;

    /* a member listed by rank, named by nobody */
    list[0].rank = 0;
    PMIX_LOAD_NSPACE(list[0].nspace, "np-a");
    memcpy(&list[1], &three, sizeof(pmix_proc_t));
    rc = prte_grpcomm_nonparticipants(list, 2, NULL, 0, blobs, 2, &np, &nnp);
    CHECK("participants: a listed member named by nobody did not take part",
          PMIX_SUCCESS == rc && 1 == nnp && PMIX_CHECK_PROCID(&np[0], &three));
    free(np);
    np = NULL;

    /* ...unless it has since ended - only the living fail to take part */
    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, 3);
    proc->state = PRTE_PROC_STATE_TERMINATED;
    rc = prte_grpcomm_nonparticipants(&wild, 1, NULL, 0, blobs, 2, &np, &nnp);
    CHECK("participants: a member that ended is not one that did not take part",
          PMIX_SUCCESS == rc && 0 == nnp && NULL == np);

    /* which is just who a lost member is */
    rc = prte_grpcomm_lost_members(&wild, 1, blobs, 2, &np, &nnp);
    CHECK("participants: a member that ended without taking part was lost",
          PMIX_SUCCESS == rc && 1 == nnp && NULL != np && PMIX_CHECK_PROCID(&np[0], &three));
    free(np);
    np = NULL;
    proc->state = PRTE_PROC_STATE_RUNNING;
    rc = prte_grpcomm_lost_members(&wild, 1, blobs, 2, &np, &nnp);
    CHECK("participants: and so was one we have yet to hear has ended",
          PMIX_SUCCESS == rc && 1 == nnp && NULL != np && PMIX_CHECK_PROCID(&np[0], &three));
    free(np);
    np = NULL;

    /* daemon 1 names its local peers: the ones it has left, if one ended */
    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, 1);
    proc->state = PRTE_PROC_STATE_ABORTED_BY_SIG;
    rc = prte_grpcomm_lost_members(&wild, 1, blobs, 1, &np, &nnp);
    CHECK("participants: a member that ended is not one of its daemon's local peers",
          PMIX_SUCCESS == rc && 1 == nnp && NULL != np && 1 == np[0].rank);
    free(np);
    np = NULL;
    proc->state = PRTE_PROC_STATE_RUNNING;

    /* an added member is a member */
    rc = prte_grpcomm_nonparticipants(&two, 1, &three, 1, blobs, 2, &np, &nnp);
    CHECK("participants: an added member that did not take part is named",
          PMIX_SUCCESS == rc && 1 == nnp && PMIX_CHECK_PROCID(&np[0], &three));
    free(np);
    np = NULL;

    /* everyone */
    CHECK("participants: daemon 2's second blob", 0 == add_blob(blobs, 2, &three, 1));
    rc = prte_grpcomm_nonparticipants(&wild, 1, NULL, 0, blobs, 3, &np, &nnp);
    CHECK("participants: when every member took part, nobody is named",
          PMIX_SUCCESS == rc && 0 == nnp && NULL == np);
    PMIX_DATA_BUFFER_RELEASE(blobs);

    /* an operation handed up complete has nothing to say; one that ran out
     * of time without a list is not known; a list of the wrong type is
     * refused */
    {
        pmix_info_t dirs[2];
        pmix_status_t st = PMIX_SUCCESS;

        PMIX_INFO_LOAD(&dirs[0], PMIX_LOCAL_PARTICIPANTS, "np-a", PMIX_STRING);
        PMIX_INFO_LOAD(&dirs[1], PMIX_LOCAL_COLLECTIVE_STATUS, &st, PMIX_STATUS);
        rc = prte_grpcomm_participant_blob(dirs, 2, false, &bo, &known);
        CHECK("participants: a complete operation carries no blob",
              PMIX_SUCCESS == rc && known && NULL == bo.bytes);
        st = PMIX_ERR_TIMEOUT;
        PMIX_INFO_DESTRUCT(&dirs[1]);
        PMIX_INFO_LOAD(&dirs[1], PMIX_LOCAL_COLLECTIVE_STATUS, &st, PMIX_STATUS);
        rc = prte_grpcomm_participant_blob(&dirs[1], 1, false, &bo, &known);
        CHECK("participants: one that ran out of time with no list is not known",
              PMIX_SUCCESS == rc && !known);
        rc = prte_grpcomm_participant_blob(dirs, 2, false, &bo, &known);
        CHECK("participants: a list of the wrong type is refused",
              PMIX_ERR_TYPE_MISMATCH == rc && !known);
        PMIX_INFO_DESTRUCT(&dirs[0]);
        PMIX_INFO_DESTRUCT(&dirs[1]);
    }

    /* a bootstrap leader's or a follower's call names its one proc whatever
     * the status, and the blob reads back to it */
    {
        pmix_info_t dirs[2];
        pmix_data_array_t one;
        pmix_status_t st = PMIX_SUCCESS;
        pmix_proc_t *got = NULL;
        size_t ngot = 0;

        one.type = PMIX_PROC;
        one.array = &two;
        one.size = 1;
        PMIX_INFO_LOAD(&dirs[0], PMIX_LOCAL_PARTICIPANTS, &one, PMIX_DATA_ARRAY);
        PMIX_INFO_LOAD(&dirs[1], PMIX_LOCAL_COLLECTIVE_STATUS, &st, PMIX_STATUS);
        rc = prte_grpcomm_participant_blob(dirs, 2, true, &bo, &known);
        CHECK("participants: a solo call carries its proc whatever the status",
              PMIX_SUCCESS == rc && known && NULL != bo.bytes);
        rc = prte_grpcomm_blob_procs(&bo, &got, &ngot);
        CHECK("participants: ...which reads back from the blob",
              PMIX_SUCCESS == rc && 1 == ngot && NULL != got && PMIX_CHECK_PROCID(&got[0], &two));
        if (NULL != got) {
            PMIX_PROC_FREE(got, ngot);
        }
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        PMIX_INFO_DESTRUCT(&dirs[0]);
        PMIX_INFO_DESTRUCT(&dirs[1]);
    }

    /* the message names a bounded few */
    list[0].rank = 0;
    s = prte_grpcomm_procs_string(list, 2, 1);
    CHECK("participants: a list too long for a message is cut short",
          NULL != s && 0 == strcmp(s, "np-a:0 and 1 more"));
    free(s);

    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_group_participants\n");
    }
    return failures;
}

static int test_member_departed(void)
{
    int failures = 0;
    pmix_proc_t member;
    prte_job_t *jdata;
    prte_proc_t *proc;
    prte_node_t *node;
    prte_proc_t *dmn;

    /* prte_init_util() opens neither the RML nor the job pool, so the two
     * globals this predicate reads are still raw static storage - stand them
     * up by hand, as the ras and runtime unit tests do */
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }

    /* with nothing failed, nobody has departed - and this is the path every
     * fault-free collective takes, so it must not even consult the job map */
    PMIX_LOAD_PROCID(&member, "no-such-nspace", 0);
    CHECK("departed: clean failed set says no",
          !prte_grpcomm_proc_departed(&member));

    /* mark daemon 1 as failed and hang a job off daemons 0 and 1 */
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 1);

    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "ft-test-nspace");
    prte_set_job_data_object(jdata);

    for (pmix_rank_t r = 0; r < 2; r++) {
        node = PMIX_NEW(prte_node_t);
        dmn = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn->name, PRTE_PROC_MY_NAME->nspace, r);
        node->daemon = dmn;
        proc = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&proc->name, jdata->nspace, r);
        proc->node = node;
        pmix_pointer_array_set_item(jdata->procs, r, proc);
    }
    jdata->num_procs = 2;

    /* rank 0 lives on the surviving daemon, rank 1 on the failed one */
    PMIX_LOAD_PROCID(&member, jdata->nspace, 0);
    CHECK("departed: member on a live daemon survives",
          !prte_grpcomm_proc_departed(&member));
    PMIX_LOAD_PROCID(&member, jdata->nspace, 1);
    CHECK("departed: member on a failed daemon departed",
          prte_grpcomm_proc_departed(&member));

    /* a wildcard names a namespace, not a process, so it is never resolvable
     * to a single daemon and must not be reported as departed */
    PMIX_LOAD_PROCID(&member, jdata->nspace, PMIX_RANK_WILDCARD);
    CHECK("departed: wildcard is not a departed member",
          !prte_grpcomm_proc_departed(&member));

    /* an unresolvable member is treated as departed rather than as an error -
     * losing the mapping is what a node being torn down looks like */
    PMIX_LOAD_PROCID(&member, "ft-test-missing", 0);
    CHECK("departed: unresolvable member counts as departed",
          prte_grpcomm_proc_departed(&member));

    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    return failures;
}

/*
 * A group operation's directives belong to the PMIx server that handed
 * them to us: it keeps them alive until the operation completes and then
 * frees them, arrays and all.  The signature we build from them has the
 * opposite ownership -- its destructor frees what it holds -- so every
 * array a directive carries has to be copied into it.  A signature that
 * merely pointed at the caller's array would free it out from under PMIx
 * and leave PMIx to free it a second time, which is why this test asserts
 * on the pointers and not just on the contents.
 */
static int test_group_directives(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_grpcomm_group_signature_t sig;
    pmix_info_t *dirs;
    pmix_data_array_t darray;
    pmix_proc_t *p, *dirmembers;
    void *grpinfo, *endpts;
    pmix_status_t rc, st = PMIX_SUCCESS;
    int timeout = 0;
    size_t bootstrap = 3;
    int tmo = 42;
    size_t ndirs = 4;

    PMIX_INFO_CREATE(dirs, ndirs);
    PMIX_INFO_LOAD(&dirs[0], PMIX_GROUP_ASSIGN_CONTEXT_ID, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&dirs[1], PMIX_TIMEOUT, &tmo, PMIX_INT);
    PMIX_INFO_LOAD(&dirs[2], PMIX_GROUP_BOOTSTRAP, &bootstrap, PMIX_SIZE);

    /* PMIX_INFO_LOAD copies the array into the directive, so the directive
     * ends up owning one of its own - exactly as it does off the wire */
    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 2, PMIX_PROC);
    p = (pmix_proc_t *) darray.array;
    PMIX_LOAD_PROCID(&p[0], "grp-added", 0);
    PMIX_LOAD_PROCID(&p[1], "grp-added", 1);
    PMIX_INFO_LOAD(&dirs[3], PMIX_GROUP_ADD_MEMBERS, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);

    dirmembers = (pmix_proc_t *) dirs[3].value.data.darray->array;

    PMIX_CONSTRUCT(&sig, prte_grpcomm_group_signature_t);
    grpinfo = PMIx_Info_list_start();
    endpts = PMIx_Info_list_start();
    rc = prte_grpcomm_group_parse_directives(&sig, dirs, ndirs,
                                                    &timeout, &st, grpinfo, endpts);
    CHECK("directives: parsed", PMIX_SUCCESS == rc);
    CHECK("directives: context id requested", sig.assignID);
    CHECK("directives: timeout collected", 42 == timeout);
    CHECK("directives: bootstrap count", 3 == sig.bootstrap);

    CHECK("directives: add-members counted", 2 == sig.naddmembers);
    CHECK("directives: add-members copied, not borrowed",
          NULL != sig.addmembers && sig.addmembers != dirmembers);
    CHECK("directives: add-members content",
          NULL != sig.addmembers &&
          0 == memcmp(sig.addmembers, dirmembers, 2 * sizeof(pmix_proc_t)));

    /* the destructor frees everything the signature owns. The directives
     * must come through it untouched, because their owner frees them next -
     * and would be freeing them a second time if we had borrowed */
    PMIX_DESTRUCT(&sig);
    CHECK("directives: add-member array survives the signature",
          dirmembers == (pmix_proc_t *) dirs[3].value.data.darray->array &&
          2 == dirs[3].value.data.darray->size &&
          0 == strcmp("grp-added", dirmembers[0].nspace));
    PMIx_Info_list_release(grpinfo);
    PMIx_Info_list_release(endpts);
    PMIX_INFO_FREE(dirs, ndirs);

    /* a directive whose array is missing describes no members rather than
     * something to reach into - these arrive off the wire too */
    PMIX_INFO_CREATE(dirs, 1);
    PMIX_INFO_LOAD(&dirs[0], PMIX_GROUP_ADD_MEMBERS, NULL, PMIX_BOOL);
    PMIX_CONSTRUCT(&sig, prte_grpcomm_group_signature_t);
    grpinfo = PMIx_Info_list_start();
    endpts = PMIx_Info_list_start();
    rc = prte_grpcomm_group_parse_directives(&sig, dirs, 1,
                                                    &timeout, &st, grpinfo, endpts);
    CHECK("directives: an empty add-members is not an error", PMIX_SUCCESS == rc);
    CHECK("directives: an empty add-members adds nobody",
          NULL == sig.addmembers && 0 == sig.naddmembers);
    PMIX_DESTRUCT(&sig);
    PMIx_Info_list_release(grpinfo);
    PMIx_Info_list_release(endpts);
    PMIX_INFO_FREE(dirs, 1);

    /* an array of the wrong element type is refused rather than copied. The
     * copy is sized in pmix_proc_t, so an array of anything smaller would be
     * read past its end by a factor - and this array is whatever a client
     * chose to send */
    PMIX_INFO_CREATE(dirs, 1);
    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 4, PMIX_BYTE);
    PMIX_INFO_LOAD(&dirs[0], PMIX_GROUP_ADD_MEMBERS, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
    PMIX_CONSTRUCT(&sig, prte_grpcomm_group_signature_t);
    grpinfo = PMIx_Info_list_start();
    endpts = PMIx_Info_list_start();
    rc = prte_grpcomm_group_parse_directives(&sig, dirs, 1,
                                                    &timeout, &st, grpinfo, endpts);
    CHECK("directives: an add-members array of the wrong type is refused",
          PMIX_SUCCESS != rc);
    CHECK("directives: ...and nothing was copied out of it",
          NULL == sig.addmembers && 0 == sig.naddmembers);
    PMIX_DESTRUCT(&sig);
    PMIx_Info_list_release(grpinfo);
    PMIx_Info_list_release(endpts);
    PMIX_INFO_FREE(dirs, 1);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_group_directives\n");
    }
    return failures;
}

/*
 * Building a fence tracker is where a fence goes wrong long before any
 * message moves, because the tracker is what says how many contributions
 * the rollup is waiting for.  Three answers have to be right:
 *
 *   - a signature naming the daemon job is "every daemon", which
 *     create_dmns() reports as a count with no array at all.  Both readers
 *     of that pair used to index the array anyway;
 *   - a signature naming nobody -- which is what a truncated message
 *     unpacks to -- resolves to no daemons, not to every daemon;
 *   - a signature that cannot be resolved yields no tracker AND leaves
 *     none behind.  A half-built one left on the list is worse than none,
 *     because the next fence of that signature finds it and answers from a
 *     rollup that expects nothing.
 */
static int test_fence_tracker(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_grpcomm_fence_signature_t sig;
    prte_grpcomm_fence_t *coll, *again;
    int32_t save_daemons;
    pmix_nspace_t save_nspace;

    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    save_daemons = prte_process_info.num_daemons;
    prte_process_info.num_daemons = 4;
    /* "is this the daemon job?" is asked with PMIX_CHECK_NSPACE, which
     * answers yes to anything when either side is empty - so this test says
     * nothing at all unless we have a namespace of our own, as a daemon
     * always does */
    PMIX_LOAD_NSPACE(save_nspace, PRTE_PROC_MY_NAME->nspace);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-unit-dvm");

    /* a fence over the daemon job itself: every daemon takes part, and we
     * are a leaf here, so our own contribution is the only one */
    PMIX_CONSTRUCT(&sig, prte_grpcomm_fence_signature_t);
    sig.sz = 1;
    PMIX_PROC_CREATE(sig.signature, 1);
    PMIX_LOAD_PROCID(&sig.signature[0], PRTE_PROC_MY_NAME->nspace, PMIX_RANK_WILDCARD);
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    CHECK("tracker: a daemon-job fence resolves", NULL != coll);
    if (NULL != coll) {
        CHECK("tracker: every daemon means all of them, with no array",
              NULL == coll->dmns && 4 == coll->ndmns);
        CHECK("tracker: expects our children plus ourselves",
              (size_t) prte_rml_base.n_children + 1 == coll->nexpected);
    }
    /* the same signature AND round must find that tracker, not build a second */
    again = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    CHECK("tracker: the same identity returns the same tracker", again == coll);
    CHECK("tracker: and does not add another",
          1 == pmix_list_get_size(&prte_grpcomm_globals.fence_ops));

    /* ...but the NEXT round over those same participants is a different
     * collective and gets a tracker of its own.  Both are live at once on
     * purpose: xcast hands a release to a daemon's children before that
     * daemon processes it, so a child can open round 1 and reach us while we
     * are still finishing round 0.  Keyed by signature alone the two would
     * be the same tracker and the new round's data would land in the old
     * round's bucket. */
    again = prte_grpcomm_fence_get_tracker(&sig, 1, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    CHECK("tracker: a later round is a different collective", again != coll);
    CHECK("tracker: ...and both are live at once",
          2 == pmix_list_get_size(&prte_grpcomm_globals.fence_ops));
    CHECK("tracker: ...each knowing which round it is",
          NULL != again && 1 == again->generation && 0 == coll->generation);

    /* the step is the third level of identity, and is where a dissemination
     * exchange would separate the blocks of one collective from each other */
    again = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP + 1,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    CHECK("tracker: a different step is a different collective too",
          again != coll && 3 == pmix_list_get_size(&prte_grpcomm_globals.fence_ops));
    PMIX_DESTRUCT(&sig);

    /* a signature naming nobody is refused rather than read as the "all
     * daemons" case above, which is what an empty nspace would otherwise
     * match */
    PMIX_CONSTRUCT(&sig, prte_grpcomm_fence_signature_t);
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    CHECK("tracker: an empty signature is refused", NULL == coll);
    CHECK("tracker: and builds nothing",
          3 == pmix_list_get_size(&prte_grpcomm_globals.fence_ops));
    PMIX_DESTRUCT(&sig);

    /* a signature we cannot resolve at all - no such job, and nothing has
     * failed, so this is a genuine error rather than a torn-down node */
    PMIX_CONSTRUCT(&sig, prte_grpcomm_fence_signature_t);
    sig.sz = 1;
    PMIX_PROC_CREATE(sig.signature, 1);
    PMIX_LOAD_PROCID(&sig.signature[0], "fence-nosuchjob", 0);
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    CHECK("tracker: an unresolvable signature yields no tracker", NULL == coll);
    CHECK("tracker: and leaves no wreckage on the list",
          3 == pmix_list_get_size(&prte_grpcomm_globals.fence_ops));
    /* ...so asking again is a fresh attempt, not a hand-back of the wreck */
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, false);
    CHECK("tracker: nothing to find on a second look", NULL == coll);
    PMIX_DESTRUCT(&sig);

    prte_process_info.num_daemons = save_daemons;
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, save_nspace);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_tracker\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* Stands in for the down-tree release the controller broadcasts to end a
 * fence.  There is no routing tree here to broadcast over, and the abort is
 * defined by what it puts on the wire anyway: the signature of the fence
 * being ended, and the status its participants are to be completed with. */
static int fence_xcast_calls;
static prte_rml_tag_t fence_xcast_tag;
static pmix_status_t fence_xcast_status;
static char fence_xcast_nspace[PMIX_MAX_NSLEN + 1];

static int stub_xcast(prte_rml_tag_t tag, pmix_data_buffer_t *msg)
{
    size_t sz = 0;
    pmix_proc_t *procs = NULL;
    pmix_status_t st = PMIX_SUCCESS;
    int32_t cnt;

    fence_xcast_calls++;
    fence_xcast_tag = tag;
    fence_xcast_status = PMIX_SUCCESS;
    fence_xcast_nspace[0] = '\0';

    /* read it back the way fence_release() does - signature, then status */
    cnt = 1;
    if (PMIX_SUCCESS != PMIx_Data_unpack(NULL, msg, &sz, &cnt, PMIX_SIZE)) {
        return PRTE_SUCCESS;
    }
    if (0 < sz) {
        PMIX_PROC_CREATE(procs, sz);
        cnt = (int32_t) sz;
        if (PMIX_SUCCESS == PMIx_Data_unpack(NULL, msg, procs, &cnt, PMIX_PROC)) {
            PMIX_LOAD_NSPACE(fence_xcast_nspace, procs[0].nspace);
        }
        PMIX_PROC_FREE(procs, sz);
    }
    cnt = 1;
    if (PMIX_SUCCESS == PMIx_Data_unpack(NULL, msg, &st, &cnt, PMIX_INT32)) {
        fence_xcast_status = st;
    }
    return PRTE_SUCCESS;
}

/* Hang a job of nprocs off daemons 0..nprocs-1, one rank apiece, so a
 * signature naming this namespace resolves through the job map. */
static void build_job(const char *nspace, pmix_rank_t nprocs)
{
    prte_job_t *jdata;
    prte_node_t *node;
    prte_proc_t *proc, *dmn;
    pmix_rank_t r;

    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    prte_set_job_data_object(jdata);

    for (r = 0; r < nprocs; r++) {
        node = PMIX_NEW(prte_node_t);
        dmn = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn->name, PRTE_PROC_MY_NAME->nspace, r);
        node->daemon = dmn;
        proc = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&proc->name, jdata->nspace, r);
        proc->node = node;
        pmix_pointer_array_set_item(jdata->procs, r, proc);
    }
    jdata->num_procs = nprocs;
}

/* Append a tracker standing in for a fence rolling up right now over the
 * whole of nspace -- the wildcard is how a fence signature is usually
 * spelled, and expanding it is part of what is under test here. */
static prte_grpcomm_fence_t *add_fence_op(const char *nspace)
{
    prte_grpcomm_fence_t *coll = PMIX_NEW(prte_grpcomm_fence_t);

    coll->sig = PMIX_NEW(prte_grpcomm_fence_signature_t);
    coll->sig->sz = 1;
    PMIX_PROC_CREATE(coll->sig->signature, 1);
    PMIX_LOAD_PROCID(&coll->sig->signature[0], nspace, PMIX_RANK_WILDCARD);
    coll->nexpected = 2;
    coll->nreported = 1;
    pmix_list_append(&prte_grpcomm_globals.fence_ops, &coll->super);
    return coll;
}
#endif

/*
 * A daemon failure used to end every fence in flight, and a fence ends its
 * participants -- so the loss of a daemon anywhere was fatal to whatever
 * else happened to be fencing at the time, and fences run constantly.  The
 * handler must now ask whether the two had anything to do with each other:
 * a fence whose participants all survive lost only a message path and
 * re-converges over the repaired tree at the new recovery epoch, while one
 * that genuinely lost a participant cannot produce its answer and ends --
 * itself, with PMIX_ERR_LOST_CONNECTION, leaving the DVM standing.
 *
 * The decision is the controller's, made once on the global-scope pass; a
 * revival is the exception, ending everything in flight because its
 * broadcast is forward-first and so cannot order a restart.
 */
static int test_fence_fault_handler(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_rml_recovery_status_t status;
    prte_grpcomm_fence_t *bystander, *doomed;
    prte_proc_type_t save_type;

    /* init() is what constructs the tracker list, and it takes a selected
     * module and a live RML - stand the list up by hand instead */
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    prte_grpcomm_release_bcast = stub_xcast;
    fence_xcast_calls = 0;

    /* daemon 1 has failed; one job lives entirely on the survivor, the
     * other straddles both */
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 1);
    build_job("fence-live-nspace", 1);
    build_job("fence-lost-nspace", 2);

    /* nothing in flight: the handler must not reach for anything */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
    prte_grpcomm_fence_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("fault: no ops, nothing broadcast", 0 == fence_xcast_calls);

    bystander = add_fence_op("fence-live-nspace");
    doomed = add_fence_op("fence-lost-nspace");

    /* the local pass of a death belongs to the RML's own tree repair - the
     * collectives act on the global notice, which reaches every daemon in
     * one order, so acting here would end a fence on the daemons nearest
     * the failure while their peers waited out a re-convergence */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_LOCAL;
    PMIx_Data_array_construct(&status.failed_ranks, 1, PMIX_PROC_RANK);
    ((pmix_rank_t *) status.failed_ranks.array)[0] = 1;
    prte_grpcomm_fence_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("fault: local pass of a death broadcasts nothing", 0 == fence_xcast_calls);
    CHECK("fault: local pass leaves the doomed fence alone", !doomed->aborting);

    /* only the controller decides: a fence's participants are completed by
     * the release it broadcasts, so a daemon acting on its own would end
     * its own clients and leave everyone else's blocked */
    save_type = prte_process_info.proc_type;
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
    prte_grpcomm_fence_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    prte_process_info.proc_type = save_type;
    CHECK("fault: a non-controller broadcasts nothing", 0 == fence_xcast_calls);
    CHECK("fault: a non-controller ends nothing", !doomed->aborting);

    /* the controller's global pass: exactly the fence that lost a
     * participant is ended, and the bystander is left to re-converge */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
    prte_grpcomm_fence_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("fault: exactly one release broadcast", 1 == fence_xcast_calls);
    CHECK("fault: released on the fence-release tag",
          PRTE_RML_TAG_FENCE_RELEASE == fence_xcast_tag);
    CHECK("fault: the fence that lost a participant is the one ended",
          0 == strcmp("fence-lost-nspace", fence_xcast_nspace));
    CHECK("fault: ended with a lost connection",
          PMIX_ERR_LOST_CONNECTION == fence_xcast_status);
    CHECK("fault: the doomed fence is marked aborting", doomed->aborting);
    CHECK("fault: the bystander fence is untouched", !bystander->aborting);
    /* the tracker is not dropped here - it goes when its own release comes
     * back around, which is also what completes the local participants */
    CHECK("fault: both trackers still in flight",
          2 == pmix_list_get_size(&prte_grpcomm_globals.fence_ops));

    /* a second failure must not re-broadcast a release already sent */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
    prte_grpcomm_fence_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("fault: an aborting fence is not ended twice", 1 == fence_xcast_calls);

    /* a revival: local scope with nothing newly failed.  It reshapes the
     * tree as a death does, but rides a forward-first broadcast, so it
     * cannot order a restart - everything in flight ends, bystander
     * included */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_LOCAL;
    prte_grpcomm_fence_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("fault: a revival ends the bystander too", 2 == fence_xcast_calls);
    CHECK("fault: revival released the bystander",
          0 == strcmp("fence-live-nspace", fence_xcast_nspace));
    CHECK("fault: bystander now aborting", bystander->aborting);

    prte_grpcomm_release_bcast = prte_grpcomm_xcast;
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_fault_handler\n");
    }
    return failures;
}

/*
 * The recovery epoch tells one round of a restarted collective from the
 * next, and it is issued by the DVM master and carried on the global failure
 * notice as an absolute value.  The alternative - each daemon counting the
 * notices it has seen - makes the number a function of what a daemon
 * received, so a daemon that missed one is a step behind for the rest of the
 * DVM's life and has every contribution it offers dropped as stale.  A
 * daemon launched into a DVM that has already recovered (an elastic grow
 * after a shrink) has missed all of them, which is why the value has to be
 * something it can simply be told.
 */
static int test_recovery_epoch(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_rml_recovery_status_t status;
    uint32_t first, second;

    /* the master issues the numbers, and they increase strictly.  They do
     * not wait on the master applying them: its own epoch does not move
     * until its broadcast is relayed back to it, and a second failure
     * detected inside that window must not reissue the number the first
     * notice is already carrying - that would collapse two restarts into
     * one, which is a hang rather than a wrong answer */
    first = prte_grpcomm_issue_epoch();
    second = prte_grpcomm_issue_epoch();
    CHECK("epoch: issued values increase", second > first);
    CHECK("epoch: issuing does not move the applied epoch",
          0 == prte_grpcomm_current_epoch());

    /* the state the fault handler walks.  Nothing is in flight, so every
     * restart below is a walk over empty lists - what is under test is the
     * counter, not what it restarts */
    PMIX_CONSTRUCT(&prte_grpcomm_globals.xcast_ops, prte_grpcomm_xcast_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);

    /* the local pass never moves the epoch: the restart has to be
     * simultaneous across the DVM, and only the global notice is */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_LOCAL;
    status.epoch = 4;
    prte_grpcomm_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("epoch: the local pass does not move the epoch",
          0 == prte_grpcomm_current_epoch());

    /* the global notice carries the epoch, and it is adopted as given -
     * not incremented.  A daemon seeing its first notice at 7 must land on
     * 7, exactly where a daemon that saw all six before it lands */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
    status.epoch = 7;
    prte_grpcomm_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("epoch: a global notice is adopted as given",
          7 == prte_grpcomm_current_epoch());

    /* replaying it changes nothing.  This is what makes the value safe to
     * send by more than one route - the WIREUP broadcast a joining daemon
     * receives carries it too, and the two can arrive in either order */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
    status.epoch = 7;
    prte_grpcomm_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("epoch: a replayed notice does not advance it",
          7 == prte_grpcomm_current_epoch());

    /* and an older one cannot walk it back */
    PMIX_CONSTRUCT(&status, prte_rml_recovery_status_t);
    status.scope = PRTE_RML_FAULT_SCOPE_GLOBAL;
    status.epoch = 3;
    prte_grpcomm_fault_handler(&status);
    PMIX_DESTRUCT(&status);
    CHECK("epoch: an older notice does not walk it back",
          7 == prte_grpcomm_current_epoch());

    /* seeding a daemon that joined late - what the WIREUP broadcast does -
     * is the same operation, and lands it where the DVM already is */
    prte_grpcomm_advance_epoch(9);
    CHECK("epoch: a seed carries a late joiner forward",
          9 == prte_grpcomm_current_epoch());

    prte_grpcomm_globals.recovery_epoch = 0;
    PMIX_DESTRUCT(&prte_grpcomm_globals.xcast_ops);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.group_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_recovery_epoch\n");
    }
    return failures;
}

/*
 * Which operation a fence runs is named by PMIX_COLLECT_DATA and by nothing
 * else.  Both halves of that are pinned here: the classifier, which reads the
 * directive out of a caller's info array, and the merge, which is how a daemon
 * decides whether an arriving contribution agrees with what it already knows.
 *
 * Note what the classifier's signature does not take: a payload.  A fence's
 * operation cannot be inferred from whether a participant contributed bytes,
 * because the bytes vary from daemon to daemon while the operation must not -
 * a participant with nothing to publish is fully a participant in an
 * allgather, and since PMIx learned to contribute only what changed that is
 * the ordinary case rather than a corner one.  Deriving the operation from the
 * payload would have daemons disagree about which collective they are running,
 * and a fence has no originator to settle it.
 */
static int test_fence_operation(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_info_t info[2];
    prte_grpcomm_fence_t *coll;
    bool flag;
    int tmo = 30;

    /* No directives at all.  The caller asked to synchronize and said nothing
     * else, and that is a barrier - the absence of the flag has to mean the
     * same as the flag being false, because a caller wanting a plain barrier
     * has no reason to pass anything. */
    CHECK("op: no directives is a barrier",
          PRTE_GRPCOMM_FENCE_OP_BARRIER == prte_grpcomm_fence_op_from_info(NULL, 0));

    flag = true;
    PMIX_INFO_LOAD(&info[0], PMIX_COLLECT_DATA, &flag, PMIX_BOOL);
    CHECK("op: collect true is an allgather",
          PRTE_GRPCOMM_FENCE_OP_ALLGATHER == prte_grpcomm_fence_op_from_info(info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);

    flag = false;
    PMIX_INFO_LOAD(&info[0], PMIX_COLLECT_DATA, &flag, PMIX_BOOL);
    CHECK("op: collect false is a barrier",
          PRTE_GRPCOMM_FENCE_OP_BARRIER == prte_grpcomm_fence_op_from_info(info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);

    /* Present with no value.  PMIx's convention is that the bare presence of
     * an attribute means true, and this has to read it the same way PMIx's own
     * fence does or a caller that set the flag that way would silently be
     * given a barrier and then find its data missing. */
    PMIX_INFO_LOAD(&info[0], PMIX_COLLECT_DATA, NULL, PMIX_BOOL);
    CHECK("op: a valueless collect flag is still true",
          PRTE_GRPCOMM_FENCE_OP_ALLGATHER == prte_grpcomm_fence_op_from_info(info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);

    /* An unrelated directive names no operation and must not be mistaken for
     * one; and the flag is still found when it is not the first entry. */
    PMIX_INFO_LOAD(&info[0], PMIX_TIMEOUT, &tmo, PMIX_INT);
    CHECK("op: an unrelated directive leaves it a barrier",
          PRTE_GRPCOMM_FENCE_OP_BARRIER == prte_grpcomm_fence_op_from_info(info, 1));
    flag = true;
    PMIX_INFO_LOAD(&info[1], PMIX_COLLECT_DATA, &flag, PMIX_BOOL);
    CHECK("op: the flag is found past the first entry",
          PRTE_GRPCOMM_FENCE_OP_ALLGATHER == prte_grpcomm_fence_op_from_info(info, 2));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* The merge.  A tracker that has heard nothing adopts; one that has heard
     * something requires agreement. */
    coll = PMIX_NEW(prte_grpcomm_fence_t);
    CHECK("merge: an unknown tracker adopts",
          prte_grpcomm_fence_op_merge(coll, PRTE_GRPCOMM_FENCE_OP_ALLGATHER));
    CHECK("merge: and records what it adopted",
          PRTE_GRPCOMM_FENCE_OP_ALLGATHER == coll->op);
    CHECK("merge: the same answer again agrees",
          prte_grpcomm_fence_op_merge(coll, PRTE_GRPCOMM_FENCE_OP_ALLGATHER));
    /* An arrival that names no operation tells us nothing, so it cannot
     * disagree with anything either - it must not be read as a barrier. */
    CHECK("merge: an unknown arrival cannot disagree",
          prte_grpcomm_fence_op_merge(coll, PRTE_GRPCOMM_FENCE_OP_UNKNOWN));
    CHECK("merge: and does not disturb what was recorded",
          PRTE_GRPCOMM_FENCE_OP_ALLGATHER == coll->op);
    /* The disagreement this whole mechanism exists to catch.  It has to be
     * caught here because it is otherwise invisible: a barrier now puts
     * nothing on the wire, so PMIx's own per-blob collect-flag comparison
     * never sees the two answers together. */
    CHECK("merge: the opposite operation disagrees",
          !prte_grpcomm_fence_op_merge(coll, PRTE_GRPCOMM_FENCE_OP_BARRIER));
    CHECK("merge: and a disagreement changes nothing",
          PRTE_GRPCOMM_FENCE_OP_ALLGATHER == coll->op);
    PMIX_RELEASE(coll);

    /* the same, adopting the other way round, so neither operation is
     * privileged by the order the tests happen to run in */
    coll = PMIX_NEW(prte_grpcomm_fence_t);
    CHECK("merge: an unknown tracker adopts a barrier too",
          prte_grpcomm_fence_op_merge(coll, PRTE_GRPCOMM_FENCE_OP_BARRIER));
    CHECK("merge: barrier recorded",
          PRTE_GRPCOMM_FENCE_OP_BARRIER == coll->op);
    CHECK("merge: an allgather against a barrier disagrees",
          !prte_grpcomm_fence_op_merge(coll, PRTE_GRPCOMM_FENCE_OP_ALLGATHER));
    PMIX_RELEASE(coll);

    /* The purpose merges the same way.  It is what the DVM master acts on
     * when the fence converges - a connect is recorded there and a disconnect
     * dropped - so a connect and a plain fence over the same participants
     * must not be allowed to run as one collective. */
    coll = PMIX_NEW(prte_grpcomm_fence_t);
    CHECK("purpose: an unknown tracker adopts",
          prte_grpcomm_fence_purpose_merge(coll, PRTE_GRPCOMM_FENCE_FOR_CONNECT));
    CHECK("purpose: and records it", PRTE_GRPCOMM_FENCE_FOR_CONNECT == coll->purpose);
    CHECK("purpose: the same again agrees",
          prte_grpcomm_fence_purpose_merge(coll, PRTE_GRPCOMM_FENCE_FOR_CONNECT));
    CHECK("purpose: an unknown arrival cannot disagree",
          prte_grpcomm_fence_purpose_merge(coll, PRTE_GRPCOMM_FENCE_FOR_UNKNOWN));
    CHECK("purpose: a plain fence disagrees with a connect",
          !prte_grpcomm_fence_purpose_merge(coll, PRTE_GRPCOMM_FENCE_FOR_FENCE));
    CHECK("purpose: so does a disconnect",
          !prte_grpcomm_fence_purpose_merge(coll, PRTE_GRPCOMM_FENCE_FOR_DISCONNECT));
    CHECK("purpose: and a disagreement changes nothing",
          PRTE_GRPCOMM_FENCE_FOR_CONNECT == coll->purpose);
    PMIX_RELEASE(coll);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_operation\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* Build a throwaway signature naming one proc, so the tests below have
 * distinct collectives to talk about without a job to resolve them against. */
static void gen_sig(prte_grpcomm_fence_signature_t *sig, const char *nspace,
                    pmix_rank_t rank)
{
    PMIX_CONSTRUCT(sig, prte_grpcomm_fence_signature_t);
    sig->sz = 1;
    PMIX_PROC_CREATE(sig->signature, 1);
    PMIX_LOAD_PROCID(&sig->signature[0], nspace, rank);
}
#endif

#if PRTE_TEST_GRPCOMM_INTERNALS
static void gen_job_over(const char *name)
{
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, name);
    prte_grpcomm_job_done(ns);
}
#endif

/*
 * Telling one round over a signature from the next.
 *
 * A fence signature is only its participant list, so a contribution that
 * outlived the release ending its fence is otherwise indistinguishable from
 * the first contribution to the next fence over the same procs - and the
 * second one converges early on the first one's data.  What makes that
 * reachable is abort_fence_op(), which ends a fence while contributions are
 * still climbing the tree.
 *
 * The counter is driven by releases, and UNKNOWN is load-bearing: it is the
 * state of a daemon grown into the DVM after the job started, which has
 * released none of the earlier rounds.  It must not be confused with round 0,
 * which every other daemon has long since retired.
 */
static int test_fence_generation(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_grpcomm_fence_signature_t a, b;
    size_t i;

    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_generations, pmix_list_t);
    gen_sig(&a, "gen-nspace-a", PMIX_RANK_WILDCARD);
    gen_sig(&b, "gen-nspace-b", PMIX_RANK_WILDCARD);

    /* Nothing released yet, on a daemon that has been here since the start.
     * The answer is round 0, and that is what bootstraps the counter: if an
     * unseen signature answered "no claim" instead, no first round would ever
     * be established, every contribution would be stamped UNKNOWN for ever,
     * and the whole mechanism would be inert. */
    prte_grpcomm_fence_note_join(false);
    CHECK("gen: an original daemon starts an unseen signature at 0",
          0 == prte_grpcomm_fence_gen_next(&a));
    CHECK("gen: round 0 is not stale before it has been released",
          !prte_grpcomm_fence_gen_is_stale(&a, 0));
    CHECK("gen: ...nor is a later one",
          !prte_grpcomm_fence_gen_is_stale(&a, 7));

    /* ...and the same question on a daemon a grow added answers differently.
     * It cannot claim 0 - every daemon that has been present is past it and
     * would drop a 0 as ancient, hanging the fence - so it says it does not
     * know, which a receiver takes into whatever round is current. */
    prte_grpcomm_globals.joined_late_known = false;
    prte_grpcomm_fence_note_join(true);
    CHECK("gen: a daemon that joined late answers UNKNOWN instead",
          PRTE_GRPCOMM_FENCE_GEN_UNKNOWN == prte_grpcomm_fence_gen_baseline());
    CHECK("gen: ...and that is what an unseen signature gives it",
          PRTE_GRPCOMM_FENCE_GEN_UNKNOWN == prte_grpcomm_fence_gen_next(&b));

    /* The flag is settled by the FIRST wireup and never revised - a later one
     * describes a DVM this daemon is already part of. */
    prte_grpcomm_fence_note_join(false);
    CHECK("gen: a later wireup does not revise how we joined",
          PRTE_GRPCOMM_FENCE_GEN_UNKNOWN == prte_grpcomm_fence_gen_baseline());

    /* back to an original daemon for the rest */
    prte_grpcomm_globals.joined_late_known = false;
    prte_grpcomm_fence_note_join(false);

    /* An UNKNOWN stamp is silence, never staleness.  This is what a
     * newly-grown daemon sends, and dropping it would hang the fence it is
     * legitimately joining. */
    prte_grpcomm_fence_gen_record(&a, 4);
    CHECK("gen: an UNKNOWN stamp is never stale",
          !prte_grpcomm_fence_gen_is_stale(&a, PRTE_GRPCOMM_FENCE_GEN_UNKNOWN));

    /* Recording a release moves us to the next round. */
    CHECK("gen: releasing 4 puts the next fence at 5",
          5 == prte_grpcomm_fence_gen_next(&a));
    CHECK("gen: round 4 is now stale", prte_grpcomm_fence_gen_is_stale(&a, 4));
    CHECK("gen: as is anything below it",
          prte_grpcomm_fence_gen_is_stale(&a, 0));
    CHECK("gen: but the round we are on is not",
          !prte_grpcomm_fence_gen_is_stale(&a, 5));
    CHECK("gen: nor is one ahead of us",
          !prte_grpcomm_fence_gen_is_stale(&a, 6));

    /* Adopt, do not increment.  A daemon that missed rounds must be able to
     * jump straight to the true number rather than count from its arrival. */
    prte_grpcomm_fence_gen_record(&a, 20);
    CHECK("gen: a release adopts its generation rather than incrementing",
          21 == prte_grpcomm_fence_gen_next(&a));

    /* ...and a release that arrives out of order cannot walk it backwards,
     * which would un-stale contributions already correctly dropped. */
    prte_grpcomm_fence_gen_record(&a, 6);
    CHECK("gen: an out-of-order release does not move it back",
          21 == prte_grpcomm_fence_gen_next(&a));

    /* Signatures are independent - a fence over other procs is another
     * collective entirely, and must not inherit this one's count. */
    /* ...and it moved only for the signature it was recorded against. b is
     * still at its baseline rather than having inherited a's count. */
    CHECK("gen: a different signature is untouched",
          0 == prte_grpcomm_fence_gen_next(&b));

    /* However many other signatures are fenced over, this one's count stays:
     * a fence over it may be under way, with contributions already in that
     * name the round. */
    for (i = 0; i < 200; i++) {
        prte_grpcomm_fence_signature_t t;
        char ns[PMIX_MAX_NSLEN + 1];
        snprintf(ns, sizeof(ns), "gen-fill-%zu", i);
        gen_sig(&t, ns, PMIX_RANK_WILDCARD);
        prte_grpcomm_fence_gen_record(&t, 0);
        PMIX_DESTRUCT(&t);
    }
    CHECK("gen: other signatures do not cost this one its count",
          21 == prte_grpcomm_fence_gen_next(&a));

    /* It goes when a job it names ends, and only then. */
    gen_job_over("gen-fill-0");
    CHECK("gen: a job's end drops its own signature",
          200 == pmix_list_get_size(&prte_grpcomm_globals.fence_generations));
    gen_job_over("");
    CHECK("gen: ...and an empty name drops nothing",
          200 == pmix_list_get_size(&prte_grpcomm_globals.fence_generations));
    {
        prte_grpcomm_fence_signature_t two;

        /* one that names two jobs goes with the first of them to end */
        PMIX_CONSTRUCT(&two, prte_grpcomm_fence_signature_t);
        two.sz = 2;
        PMIX_PROC_CREATE(two.signature, 2);
        PMIX_LOAD_PROCID(&two.signature[0], "gen-nspace-a", PMIX_RANK_WILDCARD);
        PMIX_LOAD_PROCID(&two.signature[1], "gen-nspace-b", PMIX_RANK_WILDCARD);
        prte_grpcomm_fence_gen_record(&two, 3);
        gen_job_over("gen-nspace-b");
        CHECK("gen: a signature of two jobs goes with either",
              0 == prte_grpcomm_fence_gen_next(&two));
        CHECK("gen: ...and that of the job still running stays",
              21 == prte_grpcomm_fence_gen_next(&a));
        PMIX_DESTRUCT(&two);
    }

    PMIX_DESTRUCT(&a);
    PMIX_DESTRUCT(&b);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_generations);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_generations, pmix_list_t);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_generation\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
static void grp_gen_sig(prte_grpcomm_group_signature_t *sig, const char *grpid,
                        pmix_group_operation_t op)
{
    PMIX_CONSTRUCT(sig, prte_grpcomm_group_signature_t);
    sig->groupID = strdup(grpid);
    sig->op = op;
}
#endif

/*
 * Telling one group operation over a (groupID, op) from the next.
 *
 * A group ID is the application's to choose and legal to reuse once the
 * operation that used it is over - MPI_Comm_create_from_group's stringtag
 * becomes one verbatim - so a contribution says nothing about WHICH
 * operation of that name it belongs to. This used to be a boolean memo of
 * released operations, forgotten again when a local client started another
 * of the same name; that could not work on a daemon relaying for its subtree
 * with no local client of its own to do the forgetting, and a group rollup
 * routinely has those. On one, every contribution to the second operation of
 * a reused name was discarded, hanging it.
 *
 * So it counts releases, and the number rides the wire. These are the
 * decisions that mechanism turns on; the DVM-level races are the
 * dockerswarm harness's job.
 */
static int test_group_generation(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_grpcomm_group_signature_t a, b, d;
    size_t i;
    bool kept = true;

    /* Construct, do not destruct first: grpcomm's init has not run in this
     * binary, so the list has no object magic yet and destructing it would
     * assert. The fence twin does the same. */
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);

    grp_gen_sig(&a, "gen-group-a", PMIX_GROUP_CONSTRUCT);
    grp_gen_sig(&b, "gen-group-b", PMIX_GROUP_CONSTRUCT);
    /* same NAME as a, different operation - the memo is keyed on both */
    grp_gen_sig(&d, "gen-group-a", PMIX_GROUP_DESTRUCT);

    /* Nothing released yet, on a daemon that has been here since the start.
     * The answer is round 0, and that is what bootstraps the counter: if an
     * unseen name answered "no claim" instead, no first round would ever be
     * established, every contribution would be stamped UNKNOWN for ever, and
     * the whole mechanism would be inert. */
    prte_grpcomm_fence_note_join(false);
    CHECK("grp gen: an original daemon starts an unseen name at 0",
          0 == prte_grpcomm_group_gen_next(&a));
    CHECK("grp gen: round 0 is not stale before it has been released",
          !prte_grpcomm_group_gen_is_stale(&a, 0));
    CHECK("grp gen: ...nor is a later one",
          !prte_grpcomm_group_gen_is_stale(&a, 7));

    /* ...and the same question on a daemon a grow added answers differently.
     * It cannot claim 0 - every daemon that has been present is past it and
     * would drop a 0 as ancient, hanging the operation - so it says it does
     * not know, which a receiver takes into whatever round is current. */
    prte_grpcomm_globals.joined_late_known = false;
    prte_grpcomm_fence_note_join(true);
    CHECK("grp gen: a daemon that joined late answers UNKNOWN instead",
          PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == prte_grpcomm_group_gen_baseline());
    CHECK("grp gen: ...and that is what an unseen name gives it",
          PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == prte_grpcomm_group_gen_next(&b));

    /* back to an original daemon for the rest */
    prte_grpcomm_globals.joined_late_known = false;
    prte_grpcomm_fence_note_join(false);

    /* An UNKNOWN stamp is silence, never staleness. This is what a
     * newly-grown daemon sends, and dropping it would hang the operation it
     * is legitimately joining. */
    prte_grpcomm_group_gen_record(&a, 4);
    CHECK("grp gen: an UNKNOWN stamp is never stale",
          !prte_grpcomm_group_gen_is_stale(&a, PRTE_GRPCOMM_GROUP_GEN_UNKNOWN));

    /* Recording a release moves us to the next round. */
    CHECK("grp gen: releasing 4 puts the next operation at 5",
          5 == prte_grpcomm_group_gen_next(&a));
    CHECK("grp gen: round 4 is now stale",
          prte_grpcomm_group_gen_is_stale(&a, 4));
    CHECK("grp gen: as is anything below it",
          prte_grpcomm_group_gen_is_stale(&a, 0));
    CHECK("grp gen: but the round we are on is not",
          !prte_grpcomm_group_gen_is_stale(&a, 5));
    CHECK("grp gen: nor is one ahead of us",
          !prte_grpcomm_group_gen_is_stale(&a, 6));

    /* THE BUG THIS REPLACED. The boolean memo answered "already released"
     * to every later contribution to a reused name, which is what hung the
     * second operation. A round at or above where we are must be accepted. */
    CHECK("grp gen: the operation after a release is NOT treated as a "
          "straggler",
          !prte_grpcomm_group_gen_is_stale(&a, prte_grpcomm_group_gen_next(&a)));

    /* Adopt, do not increment. A daemon that missed rounds must be able to
     * jump straight to the true number rather than count from its arrival. */
    prte_grpcomm_group_gen_record(&a, 20);
    CHECK("grp gen: a release adopts its generation rather than incrementing",
          21 == prte_grpcomm_group_gen_next(&a));

    /* ...and a release that arrives out of order cannot walk it backwards,
     * which would un-stale contributions already correctly dropped. */
    prte_grpcomm_group_gen_record(&a, 6);
    CHECK("grp gen: an out-of-order release does not move it back",
          21 == prte_grpcomm_group_gen_next(&a));

    /* A different name is another operation entirely and must not inherit
     * this one's count. */
    CHECK("grp gen: a different group ID is untouched",
          0 == prte_grpcomm_group_gen_next(&b));

    /* ...and neither is the same name under the other operation. A construct
     * and a destruct of one group are distinct collectives; sharing a
     * counter would have one's release stale the other's contributions. */
    CHECK("grp gen: the same name under a different op is untouched",
          0 == prte_grpcomm_group_gen_next(&d));
    prte_grpcomm_group_gen_record(&d, 0);
    CHECK("grp gen: ...and recording against it leaves the construct alone",
          21 == prte_grpcomm_group_gen_next(&a));
    CHECK("grp gen: ...while the destruct advances on its own",
          1 == prte_grpcomm_group_gen_next(&d));

    /* The memo is bounded. Eviction is a graceful loss - that name returns
     * to the old behaviour - but the list must not grow without end on a
     * long-lived DVM that runs many differently-named group operations. */
    for (i = 0; i < PRTE_GRPCOMM_GROUP_MEMO_MAX + 8; i++) {
        prte_grpcomm_group_signature_t t;
        char id[64];
        snprintf(id, sizeof(id), "gen-grp-fill-%zu", i);
        grp_gen_sig(&t, id, PMIX_GROUP_CONSTRUCT);
        prte_grpcomm_group_gen_record(&t, 0);
        PMIX_DESTRUCT(&t);
    }
    CHECK("grp gen: the memo stays bounded",
          PRTE_GRPCOMM_GROUP_MEMO_MAX >=
              pmix_list_get_size(&prte_grpcomm_globals.completed_group_ops));

    /* ...and a name dropped from it is not taken for a new one, which would
     * be numbered from 0 while others are still at the count it had */
    CHECK("grp gen: a name that was dropped has no number, rather than 0",
          PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == prte_grpcomm_group_gen_next(&a));
    CHECK("grp gen: ...nor has any other with no entry",
          PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == prte_grpcomm_group_gen_next(&b));
    CHECK("grp gen: ...nor is any round of them stale",
          !prte_grpcomm_group_gen_is_stale(&a, 0));
    CHECK("grp gen: the highest count dropped is kept",
          21 == prte_grpcomm_globals.group_gen_floor);

    /* a name still being used is not the next to go */
    prte_grpcomm_group_gen_record(&a, 30);
    for (i = 0; i < 2 * PRTE_GRPCOMM_GROUP_MEMO_MAX; i++) {
        prte_grpcomm_group_signature_t t;
        char id[64];
        snprintf(id, sizeof(id), "gen-grp-more-%zu", i);
        grp_gen_sig(&t, id, PMIX_GROUP_CONSTRUCT);
        prte_grpcomm_group_gen_record(&t, 0);
        PMIX_DESTRUCT(&t);
        if (0 == i % 100) {
            /* looked at first: recording it would put it back */
            if (31 + (uint32_t) i / 100 != prte_grpcomm_group_gen_next(&a)) {
                kept = false;
            }
            prte_grpcomm_group_gen_record(&a, 31 + (uint32_t) i / 100);
        }
    }
    CHECK("grp gen: a name in use outlives many that are not", kept);
    prte_grpcomm_globals.group_gen_floor = 0;

    PMIX_DESTRUCT(&a);
    PMIX_DESTRUCT(&b);
    PMIX_DESTRUCT(&d);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_group_generation\n");
    }
    return failures;
}

/*
 * The release tree: the second topology, derived rather than agreed.
 *
 * What matters is not whether one daemon's answer looks right but whether all
 * the answers fit together - every live daemon except the root has exactly
 * one parent, that parent claims it as a child, and everyone reaches the
 * root. A derivation that disagreed with itself would satisfy a
 * single-daemon check and strand a subtree in the field.
 */
static int check_release_tree(const char *label)
{
    int failures = 0;
    pmix_rank_t r, live = 0, root = PMIX_RANK_INVALID, reached = 0;
    pmix_rank_t *parent_of;
    char buf[160];

    parent_of = (pmix_rank_t *) malloc(prte_rml_base.n_dmns * sizeof(pmix_rank_t));
    if (NULL == parent_of) {
        return 1;
    }
    for (r = 0; r < prte_rml_base.n_dmns; r++) {
        parent_of[r] = PMIX_RANK_INVALID;
    }

    for (r = 0; r < prte_rml_base.n_dmns; r++) {
        pmix_rank_t parent = PMIX_RANK_INVALID, *kids = NULL;
        size_t nkids = 0, i;

        if (!prte_rml_is_node_up(r)) {
            continue;
        }
        live++;
        if (PRTE_SUCCESS != prte_rml_release_tree(r, &parent, &kids, &nkids)) {
            snprintf(buf, sizeof(buf), "%s: a live rank %u got no tree", label, r);
            CHECK(buf, false);
            continue;
        }
        if (PMIX_RANK_INVALID == parent) {
            if (PMIX_RANK_INVALID != root) {
                snprintf(buf, sizeof(buf), "%s: a second root at %u", label, r);
                CHECK(buf, false);
            }
            root = r;
        } else {
            parent_of[r] = parent;
            /* a parent must be alive - promoting past a dead ancestor is the
             * whole point of sharing the routing tree's machinery */
            if (!prte_rml_is_node_up(parent)) {
                snprintf(buf, sizeof(buf), "%s: %u's parent %u is dead",
                         label, r, parent);
                CHECK(buf, false);
            }
        }
        /* every child claimed must name us back */
        for (i = 0; i < nkids; i++) {
            pmix_rank_t cp = PMIX_RANK_INVALID, *ck = NULL;
            size_t cn = 0;
            if (!prte_rml_is_node_up(kids[i])) {
                snprintf(buf, sizeof(buf), "%s: %u claims dead child %u",
                         label, r, kids[i]);
                CHECK(buf, false);
                continue;
            }
            if (PRTE_SUCCESS == prte_rml_release_tree(kids[i], &cp, &ck, &cn)) {
                if (cp != r) {
                    snprintf(buf, sizeof(buf),
                             "%s: %u claims %u as a child, but %u's parent is %u",
                             label, r, kids[i], kids[i], cp);
                    CHECK(buf, false);
                }
                if (NULL != ck) {
                    free(ck);
                }
            }
        }
        if ((size_t) prte_rml_base.radix2 < nkids) {
            snprintf(buf, sizeof(buf), "%s: rank %u has %d children, over radix",
                     label, r, (int) nkids);
            CHECK(buf, false);
        }
        if (NULL != kids) {
            free(kids);
        }
    }

    snprintf(buf, sizeof(buf), "%s: exactly one root", label);
    CHECK(buf, PMIX_RANK_INVALID != root || 0 == live);

    for (r = 0; r < prte_rml_base.n_dmns; r++) {
        pmix_rank_t walk = r;
        int hops = 0;
        if (!prte_rml_is_node_up(r)) {
            continue;
        }
        while (PMIX_RANK_INVALID != parent_of[walk] && hops <= (int) live) {
            walk = parent_of[walk];
            hops++;
        }
        if (walk == root && hops <= (int) live) {
            reached++;
        }
    }
    snprintf(buf, sizeof(buf), "%s: every live daemon reaches the root", label);
    CHECK(buf, reached == live);

    free(parent_of);
    return failures;
}

/* How many edges move when one daemon dies?  This is the number that decided
 * the design: promoting in place moves the edges below the casualty, while
 * renumbering over the live daemons moves roughly half the tree - and every
 * moved edge is a lateral connection to open while the DVM is recovering. */
static int count_moved_edges(pmix_rank_t victim)
{
    pmix_rank_t r, before[128], moved = 0;

    for (r = 0; r < prte_rml_base.n_dmns && r < 128; r++) {
        pmix_rank_t p = PMIX_RANK_INVALID, *k = NULL;
        size_t n = 0;
        before[r] = PMIX_RANK_INVALID;
        if (prte_rml_is_node_up(r) &&
            PRTE_SUCCESS == prte_rml_release_tree(r, &p, &k, &n)) {
            before[r] = p;
            if (NULL != k) { free(k); }
        }
    }
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, victim);
    for (r = 0; r < prte_rml_base.n_dmns && r < 128; r++) {
        pmix_rank_t p = PMIX_RANK_INVALID, *k = NULL;
        size_t n = 0;
        if (r == victim || !prte_rml_is_node_up(r)) {
            continue;
        }
        if (PRTE_SUCCESS == prte_rml_release_tree(r, &p, &k, &n)) {
            if (p != before[r]) {
                moved++;
            }
            if (NULL != k) { free(k); }
        }
    }
    pmix_bitmap_clear_bit(&prte_rml_base.failed_dmns, victim);
    return (int) moved;
}

static int test_release_tree(void)
{
    int failures = 0;
    pmix_rank_t save_dmns = prte_rml_base.n_dmns;
    int save_r2 = prte_rml_base.radix2, moved;
    pmix_rank_t p = PMIX_RANK_INVALID, *k = NULL;
    size_t n = 0;

    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 128);

    /* several radices, and sizes that are not powers of them - a complete
     * tree is the easy case and not the one that breaks */
    prte_rml_base.n_dmns = 16;
    prte_rml_base.radix2 = 2;  failures += check_release_tree("16 daemons radix 2");
    prte_rml_base.radix2 = 3;  failures += check_release_tree("16 daemons radix 3");
    prte_rml_base.radix2 = 64; failures += check_release_tree("16 daemons radix 64");
    prte_rml_base.n_dmns = 1;  failures += check_release_tree("1 daemon");
    prte_rml_base.n_dmns = 2;  failures += check_release_tree("2 daemons");
    prte_rml_base.n_dmns = 7;  failures += check_release_tree("7 daemons radix 3");
    prte_rml_base.n_dmns = 13; failures += check_release_tree("13 daemons radix 3");

    /* the release radix is genuinely independent of the routing radix */
    prte_rml_base.n_dmns = 16;
    prte_rml_base.radix2 = 3;
    CHECK("release tree: radix2 is not the routing radix",
          prte_rml_base.radix2 != prte_rml_base.radix || 3 == prte_rml_base.radix);

    /* failures: a dead node is promoted past, not routed to */
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 1);
    failures += check_release_tree("16 daemons, an interior daemon dead");
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 5);
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 11);
    failures += check_release_tree("16 daemons, several dead");
    pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);

    /* ...and the property that chose promotion over renumbering. Losing one
     * daemon must disturb a bounded neighbourhood, not half the tree. */
    prte_rml_base.n_dmns = 64;
    prte_rml_base.radix2 = 3;
    moved = count_moved_edges(1);
    CHECK("release tree: losing a daemon moves few edges, not half the tree",
          moved <= 2 * prte_rml_base.radix2);

    /* a radix below 2 is not a degenerate tree, it is a division by zero */
    prte_rml_base.radix2 = 1;
    CHECK("release tree: radix below 2 is refused",
          PRTE_SUCCESS != prte_rml_release_tree(0, &p, &k, &n));
    prte_rml_base.radix2 = save_r2;

    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    prte_rml_base.n_dmns = save_dmns;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_release_tree\n");
    }
    return failures;
}

/*
 * A controller asked to fence over a namespace it has no map for - a tool
 * connected to it, say - hosts those participants itself, and says so by
 * counting itself in.  What it must not do is stop reading the signature
 * there: the daemons hosting the entries after that one are participants
 * too.  Stopping used to leave the rollup expecting nobody, so the
 * controller released the answer on its own contribution before anyone else
 * had reported.
 */
static int test_fence_tracker_mapless(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_grpcomm_fence_signature_t sig;
    prte_grpcomm_fence_t *coll;
    prte_job_t *mapped;
    pmix_rank_t save_rank = PRTE_PROC_MY_NAME->rank;
    pmix_nspace_t save_nspace, mapped_nspace;
    bool have_self = false, have_host = false;
    size_t n;

    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    PMIX_LOAD_NSPACE(save_nspace, PRTE_PROC_MY_NAME->nspace);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-unit-dvm");
    PRTE_PROC_MY_NAME->rank = 0;

    /* no map at all for the first; the second has one, and its rank 3 sits
     * on daemon 3 */
    build_job("fence-mapless", 1);
    build_job("fence-mapped", 4);
    PMIX_LOAD_NSPACE(mapped_nspace, "fence-mapped");
    mapped = prte_get_job_data_object(mapped_nspace);
    mapped->map = PMIX_NEW(prte_job_map_t);
    mapped->map->num_nodes = 4;

    PMIX_CONSTRUCT(&sig, prte_grpcomm_fence_signature_t);
    sig.sz = 2;
    PMIX_PROC_CREATE(sig.signature, 2);
    PMIX_LOAD_PROCID(&sig.signature[0], "fence-mapless", 0);
    PMIX_LOAD_PROCID(&sig.signature[1], "fence-mapped", 3);
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    CHECK("mapless: the signature resolves", NULL != coll);
    if (NULL != coll) {
        for (n = 0; n < coll->ndmns; n++) {
            if (0 == coll->dmns[n]) {
                have_self = true;
            } else if (3 == coll->dmns[n]) {
                have_host = true;
            }
        }
        CHECK("mapless: the controller counts itself in", have_self);
        CHECK("mapless: and the entry after it is still resolved", have_host);
        CHECK("mapless: nobody else", 2 == coll->ndmns);
    }
    PMIX_DESTRUCT(&sig);

    PRTE_PROC_MY_NAME->rank = save_rank;
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, save_nspace);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_tracker_mapless\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
static int failing_release_calls;

/* Refuse the first release, accept everything after it - what a controller
 * sees when it cannot emit a fence's answer but can still emit the smaller
 * abort. */
static int stub_release_fails_once(prte_rml_tag_t tag, pmix_data_buffer_t *msg)
{
    failing_release_calls++;
    if (1 == failing_release_calls) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    return stub_xcast(tag, msg);
}
#endif

/*
 * A controller whose fence has converged must get an answer out, even when
 * the answer itself cannot be sent.  Convergence latches the tracker, and the
 * recovery restart deliberately leaves a converged tracker alone on the
 * controller - its release is supposed to be on the wire already - so a
 * release that failed to go out used to leave every participant in the DVM
 * blocked for good.  The controller now falls back to the abort, which is
 * only a signature and a status.
 *
 * Driven through the restart because that is the one way to converge a fence
 * with no message in hand: a tracker whose daemon set resolves to nobody is
 * complete the moment its expectation is recomputed.
 */
static int test_fence_release_failure(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_grpcomm_fence_t *coll;
    uint32_t epoch;

    PMIX_CONSTRUCT(&prte_grpcomm_globals.xcast_ops, prte_grpcomm_xcast_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);

    coll = add_fence_op("fence-release-fails");
    coll->nexpected = 1;
    coll->nreported = 0;

    prte_grpcomm_release_bcast = stub_release_fails_once;
    failing_release_calls = 0;
    fence_xcast_calls = 0;

    epoch = prte_grpcomm_current_epoch() + 1;
    prte_grpcomm_advance_epoch(epoch);

    CHECK("release failure: the fence converged", coll->converged);
    CHECK("release failure: the release was attempted, then the abort",
          2 == failing_release_calls);
    CHECK("release failure: the abort went out", 1 == fence_xcast_calls);
    CHECK("release failure: the abort is a release on the fence tag",
          PRTE_RML_TAG_FENCE_RELEASE == fence_xcast_tag);
    CHECK("release failure: the abort carries a failure",
          PMIX_SUCCESS != fence_xcast_status);
    CHECK("release failure: the tracker is being torn down", coll->aborting);

    prte_grpcomm_release_bcast = prte_grpcomm_xcast;
    prte_grpcomm_globals.recovery_epoch = 0;
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_DESTRUCT(&prte_grpcomm_globals.xcast_ops);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.group_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_release_failure\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* how many departures the sender of the next forward knows of */
static uint32_t xcast_forward_version = 0;

/* A forward, packed the way pack_forward_msg() packs one. An op id of zero is
 * an originator's relay, which the controller numbers on receipt. */
static pmix_data_buffer_t *xcast_forward_tagged(prte_grpcomm_topology_t topo, size_t op_id,
                                                pmix_rank_t span, prte_rml_tag_t tag)
{
    pmix_data_buffer_t *buf;
    uint8_t t = (uint8_t) topo;
    uint32_t version = xcast_forward_version;
    pmix_rank_t ack_id = 0;
    bool compressed = false;
    char payload[] = "payload";
    pmix_byte_object_t bo;

    bo.bytes = payload;
    bo.size = sizeof(payload);
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_UINT8);
    (void) PMIx_Data_pack(NULL, buf, &op_id, 1, PMIX_SIZE);
    (void) PMIx_Data_pack(NULL, buf, &version, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &span, 1, PMIX_PROC_RANK);
    (void) PMIx_Data_pack(NULL, buf, &ack_id, 1, PMIX_PROC_RANK);
    (void) PMIx_Data_pack(NULL, buf, &tag, 1, PRTE_RML_TAG);
    (void) PMIx_Data_pack(NULL, buf, &compressed, 1, PMIX_BOOL);
    (void) PMIx_Data_pack(NULL, buf, &bo, 1, PMIX_BYTE_OBJECT);
    return buf;
}

/* ...for no tag in particular */
static pmix_data_buffer_t *xcast_forward_from(prte_grpcomm_topology_t topo, size_t op_id,
                                              pmix_rank_t span)
{
    return xcast_forward_tagged(topo, op_id, span, PRTE_RML_TAG_INVALID);
}

/* ...from a sender whose tree spans the daemons ours does */
static pmix_data_buffer_t *xcast_forward(prte_grpcomm_topology_t topo, size_t op_id)
{
    return xcast_forward_from(topo, op_id, prte_rml_base.n_dmns);
}
#endif

/*
 * Every tree numbers its broadcasts from 1, so an op id names one broadcast
 * per tree and the in-flight list holds broadcasts of both trees at once.
 * The lookup and the insertion used to compare the id alone: a routing-tree
 * broadcast arriving while a release-tree broadcast of the same number was
 * still in flight was taken for a duplicate of it, and was never forwarded or
 * delivered - a lost launch message, or a lost fence release.
 *
 * Driven on the controller, which numbers every broadcast itself.  The
 * release op is held in flight with the forward-delay knob (which by design
 * never holds the routing tree), and the routing op has no children, so it
 * completes on receipt - or would, if it were not mistaken for the other.
 */
static int test_xcast_tree_identity(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_data_buffer_t *buf;
    pmix_proc_t self;
    pmix_rank_t save_dmns = prte_rml_base.n_dmns;
    int save_r2 = prte_rml_base.radix2;
    int save_nchildren = prte_rml_base.n_children;
    int save_delay = prte_grpcomm_globals.xcast_delay_ms;
    int save_vpid = prte_grpcomm_globals.xcast_delay_vpid;
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    prte_grpcomm_tree_state_t *routing, *release;

    /* the held forward arms a timer, and delivery posts the payload - both
     * need an event base, which prte_init_util() does not open.  Nothing
     * runs the loop, so neither is ever dispatched */
    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [xcast identity]: cannot open an event base\n");
        return 1;
    }

    PMIX_CONSTRUCT(&prte_grpcomm_globals.xcast_ops, prte_grpcomm_xcast_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    routing = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_ROUTING];
    release = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_RELEASE];

    /* the controller has one release-tree child and no routing-tree ones;
     * it broadcasts only as a daemon of a DVM, which has a namespace */
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "xcast-test-dvm", 0);
    prte_rml_base.n_dmns = 2;
    prte_rml_base.radix2 = 4;
    prte_rml_base.n_children = 0;
    prte_grpcomm_globals.xcast_delay_ms = 1000000;
    prte_grpcomm_globals.xcast_delay_vpid = -1;
    PMIX_LOAD_PROCID(&self, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);

    buf = xcast_forward(PRTE_GRPCOMM_TOPO_RELEASE, 0);
    prte_grpcomm_xcast_recv(PRTE_SUCCESS, &self, buf, PRTE_RML_TAG_XCAST, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("xcast identity: the release op is numbered 1", 1 == release->op_id_inited);
    CHECK("xcast identity: the release op is held in flight",
          1 == pmix_list_get_size(&prte_grpcomm_globals.xcast_ops.ops));

    buf = xcast_forward(PRTE_GRPCOMM_TOPO_ROUTING, 0);
    prte_grpcomm_xcast_recv(PRTE_SUCCESS, &self, buf, PRTE_RML_TAG_XCAST, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("xcast identity: the routing op is numbered 1 too", 1 == routing->op_id_inited);
    CHECK("xcast identity: the routing op completed rather than being taken "
          "for the release op", 1 == routing->op_id_completed);
    CHECK("xcast identity: the release op is still in flight",
          0 == release->op_id_completed &&
          1 == pmix_list_get_size(&prte_grpcomm_globals.xcast_ops.ops));

    /* and an ack is counted against the op of its own tree: a routing-tree
     * ack for op 1 must not complete the release op 1 still waiting on its
     * child */
    PMIX_DATA_BUFFER_CREATE(buf);
    {
        uint8_t t = (uint8_t) PRTE_GRPCOMM_TOPO_ROUTING;
        size_t op_id = 1;
        pmix_rank_t ack_id = 0;
        bool is_request = false;
        (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &op_id, 1, PMIX_SIZE);
        (void) PMIx_Data_pack(NULL, buf, &prte_rml_base.n_dmns, 1, PMIX_PROC_RANK);
        (void) PMIx_Data_pack(NULL, buf, &ack_id, 1, PMIX_PROC_RANK);
        (void) PMIx_Data_pack(NULL, buf, &is_request, 1, PMIX_BOOL);
    }
    PMIX_LOAD_PROCID(&self, PRTE_PROC_MY_NAME->nspace, 1);
    prte_grpcomm_xcast_ack(PRTE_SUCCESS, &self, buf, PRTE_RML_TAG_XCAST_ACK, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("xcast identity: another tree's ack does not complete the op",
          0 == release->op_id_completed &&
          1 == pmix_list_get_size(&prte_grpcomm_globals.xcast_ops.ops));

    /* The held op's timer is still armed and holds a reference; it is never
     * dispatched here, because nothing runs the event loop.  Tearing the list
     * down drops the list's own reference. */
    PMIX_DESTRUCT(&prte_grpcomm_globals.xcast_ops);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    prte_rml_base.n_dmns = save_dmns;
    prte_rml_base.radix2 = save_r2;
    prte_rml_base.n_children = save_nchildren;
    prte_grpcomm_globals.xcast_delay_ms = save_delay;
    prte_grpcomm_globals.xcast_delay_vpid = save_vpid;
    *PRTE_PROC_MY_NAME = save_name;
    prte_event_base_close();
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_tree_identity\n");
    }
    return failures;
}

/*
 * Every broadcast reaches the master first, as a relay it numbers and sends
 * down the tree, and every daemon then delivers it to its tag as a message
 * from itself.  So the master is where it is decided who may broadcast what.
 * It broadcasts its own to any tag; another daemon of this DVM, and only a
 * live one, may have it broadcast only a daemon command, a monitor request
 * or an event notification - the three a daemon originates.  A refused relay
 * is not numbered, since the ids of a tree retire strictly in order and one
 * that never completes would hold up every broadcast after it.
 *
 * Driven on a master with no routing-tree children, so a relay it takes
 * completes on receipt.
 */
static int test_xcast_relay_origin(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_data_buffer_t *buf;
    pmix_proc_t from;
    pmix_rank_t save_dmns = prte_rml_base.n_dmns;
    int save_nchildren = prte_rml_base.n_children;
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    prte_grpcomm_tree_state_t *routing;
    prte_job_t *daemons, *app;
    prte_proc_t *dmn;
    size_t want = 0;
    int i;
    struct {
        const char *what;
        const char *nspace;
        pmix_rank_t rank;
        prte_rml_tag_t tag;
        bool taken;
    } cases[] = {
        {"the master's own, to a tag only it sends to", "xcast-relay-dvm", 0,
         PRTE_RML_TAG_WIREUP, true},
        {"a daemon's command", "xcast-relay-dvm", 1, PRTE_RML_TAG_DAEMON, true},
        {"a daemon's monitor request", "xcast-relay-dvm", 1, PRTE_RML_TAG_MONITOR_REQUEST, true},
        {"a daemon's notification", "xcast-relay-dvm", 1, PRTE_RML_TAG_NOTIFICATION, true},
        {"a daemon's wireup", "xcast-relay-dvm", 1, PRTE_RML_TAG_WIREUP, false},
        {"a daemon's fault notice", "xcast-relay-dvm", 1, PRTE_RML_TAG_DAEMON_DIED, false},
        {"a daemon's fence release", "xcast-relay-dvm", 1, PRTE_RML_TAG_FENCE_RELEASE, false},
        {"a daemon's group release", "xcast-relay-dvm", 1, PRTE_RML_TAG_GROUP_RELEASE, false},
        {"a daemon's launch", "xcast-relay-dvm", 1, PRTE_RML_TAG_DAEMON_LAUNCH, false},
        {"a daemon's IOF", "xcast-relay-dvm", 1, PRTE_RML_TAG_IOF_PROXY, false},
        {"a daemon's xcast", "xcast-relay-dvm", 1, PRTE_RML_TAG_XCAST, false},
        {"a failed daemon's command", "xcast-relay-dvm", 2, PRTE_RML_TAG_DAEMON, false},
        {"a command from a rank the DVM has no daemon for", "xcast-relay-dvm", 5,
         PRTE_RML_TAG_DAEMON, false},
        {"a command from a proc of another job", "xcast-relay-app", 1, PRTE_RML_TAG_DAEMON,
         false},
        {"a command from no namespace", "", 1, PRTE_RML_TAG_DAEMON, false},
        {"a command from the wildcard rank", "xcast-relay-dvm", PMIX_RANK_WILDCARD,
         PRTE_RML_TAG_DAEMON, false},
        {"a daemon's command after all that", "xcast-relay-dvm", 1, PRTE_RML_TAG_DAEMON, true},
    };

    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [xcast relay]: cannot open an event base\n");
        return 1;
    }
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    PMIX_CONSTRUCT(&prte_grpcomm_globals.xcast_ops, prte_grpcomm_xcast_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    routing = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_ROUTING];

    /* a DVM of three daemons, of which daemon 2 has failed */
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "xcast-relay-dvm", 0);
    daemons = add_job("xcast-relay-dvm", PRTE_JOB_STATE_RUNNING);
    for (i = 0; i < 3; i++) {
        dmn = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn->name, daemons->nspace, i);
        pmix_pointer_array_set_item(daemons->procs, i, dmn);
    }
    daemons->num_procs = 3;
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 2);
    /* and an application job, whose procs have ranks too */
    app = add_job("xcast-relay-app", PRTE_JOB_STATE_RUNNING);
    for (i = 0; i < 2; i++) {
        dmn = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn->name, app->nspace, i);
        pmix_pointer_array_set_item(app->procs, i, dmn);
    }
    app->num_procs = 2;
    prte_rml_base.n_dmns = 3;
    prte_rml_base.n_children = 0;

    for (i = 0; i < (int) (sizeof(cases) / sizeof(cases[0])); i++) {
        char label[160];

        PMIX_LOAD_PROCID(&from, cases[i].nspace, cases[i].rank);
        buf = xcast_forward_tagged(PRTE_GRPCOMM_TOPO_ROUTING, 0, prte_rml_base.n_dmns,
                                   cases[i].tag);
        prte_grpcomm_xcast_recv(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        if (cases[i].taken) {
            want++;
        }
        snprintf(label, sizeof(label), "xcast relay: %s is %s", cases[i].what,
                 cases[i].taken ? "broadcast" : "refused, and not numbered");
        CHECK(label, want == routing->op_id_inited && want == routing->op_id_completed);
    }

    PMIX_DESTRUCT(&prte_grpcomm_globals.xcast_ops);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    pmix_pointer_array_set_item(prte_job_data, daemons->index, NULL);
    PMIX_RELEASE(daemons);
    pmix_pointer_array_set_item(prte_job_data, app->index, NULL);
    PMIX_RELEASE(app);
    prte_rml_base.n_dmns = save_dmns;
    prte_rml_base.n_children = save_nchildren;
    *PRTE_PROC_MY_NAME = save_name;
    prte_event_base_close();
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_relay_origin\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* A daemon's view of a radix-2 DVM of ndmns daemons with dead[] departed,
 * holding every routing broadcast up to op 10 */
static void grow_view(pmix_rank_t me, pmix_rank_t ndmns,
                      const pmix_rank_t *dead, size_t ndead)
{
    prte_grpcomm_tree_state_t *routing;
    size_t i;

    PMIX_CONSTRUCT(&prte_grpcomm_globals.xcast_ops, prte_grpcomm_xcast_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    PMIX_CONSTRUCT(&prte_rml_base.global_failed_dmns, pmix_bitmap_t);
    PMIX_CONSTRUCT(&prte_rml_base.dead_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.dead_dmns, 64);
    PMIX_CONSTRUCT(&prte_rml_base.absent_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.absent_dmns, 64);
    PMIX_CONSTRUCT(&prte_rml_base.revived_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.revived_dmns, 64);
    PMIX_CONSTRUCT(&prte_rml_base.lateral_links, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.lateral_links, 64);
    for (i = 0; i < ndead; i++) {
        pmix_bitmap_set_bit(&prte_rml_base.dead_dmns, dead[i]);
    }
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    PRTE_PROC_MY_NAME->rank = me;
    prte_process_info.num_daemons = ndmns;
    prte_rml_base.radix = 2;
    prte_rml_compute_routing_tree();

    routing = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_ROUTING];
    routing->op_id_inited = 10;
    routing->op_id_completed = 10;
    routing->op_id_completed_at_promotion = 0;
}

static void grow_view_release(void)
{
    PMIX_DESTRUCT(&prte_grpcomm_globals.xcast_ops);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    PMIX_DESTRUCT(&prte_rml_base.global_failed_dmns);
    PMIX_DESTRUCT(&prte_rml_base.dead_dmns);
    PMIX_DESTRUCT(&prte_rml_base.absent_dmns);
    PMIX_DESTRUCT(&prte_rml_base.revived_dmns);
    PMIX_DESTRUCT(&prte_rml_base.lateral_links);
}

/* Hand the daemon a routing-tree forward of the op after the last it holds,
 * from sender, stamped with span; report whether it was taken */
static bool grow_forward_taken(pmix_rank_t sender, pmix_rank_t span)
{
    prte_grpcomm_tree_state_t *routing;
    pmix_data_buffer_t *buf;
    pmix_proc_t from;
    size_t seen;

    routing = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_ROUTING];
    seen = routing->op_id_inited;
    PMIX_LOAD_PROCID(&from, PRTE_PROC_MY_NAME->nspace, sender);
    buf = xcast_forward_from(PRTE_GRPCOMM_TOPO_ROUTING, seen + 1, span);
    prte_grpcomm_xcast_recv(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    return seen + 1 == routing->op_id_inited;
}
#endif

/*
 * Whose routing-tree forward is taken - see from_old_routing_parent().  One
 * from a daemon we do not call our parent is dropped if its tree spans no
 * more daemons than ours, and taken if it spans more: it has processed a grow
 * we have not, so it is no old parent.  That holds whether or not the sender
 * is a daemon we know.
 *
 * We are 7, at radix 2 over twelve daemons with 1, 5 and 9 departed.  3 stands
 * in slot 1 and is our parent, and 11 is our child, so the op we take waits
 * for that child's ack instead of completing: completing would ack the sender,
 * which for a grown one needs the daemon count only a real wireup brings.
 */
static int test_xcast_sender_span(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_rank_t save_rank = PRTE_PROC_MY_NAME->rank;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix;
    const pmix_rank_t dead[] = {1, 5, 9};

    /* delivery posts the payload and the forward to a child is queued as a
     * send - both need an event base, and nothing runs the loop, so neither
     * is dispatched */
    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [xcast span]: cannot open an event base\n");
        return 1;
    }

    grow_view(7, 12, dead, 3);
    CHECK("xcast span: 7's parent is 3", 3 == PRTE_PROC_MY_PARENT->rank);
    CHECK("xcast span: 7 has a child to wait on", 1 == prte_rml_base.n_children);
    CHECK("xcast span: a daemon that is not our parent, over a tree like ours, "
          "is screened", !grow_forward_taken(2, 12));
    CHECK("xcast span: the same daemon is taken over a larger tree",
          grow_forward_taken(2, 14));
    grow_view_release();

    grow_view(7, 12, dead, 3);
    CHECK("xcast span: so is one the grow added", grow_forward_taken(13, 14));
    grow_view_release();

    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    PRTE_PROC_MY_NAME->rank = save_rank;
    prte_process_info.proc_type = save_type;
    prte_event_base_close();
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_sender_span\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* an ack for the routing-tree op op_id, under ack round ack_id, from rank of
 * nspace */
static void xcast_ack_on(prte_grpcomm_topology_t topo, const char *nspace,
                         pmix_rank_t rank, size_t op_id, pmix_rank_t ack_id)
{
    pmix_data_buffer_t *buf;
    pmix_proc_t from;
    uint8_t t = (uint8_t) topo;
    bool is_request = false;

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_UINT8);
    (void) PMIx_Data_pack(NULL, buf, &op_id, 1, PMIX_SIZE);
    (void) PMIx_Data_pack(NULL, buf, &prte_rml_base.n_dmns, 1, PMIX_PROC_RANK);
    (void) PMIx_Data_pack(NULL, buf, &ack_id, 1, PMIX_PROC_RANK);
    (void) PMIx_Data_pack(NULL, buf, &is_request, 1, PMIX_BOOL);
    PMIX_LOAD_PROCID(&from, nspace, rank);
    prte_grpcomm_xcast_ack(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST_ACK, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}

static void xcast_ack_from(const char *nspace, pmix_rank_t rank, size_t op_id,
                           pmix_rank_t ack_id)
{
    xcast_ack_on(PRTE_GRPCOMM_TOPO_ROUTING, nspace, rank, op_id, ack_id);
}
#endif

#if PRTE_TEST_GRPCOMM_INTERNALS
static int xcast_job_state = -1;
static void xcast_record_job_state(prte_job_t *jdata, prte_job_state_t state)
{
    PRTE_HIDE_UNUSED_PARAMS(jdata);
    xcast_job_state = (int) state;
}
#endif

/*
 * A daemon holding a broadcast retires it once every daemon it sent it to has
 * acked.  An ack counted whenever it carried the round's id, so one child's
 * ack sent twice, or an ack from a daemon the op was never sent to, stood in
 * for a child still working - and the op retired, and acked up, before its
 * subtree had it.  An ack now counts only from a daemon the round sent the
 * op to or polled, and only once.
 */
static int test_xcast_ack_awaited(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix;
    prte_grpcomm_tree_state_t *routing;
    const pmix_rank_t *kids;
    pmix_rank_t a = PMIX_RANK_INVALID, b = PMIX_RANK_INVALID, stranger;
    size_t i;

    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [xcast ack]: cannot open an event base\n");
        return 1;
    }
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "ack-test-dvm");
    /* daemon 1 of a radix-2 tree of seven, holding every op up to 10 */
    grow_view(1, 7, NULL, 0);
    routing = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_ROUTING];
    kids = (const pmix_rank_t *) prte_rml_base.children.array;
    for (i = 0; i < prte_rml_base.children.size; i++) {
        if (PMIX_RANK_INVALID == kids[i]) {
            continue;
        }
        if (PMIX_RANK_INVALID == a) {
            a = kids[i];
        } else if (PMIX_RANK_INVALID == b) {
            b = kids[i];
        }
    }
    CHECK("xcast ack: daemon 1 has two children", PMIX_RANK_INVALID != b &&
                                                  2 == prte_rml_base.n_children);
    /* a daemon of the DVM that is not one of them */
    for (stranger = 2; stranger == a || stranger == b; stranger++) {
    }

    CHECK("xcast ack: the forward is taken", grow_forward_taken(PRTE_PROC_MY_PARENT->rank, 7));
    xcast_ack_from("ack-test-dvm", a, 11, 0);
    CHECK("xcast ack: one child's ack does not retire it", 10 == routing->op_id_completed);
    xcast_ack_from("ack-test-dvm", a, 11, 0);
    CHECK("xcast ack: nor does that child's ack again", 10 == routing->op_id_completed);
    xcast_ack_from("ack-test-dvm", stranger, 11, 0);
    CHECK("xcast ack: nor one from a daemon it was not sent to",
          10 == routing->op_id_completed);
    xcast_ack_from("ack-test-other", b, 11, 0);
    CHECK("xcast ack: nor one from another namespace", 10 == routing->op_id_completed);
    xcast_ack_from("ack-test-dvm", b, 11, 1);
    CHECK("xcast ack: nor the other child's under another round",
          10 == routing->op_id_completed);
    xcast_ack_from("ack-test-dvm", b, 11, 0);
    CHECK("xcast ack: the other child's retires it", 11 == routing->op_id_completed);

    /* A repair opens a new round.  a has acked op 12 under the old one; the
     * repair then takes b away from us.  The new round awaits a again, and
     * not b, which still holds the forward and could still ack it. */
    CHECK("xcast ack: the next forward is taken",
          grow_forward_taken(PRTE_PROC_MY_PARENT->rank, 7));
    xcast_ack_from("ack-test-dvm", a, 12, 0);
    {
        prte_rml_recovery_status_t status;
        pmix_rank_t *now = (pmix_rank_t *) prte_rml_base.children.array;
        pmix_rank_t prev[2];

        memset(&status, 0, sizeof(status));
        status.scope = PRTE_RML_FAULT_SCOPE_LOCAL;
        status.children_changed = true;
        prev[0] = now[0];
        prev[1] = now[1];
        status.prev_children.array = prev;
        status.prev_children.size = 2;
        status.prev_children.type = PMIX_PROC_RANK;
        for (i = 0; i < prte_rml_base.children.size; i++) {
            if (b == now[i]) {
                now[i] = PMIX_RANK_INVALID;
            }
        }
        prte_rml_base.n_children = 1;
        prte_grpcomm_xcast_fault_handler(&status);
    }
    xcast_ack_from("ack-test-dvm", b, 12, 1);
    CHECK("xcast ack: after a repair, a daemon no longer a child does not retire it",
          11 == routing->op_id_completed);
    xcast_ack_from("ack-test-dvm", a, 12, 1);
    CHECK("xcast ack: the child that acked the old round is awaited in the new",
          12 == routing->op_id_completed);

    /* An ack or a poll that cannot be read is dropped; a forward that cannot
     * be read still ends the DVM, its broadcast being lost to our subtree */
    {
        void (*save_job)(prte_job_t *, prte_job_state_t) = prte_state.activate_job_state;
        pmix_data_buffer_t *buf;
        pmix_proc_t from;
        uint8_t t = (uint8_t) PRTE_GRPCOMM_TOPO_ROUTING;
        size_t id = 13;

        prte_state.activate_job_state = xcast_record_job_state;
        xcast_job_state = -1;
        PMIX_LOAD_PROCID(&from, PRTE_PROC_MY_NAME->nspace, a);
        PMIX_DATA_BUFFER_CREATE(buf);
        (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_UINT8);
        prte_grpcomm_xcast_ack(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST_ACK, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        CHECK("xcast ack: an ack cut short does not end the DVM",
              PRTE_JOB_STATE_FORCED_EXIT != xcast_job_state);
        PMIX_DATA_BUFFER_CREATE(buf);
        t = (uint8_t) PRTE_GRPCOMM_TOPO_COUNT;
        (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_SIZE);
        prte_grpcomm_xcast_ack(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST_ACK, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        CHECK("xcast ack: nor one naming no tree", PRTE_JOB_STATE_FORCED_EXIT != xcast_job_state);

        PMIX_LOAD_PROCID(&from, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_PARENT->rank);
        PMIX_DATA_BUFFER_CREATE(buf);
        t = (uint8_t) PRTE_GRPCOMM_TOPO_ROUTING;
        (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_SIZE);
        prte_grpcomm_xcast_recv(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        CHECK("xcast ack: a forward cut short does",
              PRTE_JOB_STATE_FORCED_EXIT == xcast_job_state);
        xcast_job_state = -1;
        PMIX_DATA_BUFFER_CREATE(buf);
        t = (uint8_t) PRTE_GRPCOMM_TOPO_COUNT;
        (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_SIZE);
        prte_grpcomm_xcast_recv(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        CHECK("xcast ack: and so does one naming no tree",
              PRTE_JOB_STATE_FORCED_EXIT == xcast_job_state);
        prte_state.activate_job_state = save_job;
    }

    /* The same on a derived tree, which no daemon is told has changed: the
     * fault handler re-derives it and re-forwards each op held on it.  Daemon
     * 1 of eight on a radix-2 release tree; one of its release children
     * fails, and the round that follows does not await it. */
    {
        prte_grpcomm_tree_state_t *release =
            &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_RELEASE];
        prte_rml_recovery_status_t status;
        pmix_rank_t parent = PMIX_RANK_INVALID, *rkids = NULL, gone;
        size_t nrkids = 0;
        pmix_data_buffer_t *buf;
        pmix_proc_t from;

        prte_rml_base.n_dmns = 8;
        prte_rml_base.radix2 = 2;
        pmix_bitmap_init(&prte_rml_base.failed_dmns, 64);
        CHECK("xcast ack: daemon 1 has release children",
              PRTE_SUCCESS == prte_rml_release_tree(1, &parent, &rkids, &nrkids) &&
              0 < nrkids && PMIX_RANK_INVALID != parent);
        if (NULL != rkids && 0 < nrkids) {
            gone = rkids[0];
            PMIX_LOAD_PROCID(&from, PRTE_PROC_MY_NAME->nspace, parent);
            buf = xcast_forward_from(PRTE_GRPCOMM_TOPO_RELEASE, 1, 8);
            prte_grpcomm_xcast_recv(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST, NULL);
            PMIX_DATA_BUFFER_RELEASE(buf);
            CHECK("xcast ack: the release forward is taken", 1 == release->op_id_inited);
            free(rkids);
            rkids = NULL;

            pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, gone);
            memset(&status, 0, sizeof(status));
            status.scope = PRTE_RML_FAULT_SCOPE_LOCAL;
            prte_grpcomm_xcast_fault_handler(&status);
            xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "ack-test-dvm", gone, 1, 1);
            CHECK("xcast ack: a failed release child's ack in the new round does "
                  "not retire it", 0 == release->op_id_completed);
            CHECK("xcast ack: daemon 1 still has release children after the failure",
                  PRTE_SUCCESS == prte_rml_release_tree(1, &parent, &rkids, &nrkids) &&
                  0 < nrkids);
            for (i = 0; NULL != rkids && i + 1 < nrkids; i++) {
                xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "ack-test-dvm", rkids[i], 1, 1);
            }
            CHECK("xcast ack: nor does it stand in for the last remaining child",
                  0 == release->op_id_completed);
            if (NULL != rkids && 0 < nrkids) {
                xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "ack-test-dvm", rkids[nrkids - 1], 1, 1);
            }
            free(rkids);
            CHECK("xcast ack: the remaining release children's retire it",
                  1 == release->op_id_completed);
        }
    }
    grow_view_release();

    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    *PRTE_PROC_MY_NAME = save_name;
    prte_event_base_close();
#endif
    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_ack_awaited\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
static int xcast_proc_states = 0;
static void xcast_count_proc_state(pmix_proc_t *proc, prte_proc_state_t state)
{
    PRTE_HIDE_UNUSED_PARAMS(proc, state);
    xcast_proc_states++;
}

/* A peer whose messages wait on its queue, as if its socket were full: one
 * still connecting only collects them */
static prte_oob_tcp_peer_t *xcast_peer(pmix_rank_t rank)
{
    prte_oob_tcp_peer_t *peer = PMIX_NEW(prte_oob_tcp_peer_t);

    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, rank);
    peer->sd = -1;
    peer->evbase = prte_event_base;
    peer->state = MCA_OOB_TCP_CONNECTING;
    pmix_list_append(&prte_oob_base.peers, &peer->super);
    return peer;
}

/* close it with what it has queued: as a connection that was up, or as one
 * that never was, whose loss nobody is told of */
static void xcast_peer_close(prte_oob_tcp_peer_t *peer, bool was_up)
{
    peer->established = was_up;
    peer->state = was_up ? MCA_OOB_TCP_CONNECTED : MCA_OOB_TCP_UNCONNECTED;
    prte_oob_tcp_peer_close(peer);
}

static prte_reachable_t *xcast_no_route(pmix_list_t *local_ifs, pmix_list_t *remote_ifs)
{
    PRTE_HIDE_UNUSED_PARAMS(local_ifs, remote_ifs);
    return NULL;
}

/* run out of ways to connect to it: it has no address to try */
static void xcast_peer_give_up(prte_oob_tcp_peer_t *peer)
{
    prte_reachable_base_module_reachable_fn_t save = prte_reachable.reachable;
    prte_oob_tcp_conn_op_t *op = PMIX_NEW(prte_oob_tcp_conn_op_t);

    prte_reachable.reachable = xcast_no_route;
    op->peer = peer;
    prte_oob_tcp_peer_try_connect(-1, 0, op);
    prte_reachable.reachable = save;
}

static void xcast_run_events(void)
{
    int n;

    for (n = 0; n < 20; n++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
    }
}

/* how many messages for `dst` wait on this peer's queue */
static int xcast_queued_for(prte_oob_tcp_peer_t *peer, pmix_rank_t dst)
{
    prte_oob_tcp_send_t *snd;
    int n = 0;

    if (NULL != peer->send_msg && dst == peer->send_msg->msg->dst.rank) {
        n++;
    }
    PMIX_LIST_FOREACH(snd, &peer->send_queue, prte_oob_tcp_send_t) {
        if (dst == snd->msg->dst.rank) {
            n++;
        }
    }
    return n;
}
#endif

/*
 * What a daemon holding a broadcast does when a daemon next to it goes.
 *
 * A child: the forward still queued to it is failed before the loss of the
 * connection is acted on.  That failure used to take the child out of the
 * count, so the op could complete, and be released, before the repair came to
 * replay it to the daemons below the child.  The op now waits for the repair.
 * It does the same for a child that could not be connected to, which is
 * reported in the same way.  A loss that is not reported has no repair coming,
 * and the child is still written off; so is any child once the DVM is being torn down, when none is made.
 *
 * The daemon that forwarded it to us: our ack has nobody to go to.  The
 * refused send used to be treated as an internal error.
 */
static int test_xcast_neighbour_lost(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix, i, n;
    void (*save_job)(prte_job_t *, prte_job_state_t) = prte_state.activate_job_state;
    void (*save_proc)(pmix_proc_t *, prte_proc_state_t) = prte_state.activate_proc_state;
    prte_grpcomm_tree_state_t *routing;
    prte_oob_tcp_peer_t *three, *five;
    static const struct {
        const char *what;
        bool gave_up;       // could not be connected to, rather than closed
        bool was_up;
        bool teardown;
        size_t completed;   // once the other child has acked
    } cases[] = {
        {"a connection that was up leaves the op to the repair", false, true, false, 10},
        {"so does one that could not be made", true, false, false, 10},
        {"a loss nobody reports writes the child off", false, false, false, 11},
        {"and so does any in a teardown", false, true, true, 11},
        {"however it came about", true, false, true, 11},
    };

    prte_state.activate_job_state = xcast_record_job_state;
    prte_state.activate_proc_state = xcast_count_proc_state;
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "lost-test-dvm");

    for (i = 0; i < (int) (sizeof(cases) / sizeof(cases[0])); i++) {
        if (PRTE_SUCCESS != prte_event_base_open()) {
            fprintf(stderr, "FAIL [xcast lost]: cannot open an event base\n");
            return 1;
        }
        PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);
        /* daemon 1 of a radix-2 tree of fifteen, over 3 and 5, which have
         * children of their own */
        grow_view(1, 15, NULL, 0);
        routing = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_ROUTING];
        three = xcast_peer(3);
        five = xcast_peer(5);
        CHECK("xcast lost: the forward is taken", grow_forward_taken(0, 15));
        /* the sends are events of their own; let them reach the queues */
        xcast_run_events();
        CHECK("xcast lost: a forward is queued to each child",
              (NULL != three->send_msg || 0 < pmix_list_get_size(&three->send_queue)) &&
              (NULL != five->send_msg || 0 < pmix_list_get_size(&five->send_queue)));

        prte_prteds_term_ordered = cases[i].teardown;
        if (cases[i].gave_up) {
            xcast_peer_give_up(three);
        } else {
            xcast_peer_close(three, cases[i].was_up);
        }
        prte_prteds_term_ordered = false;
        xcast_ack_from("lost-test-dvm", 5, 11, 0);
        CHECK(cases[i].what, cases[i].completed == routing->op_id_completed);

        if (10 == routing->op_id_completed) {
            /* The repair puts 3's first living descendant in its slot, and
             * the op - still held - goes to it */
            prte_rml_recovery_status_t status;
            pmix_rank_t *now = (pmix_rank_t *) prte_rml_base.children.array;
            pmix_rank_t prev[2] = {now[0], now[1]};

            memset(&status, 0, sizeof(status));
            status.scope = PRTE_RML_FAULT_SCOPE_LOCAL;
            status.children_changed = true;
            status.prev_children.array = prev;
            status.prev_children.size = 2;
            status.prev_children.type = PMIX_PROC_RANK;
            for (n = 0; n < (int) prte_rml_base.children.size; n++) {
                if (3 == now[n]) {
                    now[n] = 11;
                }
            }
            prte_grpcomm_xcast_fault_handler(&status);
            xcast_ack_from("lost-test-dvm", 5, 11, 1);
            CHECK("xcast lost: the op waits for the daemon that took the place",
                  10 == routing->op_id_completed);
            xcast_ack_from("lost-test-dvm", 11, 11, 1);
            CHECK("xcast lost: and completes when it acks", 11 == routing->op_id_completed);
        }
        /* nothing queued may outlive the peers it is queued to */
        xcast_peer_close(five, false);
        PMIX_LIST_DESTRUCT(&prte_oob_base.peers);
        PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);
        grow_view_release();
        prte_event_base_close();
    }

    /* daemon 3 of fifteen, whose parent 1 goes while 3 waits on its children */
    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [xcast lost]: cannot open an event base\n");
        return 1;
    }
    grow_view(3, 15, NULL, 0);
    routing = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_ROUTING];
    xcast_job_state = -1;
    CHECK("xcast lost: the parent's forward is taken", grow_forward_taken(1, 15));
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 1);
    for (n = 0; n < (int) prte_rml_base.children.size; n++) {
        xcast_ack_from("lost-test-dvm", ((pmix_rank_t *) prte_rml_base.children.array)[n], 11, 0);
    }
    CHECK("xcast lost: the op completes with its forwarder gone",
          11 == routing->op_id_completed);
    CHECK("xcast lost: and having nobody to ack is not an error",
          PRTE_JOB_STATE_FORCED_EXIT != xcast_job_state);
    grow_view_release();
    prte_event_base_close();

    /* A release travels edges that are not the routing tree's, and failing to
     * connect along one says nothing about the daemon at the end of it: the
     * forward goes through the routing tree instead, and the op goes on
     * waiting for the ack.  Daemon 1 of fifteen, under a flat routing tree -
     * its only neighbour there is 0 - and over 3 and 5 on the release tree. */
    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [xcast lost]: cannot open an event base\n");
        return 1;
    }
    {
        prte_grpcomm_tree_state_t *release;
        prte_oob_tcp_peer_t *zero;
        pmix_data_buffer_t *buf;
        pmix_proc_t from;
        int save_radix2 = prte_rml_base.radix2;
        size_t op;

        PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);
        grow_view(1, 15, NULL, 0);
        prte_rml_base.radix = 64;
        prte_rml_base.radix2 = 2;
        prte_rml_compute_routing_tree();
        release = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_RELEASE];
        zero = xcast_peer(0);
        three = xcast_peer(3);
        five = xcast_peer(5);
        PMIX_LOAD_PROCID(&from, PRTE_PROC_MY_NAME->nspace, 0);

        for (op = 1; op <= 2; op++) {
            buf = xcast_forward_from(PRTE_GRPCOMM_TOPO_RELEASE, op, 15);
            prte_grpcomm_xcast_recv(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST, NULL);
            PMIX_DATA_BUFFER_RELEASE(buf);
            xcast_run_events();
            if (1 == op) {
                CHECK("xcast lost: the release goes to 3 directly",
                      1 == xcast_queued_for(three, 3) && 0 == xcast_queued_for(zero, 3));
                xcast_proc_states = 0;
                xcast_peer_give_up(three);
                xcast_run_events();
                CHECK("xcast lost: a lateral link that cannot be made is not a dead daemon",
                      0 == xcast_proc_states && prte_rml_is_node_up(3));
            }
            CHECK("xcast lost: the release takes the tree, the second one at once",
                  (int) op == xcast_queued_for(zero, 3) && 0 == xcast_queued_for(three, 3));
            CHECK("xcast lost: the other child is still sent to directly",
                  0 == xcast_queued_for(zero, 5) && (int) op == xcast_queued_for(five, 5));
            xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "lost-test-dvm", 5, op, 0);
            CHECK("xcast lost: the op still waits for 3", op - 1 == release->op_id_completed);
            xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "lost-test-dvm", 3, op, 0);
            CHECK("xcast lost: and completes when it acks", op == release->op_id_completed);
        }
        xcast_run_events();
        prte_prteds_term_ordered = true;
        xcast_peer_close(zero, false);
        xcast_peer_close(three, false);
        xcast_peer_close(five, false);
        prte_prteds_term_ordered = false;
        PMIX_LIST_DESTRUCT(&prte_oob_base.peers);
        PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);
        prte_rml_base.radix2 = save_radix2;
        grow_view_release();
    }
    prte_event_base_close();

    prte_state.activate_job_state = save_job;
    prte_state.activate_proc_state = save_proc;
    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    *PRTE_PROC_MY_NAME = save_name;
#endif
    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_neighbour_lost\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* A daemon's view of fifteen daemons, with the routing and the release tree
 * at radices of their own */
static void lateral_view(pmix_rank_t me, int radix, int radix2)
{
    PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);
    grow_view(me, 15, NULL, 0);
    prte_rml_base.radix = radix;
    prte_rml_base.radix2 = radix2;
    prte_rml_compute_routing_tree();
    prte_rml_lateral_set_lost_callback(prte_grpcomm_xcast_lateral_lost);
    xcast_proc_states = 0;
}

static void lateral_view_release(void)
{
    prte_oob_tcp_peer_t *peer;

    /* nothing queued may outlive the peers it is queued to */
    xcast_run_events();
    prte_prteds_term_ordered = true;
    PMIX_LIST_FOREACH(peer, &prte_oob_base.peers, prte_oob_tcp_peer_t) {
        xcast_peer_close(peer, false);
    }
    /* that writes off the children an op waits on, and the ack it then sends
     * must not turn up in the next view */
    xcast_run_events();
    prte_prteds_term_ordered = false;
    PMIX_LIST_DESTRUCT(&prte_oob_base.peers);
    PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);
    prte_rml_lateral_set_lost_callback(NULL);
    grow_view_release();
}

/* the first broadcast of the release tree, from a daemon that knows of
 * `ahead` more departures than we do */
static void lateral_forward(pmix_rank_t sender, uint32_t ahead)
{
    pmix_data_buffer_t *buf;
    pmix_proc_t from;

    PMIX_LOAD_PROCID(&from, PRTE_PROC_MY_NAME->nspace, sender);
    xcast_forward_version = prte_rml_base.tree_version + ahead;
    buf = xcast_forward_from(PRTE_GRPCOMM_TOPO_RELEASE, 1, 15);
    xcast_forward_version = 0;
    prte_grpcomm_xcast_recv(PRTE_SUCCESS, &from, buf, PRTE_RML_TAG_XCAST, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
    xcast_run_events();
}
#endif

/*
 * A connection that is not one of the routing tree's drops, and the daemons at
 * both ends live on.
 *
 * Neither may take the other for dead: that is for its neighbours in the tree
 * to say.  The sender resends what was not acked, and what either had queued
 * goes through the tree.  The receiver knows the link for what it is from the
 * message that came along it, not only once it has acked: until then it used
 * to take the drop for the loss of a neighbour, or of its lifeline when the
 * sender was the controller.
 *
 * A dialed peer has no address here, so whatever is sent directly after the
 * drop ends up going through the tree as well.
 */
static int test_xcast_lateral_dropped(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix, save_radix2 = prte_rml_base.radix2;
    bool save_elastic = prte_elastic_mode;
    void (*save_job)(prte_job_t *, prte_job_state_t) = prte_state.activate_job_state;
    void (*save_proc)(pmix_proc_t *, prte_proc_state_t) = prte_state.activate_proc_state;
    prte_reachable_base_module_reachable_fn_t save_reach = prte_reachable.reachable;
    prte_grpcomm_tree_state_t *release;
    prte_oob_tcp_peer_t *zero, *one, *three;
    prte_rml_recovery_status_t status;
    int i, n;
    static const struct {
        const char *what;
        bool gone;      // already recorded as having left
        bool elastic;
        int states;
    } ctl[] = {
        {"xcast lateral: the controller does not take the daemon for dead", false, false, 0},
        {"xcast lateral: nor does one whose DVM can be resized", false, true, 0},
        {"xcast lateral: a departure it has acted on is not acted on again", true, false, 0},
        {"xcast lateral: but a completed shrink is told its target has left", true, true, 1},
    };

    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [xcast lateral]: cannot open an event base\n");
        return 1;
    }
    prte_state.activate_job_state = xcast_record_job_state;
    prte_state.activate_proc_state = xcast_count_proc_state;
    prte_reachable.reachable = xcast_no_route;
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "lost-test-dvm");
    release = &prte_grpcomm_globals.xcast_ops.tree[PRTE_GRPCOMM_TOPO_RELEASE];

    /* The sender: daemon 1, whose only routing neighbour is 0, over 3 and 5 on
     * the release tree.  First with the forward to 3 still queued, then with
     * nothing queued - it was sent, and may or may not have arrived. */
    for (i = 0; i < 2; i++) {
        lateral_view(1, 64, 2);
        zero = xcast_peer(0);
        three = xcast_peer(3);
        (void) xcast_peer(5);
        lateral_forward(0, 0);
        CHECK("xcast lateral: the release goes to 3 directly", 1 == xcast_queued_for(three, 3));
        if (1 == i) {
            prte_oob_tcp_send_t *snd = three->send_msg;
            if (NULL == snd) {
                snd = (prte_oob_tcp_send_t *) pmix_list_remove_first(&three->send_queue);
            }
            three->send_msg = NULL;
            if (NULL != snd) {
                snd->msg->status = PRTE_SUCCESS;
                PRTE_RML_SEND_COMPLETE(snd->msg);
                snd->msg = NULL;
                PMIX_RELEASE(snd);
            }
        }
        xcast_peer_close(three, true);
        xcast_run_events();
        CHECK("xcast lateral: the sender does not take the receiver for dead",
              0 == xcast_proc_states && prte_rml_is_node_up(3));
        /* the one that was queued, if one was, and the one sent again */
        CHECK("xcast lateral: the release is sent again", 2 - i == xcast_queued_for(zero, 3));
        xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "lost-test-dvm", 5, 1, 1);
        CHECK("xcast lateral: and the op waits for its ack", 0 == release->op_id_completed);
        xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "lost-test-dvm", 3, 1, 1);
        CHECK("xcast lateral: then completes", 1 == release->op_id_completed);
        lateral_view_release();
    }

    /* The receiver, before it has acked: daemon 3, which waits on daemons of
     * its own.  1 is the sender under a flat routing tree, and the controller
     * where the release tree is the flatter one. */
    for (i = 0; i < 2; i++) {
        pmix_rank_t up = (0 == i) ? 1 : 0;

        lateral_view(3, (0 == i) ? 64 : 2, (0 == i) ? 2 : 4);
        zero = xcast_peer(0);
        one = xcast_peer(1);
        (void) xcast_peer(7);
        (void) xcast_peer(11);
        CHECK("xcast lateral: the sender is no routing neighbour",
              up != PRTE_PROC_MY_PARENT->rank);
        lateral_forward(up, 0);
        CHECK("xcast lateral: 3 has yet to ack", 0 == release->op_id_completed);
        xcast_peer_close((0 == i) ? one : zero, true);
        xcast_run_events();
        CHECK("xcast lateral: the receiver does not take the sender for dead",
              0 == xcast_proc_states && prte_rml_is_node_up(up));
        lateral_view_release();
    }

    /* ...and after, with the ack to the controller still queued */
    lateral_view(3, 2, 4);
    zero = xcast_peer(0);
    one = xcast_peer(1);
    (void) xcast_peer(7);
    (void) xcast_peer(11);
    lateral_forward(0, 0);
    xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "lost-test-dvm", 7, 1, 0);
    xcast_ack_on(PRTE_GRPCOMM_TOPO_RELEASE, "lost-test-dvm", 11, 1, 0);
    xcast_run_events();
    CHECK("xcast lateral: 3 acks the controller directly", 1 == xcast_queued_for(zero, 0));
    xcast_peer_close(zero, true);
    xcast_run_events();
    CHECK("xcast lateral: the queued ack goes through the tree", 1 == xcast_queued_for(one, 0));
    CHECK("xcast lateral: and is not reported as a lost lifeline", 0 == xcast_proc_states);
    lateral_view_release();

    /* the controller's end */
    for (i = 0; i < (int) (sizeof(ctl) / sizeof(ctl[0])); i++) {
        lateral_view(0, 2, 4);
        prte_process_info.proc_type = PRTE_PROC_MASTER;
        three = xcast_peer(3);
        prte_rml_lateral_register(3);
        if (ctl[i].gone) {
            pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 3);
        }
        prte_elastic_mode = ctl[i].elastic;
        xcast_peer_close(three, true);
        xcast_run_events();
        n = xcast_proc_states;
        prte_elastic_mode = save_elastic;
        CHECK(ctl[i].what, ctl[i].states == n);
        lateral_view_release();
    }

    /* An op held for news of a departure is not released by a link dropping:
     * daemon 7 has no children yet, and would complete it. */
    lateral_view(7, 64, 2);
    (void) xcast_peer(0);
    one = xcast_peer(1);
    lateral_forward(1, 1);
    CHECK("xcast lateral: a forward from a daemon that knows more is held",
          0 == release->op_id_completed);
    xcast_peer_close(one, true);
    xcast_run_events();
    CHECK("xcast lateral: and stays held when the link drops",
          0 == release->op_id_completed);
    memset(&status, 0, sizeof(status));
    status.scope = PRTE_RML_FAULT_SCOPE_LOCAL;
    prte_grpcomm_xcast_fault_handler(&status);
    CHECK("xcast lateral: until the news comes", 1 == release->op_id_completed);
    lateral_view_release();

    prte_event_base_close();
    prte_reachable.reachable = save_reach;
    prte_state.activate_job_state = save_job;
    prte_state.activate_proc_state = save_proc;
    prte_rml_base.radix = save_radix;
    prte_rml_base.radix2 = save_radix2;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    *PRTE_PROC_MY_NAME = save_name;
#endif
    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_lateral_dropped\n");
    }
    return failures;
}

/*
 * A survivable job's fence must not wait for a daemon whose processes have
 * all departed.
 *
 * A fence over a whole namespace counts every daemon hosting one of its
 * processes, and each of those contributes once its PMIx server has heard
 * from every local participant. A daemon whose processes are all gone has
 * nobody left to call the fence, so its PMIx server never contributes, and
 * the rollup used to wait for it forever - every survivor of a ULFM
 * application hung in MPI_Finalize. A departure now travels up the routing
 * tree, and a subtree whose participants have all departed stops being
 * waited for.
 *
 * We are the controller of a radix-2 tree of four daemons, each hosting one
 * process of the job. Our own contribution and every subtree but the one
 * holding daemon 3 have reported; then the processes of that subtree depart
 * one by one. The fence must hold until the last of them has gone, then
 * complete - once - with its status untouched.
 */
#if PRTE_TEST_GRPCOMM_INTERNALS
/* give a job built by build_job() the map create_dmns() resolves a wildcard
 * through */
static void map_job(const char *nspace)
{
    pmix_nspace_t ns;
    prte_job_t *jdata;
    prte_proc_t *proc;
    int i;

    PMIX_LOAD_NSPACE(ns, nspace);
    jdata = prte_get_job_data_object(ns);
    jdata->map = PMIX_NEW(prte_job_map_t);
    for (i = 0; i < jdata->procs->size; i++) {
        proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, i);
        if (NULL != proc && NULL != proc->node) {
            pmix_pointer_array_add(jdata->map->nodes, proc->node);
            jdata->map->num_nodes++;
        }
    }
}

static prte_grpcomm_fence_t *whole_job_fence(const char *nspace)
{
    prte_grpcomm_fence_signature_t sig;
    prte_grpcomm_fence_t *coll;

    PMIX_CONSTRUCT(&sig, prte_grpcomm_fence_signature_t);
    sig.sz = 1;
    PMIX_PROC_CREATE(sig.signature, 1);
    PMIX_LOAD_PROCID(&sig.signature[0], nspace, PMIX_RANK_WILDCARD);
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    PMIX_DESTRUCT(&sig);
    return coll;
}

/* mark every child subtree reported except the one holding daemon `except` */
static void report_all_but(prte_grpcomm_fence_t *coll, pmix_rank_t except)
{
    int skip = prte_rml_get_subtree_index(except);
    pmix_rank_t d;
    int slot;

    for (d = 1; d < 4; d++) {
        slot = prte_rml_get_subtree_index(d);
        if (0 <= slot && slot != skip &&
            !pmix_bitmap_is_set_bit(&coll->reported_slots, slot)) {
            pmix_bitmap_set_bit(&coll->reported_slots, slot);
            coll->nreported++;
        }
    }
}

static void drop_fences(void)
{
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
}
#endif

static int test_fence_departed(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_rank_t save_rank = PRTE_PROC_MY_NAME->rank;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix;
    pmix_nspace_t save_nspace, ns, other;
    prte_grpcomm_fence_t *coll;
    prte_job_t *jdata;
    pmix_proc_t proc;
    pmix_rank_t d, slot3_dmns[4];
    size_t nslot3 = 0, i;
    pmix_data_buffer_t *msg;
    pmix_rank_t ranks[2];
    size_t nr;
    uint32_t epoch;
    uint8_t op;

    PMIX_LOAD_NSPACE(save_nspace, PRTE_PROC_MY_NAME->nspace);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-unit-dvm");
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.departed, pmix_list_t);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    /* the controller of four daemons - grow_view sets us up as a plain
     * daemon, and a controller is what answers a converged fence by
     * broadcasting its release, which the stub then reads back */
    grow_view(0, 4, NULL, 0);
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    prte_grpcomm_release_bcast = stub_xcast;

    build_job("departed-job", 4);
    map_job("departed-job");
    PMIX_LOAD_NSPACE(ns, "departed-job");
    jdata = prte_get_job_data_object(ns);
    build_job("departed-other", 4);
    map_job("departed-other");
    PMIX_LOAD_NSPACE(other, "departed-other");
    /* departures are reported only for a job that survives them */
    prte_set_bool_attribute(&prte_get_job_data_object(other)->attributes, PRTE_JOB_RECOVERABLE,
                            PRTE_ATTR_GLOBAL, true);

    /* which daemons share daemon 3's subtree - every one of them has to go
     * before that subtree stops being owed */
    for (d = 1; d < 4; d++) {
        if (prte_rml_get_subtree_index(d) == prte_rml_get_subtree_index(3)) {
            slot3_dmns[nslot3++] = d;
        }
    }
    CHECK("departed: daemon 3 is below us", 0 < nslot3);

    /* a job that ends with its first loss records nothing */
    PMIX_LOAD_PROCID(&proc, ns, 3);
    prte_grpcomm_proc_terminated(&proc);
    CHECK("departed: a job that is not survivable records nothing",
          !prte_grpcomm_departed_has(ns, 3));

    prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_RECOVERABLE, PRTE_ATTR_GLOBAL, true);

    coll = whole_job_fence("departed-job");
    CHECK("departed: the fence resolves", NULL != coll);
    if (NULL == coll) {
        goto cleanup;
    }
    CHECK("departed: it waits for us and each child subtree",
          (size_t) prte_rml_base.n_children + 1 == coll->nexpected);
    coll->self_reported = true;
    coll->nreported++;
    report_all_but(coll, 3);
    fence_xcast_calls = 0;

    /* a loss in some other job says nothing about this fence */
    ranks[0] = 3;
    (void) prte_grpcomm_departed_add(other, ranks, 1, NULL);
    prte_grpcomm_fence_departed_recheck();
    CHECK("departed: another job's loss does not complete it", !coll->converged);

    /* depart the subtree's processes one at a time */
    for (i = 0; i < nslot3; i++) {
        CHECK("departed: still waiting while any of the subtree is left",
              !coll->converged && 0 == fence_xcast_calls);
        PMIX_LOAD_PROCID(&proc, ns, slot3_dmns[i]);
        prte_grpcomm_proc_terminated(&proc);
        CHECK("departed: the departure is recorded",
              prte_grpcomm_departed_has(ns, slot3_dmns[i]));
    }
    CHECK("departed: the fence completes once the subtree is gone", coll->converged);
    CHECK("departed: exactly one release", 1 == fence_xcast_calls);
    CHECK("departed: released on the fence-release tag",
          PRTE_RML_TAG_FENCE_RELEASE == fence_xcast_tag);
    CHECK("departed: for this job's fence", 0 == strcmp("departed-job", fence_xcast_nspace));
    CHECK("departed: with its status untouched", PMIX_SUCCESS == fence_xcast_status);

    /* hearing of it again changes nothing */
    PMIX_LOAD_PROCID(&proc, ns, 3);
    prte_grpcomm_proc_terminated(&proc);
    CHECK("departed: a repeat does not answer the fence again", 1 == fence_xcast_calls);
    drop_fences();

    /* our own contribution is owed only while one of our processes is left -
     * every child subtree reported, and our process departs */
    coll = whole_job_fence("departed-job");
    if (NULL != coll) {
        report_all_but(coll, 0);  /* daemon 0 is no child, so this is all of them */
        fence_xcast_calls = 0;
        prte_grpcomm_fence_departed_recheck();
        CHECK("departed: our own contribution is still owed", !coll->converged);
        PMIX_LOAD_PROCID(&proc, ns, 0);
        prte_grpcomm_proc_terminated(&proc);
        CHECK("departed: until our own process departs", coll->converged);
        CHECK("departed: and then it completes once", 1 == fence_xcast_calls);
    }
    drop_fences();

    /* a notice from a child is recorded like our own; one whose count the
     * message cannot hold is refused */
    PMIX_LOAD_PROCID(&proc, PRTE_PROC_MY_NAME->nspace, 1);
    PMIX_DATA_BUFFER_CREATE(msg);
    nr = 2;
    ranks[0] = 1;
    ranks[1] = 2;
    epoch = prte_grpcomm_globals.recovery_epoch;
    op = 0;
    PMIx_Data_pack(NULL, msg, &epoch, 1, PMIX_UINT32);
    PMIx_Data_pack(NULL, msg, &op, 1, PMIX_UINT8);
    PMIx_Data_pack(NULL, msg, &other, 1, PMIX_PROC_NSPACE);
    PMIx_Data_pack(NULL, msg, &nr, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, msg, ranks, 2, PMIX_PROC_RANK);
    prte_grpcomm_departed_recv(PRTE_SUCCESS, &proc, msg, PRTE_RML_TAG_FENCE_DEPARTED, NULL);
    PMIX_DATA_BUFFER_RELEASE(msg);
    CHECK("departed: a child's notice is recorded",
          prte_grpcomm_departed_has(other, 1) && prte_grpcomm_departed_has(other, 2));
    PMIX_DATA_BUFFER_CREATE(msg);
    nr = SIZE_MAX / 2;
    PMIx_Data_pack(NULL, msg, &epoch, 1, PMIX_UINT32);
    PMIx_Data_pack(NULL, msg, &op, 1, PMIX_UINT8);
    PMIx_Data_pack(NULL, msg, &other, 1, PMIX_PROC_NSPACE);
    PMIx_Data_pack(NULL, msg, &nr, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, msg, ranks, 1, PMIX_PROC_RANK);
    prte_grpcomm_departed_recv(PRTE_SUCCESS, &proc, msg, PRTE_RML_TAG_FENCE_DEPARTED, NULL);
    PMIX_DATA_BUFFER_RELEASE(msg);
    CHECK("departed: a count the message cannot hold is refused",
          !prte_grpcomm_departed_has(other, 0));

    /* and a notice is taken only from a daemon, for a survivable job, and
     * only for ranks that job has */
    {
        struct {
            const char *what;
            const char *from_ns;
            pmix_rank_t from;
            const char *job;
            pmix_rank_t rank;
        } bad[] = {
            {"departed: a notice from another namespace is ignored", "departed-job", 1,
             "departed-other", 0},
            {"departed: so is one from a rank with no daemon", "prte-unit-dvm", 4,
             "departed-other", 0},
            {"departed: so is one for a job that is not survivable", "prte-unit-dvm", 1,
             "departed-plain", 0},
            {"departed: so is one for a job this daemon does not have", "prte-unit-dvm", 1,
             "departed-unknown", 0},
            {"departed: and a rank the job does not have is not recorded", "prte-unit-dvm", 1,
             "departed-other", 4},
        };
        pmix_nspace_t jns;
        pmix_proc_t from;

        build_job("departed-plain", 4);
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            PMIX_LOAD_PROCID(&from, bad[i].from_ns, bad[i].from);
            PMIX_LOAD_NSPACE(jns, bad[i].job);
            PMIX_DATA_BUFFER_CREATE(msg);
            nr = 1;
            ranks[0] = bad[i].rank;
            PMIx_Data_pack(NULL, msg, &epoch, 1, PMIX_UINT32);
            PMIx_Data_pack(NULL, msg, &op, 1, PMIX_UINT8);
            PMIx_Data_pack(NULL, msg, &jns, 1, PMIX_PROC_NSPACE);
            PMIx_Data_pack(NULL, msg, &nr, 1, PMIX_SIZE);
            PMIx_Data_pack(NULL, msg, ranks, 1, PMIX_PROC_RANK);
            prte_grpcomm_departed_recv(PRTE_SUCCESS, &from, msg, PRTE_RML_TAG_FENCE_DEPARTED,
                                       NULL);
            PMIX_DATA_BUFFER_RELEASE(msg);
            CHECK(bad[i].what, !prte_grpcomm_departed_has(jns, bad[i].rank));
        }
    }

    /* a notice stamped before a recovery we have been through describes a
     * tree that no longer exists, and is dropped */
    prte_grpcomm_globals.recovery_epoch = 5;
    PMIX_DATA_BUFFER_CREATE(msg);
    nr = 1;
    ranks[0] = 0;
    epoch = 4;
    PMIx_Data_pack(NULL, msg, &epoch, 1, PMIX_UINT32);
    PMIx_Data_pack(NULL, msg, &op, 1, PMIX_UINT8);
    PMIx_Data_pack(NULL, msg, &other, 1, PMIX_PROC_NSPACE);
    PMIx_Data_pack(NULL, msg, &nr, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, msg, ranks, 1, PMIX_PROC_RANK);
    prte_grpcomm_departed_recv(PRTE_SUCCESS, &proc, msg, PRTE_RML_TAG_FENCE_DEPARTED, NULL);
    PMIX_DATA_BUFFER_RELEASE(msg);
    CHECK("departed: a notice from before a recovery is dropped",
          !prte_grpcomm_departed_has(other, 0));
    prte_grpcomm_globals.recovery_epoch = 0;

    /* a child reporting that a process came back */
    PMIX_DATA_BUFFER_CREATE(msg);
    nr = 1;
    ranks[0] = 2;
    epoch = prte_grpcomm_globals.recovery_epoch;
    op = 1;
    PMIx_Data_pack(NULL, msg, &epoch, 1, PMIX_UINT32);
    PMIx_Data_pack(NULL, msg, &op, 1, PMIX_UINT8);
    PMIx_Data_pack(NULL, msg, &other, 1, PMIX_PROC_NSPACE);
    PMIx_Data_pack(NULL, msg, &nr, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, msg, ranks, 1, PMIX_PROC_RANK);
    prte_grpcomm_departed_recv(PRTE_SUCCESS, &proc, msg, PRTE_RML_TAG_FENCE_DEPARTED, NULL);
    PMIX_DATA_BUFFER_RELEASE(msg);
    CHECK("departed: a child's report of a return clears the departure",
          !prte_grpcomm_departed_has(other, 2) && prte_grpcomm_departed_has(other, 1));

    /* a process we host restarted: the fence waits for it again */
    PMIX_LOAD_PROCID(&proc, ns, 0);
    prte_grpcomm_proc_restarted(&proc);
    CHECK("departed: a restarted process is no longer departed",
          !prte_grpcomm_departed_has(ns, 0));
    coll = whole_job_fence("departed-job");
    if (NULL != coll) {
        report_all_but(coll, 0);
        fence_xcast_calls = 0;
        prte_grpcomm_fence_departed_recheck();
        CHECK("departed: a fence waits for the restarted process", !coll->converged);
        coll->self_reported = true;
        coll->nreported++;
        prte_grpcomm_fence_departed_recheck();
        CHECK("departed: until it contributes",
              coll->converged && 1 == fence_xcast_calls);
    }
    drop_fences();

    /* a recovery rebuilds the set: what others reported goes, and only the
     * departures of processes we host - rank 0 lives on us - are kept */
    ranks[0] = 0;
    ranks[1] = 1;
    (void) prte_grpcomm_departed_add(ns, ranks, 2, NULL);
    prte_grpcomm_departed_resend();
    CHECK("departed: a rebuild keeps the departures of our own processes",
          prte_grpcomm_departed_has(ns, 0));
    CHECK("departed: and drops what others reported",
          !prte_grpcomm_departed_has(ns, 1) && !prte_grpcomm_departed_has(other, 1));

cleanup:
    prte_grpcomm_release_bcast = prte_grpcomm_xcast;
    drop_fences();
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.departed);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.departed, pmix_list_t);
    grow_view_release();
    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    PRTE_PROC_MY_NAME->rank = save_rank;
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, save_nspace);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_departed\n");
    }
    return failures;
}

/*
 * A daemon whose own share of a job has ended still relays the job's
 * collectives for its subtree. state/prted's job_teardown gives up the job's
 * map at that point while keeping the job object, and create_dmns() used to
 * refuse any fence over a job with no map on a daemon other than the
 * controller - so the contribution of every daemon below one whose
 * processes had all finished was dropped, and the fence hung. The daemons
 * are found through the job's processes instead.
 */
static int test_fence_tracker_unmapped_daemon(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_rank_t save_rank = PRTE_PROC_MY_NAME->rank;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix;
    pmix_nspace_t save_nspace;
    prte_grpcomm_fence_t *coll;
    prte_grpcomm_fence_signature_t sig;

    PMIX_LOAD_NSPACE(save_nspace, PRTE_PROC_MY_NAME->nspace);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-unit-dvm");
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    /* daemon 1 of four, which grow_view leaves a plain daemon */
    grow_view(1, 4, NULL, 0);

    /* every process placed, and no map - what job_teardown leaves */
    build_job("unmapped-job", 4);

    coll = whole_job_fence("unmapped-job");
    CHECK("unmapped: a whole-job fence still resolves on a relay daemon", NULL != coll);
    if (NULL != coll) {
        CHECK("unmapped: every daemon hosting the job takes part", 4 == coll->ndmns);
    }

    /* a named rank needed no map to begin with */
    PMIX_CONSTRUCT(&sig, prte_grpcomm_fence_signature_t);
    sig.sz = 1;
    PMIX_PROC_CREATE(sig.signature, 1);
    PMIX_LOAD_PROCID(&sig.signature[0], "unmapped-job", 3);
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, true);
    PMIX_DESTRUCT(&sig);
    CHECK("unmapped: a named rank resolves to its daemon",
          NULL != coll && 1 == coll->ndmns && 3 == coll->dmns[0]);

    /* a job we know nothing placed for is still refused */
    build_job("unmapped-empty", 0);
    coll = whole_job_fence("unmapped-empty");
    CHECK("unmapped: a job with nothing placed is refused", NULL == coll);

    drop_fences();
    grow_view_release();
    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    PRTE_PROC_MY_NAME->rank = save_rank;
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, save_nspace);
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_tracker_unmapped_daemon\n");
    }
    return failures;
}

/* A broadcast's payload is compressed in pieces, and the piece list comes
 * back as the payload: with the piece size lowered, a payload of several
 * pieces, of one, of pieces that compress and pieces that do not; a payload
 * none of whose pieces shrinks is not listed at all; and a list whose pieces
 * do not make up the length it records is refused. */
static uint32_t lcg = 12345;
static uint8_t noise_byte(void)
{
    lcg = lcg * 1103515245u + 12345u;
    return (uint8_t) (lcg >> 16);
}

static bool pieces_round_trip(const uint8_t *raw, size_t len)
{
    pmix_byte_object_t list = PMIX_BYTE_OBJECT_STATIC_INIT, back = PMIX_BYTE_OBJECT_STATIC_INIT;
    bool ok;

    if (!prte_grpcomm_xcast_compress(raw, len, &list)) {
        return false;
    }
    ok = (PRTE_SUCCESS == prte_grpcomm_xcast_decompress(&list, &back) && len == back.size &&
          0 == memcmp(raw, back.bytes, len));
    PMIX_BYTE_OBJECT_DESTRUCT(&list);
    PMIX_BYTE_OBJECT_DESTRUCT(&back);
    return ok;
}

/* a piece list made by hand: `n` uncompressed pieces of `each` bytes, under
 * a recorded length of `total` */
static void hand_list(pmix_byte_object_t *out, uint64_t total, uint32_t npieces, uint32_t n,
                      size_t each)
{
    pmix_data_buffer_t buf;
    pmix_byte_object_t bo;
    uint8_t bytes[64];
    bool zipped = false;
    uint32_t i;

    memset(bytes, 0x41, sizeof(bytes));
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIx_Data_pack(NULL, &buf, &total, 1, PMIX_UINT64);
    PMIx_Data_pack(NULL, &buf, &npieces, 1, PMIX_UINT32);
    for (i = 0; i < n; i++) {
        bo.bytes = (char *) bytes;
        bo.size = each;
        PMIx_Data_pack(NULL, &buf, &zipped, 1, PMIX_BOOL);
        PMIx_Data_pack(NULL, &buf, &bo, 1, PMIX_BYTE_OBJECT);
    }
    PMIx_Data_unload(&buf, out);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

/* A bootstrap leader's or follower's contribution counts once per proc it
 * names: a repeated call does not count again, a new proc does, and a blob
 * naming more than one proc - which no server makes, a solo call going up
 * alone - counts for nothing and notes nobody.  The procs counted are kept
 * so each lookup costs the same however many have been counted. */
static bool solo_blob(const pmix_proc_t *procs, size_t n, pmix_byte_object_t *bo)
{
    pmix_info_t dir;
    pmix_data_array_t arr;
    bool known = false;
    pmix_status_t rc;

    arr.type = PMIX_PROC;
    arr.array = (void *) procs;
    arr.size = n;
    PMIX_INFO_LOAD(&dir, PMIX_LOCAL_PARTICIPANTS, &arr, PMIX_DATA_ARRAY);
    rc = prte_grpcomm_participant_blob(&dir, 1, true, bo, &known);
    PMIX_INFO_DESTRUCT(&dir);
    return PMIX_SUCCESS == rc && known && NULL != bo->bytes;
}

static bool solo_counts(prte_grpcomm_group_t *coll, const pmix_proc_t *procs, size_t n)
{
    pmix_byte_object_t bo;
    bool isnew;

    if (!solo_blob(procs, n, &bo)) {
        return false;
    }
    isnew = prte_grpcomm_solo_is_new(coll, &bo);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    return isnew;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* as solo_counts(), for daemon `from`'s only proc of a job, which its PMIx
 * server gives as PMIX_RANK_LOCAL_PEERS */
static bool solo_peer_counts(prte_grpcomm_group_t *coll, const char *nspace, pmix_rank_t from)
{
    pmix_rank_t me = PRTE_PROC_MY_NAME->rank;
    pmix_proc_t p;
    pmix_byte_object_t bo;
    bool isnew;

    PMIX_LOAD_PROCID(&p, nspace, PMIX_RANK_LOCAL_PEERS);
    PRTE_PROC_MY_NAME->rank = from;
    isnew = solo_blob(&p, 1, &bo);
    PRTE_PROC_MY_NAME->rank = me;
    if (!isnew) {
        return false;
    }
    isnew = prte_grpcomm_solo_is_new(coll, &bo);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    return isnew;
}

/* the DVM's daemons, each on the node of the proc of nspace of its rank */
static void solo_daemons(const char *dvm, const char *nspace, pmix_rank_t n)
{
    prte_job_t *daemons = add_job(dvm, PRTE_JOB_STATE_RUNNING), *jdata;
    prte_proc_t *dmn, *proc;
    pmix_nspace_t ns;
    pmix_rank_t r;

    PMIX_LOAD_NSPACE(ns, nspace);
    jdata = prte_get_job_data_object(ns);
    for (r = 0; r < n; r++) {
        proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, r);
        dmn = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn->name, dvm, r);
        dmn->node = proc->node;
        pmix_pointer_array_add(proc->node->procs, proc);
        pmix_pointer_array_set_item(daemons->procs, r, dmn);
    }
}
#endif

static int test_solo_counted_once(void)
{
    int failures = 0;
    prte_grpcomm_group_t *coll = PMIX_NEW(prte_grpcomm_group_t);
    pmix_proc_t p[3], pair[2];
    pmix_byte_object_t none = PMIX_BYTE_OBJECT_STATIC_INIT;
    bool all = true;

    PMIX_LOAD_PROCID(&p[0], "solo-ns", 0);
    PMIX_LOAD_PROCID(&p[1], "solo-ns", 1);
    PMIX_LOAD_PROCID(&p[2], "solo-ns", 2);
    CHECK("solo: a blob that names nobody counts, as before",
          prte_grpcomm_solo_is_new(coll, &none));
    CHECK("solo: a first call counts", solo_counts(coll, &p[0], 1));
    CHECK("solo: the same proc's call again does not", !solo_counts(coll, &p[0], 1));
    CHECK("solo: another proc's call does", solo_counts(coll, &p[1], 1));

    pair[0] = p[2];
    pair[1] = p[0];
    CHECK("solo: a blob naming two procs counts for nothing", !solo_counts(coll, pair, 2));
    CHECK("solo: ...and notes neither", solo_counts(coll, &p[2], 1));

    /* many leaders: each counts once */
    for (pmix_rank_t r = 3; r < 20003; r++) {
        pmix_proc_t q;
        PMIX_LOAD_PROCID(&q, "solo-ns", r);
        if (!solo_counts(coll, &q, 1)) {
            all = false;
        }
    }
    CHECK("solo: twenty thousand leaders each count", all);
    {
        pmix_proc_t q;
        PMIX_LOAD_PROCID(&q, "solo-ns", 10000);
        CHECK("solo: ...and once", !solo_counts(coll, &q, 1));
        PMIX_LOAD_PROCID(&q, "other-ns", 10000);
        CHECK("solo: the same rank of another namespace is another proc",
              solo_counts(coll, &q, 1));
    }
    PMIX_RELEASE(coll);

#if PRTE_TEST_GRPCOMM_INTERNALS
    /* one proc a node: every server gives its caller the same rank */
    {
        pmix_proc_t save_name = *PRTE_PROC_MY_NAME, q;

        if (NULL == prte_job_data) {
            prte_job_data = PMIX_NEW(pmix_pointer_array_t);
            pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
        }
        PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "solo-dvm", 0);
        build_job("solo-peers", 3);
        solo_daemons("solo-dvm", "solo-peers", 3);
        coll = PMIX_NEW(prte_grpcomm_group_t);
        CHECK("solo: a node's only proc counts", solo_peer_counts(coll, "solo-peers", 0));
        CHECK("solo: ...and so does another node's", solo_peer_counts(coll, "solo-peers", 2));
        CHECK("solo: ...but neither twice", !solo_peer_counts(coll, "solo-peers", 0) &&
                                                !solo_peer_counts(coll, "solo-peers", 2));
        PMIX_LOAD_PROCID(&q, "solo-peers", 2);
        CHECK("solo: ...by its own rank", !solo_counts(coll, &q, 1));
        PMIX_LOAD_PROCID(&q, "solo-peers", 1);
        CHECK("solo: ...which is no other's", solo_counts(coll, &q, 1));
        PMIX_RELEASE(coll);
        *PRTE_PROC_MY_NAME = save_name;
    }
#endif
    if (0 == failures) {
        fprintf(stdout, "PASSED test_solo_counted_once\n");
    }
    return failures;
}

/* A group's membership is merged and made into one list under
 * PMIX_CHECK_PROCID's rules, in which an empty namespace and a WILDCARD rank
 * each match anything, and an entry an incoming WILDCARD matches is widened
 * to one. The merge used to search the list end to end for each proc; it is
 * now indexed. The index has to give exactly the old answers, so the old
 * loops are kept here, and both are run over random lists drawn from few
 * enough names that every kind of match happens. */
static void ref_merge(pmix_proc_t **have, size_t *nhave, const pmix_proc_t *in, size_t nin)
{
    pmix_proc_t *add = malloc((nin + 1) * sizeof(pmix_proc_t)), *p;
    size_t nadd = 0, n, m;
    bool found;

    for (n = 0; n < nin; n++) {
        found = false;
        for (m = 0; m < *nhave; m++) {
            if (PMIX_CHECK_PROCID(&in[n], &(*have)[m])) {
                found = true;
                if (PMIX_RANK_WILDCARD == in[n].rank) {
                    (*have)[m].rank = PMIX_RANK_WILDCARD;
                }
                break;
            }
        }
        if (!found) {
            add[nadd++] = in[n];
        }
    }
    if (0 < nadd) {
        p = malloc((*nhave + nadd) * sizeof(pmix_proc_t));
        if (0 < *nhave) {
            memcpy(p, *have, *nhave * sizeof(pmix_proc_t));
        }
        memcpy(&p[*nhave], add, nadd * sizeof(pmix_proc_t));
        free(*have);
        *have = p;
        *nhave += nadd;
    }
    free(add);
}

/* the union made at a release: each proc against the list made so far */
static size_t ref_union(const pmix_proc_t *in, size_t nin, pmix_proc_t *out)
{
    size_t n, m, nout = 0;
    bool found;

    for (n = 0; n < nin; n++) {
        found = false;
        for (m = 0; m < nout; m++) {
            if (PMIX_CHECK_PROCID(&in[n], &out[m])) {
                found = true;
                if (PMIX_RANK_WILDCARD == in[n].rank) {
                    out[m].rank = PMIX_RANK_WILDCARD;
                }
                break;
            }
        }
        if (!found) {
            out[nout++] = in[n];
        }
    }
    return nout;
}

static size_t idx_union(const pmix_proc_t *in, size_t nin, pmix_proc_t *out)
{
    prte_grpcomm_procidx_t *idx = PMIX_NEW(prte_grpcomm_procidx_t);
    size_t n, f, nout = 0;

    for (n = 0; n < nin; n++) {
        f = prte_grpcomm_procidx_find(idx, &in[n]);
        if (0 < f) {
            if (PMIX_RANK_WILDCARD == in[n].rank) {
                out[f - 1].rank = PMIX_RANK_WILDCARD;
                prte_grpcomm_procidx_widen(idx, &out[f - 1], f - 1);
            }
            continue;
        }
        out[nout] = in[n];
        (void) prte_grpcomm_procidx_add(idx, &in[n]);
        nout++;
    }
    PMIX_RELEASE(idx);
    return nout;
}

static void random_proc(pmix_proc_t *p)
{
    static const char *ns[] = {"", "a", "b", "c"};
    unsigned r = noise_byte();

    memset(p, 0, sizeof(*p));
    PMIX_LOAD_NSPACE(p->nspace, ns[r % 4]);
    r = noise_byte() % 8;
    p->rank = (7 == r) ? PMIX_RANK_WILDCARD : (pmix_rank_t) r;
}

static bool same_procs(const pmix_proc_t *a, size_t na, const pmix_proc_t *b, size_t nb)
{
    if (na != nb) {
        return false;
    }
    for (size_t n = 0; n < na; n++) {
        if (a[n].rank != b[n].rank || 0 != strncmp(a[n].nspace, b[n].nspace, PMIX_MAX_NSLEN)) {
            return false;
        }
    }
    return true;
}

static int test_member_merge_matches(void)
{
    int failures = 0, trial, round;
    bool merges = true, unions = true;

    for (trial = 0; trial < 400; trial++) {
        pmix_proc_t *ref = NULL, *got = NULL, in[12];
        size_t nref = 0, ngot = 0, nin, n;
        prte_grpcomm_procidx_t *idx = NULL;

        for (round = 0; round < 6; round++) {
            nin = noise_byte() % 12;
            for (n = 0; n < nin; n++) {
                random_proc(&in[n]);
            }
            ref_merge(&ref, &nref, in, nin);
            if (PMIX_SUCCESS != prte_grpcomm_merge_procs(&got, &ngot, &idx, in, nin) ||
                !same_procs(ref, nref, got, ngot)) {
                merges = false;
            }
        }
        free(ref);
        if (NULL != got) {
            PMIX_PROC_FREE(got, ngot);
        }
        if (NULL != idx) {
            PMIX_RELEASE(idx);
        }

        {
            pmix_proc_t all[40], a[40], b[40];
            size_t nall = 1 + noise_byte() % 39, na, nb;

            for (n = 0; n < nall; n++) {
                random_proc(&all[n]);
            }
            na = ref_union(all, nall, a);
            nb = idx_union(all, nall, b);
            if (!same_procs(a, na, b, nb)) {
                unions = false;
            }
        }
    }
    CHECK("members: an indexed merge gives what the search did", merges);
    CHECK("members: an indexed union gives what the search did", unions);

    /* and a merge into an array that already has members indexes them
     * first - including a WILDCARD that must absorb what follows */
    {
        pmix_proc_t *have, in[2];
        size_t nhave = 2;
        prte_grpcomm_procidx_t *idx = NULL;

        PMIX_PROC_CREATE(have, 2);
        PMIX_LOAD_PROCID(&have[0], "x", PMIX_RANK_WILDCARD);
        PMIX_LOAD_PROCID(&have[1], "y", 3);
        PMIX_LOAD_PROCID(&in[0], "x", 9);
        PMIX_LOAD_PROCID(&in[1], "y", PMIX_RANK_WILDCARD);
        CHECK("members: merging into an existing list",
              PMIX_SUCCESS == prte_grpcomm_merge_procs(&have, &nhave, &idx, in, 2));
        CHECK("members: ...adds no proc a WILDCARD covers", 2 == nhave);
        CHECK("members: ...and widens the entry an incoming WILDCARD matched",
              PMIX_RANK_WILDCARD == have[1].rank);
        PMIX_PROC_FREE(have, nhave);
        PMIX_RELEASE(idx);
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED test_member_merge_matches\n");
    }
    return failures;
}

static int test_xcast_pieces(void)
{
    int failures = 0;
    size_t len = 100 * 1000, n;
    uint8_t *text = malloc(len), *mixed = malloc(len), *rand = malloc(len);
    pmix_byte_object_t list = PMIX_BYTE_OBJECT_STATIC_INIT, back = PMIX_BYTE_OBJECT_STATIC_INIT;

    for (n = 0; n < len; n++) {
        text[n] = (uint8_t) ('a' + (n % 23));
        rand[n] = noise_byte();
        /* alternate 10000-byte stretches of each */
        mixed[n] = ((n / 10000) % 2) ? rand[n] : text[n];
    }
    prte_grpcomm_xcast_piece_size = 10000;

    CHECK("a payload of many pieces comes back", pieces_round_trip(text, len));
    CHECK("one that does not end on a piece", pieces_round_trip(text, len - 7));
    CHECK("one of a single piece", pieces_round_trip(text, 9000));
    CHECK("pieces that compress mixed with pieces that do not",
          pieces_round_trip(mixed, len));
    CHECK("a payload none of whose pieces shrinks is not listed",
          !prte_grpcomm_xcast_compress(rand, len, &list) && NULL == list.bytes);
    CHECK("and an empty one is not either", !prte_grpcomm_xcast_compress(text, 0, &list));

    /* the pieces are no larger than the piece size: a list of the mixed
     * payload holds its incompressible stretches as they were, so it is
     * no smaller than they are, and no larger than the payload and the
     * framing of its ten pieces */
    if (prte_grpcomm_xcast_compress(mixed, len, &list)) {
        CHECK("the incompressible pieces travel as they were",
              list.size > len / 2 && list.size < len + 10 * 32);
        PMIX_BYTE_OBJECT_DESTRUCT(&list);
    }

    /* lists whose pieces do not make up their length */
    hand_list(&list, 100, 2, 2, 40);
    CHECK("pieces short of the length are refused",
          PRTE_SUCCESS != prte_grpcomm_xcast_decompress(&list, &back) && NULL == back.bytes);
    PMIX_BYTE_OBJECT_DESTRUCT(&list);
    hand_list(&list, 60, 2, 2, 40);
    CHECK("pieces past the length are refused",
          PRTE_SUCCESS != prte_grpcomm_xcast_decompress(&list, &back) && NULL == back.bytes);
    PMIX_BYTE_OBJECT_DESTRUCT(&list);
    hand_list(&list, 80, 3, 2, 40);
    CHECK("a list missing a piece it counts is refused",
          PRTE_SUCCESS != prte_grpcomm_xcast_decompress(&list, &back) && NULL == back.bytes);
    PMIX_BYTE_OBJECT_DESTRUCT(&list);
    hand_list(&list, (uint64_t) 1 << 62, 2, 2, 40);
    CHECK("a length no list of that many pieces can make up is refused",
          PRTE_SUCCESS != prte_grpcomm_xcast_decompress(&list, &back) && NULL == back.bytes);
    PMIX_BYTE_OBJECT_DESTRUCT(&list);
    hand_list(&list, 80, 2, 2, 40);
    CHECK("and one that adds up comes back",
          PRTE_SUCCESS == prte_grpcomm_xcast_decompress(&list, &back) && 80 == back.size);
    PMIX_BYTE_OBJECT_DESTRUCT(&list);
    PMIX_BYTE_OBJECT_DESTRUCT(&back);
    /* a piece that holds nothing is not one a sender makes, and a list of
     * them would cost a piece's framing for no bytes at all */
    hand_list(&list, 80, 3, 2, 40);
    {
        /* the same list with an empty third piece */
        pmix_data_buffer_t buf;
        pmix_byte_object_t empty = PMIX_BYTE_OBJECT_STATIC_INIT;
        bool zipped = false;

        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        PMIx_Data_load(&buf, &list);
        buf.pack_ptr = buf.base_ptr + buf.bytes_used;
        PMIx_Data_pack(NULL, &buf, &zipped, 1, PMIX_BOOL);
        PMIx_Data_pack(NULL, &buf, &empty, 1, PMIX_BYTE_OBJECT);
        PMIx_Data_unload(&buf, &list);
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }
    CHECK("an empty piece is refused",
          PRTE_SUCCESS != prte_grpcomm_xcast_decompress(&list, &back) && NULL == back.bytes);
    PMIX_BYTE_OBJECT_DESTRUCT(&list);

    /* A payload larger than this daemon will unpack is refused before any of
     * it is assembled: the list is a fraction of the payload's size, so the
     * message limit, which the list passed, says nothing about the payload */
    {
        size_t saved = prte_oob_base.max_msg_size, big = 3 * 1024 * 1024;
        uint8_t *lots = malloc(big);

        for (n = 0; n < big; n++) {
            lots[n] = (uint8_t) ('a' + (n % 23));
        }
        prte_grpcomm_xcast_piece_size = 0;
        CHECK("a large payload lists", prte_grpcomm_xcast_compress(lots, big, &list));
        prte_oob_base.max_msg_size = 1; // MiB
        CHECK("a payload past the message limit is refused",
              PRTE_SUCCESS != prte_grpcomm_xcast_decompress(&list, &back) && NULL == back.bytes);
        prte_oob_base.max_msg_size = 4;
        CHECK("and within it comes back",
              PRTE_SUCCESS == prte_grpcomm_xcast_decompress(&list, &back) && big == back.size);
        prte_oob_base.max_msg_size = saved;
        PMIX_BYTE_OBJECT_DESTRUCT(&list);
        PMIX_BYTE_OBJECT_DESTRUCT(&back);
        free(lots);
        prte_grpcomm_xcast_piece_size = 10000;
    }

    prte_grpcomm_xcast_piece_size = 0;
    free(text);
    free(mixed);
    free(rand);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_pieces\n");
    }
    return failures;
}

/* A broadcast larger than the message limit is refused at its origin, before
 * anything is sent - the originator's own copy never crosses the transport,
 * so nothing else would refuse it until PMIx's unpack - and the caller is
 * told. Only the refusal is driven: a broadcast that is accepted goes on to
 * the event base, which this test does not run. */
static int test_xcast_refused_over_limit(void)
{
    int failures = 0, rc;
    size_t len = 2 * 1024 * 1024, n, saved = prte_oob_base.max_msg_size;
    pmix_data_buffer_t buf;
    uint8_t *noise = malloc(len);

    for (n = 0; n < len; n++) {
        noise[n] = noise_byte();
    }
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIx_Data_pack(NULL, &buf, noise, (int32_t) len, PMIX_BYTE);

    prte_oob_base.max_msg_size = 1;  /* MBytes */
    rc = prte_grpcomm_xcast_topo(PRTE_RML_TAG_FENCE_RELEASE, &buf, PRTE_GRPCOMM_TOPO_ROUTING,
                                 NULL, NULL);
    CHECK("a broadcast over the limit is refused at its origin",
          PRTE_ERR_VALUE_OUT_OF_BOUNDS == rc);
    CHECK("and the caller's buffer is left as it was", len <= buf.bytes_used);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* the receivers restore the payload, so what it compresses to is no
     * measure of whether they will take it */
    memset(noise, 'a', len);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIx_Data_pack(NULL, &buf, noise, (int32_t) len, PMIX_BYTE);
    rc = prte_grpcomm_xcast_topo(PRTE_RML_TAG_FENCE_RELEASE, &buf, PRTE_GRPCOMM_TOPO_ROUTING,
                                 NULL, NULL);
    CHECK("one over the limit until it is compressed is refused too",
          PRTE_ERR_VALUE_OUT_OF_BOUNDS == rc);

    prte_oob_base.max_msg_size = saved;
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    free(noise);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_xcast_refused_over_limit\n");
    }
    return failures;
}

/*
 * Who each collective control message is taken from.  A release, and an
 * expiry order, come only from the master by broadcast - which reaches the
 * tag as a message from this daemon itself - so one sent to it directly by
 * any daemon is ignored.  An expiry request is taken only on the master,
 * from the master or a live daemon, and a kind that is neither is refused.
 * A group cancel is taken from a live daemon hosting a member, or from any
 * live daemon where the construct does not list its members.
 */
static int test_collective_senders(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME, self, peer, failed, nodaemon, stranger;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_fdelay = prte_grpcomm_globals.release_delay_ms;
    int save_gdelay = prte_grpcomm_globals.group_release_delay_ms;
    prte_grpcomm_fence_signature_t fsig;
    prte_grpcomm_group_signature_t *gsig;
    pmix_data_buffer_t *buf;
    prte_job_t *daemons;
    prte_proc_t *dmn;
    size_t one = 1, zero = 0;
    int32_t ret = PMIX_SUCCESS;
    uint32_t gen = 7;
    int op = PMIX_GROUP_DESTRUCT;
    char *id = "senders-group";
    bool f = false;
    pmix_status_t st = PMIX_SUCCESS;
    int i;
    bool groups_made = (NULL == prte_pmix_server_globals.groups.super.obj_class);
    bool ops_made = (NULL == prte_grpcomm_globals.group_ops.super.obj_class);

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    /* a group release looks the group up among the server's, and among the
     * operations in flight */
    if (groups_made) {
        PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    }
    if (ops_made) {
        PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    }
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_generations, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    prte_grpcomm_globals.release_delay_ms = 0;
    prte_grpcomm_globals.group_release_delay_ms = 0;
    prte_grpcomm_fence_note_join(false);

    /* the master of a DVM of three daemons, of which daemon 2 has failed */
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "senders-dvm", 0);
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    daemons = add_job("senders-dvm", PRTE_JOB_STATE_RUNNING);
    for (i = 0; i < 3; i++) {
        dmn = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn->name, daemons->nspace, i);
        pmix_pointer_array_set_item(daemons->procs, i, dmn);
    }
    daemons->num_procs = 3;
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 2);
    PMIX_LOAD_PROCID(&self, "senders-dvm", 0);
    PMIX_LOAD_PROCID(&peer, "senders-dvm", 1);
    PMIX_LOAD_PROCID(&failed, "senders-dvm", 2);
    PMIX_LOAD_PROCID(&nodaemon, "senders-dvm", 5);
    PMIX_LOAD_PROCID(&stranger, "senders-other", 1);

    /* a fence release records the round it ends - when it is a broadcast. The
     * job is running, so the master holds an object for it */
    (void) add_job("senders-fence", PRTE_JOB_STATE_RUNNING);
    gen_sig(&fsig, "senders-fence", PMIX_RANK_WILDCARD);
    for (i = 0; i < 2; i++) {
        PMIX_DATA_BUFFER_CREATE(buf);
        (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);
        (void) PMIx_Data_pack(NULL, buf, fsig.signature, 1, PMIX_PROC);
        (void) PMIx_Data_pack(NULL, buf, &ret, 1, PMIX_INT32);
        (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
        prte_grpcomm_fence_release(PRTE_SUCCESS, (0 == i) ? &peer : &self, buf,
                                   PRTE_RML_TAG_FENCE_RELEASE, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        if (0 == i) {
            CHECK("senders: a fence release sent by a daemon is ignored",
                  0 == prte_grpcomm_fence_gen_next(&fsig));
        } else {
            CHECK("senders: a broadcast one is taken", gen + 1 == prte_grpcomm_fence_gen_next(&fsig));
        }
    }
    PMIX_DESTRUCT(&fsig);

    /* and a group release records its round, likewise */
    for (i = 0; i < 2; i++) {
        PMIX_DATA_BUFFER_CREATE(buf);
        (void) PMIx_Data_pack(NULL, buf, &op, 1, PMIX_INT);
        (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_STRING);
        (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // assignID
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ctxid_assigned
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // nmembers
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // bootstrap
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // follower
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // naddmembers
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ft_collective
        (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
        prte_grpcomm_grp_release(PRTE_SUCCESS, (0 == i) ? &peer : &self, buf,
                                 PRTE_RML_TAG_GROUP_RELEASE, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        if (0 == i) {
            CHECK("senders: a group release sent by a daemon is ignored",
                  0 == pmix_list_get_size(&prte_grpcomm_globals.completed_group_ops));
        } else {
            CHECK("senders: a broadcast one is taken",
                  1 == pmix_list_get_size(&prte_grpcomm_globals.completed_group_ops));
        }
    }

    /* expiry */
    CHECK("senders: the master takes its own expiry request",
          prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_REQUEST, &self));
    CHECK("senders: and a live daemon's",
          prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_REQUEST, &peer));
    CHECK("senders: not a failed daemon's",
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_REQUEST, &failed));
    CHECK("senders: nor one from a rank with no daemon",
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_REQUEST, &nodaemon));
    CHECK("senders: nor one from another namespace",
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_REQUEST, &stranger));
    CHECK("senders: an expiry order is taken as a broadcast",
          prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_ORDER, &self));
    CHECK("senders: not sent by a daemon",
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_ORDER, &peer));
    CHECK("senders: an expiry of no known kind is refused",
          !prte_grpcomm_expire_permitted(3, &self) && !prte_grpcomm_expire_permitted(3, &peer));
    CHECK("senders: the word that a job has ended is taken as an expiry request is",
          prte_grpcomm_expire_permitted(PRTE_GRPCOMM_ENDED_REQUEST, &peer) &&
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_ENDED_REQUEST, &failed));
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    CHECK("senders: a daemon takes no expiry request",
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_REQUEST, &self) &&
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_EXPIRE_REQUEST, &peer) &&
          !prte_grpcomm_expire_permitted(PRTE_GRPCOMM_ENDED_REQUEST, &peer));
    prte_process_info.proc_type = PRTE_PROC_MASTER;

    /* cancel: a construct whose two members sit on daemons 1 and 2 */
    build_job("senders-job", 3);
    map_job("senders-job");
    gsig = PMIX_NEW(prte_grpcomm_group_signature_t);
    gsig->op = PMIX_GROUP_CONSTRUCT;
    gsig->groupID = strdup("senders-cancel");
    gsig->nmembers = 1;
    PMIX_PROC_CREATE(gsig->members, 1);
    PMIX_LOAD_PROCID(&gsig->members[0], "senders-job", 1);
    CHECK("senders: a cancel from the daemon of a member is taken",
          prte_grpcomm_group_cancel_permitted(&peer, gsig));
    CHECK("senders: not from a daemon hosting none",
          !prte_grpcomm_group_cancel_permitted(&self, gsig));
    PMIX_LOAD_PROCID(&gsig->members[0], "senders-job", 2);
    CHECK("senders: nor from a failed one hosting one",
          !prte_grpcomm_group_cancel_permitted(&failed, gsig));
    gsig->bootstrap = 2;
    CHECK("senders: where the members are not listed, any live daemon's is taken",
          prte_grpcomm_group_cancel_permitted(&peer, gsig) &&
          prte_grpcomm_group_cancel_permitted(&self, gsig));
    CHECK("senders: but no other's",
          !prte_grpcomm_group_cancel_permitted(&failed, gsig) &&
          !prte_grpcomm_group_cancel_permitted(&nodaemon, gsig) &&
          !prte_grpcomm_group_cancel_permitted(&stranger, gsig));
    PMIX_RELEASE(gsig);

    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_generations);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_ops);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    memset(&prte_grpcomm_globals.completed_group_ops, 0,
           sizeof(prte_grpcomm_globals.completed_group_ops));
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    if (groups_made) {
        PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
        memset(&prte_pmix_server_globals.groups, 0, sizeof(prte_pmix_server_globals.groups));
    }
    if (ops_made) {
        PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.group_ops);
        memset(&prte_grpcomm_globals.group_ops, 0, sizeof(prte_grpcomm_globals.group_ops));
    }
    prte_grpcomm_globals.release_delay_ms = save_fdelay;
    prte_grpcomm_globals.group_release_delay_ms = save_gdelay;
    prte_process_info.proc_type = save_type;
    *PRTE_PROC_MY_NAME = save_name;
#endif
    if (0 == failures) {
        fprintf(stdout, "PASSED test_collective_senders\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
#define ROUNDS_U UINT32_MAX /* no round named, for a fence and a group alike */

/* one contribution to a barrier, or to a group destruct, over the whole of
 * "rounds-job", as it arrives from `from` naming round `gen` */
static void rounds_contribute(bool group, pmix_rank_t from, uint32_t gen)
{
    pmix_data_buffer_t *buf;
    pmix_proc_t sender, all;
    size_t one = 1, zero = 0;
    uint8_t barrier[2] = {PRTE_GRPCOMM_FENCE_OP_BARRIER, PRTE_GRPCOMM_FENCE_FOR_FENCE};
    int op = PMIX_GROUP_DESTRUCT, timeout = 0;
    char *id = "rounds-group";
    bool f = false;
    pmix_status_t st = PMIX_SUCCESS;

    PMIX_LOAD_PROCID(&sender, PRTE_PROC_MY_NAME->nspace, from);
    PMIX_LOAD_PROCID(&all, "rounds-job", PMIX_RANK_WILDCARD);
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &prte_grpcomm_globals.recovery_epoch, 1, PMIX_UINT32);
    if (group) {
        (void) PMIx_Data_pack(NULL, buf, &op, 1, PMIX_INT);
        (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_STRING);
        (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // assignID
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ctxid_assigned
        (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);   // nmembers
        (void) PMIx_Data_pack(NULL, buf, &all, 1, PMIX_PROC);
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // bootstrap
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // follower
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // naddmembers
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ft_collective
        (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
        (void) PMIx_Data_pack(NULL, buf, &timeout, 1, PMIX_INT);
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // participants known
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);
        prte_grpcomm_grp_recv(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_GROUP, NULL);
    } else {
        (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);
        (void) PMIx_Data_pack(NULL, buf, &all, 1, PMIX_PROC);
        (void) PMIx_Data_pack(NULL, buf, barrier, 2, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // ninfo
        prte_grpcomm_fence_recv(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_FENCE, NULL);
    }
    PMIX_DATA_BUFFER_RELEASE(buf);
}

/* daemon 1, which knows no number, asks the controller to expire the barrier
 * or the group destruct */
static void rounds_expire(bool group)
{
    pmix_data_buffer_t *buf;
    pmix_proc_t sender, all;
    size_t one = 1, zero = 0;
    uint8_t kind = PRTE_GRPCOMM_EXPIRE_REQUEST;
    uint8_t barrier[2] = {PRTE_GRPCOMM_FENCE_OP_BARRIER, PRTE_GRPCOMM_FENCE_FOR_FENCE};
    uint32_t unknown = ROUNDS_U;
    int op = PMIX_GROUP_DESTRUCT, timeout = 0;
    char *id = "rounds-group";
    bool f = false;

    PMIX_LOAD_PROCID(&sender, PRTE_PROC_MY_NAME->nspace, 1);
    PMIX_LOAD_PROCID(&all, "rounds-job", PMIX_RANK_WILDCARD);
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &kind, 1, PMIX_UINT8);
    (void) PMIx_Data_pack(NULL, buf, &timeout, 1, PMIX_INT);
    if (group) {
        (void) PMIx_Data_pack(NULL, buf, &op, 1, PMIX_INT);
        (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_STRING);
        (void) PMIx_Data_pack(NULL, buf, &unknown, 1, PMIX_UINT32);
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // assignID
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ctxid_assigned
        (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);   // nmembers
        (void) PMIx_Data_pack(NULL, buf, &all, 1, PMIX_PROC);
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // bootstrap
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // follower
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // naddmembers
        (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ft_collective
        prte_grpcomm_grp_expire(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_GROUP_EXPIRE, NULL);
    } else {
        (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);
        (void) PMIx_Data_pack(NULL, buf, &all, 1, PMIX_PROC);
        (void) PMIx_Data_pack(NULL, buf, barrier, 2, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &unknown, 1, PMIX_UINT32);
        prte_grpcomm_fence_expire(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_FENCE_EXPIRE, NULL);
    }
    PMIX_DATA_BUFFER_RELEASE(buf);
}

/* the release of the group destruct, numbered `gen` */
static void rounds_release(uint32_t gen)
{
    pmix_data_buffer_t *buf;
    pmix_proc_t me, all;
    size_t one = 1, zero = 0;
    int op = PMIX_GROUP_DESTRUCT;
    char *id = "rounds-group";
    bool f = false;
    pmix_status_t st = PMIX_SUCCESS;

    PMIX_LOAD_PROCID(&me, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    PMIX_LOAD_PROCID(&all, "rounds-job", PMIX_RANK_WILDCARD);
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &op, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // assignID
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ctxid_assigned
    (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);   // nmembers
    (void) PMIx_Data_pack(NULL, buf, &all, 1, PMIX_PROC);
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // bootstrap
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // follower
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // naddmembers
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ft_collective
    (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
    prte_grpcomm_grp_release(PRTE_SUCCESS, &me, buf, PRTE_RML_TAG_GROUP_RELEASE, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}

/* how many contributions the open round `gen` holds, or -1 if none is open */
static int rounds_held(bool group, uint32_t gen)
{
    prte_grpcomm_fence_t *fc;
    prte_grpcomm_group_t *gc;

    if (group) {
        PMIX_LIST_FOREACH(gc, &prte_grpcomm_globals.group_ops, prte_grpcomm_group_t) {
            if (gen == gc->sig->generation) {
                return (int) gc->nreported;
            }
        }
        return -1;
    }
    PMIX_LIST_FOREACH(fc, &prte_grpcomm_globals.fence_ops, prte_grpcomm_fence_t) {
        if (gen == fc->generation) {
            return (int) fc->nreported;
        }
    }
    return -1;
}

static size_t rounds_open(bool group)
{
    return pmix_list_get_size(group ? &prte_grpcomm_globals.group_ops
                                    : &prte_grpcomm_globals.fence_ops);
}

/* has everything it waits for reached the open round `gen`? */
static bool rounds_converged(bool group, uint32_t gen)
{
    prte_grpcomm_fence_t *fc;
    prte_grpcomm_group_t *gc;

    if (group) {
        PMIX_LIST_FOREACH(gc, &prte_grpcomm_globals.group_ops, prte_grpcomm_group_t) {
            if (gen == gc->sig->generation) {
                return gc->converged;
            }
        }
        return false;
    }
    PMIX_LIST_FOREACH(fc, &prte_grpcomm_globals.fence_ops, prte_grpcomm_fence_t) {
        if (gen == fc->generation) {
            return fc->converged;
        }
    }
    return false;
}

static void rounds_drop(void)
{
    drop_fences();
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.group_ops);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
}
#endif

/*
 * A daemon that joined late does not know a round's number, and meets others
 * that do.  Its own contribution, or that of a child that joined late with
 * it, names no round while the next child's names one, and the two are one
 * round: kept apart, each waits for what the other holds and neither ever
 * converges.
 *
 * We are daemon 1 of eight at radix 2, with a process on every daemon, so a
 * round here waits for three contributions: ours, and those of children 3
 * and 5.  They are given in each order that matters, to a fence and to a
 * group alike.
 */
static int test_round_matching(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix, g;
    bool ops_made = (NULL == prte_grpcomm_globals.group_ops.super.obj_class);
    prte_grpcomm_fence_signature_t sig;
    prte_grpcomm_fence_t *coll;

    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [rounds]: cannot open an event base\n");
        return 1;
    }
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "rounds-dvm");
    if (ops_made) {
        PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    }
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_generations, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.departed, pmix_list_t);
    grow_view(1, 8, NULL, 0);
    build_job("rounds-job", 8);
    map_job("rounds-job");
    prte_grpcomm_globals.joined_late_known = false;
    prte_grpcomm_fence_note_join(true);

    for (g = 0; g < 2; g++) {
        bool group = (1 == g);

        /* ours first, then a child that knows the number */
        rounds_contribute(group, 1, ROUNDS_U);
        CHECK("rounds: ours opens one with no number", 1 == rounds_held(group, ROUNDS_U));
        rounds_contribute(group, 3, 4);
        CHECK("rounds: a child that names the round joins it",
              1 == rounds_open(group) && 2 == rounds_held(group, 4));
        CHECK("rounds: which still waits for the other child", !rounds_converged(group, 4));
        rounds_contribute(group, 5, 4);
        CHECK("rounds: and completes with it", 1 == rounds_open(group) &&
              rounds_converged(group, 4));
        rounds_drop();

        /* the child first: ours names no round, and joins the one it named */
        rounds_contribute(group, 3, 4);
        rounds_contribute(group, 1, ROUNDS_U);
        CHECK("rounds: ours joins a round a child has named",
              1 == rounds_open(group) && 2 == rounds_held(group, 4));
        rounds_contribute(group, 5, ROUNDS_U);
        CHECK("rounds: as does a child that knows no number",
              1 == rounds_open(group) && rounds_converged(group, 4));
        rounds_drop();

        /* child 3 is released from a round and into the next before we are:
         * what it names is not the round that has its contribution already */
        rounds_contribute(group, 3, ROUNDS_U);
        rounds_contribute(group, 1, ROUNDS_U);
        rounds_contribute(group, 3, 5);
        CHECK("rounds: a child's next round is not the one it has contributed to",
              2 == rounds_open(group) && 2 == rounds_held(group, ROUNDS_U) &&
              1 == rounds_held(group, 5));
        rounds_contribute(group, 5, 4);
        CHECK("rounds: which another child can still name",
              2 == rounds_open(group) && rounds_converged(group, 4) &&
              1 == rounds_held(group, 5));
        rounds_drop();

        /* two named rounds open, the later one first: we are in the earlier */
        rounds_contribute(group, 3, 5);
        rounds_contribute(group, 5, 4);
        rounds_contribute(group, 1, ROUNDS_U);
        CHECK("rounds: ours joins the earlier of two",
              2 == rounds_open(group) && 2 == rounds_held(group, 4) &&
              1 == rounds_held(group, 5));
        rounds_drop();

        /* rounds that have numbers are never matched to each other */
        rounds_contribute(group, 3, 4);
        rounds_contribute(group, 5, 5);
        CHECK("rounds: two named rounds stay two", 2 == rounds_open(group) &&
              1 == rounds_held(group, 4) && 1 == rounds_held(group, 5));
        rounds_drop();

        /* a contribution from outside our subtrees opens nothing */
        rounds_contribute(group, 2, 4);
        CHECK("rounds: a daemon that is no child of ours opens none", 0 == rounds_open(group));
    }

    /* our own call finds a round a child has named, and is stamped with it;
     * the controller names the round it has open, or has released, whoever
     * has contributed to ours */
    gen_sig(&sig, "rounds-job", PMIX_RANK_WILDCARD);
    rounds_contribute(false, 3, 4);
    coll = prte_grpcomm_fence_get_tracker(&sig, ROUNDS_U, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_SELF, true);
    CHECK("rounds: our own call joins a round a child has named",
          NULL != coll && 4 == coll->generation && 1 == rounds_open(false));
    rounds_drop();
    rounds_contribute(false, 1, ROUNDS_U);
    rounds_contribute(false, 3, ROUNDS_U);
    coll = prte_grpcomm_fence_get_tracker(&sig, 9, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, false);
    CHECK("rounds: the controller's word names ours",
          NULL != coll && 9 == coll->generation && 2 == coll->nreported);
    rounds_drop();

    /* a request for a round's expiry can be lost with the daemon that was
     * carrying it, so the restart that follows lets it be made again */
    for (g = 0; g < 2; g++) {
        bool *asked;

        rounds_contribute(1 == g, 3, 4);
        asked = (1 == g)
                    ? &((prte_grpcomm_group_t *) pmix_list_get_first(
                            &prte_grpcomm_globals.group_ops))->expired
                    : &((prte_grpcomm_fence_t *) pmix_list_get_first(
                            &prte_grpcomm_globals.fence_ops))->expired;
        *asked = true;
        prte_grpcomm_advance_epoch(prte_grpcomm_current_epoch() + 1);
        CHECK("rounds: a restart lets the expiry be asked for again",
              1 == rounds_open(1 == g) && !*asked);
        rounds_drop();
    }

    /* the controller, asked by a daemon that knows no number to expire a
     * fence: it means the one the controller has open */
    grow_view_release();
    grow_view(0, 8, NULL, 0);
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    prte_grpcomm_globals.joined_late_known = false;
    prte_grpcomm_fence_note_join(false);
    prte_grpcomm_release_bcast = stub_xcast;
    if (NULL == prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace)) {
        prte_job_t *daemons = add_job("rounds-dvm", PRTE_JOB_STATE_RUNNING);
        prte_proc_t *dmn = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&dmn->name, "rounds-dvm", 1);
        pmix_pointer_array_set_item(daemons->procs, 1, dmn);
    }
    rounds_contribute(false, 1, ROUNDS_U);
    CHECK("rounds: the controller numbers what it opens", 1 == rounds_held(false, 0));
    rounds_expire(false);
    coll = prte_grpcomm_fence_get_tracker(&sig, 0, PRTE_GRPCOMM_FENCE_STEP_ROLLUP,
                                          PRTE_GRPCOMM_FROM_ANY, false);
    CHECK("rounds: a request with no number expires the round that is open",
          1 == rounds_open(false) && NULL != coll && coll->expired);
    prte_grpcomm_advance_epoch(prte_grpcomm_current_epoch() + 1);
    CHECK("rounds: which the controller orders once, restart or not",
          1 == rounds_open(false) && coll->expired);
    rounds_drop();

    /* and where it has heard nothing of the operation yet, the round it opens
     * for the request has a number for the contributions to find */
    for (g = 0; g < 2; g++) {
        rounds_expire(1 == g);
        CHECK("rounds: a request with no number opens a round that has one",
              1 == rounds_open(1 == g) && 0 == rounds_held(1 == g, 0));
        rounds_drop();
    }

    /* a controller that has dropped a count numbers no round it opens, so
     * that a child which knows the number can still name it... */
    PMIX_CONSTRUCT(&prte_grpcomm_globals.live_groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    prte_grpcomm_globals.group_gen_floor = 7;
    rounds_contribute(true, 1, ROUNDS_U);
    CHECK("rounds: a controller that dropped a count leaves the round to be named",
          1 == rounds_held(true, ROUNDS_U));
    rounds_contribute(true, 2, 4);
    CHECK("rounds: which a child that knows it does",
          1 == rounds_open(true) && 2 == rounds_held(true, 4));
    rounds_drop();
    /* ...and numbers it itself, above any it dropped, if none has */
    fence_xcast_calls = 0;
    rounds_contribute(true, 1, ROUNDS_U);
    rounds_contribute(true, 2, ROUNDS_U);
    rounds_contribute(true, 0, ROUNDS_U);
    CHECK("rounds: one nobody names is numbered as it is released",
          1 == fence_xcast_calls && 1 == rounds_open(true) && rounds_converged(true, 7));
    rounds_drop();

    /* a daemon still holding that round by its old number is released too, and
     * not from a round after it */
    grow_view_release();
    grow_view(1, 8, NULL, 0);
    rounds_contribute(true, 3, 9);
    rounds_contribute(true, 3, 4);
    rounds_release(7);
    CHECK("rounds: a release ends the round held under a lower number, and no later one",
          1 == rounds_open(true) && 1 == rounds_held(true, 9));
    rounds_drop();
    prte_grpcomm_globals.group_gen_floor = 0;
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.live_groups);
    memset(&prte_grpcomm_globals.live_groups, 0, sizeof(prte_grpcomm_globals.live_groups));
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    memset(&prte_pmix_server_globals.groups, 0, sizeof(prte_pmix_server_globals.groups));

    prte_grpcomm_release_bcast = prte_grpcomm_xcast;
    rounds_drop();
    PMIX_DESTRUCT(&sig);

    grow_view_release();
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.departed);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.departed, pmix_list_t);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    memset(&prte_grpcomm_globals.completed_group_ops, 0,
           sizeof(prte_grpcomm_globals.completed_group_ops));
    if (ops_made) {
        PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.group_ops);
        memset(&prte_grpcomm_globals.group_ops, 0, sizeof(prte_grpcomm_globals.group_ops));
    }
    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    *PRTE_PROC_MY_NAME = save_name;
    prte_event_base_close();
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_round_matching\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
static int ended_answers;
static pmix_status_t ended_status;

static void ended_fence_answer(pmix_status_t status, const char *data, size_t ndata,
                               void *cbdata, pmix_release_cbfunc_t relfn, void *relcbd)
{
    PRTE_HIDE_UNUSED_PARAMS(data, ndata, cbdata, relfn, relcbd);
    ended_answers++;
    ended_status = status;
}

static void ended_group_answer(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                               void *cbdata, pmix_release_cbfunc_t relfn, void *relcbd)
{
    PRTE_HIDE_UNUSED_PARAMS(info, ninfo, cbdata, relfn, relcbd);
    ended_answers++;
    ended_status = status;
}

typedef enum {
    ENDED_FENCE,
    ENDED_CONSTRUCT,
    ENDED_CONSTRUCT_FT,
    ENDED_DESTRUCT
} ended_op_t;

/* One message about an operation over all of "ended-dead" and, unless
 * `alone`, all of "ended-live": a contribution to round 4 of it from daemon
 * `from`, or that daemon's word that a job taking part has ended. */
static void ended_send(ended_op_t what, bool alone, bool request, pmix_rank_t from)
{
    pmix_data_buffer_t *buf;
    pmix_proc_t sender, procs[2];
    size_t np = alone ? 1 : 2, zero = 0;
    uint8_t kind = PRTE_GRPCOMM_ENDED_REQUEST;
    uint8_t barrier[2] = {PRTE_GRPCOMM_FENCE_OP_BARRIER, PRTE_GRPCOMM_FENCE_FOR_FENCE};
    int op = (ENDED_DESTRUCT == what) ? PMIX_GROUP_DESTRUCT : PMIX_GROUP_CONSTRUCT, timeout = 0;
    uint32_t gen = 4;
    char *id = "ended-group";
    bool f = false, ft = (ENDED_CONSTRUCT_FT == what);
    pmix_status_t st = PMIX_SUCCESS;

    PMIX_LOAD_PROCID(&sender, PRTE_PROC_MY_NAME->nspace, from);
    PMIX_LOAD_PROCID(&procs[0], "ended-dead", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&procs[1], "ended-live", PMIX_RANK_WILDCARD);
    PMIX_DATA_BUFFER_CREATE(buf);
    if (request) {
        (void) PMIx_Data_pack(NULL, buf, &kind, 1, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &timeout, 1, PMIX_INT);
    } else {
        (void) PMIx_Data_pack(NULL, buf, &prte_grpcomm_globals.recovery_epoch, 1, PMIX_UINT32);
    }
    if (ENDED_FENCE == what) {
        (void) PMIx_Data_pack(NULL, buf, &np, 1, PMIX_SIZE);
        (void) PMIx_Data_pack(NULL, buf, procs, np, PMIX_PROC);
        (void) PMIx_Data_pack(NULL, buf, barrier, 2, PMIX_UINT8);
        (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
        if (request) {
            prte_grpcomm_fence_expire(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_FENCE_EXPIRE, NULL);
        } else {
            (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // ninfo
            prte_grpcomm_fence_recv(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_FENCE, NULL);
        }
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    (void) PMIx_Data_pack(NULL, buf, &op, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // assignID
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ctxid_assigned
    (void) PMIx_Data_pack(NULL, buf, &np, 1, PMIX_SIZE);    // nmembers
    (void) PMIx_Data_pack(NULL, buf, procs, np, PMIX_PROC);
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // bootstrap
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // follower
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // naddmembers
    (void) PMIx_Data_pack(NULL, buf, &ft, 1, PMIX_BOOL);    // ft_collective
    if (request) {
        prte_grpcomm_grp_expire(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_GROUP_EXPIRE, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
    (void) PMIx_Data_pack(NULL, buf, &timeout, 1, PMIX_INT);
    if (PMIX_GROUP_CONSTRUCT == op) {
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // group info
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // endpoints
    }
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // participants known
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);
    prte_grpcomm_grp_recv(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_GROUP, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}

/* the final membership a construct's release names, read back the way
 * grp_release_process() does */
static size_t ended_nfinal;
static pmix_proc_t ended_final;

static int ended_stub_xcast(prte_rml_tag_t tag, pmix_data_buffer_t *msg)
{
    int op;
    char *id = NULL;
    uint32_t gen;
    bool flag;
    size_t n = 0, nmembers = 0;
    pmix_proc_t procs[2];
    pmix_status_t st;
    int32_t cnt;

#define ENDED_UNPACK(p, n, t)                                             \
    do {                                                                  \
        cnt = (n);                                                        \
        if (PMIX_SUCCESS != PMIx_Data_unpack(NULL, msg, (p), &cnt, (t))) { \
            return PRTE_ERROR;                                            \
        }                                                                 \
    } while (0)

    fence_xcast_calls++;
    fence_xcast_tag = tag;
    ENDED_UNPACK(&op, 1, PMIX_INT);
    ENDED_UNPACK(&id, 1, PMIX_STRING);
    free(id);
    ENDED_UNPACK(&gen, 1, PMIX_UINT32);
    ENDED_UNPACK(&flag, 1, PMIX_BOOL);      // assignID
    ENDED_UNPACK(&flag, 1, PMIX_BOOL);      // ctxid_assigned
    ENDED_UNPACK(&nmembers, 1, PMIX_SIZE);
    if (2 != nmembers) {
        return PRTE_ERROR;
    }
    ENDED_UNPACK(procs, 2, PMIX_PROC);
    ENDED_UNPACK(&n, 1, PMIX_SIZE);         // bootstrap
    ENDED_UNPACK(&flag, 1, PMIX_BOOL);      // follower
    ENDED_UNPACK(&n, 1, PMIX_SIZE);         // naddmembers
    ENDED_UNPACK(&flag, 1, PMIX_BOOL);      // ft_collective
    ENDED_UNPACK(&st, 1, PMIX_STATUS);
    ENDED_UNPACK(&n, 1, PMIX_SIZE);         // nonparticipants
    ENDED_UNPACK(&n, 1, PMIX_SIZE);
    if (0 < n && 2 >= n) {
        ENDED_UNPACK(procs, (int32_t) n, PMIX_PROC);
        ended_final = procs[0];
    }
    ended_nfinal = n;
    return PRTE_SUCCESS;
}

/* the next case: "ended-dead" runs again, and nothing is open */
static void ended_reset(void)
{
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, "ended-dead");
    PRTE_FLAG_UNSET(prte_get_job_data_object(ns), PRTE_JOB_FLAG_TERMINATING);
    rounds_drop();
    fence_xcast_calls = 0;
    ended_answers = 0;
    ended_status = PMIX_SUCCESS;
}
#endif

/*
 * A job ends with operations in flight that name it.  One nobody else is in
 * is dropped by each daemon, uncounted, and its callbacks are answered.  One
 * another job is in is ended by the controller, once, whether it holds it or
 * is told of it - except a group destruct and a fault-tolerant construct,
 * which stop waiting for the daemons that hosted only the job that ended,
 * and complete when the rest have been heard from.
 *
 * "ended-dead" runs on daemons 0 to 7 and "ended-live" on 0 to 3, at radix 2.
 * So daemon 1 waits for itself and for its children 3, below which both jobs
 * run, and 5, below which only the first does; and the controller for itself
 * and its children 1 and 2.
 */
static int test_job_ended(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix, g;
    bool ops_made = (NULL == prte_grpcomm_globals.group_ops.super.obj_class);
    prte_grpcomm_fence_signature_t sig;
    prte_grpcomm_fence_t *fc;
    prte_grpcomm_group_t *gc;
    prte_grpcomm_grp_pending_t *pnd;
    prte_job_t *daemons, *dead;
    prte_proc_t *dmn;
    pmix_nspace_t ns;
    const ended_op_t ends[2] = {ENDED_FENCE, ENDED_CONSTRUCT};
    const ended_op_t goes_on[2] = {ENDED_DESTRUCT, ENDED_CONSTRUCT_FT};

    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [ended]: cannot open an event base\n");
        return 1;
    }
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "ended-dvm");
    if (ops_made) {
        PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    }
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_generations, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.departed, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.live_groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    prte_grpcomm_release_bcast = stub_xcast;
    build_job("ended-dead", 8);
    map_job("ended-dead");
    build_job("ended-live", 4);
    map_job("ended-live");
    prte_grpcomm_globals.joined_late_known = false;
    prte_grpcomm_fence_note_join(false);

    /* what "ended" means, with and without a job object */
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    PMIX_LOAD_NSPACE(ns, "ended-gone");
    CHECK("ended: to a daemon, a job never heard of has not", !prte_grpcomm_job_ended(ns));
    prte_pmix_server_job_departed(ns);
    CHECK("ended: one that has departed has", prte_grpcomm_job_ended(ns));
    PMIX_LOAD_NSPACE(ns, "");
    CHECK("ended: no job at all has not", !prte_grpcomm_job_ended(ns));
    PMIX_LOAD_NSPACE(ns, "ended-dead");
    CHECK("ended: a running one has not", !prte_grpcomm_job_ended(ns));
    gen_job_over("ended-dead");
    CHECK("ended: one whose object is still here has", prte_grpcomm_job_ended(ns));

    /* daemon 1, of operations nobody else is in */
    grow_view(1, 8, NULL, 0);
    for (g = 0; g < 2; g++) {
        bool group = (1 == g);

        ended_reset();
        ended_send(ends[g], true, false, 3);
        CHECK("ended: a child opens one", 1 == rounds_open(group));
        if (group) {
            gc = (prte_grpcomm_group_t *) pmix_list_get_first(&prte_grpcomm_globals.group_ops);
            pnd = PMIX_NEW(prte_grpcomm_grp_pending_t);
            pnd->cbfunc = ended_group_answer;
            pmix_list_append(&gc->pending, &pnd->super);
        } else {
            fc = (prte_grpcomm_fence_t *) pmix_list_get_first(&prte_grpcomm_globals.fence_ops);
            fc->cbfunc = ended_fence_answer;
        }
        gen_job_over("ended-live");
        CHECK("ended: another job's end leaves it", 1 == rounds_open(group) && 0 == ended_answers);
        PMIX_LOAD_NSPACE(ns, "ended-live");
        PRTE_FLAG_UNSET(prte_get_job_data_object(ns), PRTE_JOB_FLAG_TERMINATING);
        gen_job_over("ended-dead");
        CHECK("ended: its own drops it", 0 == rounds_open(group));
        CHECK("ended: answering the server's callback",
              1 == ended_answers &&
              (group ? PMIX_GROUP_CONSTRUCT_ABORT : PMIX_ERR_LOST_CONNECTION) == ended_status);
        CHECK("ended: and counts no round",
              0 == pmix_list_get_size(&prte_grpcomm_globals.completed_group_ops) &&
              0 == pmix_list_get_size(&prte_grpcomm_globals.fence_generations));
        ended_send(ends[g], true, false, 5);
        ended_send(ends[g], false, false, 5);
        CHECK("ended: a contribution that comes after opens none", 0 == rounds_open(group));
    }
    ended_reset();
    gen_job_over("ended-dead");
    ended_send(ENDED_DESTRUCT, true, false, 3);
    ended_send(ENDED_CONSTRUCT_FT, true, false, 3);
    CHECK("ended: nor for those that go on, with nobody left", 0 == rounds_open(true));

    /* daemon 1, of those that go on: child 5 is not waited for, and counts
     * for nobody else if it was heard from */
    for (g = 0; g < 2; g++) {
        ended_reset();
        ended_send(goes_on[g], false, false, 1);
        ended_send(goes_on[g], false, false, 3);
        CHECK("ended: it waits for each child", 1 == rounds_open(true) && !rounds_converged(true, 4));
        gen_job_over("ended-dead");
        CHECK("ended: but not for one with only the job that ended",
              1 == rounds_open(true) && rounds_converged(true, 4));

        ended_reset();
        ended_send(goes_on[g], false, false, 1);
        ended_send(goes_on[g], false, false, 5);
        gen_job_over("ended-dead");
        CHECK("ended: which does not stand in for another", !rounds_converged(true, 4));
        ended_send(goes_on[g], false, false, 3);
        CHECK("ended: that is still to come", rounds_converged(true, 4));

        ended_reset();
        gen_job_over("ended-dead");
        ended_send(goes_on[g], false, false, 3);
        CHECK("ended: one can start once the job has ended",
              1 == rounds_open(true) && !rounds_converged(true, 4));
        ended_send(goes_on[g], false, false, 1);
        CHECK("ended: and completes without it", rounds_converged(true, 4));
    }

    /* the controller */
    grow_view_release();
    grow_view(0, 8, NULL, 0);
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    daemons = add_job("ended-dvm", PRTE_JOB_STATE_RUNNING);
    dmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dmn->name, "ended-dvm", 1);
    pmix_pointer_array_set_item(daemons->procs, 1, dmn);
    for (g = 0; g < 2; g++) {
        bool group = (1 == g);

        ended_reset();
        ended_send(ends[g], false, false, 1);
        gen_job_over("ended-dead");
        CHECK("ended: the controller ends one it holds",
              1 == fence_xcast_calls && 1 == rounds_open(group));
        CHECK("ended: on the release tag of its kind",
              (group ? PRTE_RML_TAG_GROUP_RELEASE : PRTE_RML_TAG_FENCE_RELEASE) == fence_xcast_tag);
        if (!group) {
            CHECK("ended: a fence, with a lost connection",
                  PMIX_ERR_LOST_CONNECTION == fence_xcast_status);
        }
        ended_send(ends[g], false, true, 1);
        gen_job_over("ended-dead");
        CHECK("ended: once", 1 == fence_xcast_calls);

        ended_reset();
        ended_send(ends[g], false, true, 1);
        CHECK("ended: told of a job that runs, it does nothing",
              0 == fence_xcast_calls && 0 == rounds_open(group));
        gen_job_over("ended-dead");
        ended_send(ends[g], false, true, 1);
        CHECK("ended: told of one it does not hold, it ends that",
              1 == fence_xcast_calls && 1 == rounds_open(group));
        ended_send(ends[g], false, true, 1);
        CHECK("ended: once, too", 1 == fence_xcast_calls);

        ended_reset();
        gen_job_over("ended-dead");
        ended_send(ends[g], true, true, 1);
        CHECK("ended: but not one nobody is left in",
              0 == fence_xcast_calls && 0 == rounds_open(group));
    }

    /* a fault-tolerant construct names whom it lost */
    ended_reset();
    ended_send(ENDED_CONSTRUCT_FT, false, false, 0);
    ended_send(ENDED_CONSTRUCT_FT, false, false, 1);
    gen_job_over("ended-dead");
    CHECK("ended: a fault-tolerant construct is not ended", 0 == fence_xcast_calls);
    ended_nfinal = 0;
    prte_grpcomm_release_bcast = ended_stub_xcast;
    ended_send(ENDED_CONSTRUCT_FT, false, false, 2);
    prte_grpcomm_release_bcast = stub_xcast;
    CHECK("ended: it completes", 1 == fence_xcast_calls && rounds_converged(true, 4));
    CHECK("ended: as a group of the job that is left",
          1 == ended_nfinal && PMIX_CHECK_NSPACE_STRICT(ended_final.nspace, "ended-live"));
    gc = (prte_grpcomm_group_t *) pmix_list_get_first(&prte_grpcomm_globals.group_ops);
    CHECK("ended: with the job that ended reported lost",
          1 == rounds_open(true) && PMIX_SUCCESS == gc->status && 1 == gc->ndeparted &&
          PMIX_CHECK_NSPACE_STRICT(gc->departed[0].nspace, "ended-dead"));

    /* The controller lets go of a job's object soon after the job ends, and
     * remembers only so many by name. It holds one for every job that runs,
     * so a daemon that names one it does not hold is naming one that ended -
     * and is waiting for an answer. */
    ended_reset();
    PMIX_LOAD_NSPACE(ns, "ended-dead");
    dead = prte_get_job_data_object(ns);
    pmix_pointer_array_set_item(prte_job_data, dead->index, NULL);
    CHECK("ended: to the controller, a job it does not hold has", prte_grpcomm_job_ended(ns));
    CHECK("ended: though never the daemons' own",
          !prte_grpcomm_job_ended(PRTE_PROC_MY_NAME->nspace));
    /* the group of this name that was just made is gone */
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.live_groups);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.live_groups, pmix_list_t);
    ended_nfinal = 0;
    prte_grpcomm_release_bcast = ended_stub_xcast;
    for (g = 0; g < 3; g++) {
        ended_send(ENDED_CONSTRUCT_FT, false, false, g);
    }
    prte_grpcomm_release_bcast = stub_xcast;
    CHECK("ended: a construct naming it completes all the same",
          1 == fence_xcast_calls && rounds_converged(true, 4));
    CHECK("ended: as a group of the job that is left, too",
          1 == ended_nfinal && PMIX_CHECK_NSPACE_STRICT(ended_final.nspace, "ended-live"));
    rounds_drop();
    fence_xcast_calls = 0;
    ended_send(ENDED_FENCE, false, true, 1);
    CHECK("ended: and a fence naming it is ended when a daemon asks", 1 == fence_xcast_calls);
    pmix_pointer_array_set_item(prte_job_data, dead->index, dead);

    /* the release of a fence a running job is in is counted, and of one
     * nobody is left in is not */
    ended_reset();
    gen_job_over("ended-dead");
    gen_sig(&sig, "ended-dead", PMIX_RANK_WILDCARD);
    for (g = 0; g < 2; g++) {
        pmix_data_buffer_t *buf;
        size_t one = 1;
        int32_t ret = PMIX_SUCCESS;
        uint32_t gen = 4;

        PMIX_LOAD_PROCID(&sig.signature[0], (0 == g) ? "ended-dead" : "ended-live",
                         PMIX_RANK_WILDCARD);
        PMIX_DATA_BUFFER_CREATE(buf);
        (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);
        (void) PMIx_Data_pack(NULL, buf, sig.signature, 1, PMIX_PROC);
        (void) PMIx_Data_pack(NULL, buf, &ret, 1, PMIX_INT32);
        (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
        prte_grpcomm_fence_release(PRTE_SUCCESS, PRTE_PROC_MY_NAME, buf,
                                   PRTE_RML_TAG_FENCE_RELEASE, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        CHECK("ended: a release is counted only while a job in it runs",
              (size_t) g == pmix_list_get_size(&prte_grpcomm_globals.fence_generations));
    }
    PMIX_DESTRUCT(&sig);

    prte_grpcomm_release_bcast = prte_grpcomm_xcast;
    rounds_drop();
    grow_view_release();
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.fence_generations);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.departed);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.departed, pmix_list_t);
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    memset(&prte_grpcomm_globals.completed_group_ops, 0,
           sizeof(prte_grpcomm_globals.completed_group_ops));
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.live_groups);
    memset(&prte_grpcomm_globals.live_groups, 0, sizeof(prte_grpcomm_globals.live_groups));
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    memset(&prte_pmix_server_globals.groups, 0, sizeof(prte_pmix_server_globals.groups));
    if (ops_made) {
        PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.group_ops);
        memset(&prte_grpcomm_globals.group_ops, 0, sizeof(prte_grpcomm_globals.group_ops));
    }
    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    *PRTE_PROC_MY_NAME = save_name;
    prte_event_base_close();
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_job_ended\n");
    }
    return failures;
}

#if PRTE_TEST_GRPCOMM_INTERNALS
/* One call to construct "added-group", as it arrives from daemon `from`. An
 * added member's names nobody, and says which proc of "added-job" it is.
 * A founder's names ranks 0 and 1 as the members and, if `nadd` is not
 * zero, those of `add` as the ones to add. */
static pmix_status_t added_st = PMIX_SUCCESS;   // a founder's local status
static bool added_ft = false;                   // PMIX_GROUP_FT_COLLECTIVE
static void added_call(pmix_rank_t from, bool founder, pmix_rank_t who, const pmix_rank_t *add,
                       size_t nadd)
{
    pmix_data_buffer_t *buf;
    pmix_proc_t sender, procs[2], adds[4], me;
    pmix_byte_object_t bo;
    size_t zero = 0, two = 2, one = 1, n;
    int op = PMIX_GROUP_CONSTRUCT, timeout = 0;
    uint32_t gen = 4;
    char *id = "added-group";
    bool f = false, t = true, named = false;
    pmix_status_t st = founder ? added_st : PMIX_SUCCESS;

    PMIX_LOAD_PROCID(&sender, PRTE_PROC_MY_NAME->nspace, from);
    PMIX_LOAD_PROCID(&procs[0], "added-job", 0);
    PMIX_LOAD_PROCID(&procs[1], "added-job", 1);
    for (n = 0; n < nadd; n++) {
        PMIX_LOAD_PROCID(&adds[n], "added-job", add[n]);
    }
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &prte_grpcomm_globals.recovery_epoch, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &op, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // assignID
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ctxid_assigned
    (void) PMIx_Data_pack(NULL, buf, founder ? &two : &zero, 1, PMIX_SIZE);
    if (founder) {
        (void) PMIx_Data_pack(NULL, buf, procs, 2, PMIX_PROC);
    }
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // bootstrap
    (void) PMIx_Data_pack(NULL, buf, founder ? &f : &t, 1, PMIX_BOOL);
    (void) PMIx_Data_pack(NULL, buf, &nadd, 1, PMIX_SIZE);
    if (0 < nadd) {
        (void) PMIx_Data_pack(NULL, buf, adds, (int32_t) nadd, PMIX_PROC);
    }
    (void) PMIx_Data_pack(NULL, buf, &added_ft, 1, PMIX_BOOL);
    (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
    (void) PMIx_Data_pack(NULL, buf, &timeout, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // group info
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // endpoints
    if (founder && PMIX_ERR_LOST_CONNECTION == st) {
        /* its member was lost: none of those named took part there */
        pmix_rank_t self = PRTE_PROC_MY_NAME->rank;

        PRTE_PROC_MY_NAME->rank = from;
        named = (PMIX_SUCCESS == prte_grpcomm_empty_participant_blob(&bo));
        PRTE_PROC_MY_NAME->rank = self;
    }
    if (!founder && PMIX_RANK_INVALID != who) {
        /* on its own node, a proc is the only one of its job */
        pmix_rank_t self = PRTE_PROC_MY_NAME->rank;

        PMIX_LOAD_PROCID(&me, "added-job", (from == who) ? PMIX_RANK_LOCAL_PEERS : who);
        PRTE_PROC_MY_NAME->rank = from;
        named = solo_blob(&me, 1, &bo);
        PRTE_PROC_MY_NAME->rank = self;
    }
    if (named) {
        (void) PMIx_Data_pack(NULL, buf, &t, 1, PMIX_BOOL); // participants known
        (void) PMIx_Data_pack(NULL, buf, &one, 1, PMIX_SIZE);
        (void) PMIx_Data_pack(NULL, buf, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    } else {
        /* a founder's daemon has nothing to say when all of them called */
        (void) PMIx_Data_pack(NULL, buf, founder ? &t : &f, 1, PMIX_BOOL);
        (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);
    }
    prte_grpcomm_grp_recv(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_GROUP, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}

/* the members a construct's release says never took part */
static size_t added_nnonpart;
/* its final membership, and the lost ones it has daemons tell the members of */
static size_t added_nfinal, added_ndeparted;
static pmix_proc_t added_final;
static pmix_proc_t added_nonpart;

static int added_stub_xcast(prte_rml_tag_t tag, pmix_data_buffer_t *msg)
{
    int op;
    char *id = NULL;
    uint32_t gen;
    bool flag;
    size_t n = 0, i;
    pmix_proc_t procs[4];
    pmix_status_t st;
    int32_t cnt;

    fence_xcast_calls++;
    fence_xcast_tag = tag;
    ENDED_UNPACK(&op, 1, PMIX_INT);
    ENDED_UNPACK(&id, 1, PMIX_STRING);
    free(id);
    ENDED_UNPACK(&gen, 1, PMIX_UINT32);
    ENDED_UNPACK(&flag, 1, PMIX_BOOL);      // assignID
    ENDED_UNPACK(&flag, 1, PMIX_BOOL);      // ctxid_assigned
    for (i = 0; i < 2; i++) {               // members, then added members
        ENDED_UNPACK(&n, 1, PMIX_SIZE);
        if (4 < n) {
            return PRTE_ERROR;
        }
        if (0 < n) {
            ENDED_UNPACK(procs, (int32_t) n, PMIX_PROC);
        }
        if (0 == i) {
            ENDED_UNPACK(&n, 1, PMIX_SIZE);     // bootstrap
            ENDED_UNPACK(&flag, 1, PMIX_BOOL);  // follower
        }
    }
    ENDED_UNPACK(&flag, 1, PMIX_BOOL);      // ft_collective
    ENDED_UNPACK(&st, 1, PMIX_STATUS);
    ENDED_UNPACK(&n, 1, PMIX_SIZE);         // nonparticipants
    if (0 < n && 4 >= n) {
        ENDED_UNPACK(procs, (int32_t) n, PMIX_PROC);
        added_nonpart = procs[0];
    }
    added_nnonpart = n;
    ENDED_UNPACK(&n, 1, PMIX_SIZE);         // final membership
    if (0 < n && 4 >= n) {
        ENDED_UNPACK(procs, (int32_t) n, PMIX_PROC);
        added_final = procs[0];
    }
    added_nfinal = n;
    ENDED_UNPACK(&added_ndeparted, 1, PMIX_SIZE);
    return PRTE_SUCCESS;
}

/* the next case: nothing is open, and no group of the name was made */
static void added_reset(void)
{
    rounds_drop();
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.live_groups);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.live_groups, pmix_list_t);
    fence_xcast_calls = 0;
}

static prte_grpcomm_group_t *added_op(void)
{
    return (prte_grpcomm_group_t *) pmix_list_get_first(&prte_grpcomm_globals.group_ops);
}
#endif

/*
 * A construct whose founders all name each other can add members, just as a
 * bootstrap can.  The founders' calls come up the routing tree and the added
 * members' straight to the controller, in any order, and the group is
 * complete when it has both - not when it has the first of them, and not
 * never because an added member called before any founder did.
 *
 * "added-job" runs on daemons 0 to 7 at radix 2, and ranks 0 and 1 are the
 * founders: so the controller waits for itself and for its child 1.
 */
static int test_added_members(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    pmix_rank_t save_ndaemons = prte_process_info.num_daemons;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    int save_radix = prte_rml_base.radix;
    bool ops_made = (NULL == prte_grpcomm_globals.group_ops.super.obj_class);
    const pmix_rank_t add[2] = {2, 3}, both[2] = {1, 2}, all[1] = {PMIX_RANK_WILDCARD};
    pmix_rank_t r;

    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL [added]: cannot open an event base\n");
        return 1;
    }
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    }
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "added-dvm");
    if (ops_made) {
        PMIX_CONSTRUCT(&prte_grpcomm_globals.group_ops, pmix_list_t);
    }
    PMIX_CONSTRUCT(&prte_grpcomm_globals.fence_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grpcomm_globals.live_groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    prte_grpcomm_release_bcast = stub_xcast;
    build_job("added-job", 8);
    map_job("added-job");

    /* a daemon above two founders, one of them its own, when a member to add
     * on its node has called first */
    grow_view(1, 8, NULL, 0);
    added_reset();
    added_call(1, false, 3, NULL, 0);
    CHECK("added: a daemon passes nothing up for one", !rounds_converged(true, 4));
    added_call(1, true, 1, add, 2);
    CHECK("added: but a founder's call after it does start the rollup",
          1 == rounds_open(true) && rounds_converged(true, 4));
    CHECK("added: which goes up as a founder's",
          !added_op()->sig->follower && 2 == added_op()->sig->nmembers &&
          2 == added_op()->sig->naddmembers);

    /* the controller */
    grow_view_release();
    grow_view(0, 8, NULL, 0);
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    solo_daemons("added-dvm", "added-job", 8);

    added_reset();
    added_call(0, true, 0, add, 2);
    added_call(1, true, 1, NULL, 0);
    CHECK("added: the founders alone do not complete it", !rounds_converged(true, 4));
    added_call(2, false, 2, NULL, 0);
    added_call(2, false, 2, NULL, 0);
    CHECK("added: nor one added member, calling twice", !rounds_converged(true, 4));
    added_call(4, false, 4, NULL, 0);
    CHECK("added: nor one that nobody added", !rounds_converged(true, 4));
    added_call(3, false, 3, NULL, 0);
    CHECK("added: all of them do", 1 == fence_xcast_calls && rounds_converged(true, 4) &&
                                       PMIX_SUCCESS == added_op()->status);

    added_reset();
    added_call(3, false, 3, NULL, 0);
    added_call(2, false, 2, NULL, 0);
    CHECK("added: the added members alone do not", !rounds_converged(true, 4));
    added_call(1, true, 1, NULL, 0);
    CHECK("added: nor with one founder", !rounds_converged(true, 4));
    added_call(0, true, 0, add, 2);
    CHECK("added: but with both, in that order too",
          1 == fence_xcast_calls && rounds_converged(true, 4) &&
              PMIX_SUCCESS == added_op()->status);
    CHECK("added: and all four are in it",
          2 == added_op()->sig->nmembers && 2 == added_op()->sig->naddmembers);

    /* a founder named again as one to add takes part as a founder */
    added_reset();
    added_call(0, true, 0, both, 2);
    added_call(1, true, 1, NULL, 0);
    CHECK("added: it waits for the one that is not a founder", !rounds_converged(true, 4));
    added_call(2, false, 2, NULL, 0);
    CHECK("added: and for no other", rounds_converged(true, 4));

    /* the whole job, by WILDCARD: ranks 2 to 7 are the ones to call */
    added_reset();
    added_call(2, false, 2, NULL, 0);
    added_call(0, true, 0, all, 1);
    added_call(1, true, 1, NULL, 0);
    for (r = 3; r < 8; r++) {
        CHECK("added: a WILDCARD is every proc of the job", !rounds_converged(true, 4));
        added_call(r, false, r, NULL, 0);
    }
    CHECK("added: that is not a founder", rounds_converged(true, 4));

    /* a server that does not say whose call it is: it stands for one */
    added_reset();
    added_call(0, true, 0, add, 2);
    added_call(1, true, 1, NULL, 0);
    added_call(2, false, PMIX_RANK_INVALID, NULL, 0);
    CHECK("added: a call with no name counts as one", !rounds_converged(true, 4));
    added_call(3, false, PMIX_RANK_INVALID, NULL, 0);
    CHECK("added: and two as two", rounds_converged(true, 4));

    /* a fault restarts the rollup. The founders' daemons send theirs again,
     * and nobody sends the added members' */
    added_reset();
    added_call(2, false, 2, NULL, 0);
    added_call(3, false, 3, NULL, 0);
    added_call(1, true, 1, add, 2);
    prte_grpcomm_group_restart();
    CHECK("added: a restart waits for the founders again",
          1 == rounds_open(true) && 0 == added_op()->nreported && !rounds_converged(true, 4));
    added_call(0, true, 0, add, 2);
    added_call(1, true, 1, add, 2);
    CHECK("added: and has kept the added members' calls",
          rounds_converged(true, 4) && PMIX_SUCCESS == added_op()->status);

    /* out of time, with an added member that never called */
    added_reset();
    added_call(0, true, 0, add, 2);
    added_call(1, true, 1, NULL, 0);
    added_call(2, false, 2, NULL, 0);
    added_op()->expired = true;
    added_nnonpart = 0;
    prte_grpcomm_release_bcast = added_stub_xcast;
    added_call(4, false, 4, NULL, 0);
    CHECK("added: when the time runs out it waits no longer, and says so",
          rounds_converged(true, 4) && PMIX_ERR_TIMEOUT == added_op()->status);
    CHECK("added: and says who never called",
          1 == added_nnonpart && 3 == added_nonpart.rank &&
              PMIX_CHECK_NSPACE_STRICT(added_nonpart.nspace, "added-job"));

    /* daemon 1's member was lost, and the daemon was not. A fault-tolerant
     * construct is of the one that is left, and the release does not have
     * daemons tell it - the PMIx server that lost the member does */
    added_reset();
    added_ft = true;
    added_call(0, true, 0, NULL, 0);
    added_st = PMIX_ERR_LOST_CONNECTION;
    added_nfinal = 0;
    added_ndeparted = 1;
    added_call(1, true, 1, NULL, 0);
    CHECK("lost: a fault-tolerant construct goes on without the member",
          rounds_converged(true, 4) && PMIX_SUCCESS == added_op()->status);
    CHECK("lost: and leaves it out of the group",
          1 == added_nfinal && 0 == added_final.rank && 0 == added_ndeparted);

    /* another daemon's failure is one, whichever came first */
    added_reset();
    added_call(1, true, 1, NULL, 0);
    added_st = PMIX_ERR_BAD_PARAM;
    added_call(0, true, 0, NULL, 0);
    CHECK("lost: it does not hide another failure",
          rounds_converged(true, 4) && PMIX_ERR_BAD_PARAM == added_op()->status);

    /* nobody asked for a fault-tolerant one */
    added_reset();
    added_ft = false;
    added_st = PMIX_SUCCESS;
    added_call(0, true, 0, NULL, 0);
    added_st = PMIX_ERR_LOST_CONNECTION;
    added_call(1, true, 1, NULL, 0);
    CHECK("lost: any other construct fails",
          rounds_converged(true, 4) && PMIX_ERR_LOST_CONNECTION == added_op()->status);
    added_st = PMIX_SUCCESS;

    prte_grpcomm_release_bcast = prte_grpcomm_xcast;
    rounds_drop();
    grow_view_release();
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    memset(&prte_grpcomm_globals.completed_group_ops, 0,
           sizeof(prte_grpcomm_globals.completed_group_ops));
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.live_groups);
    memset(&prte_grpcomm_globals.live_groups, 0, sizeof(prte_grpcomm_globals.live_groups));
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    memset(&prte_pmix_server_globals.groups, 0, sizeof(prte_pmix_server_globals.groups));
    if (ops_made) {
        PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.group_ops);
        memset(&prte_grpcomm_globals.group_ops, 0, sizeof(prte_grpcomm_globals.group_ops));
    }
    prte_rml_base.radix = save_radix;
    prte_process_info.num_daemons = save_ndaemons;
    prte_process_info.proc_type = save_type;
    *PRTE_PROC_MY_NAME = save_name;
    prte_event_base_close();
#endif

    if (0 == failures) {
        fprintf(stdout, "PASSED test_added_members\n");
    }
    return failures;
}

/*
 * A group signature that names no group.  A NULL group ID packs as an empty
 * string and unpacks as NULL again, and the group release that carries it
 * reaches every daemon - where a destruct compares it against every pset and
 * then records the round under it (a strdup of NULL).  The signature unpack
 * has to refuse it, so the release is dropped before anything reads the ID:
 * here, before the round is recorded.
 */
static int test_group_release_empty_id(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    pmix_data_buffer_t *buf;
    int op = PMIX_GROUP_DESTRUCT;
    char *id = NULL;
    uint32_t gen = 0;
    bool f = false;
    size_t zero = 0;
    pmix_status_t st = PMIX_SUCCESS;
    pmix_proc_t me, save_name = *PRTE_PROC_MY_NAME;
    int save_delay = prte_grpcomm_globals.group_release_delay_ms;

    PMIX_CONSTRUCT(&prte_grpcomm_globals.completed_group_ops, pmix_list_t);
    prte_grpcomm_globals.group_release_delay_ms = 0;
    /* a release reaches its tag as a broadcast, from this daemon of a DVM */
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "grp-release-dvm");

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &op, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &id, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, buf, &gen, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // assignID
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ctxid_assigned
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // nmembers
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // bootstrap
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // follower
    (void) PMIx_Data_pack(NULL, buf, &zero, 1, PMIX_SIZE);  // naddmembers
    (void) PMIx_Data_pack(NULL, buf, &f, 1, PMIX_BOOL);     // ft_collective
    (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);

    PMIX_LOAD_PROCID(&me, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    prte_grpcomm_grp_release(PRTE_SUCCESS, &me, buf, PRTE_RML_TAG_GROUP_RELEASE, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);

    CHECK("grp release: a release naming no group records no round",
          0 == pmix_list_get_size(&prte_grpcomm_globals.completed_group_ops));

    prte_grpcomm_globals.group_release_delay_ms = save_delay;
    *PRTE_PROC_MY_NAME = save_name;
    PMIX_LIST_DESTRUCT(&prte_grpcomm_globals.completed_group_ops);
    memset(&prte_grpcomm_globals.completed_group_ops, 0,
           sizeof(prte_grpcomm_globals.completed_group_ops));
#endif
    if (0 == failures) {
        fprintf(stdout, "PASSED test_group_release_empty_id\n");
    }
    return failures;
}

/*
 * The participants entry a fence contribution carries upward is this daemon's
 * own, and the controller merges every one it finds.  The caller's directives
 * are forwarded with it, and "prte.coll.parts" is not a reserved pmix. key, so
 * a client could pass one of its own and have the controller name whatever
 * procs it liked as having taken part, or not.  The packer must drop it.
 */
static int test_fence_info_drops_callers_parts(void)
{
    int failures = 0;
#if PRTE_TEST_GRPCOMM_INTERNALS
    prte_pmix_fence_caddy_t *cd;
    pmix_data_buffer_t relay;
    pmix_byte_object_t bo;
    size_t k = 0, n;
    int32_t cnt;
    pmix_info_t *got = NULL;
    bool flag = true, ours = false;
    pmix_status_t rc;

    cd = PMIX_NEW(prte_pmix_fence_caddy_t);
    cd->ninfo = 2;
    PMIX_INFO_CREATE(cd->info, cd->ninfo);
    PMIX_INFO_LOAD(&cd->info[0], PMIX_COLLECT_DATA, &flag, PMIX_BOOL);
    bo.bytes = strdup("not-a-participant-list");
    bo.size = strlen(bo.bytes) + 1;
    PMIX_INFO_LOAD(&cd->info[1], PRTE_GRPCOMM_PARTICIPANTS, &bo, PMIX_BYTE_OBJECT);
    free(bo.bytes);
    /* this daemon knows its participants completely, so adds no entry */
    cd->pknown = true;

    PMIX_DATA_BUFFER_CONSTRUCT(&relay);
    rc = prte_grpcomm_fence_pack_info(&relay, cd);
    CHECK("fence info: packs", PMIX_SUCCESS == rc);
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &relay, &k, &cnt, PMIX_SIZE);
    CHECK("fence info: carries a count", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc && 0 < k && 8 > k) {
        PMIX_INFO_CREATE(got, k);
        cnt = (int32_t) k;
        rc = PMIx_Data_unpack(NULL, &relay, got, &cnt, PMIX_INFO);
        CHECK("fence info: carries the directives", PMIX_SUCCESS == rc);
        for (n = 0; PMIX_SUCCESS == rc && n < k; n++) {
            if (PMIX_CHECK_KEY(&got[n], PRTE_GRPCOMM_PARTICIPANTS)) {
                ours = true;
            }
        }
        PMIX_INFO_FREE(got, k);
    }
    CHECK("fence info: the caller's own directive survives", 1 == k);
    CHECK("fence info: a participants entry the caller brought is dropped", !ours);
    PMIX_DATA_BUFFER_DESTRUCT(&relay);
    PMIX_INFO_FREE(cd->info, cd->ninfo);
    cd->info = NULL;
    cd->ninfo = 0;
    PMIX_RELEASE(cd);
#endif
    if (0 == failures) {
        fprintf(stdout, "PASSED test_fence_info_drops_callers_parts\n");
    }
    return failures;
}

int main(void)
{
    int rc, failures = 0;
    pmix_status_t prc;

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }

    /* the fence abort under test packs a release buffer, and PMIx_Data_pack
     * refuses to run until PMIx itself is up.  A daemon reaches that state
     * through PMIx_server_init, so do the same */
    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(prc));
        prte_finalize();
        return 1;
    }

    /* the jobs that have been and gone, which an operation asks about - the
     * daemon's PMIx server sets this up, and it is not started here */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);

    failures += test_release_bcast_default();
    failures += test_base_context_id();
    failures += test_classes();
#if PRTE_TEST_GRPCOMM_INTERNALS
    failures += test_member_departed();
#endif
    failures += test_group_id_taken();
    failures += test_group_members();
    failures += test_group_participants();
    failures += test_group_directives();
    failures += test_fence_operation();
    failures += test_fence_info_drops_callers_parts();
    failures += test_fence_generation();
    failures += test_group_generation();
    failures += test_group_release_empty_id();
    failures += test_collective_senders();
    failures += test_release_tree();
    failures += test_fence_tracker();
    failures += test_fence_fault_handler();
    failures += test_recovery_epoch();
    failures += test_fence_tracker_mapless();
    failures += test_fence_release_failure();
    failures += test_xcast_tree_identity();
    failures += test_xcast_relay_origin();
    failures += test_xcast_sender_span();
    failures += test_xcast_ack_awaited();
    failures += test_xcast_neighbour_lost();
    failures += test_xcast_lateral_dropped();
    failures += test_fence_departed();
    failures += test_round_matching();
    failures += test_job_ended();
    failures += test_added_members();
    failures += test_fence_tracker_unmapped_daemon();
    failures += test_xcast_pieces();
    failures += test_solo_counted_once();
    failures += test_member_merge_matches();
    failures += test_xcast_refused_over_limit();

    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);
    PMIx_server_finalize();
    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all grpcomm unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d grpcomm unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
