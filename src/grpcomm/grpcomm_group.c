/* -*- Mode: C; c-basic-offset:4 ; -*- */
/*
 * Copyright (c) 2007      The Trustees of Indiana University.
 *                         All rights reserved.
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC. All
 *                         rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2017 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <string.h>

#include "src/class/pmix_list.h"
#include "src/pmix/pmix-internal.h"

#include "src/prted/pmix/pmix_server_internal.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/rml/rml.h"
#include "src/mca/state/state.h"
#include "src/util/name_fns.h"
#include "src/util/nidmap.h"
#include "src/util/proc_info.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"

#include "grpcomm_internal.h"
#include "src/grpcomm/grpcomm.h"

static void group(int sd, short args, void *cbdata);
static void expire_group_op(prte_grpcomm_group_t *coll);
static void note_timed_out(prte_grpcomm_group_t *coll);
static pmix_status_t pack_own_participants(pmix_data_buffer_t *buf, bool known,
                                           pmix_byte_object_t *bo);
static void check_complete(prte_grpcomm_group_t *coll);
static void group_timeout(int sd, short args, void *cbdata);
#if PRTE_PMIX_HAVE_GROUP_FT
static void collect_departed(prte_grpcomm_group_t *coll);
#endif

/* the key a counted proc is kept under: its namespace, zero-padded, and
 * its rank - so two names that compare equal have equal keys whatever
 * followed the namespace's terminator in the array it was unpacked to */
typedef struct {
    char nspace[PMIX_MAX_NSLEN + 1];
    pmix_rank_t rank;
} solo_key_t;

static void solo_key(const pmix_proc_t *p, solo_key_t *key)
{
    memset(key, 0, sizeof(*key));
    pmix_strncpy(key->nspace, p->nspace, PMIX_MAX_NSLEN);
    key->rank = p->rank;
}

/* The recovery epoch lives on the component and is shared with fence: one
 * failure means one restart of every collective in flight, so there is one
 * counter. See the commentary on recovery_epoch in grpcomm_internal.h for why a
 * daemon-wide counter rather than a per-tracker one, and for the ordering
 * argument that makes a simultaneous restart possible without a protocol of
 * its own.
 */

/* Frame a contribution with the current epoch. The body is copied, not
 * consumed, so the caller keeps ownership of it. */
static int pack_epoch_frame(pmix_data_buffer_t *framed, pmix_data_buffer_t *body)
{
    pmix_status_t rc;

    rc = PMIx_Data_pack(NULL, framed, &prte_grpcomm_globals.recovery_epoch, 1, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }
    rc = PMIx_Data_copy_payload(framed, body);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }
    return PRTE_SUCCESS;
}

/* Turn an info list into the array we pack, screening the conversion.
 *
 * PMIx_Info_list_convert() answers PMIX_ERR_EMPTY for a list nothing was ever
 * added to - the ordinary case for a construct that carries no group info and
 * no endpoints - and on that early return it is under no obligation to have
 * touched the caller's pmix_data_array_t. Callers here hand it an
 * uninitialized stack variable, so reading darray.array/darray.size after an
 * unchecked call reads whatever was on the stack, packs that many pmix_info_t
 * from that pointer, and then hands the same pointer to
 * PMIX_DATA_ARRAY_DESTRUCT. Initialize it ourselves and answer an empty array
 * on any failure, so the array is always one the caller can pack from and
 * destruct. */
static void convert_info_list(void *ilist, pmix_data_array_t *darray,
                              pmix_info_t **info, size_t *ninfo)
{
    pmix_status_t rc;

    PMIX_DATA_ARRAY_INIT(darray, PMIX_INFO);
    rc = PMIx_Info_list_convert(ilist, darray);
    if (PMIX_SUCCESS != rc) {
        /* an empty list is not an error - it just means there is nothing of
         * this kind to carry */
        if (PMIX_ERR_EMPTY != rc) {
            PMIX_ERROR_LOG(rc);
        }
        PMIX_DATA_ARRAY_INIT(darray, PMIX_INFO);
        *info = NULL;
        *ninfo = 0;
        return;
    }
    *info = (pmix_info_t *) darray->array;
    *ninfo = darray->size;
}

/* Take a copy of a proc array a directive carried into the signature.
 *
 * The array belongs to the caller: the directives come straight from the
 * PMIx server upcall, and PMIx frees them - the darray and the array inside
 * it - once the operation completes. The signature's destructor frees
 * whatever the signature holds, so pointing at the caller's array would have
 * us free it out from under PMIx and have PMIx free it a second time. Every
 * other populator of these fields (the tracker cache in get_tracker(), the
 * unpack of an arriving signature) already allocates, so this keeps the
 * ownership rule uniform: the signature owns its arrays, always. */
static pmix_status_t copy_directive_procs(const pmix_info_t *dir,
                                          pmix_proc_t **procs, size_t *nprocs)
{
    pmix_data_array_t *darray;

    if (PMIX_DATA_ARRAY != dir->value.type) {
        /* nothing usable was given - not an error, just no members */
        return PMIX_SUCCESS;
    }
    darray = dir->value.data.darray;
    if (NULL == darray || NULL == darray->array || 0 == darray->size) {
        return PMIX_SUCCESS;
    }
    /* The element type has to be checked, not assumed: this array reaches us
     * from a client's info array, and the copy below is sized in
     * pmix_proc_t. An array of anything smaller would have us read past the
     * end of it - by a factor, not by a few bytes. */
    if (PMIX_PROC != darray->type) {
        PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
        return PMIX_ERR_TYPE_MISMATCH;
    }
    if (NULL != *procs) {
        /* a second directive of the same key - the PMIx server aggregates
         * these, so this should not happen, but do not strand the first */
        PMIX_PROC_FREE(*procs, *nprocs);
    }
    PMIX_PROC_CREATE(*procs, darray->size);
    if (NULL == *procs) {
        *nprocs = 0;
        return PMIX_ERR_NOMEM;
    }
    memcpy(*procs, darray->array, darray->size * sizeof(pmix_proc_t));
    *nprocs = darray->size;
    return PMIX_SUCCESS;
}

/* Scan the directives a participant gave us, filling in the signature and the
 * values collected alongside it. Split out of group() so it can be exercised
 * without a DVM - it reads nothing but its arguments. */
pmix_status_t prte_grpcomm_group_parse_directives(prte_grpcomm_group_signature_t *sig,
                                                         const pmix_info_t *directives, size_t ndirs,
                                                         int *timeout, pmix_status_t *st,
                                                         void *grpinfo, void *endpts)
{
    pmix_status_t rc;
    size_t i;

    for (i = 0; i < ndirs; i++) {
        /* see if they want a context id assigned */
        if (PMIX_CHECK_KEY(&directives[i], PMIX_GROUP_ASSIGN_CONTEXT_ID)) {
            sig->assignID = PMIX_INFO_TRUE(&directives[i]);

        } else if (PMIX_CHECK_KEY(&directives[i], PMIX_GROUP_BOOTSTRAP)) {
            rc = PMIx_Value_get_number(&directives[i].value, &sig->bootstrap, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&directives[i], PMIX_LOCAL_COLLECTIVE_STATUS)) {
            rc = PMIx_Value_get_number(&directives[i].value, st, PMIX_STATUS);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&directives[i], PMIX_TIMEOUT)) {
            rc = PMIx_Value_get_number(&directives[i].value, timeout, PMIX_INT);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&directives[i], PMIX_GROUP_ADD_MEMBERS)) {
            // there is only one of these as it is aggregated by the
            // PMIx server library
            rc = copy_directive_procs(&directives[i], &sig->addmembers, &sig->naddmembers);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&directives[i], PMIX_GROUP_INFO)) {
            rc = PMIx_Info_list_xfer(grpinfo, &directives[i]);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }

        } else if (PMIX_CHECK_KEY(&directives[i], PMIX_PROC_INFO_ARRAY)) {
            rc = PMIx_Info_list_xfer(endpts, &directives[i]);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }

#if PRTE_PMIX_HAVE_GROUP_FT
        } else if (PMIX_CHECK_KEY(&directives[i], PMIX_GROUP_FT_COLLECTIVE)) {
            sig->ft_collective = PMIX_INFO_TRUE(&directives[i]);
#endif
        }
    }

    return PMIX_SUCCESS;
}

static prte_grpcomm_group_t *get_tracker(prte_grpcomm_group_signature_t *sig, int from,
                                         bool create);
static prte_grpcomm_group_t *released_tracker(prte_grpcomm_group_signature_t *sig);
static prte_grpcomm_group_t *find_tracker(prte_grpcomm_group_signature_t *sig, int from);
static prte_grpcomm_group_t *new_tracker(prte_grpcomm_group_signature_t *sig);
static bool from_reported(prte_grpcomm_group_t *coll, int from);
static bool group_job_ended(const prte_grpcomm_group_signature_t *sig, bool *all);
static void group_ended_request(prte_grpcomm_group_signature_t *sig);
static void find_added_due(prte_grpcomm_group_t *coll);

/* Is this one proc's call, that its daemon passes straight to the
 * controller: a bootstrap leader's, or an added member's? The rest go up the
 * routing tree. It is a matter of the call and not of its tracker, since a
 * construct that is not a bootstrap can have added members as well. */
static bool solo_call(const prte_grpcomm_group_signature_t *sig)
{
    return 0 < sig->bootstrap || sig->follower;
}

static int create_dmns(prte_grpcomm_group_signature_t *sig,
                       pmix_rank_t **dmns, size_t *ndmns);

static int pack_signature(pmix_data_buffer_t *buf,
                          prte_grpcomm_group_signature_t *sig);

static int unpack_signature(pmix_data_buffer_t *buf,
                            prte_grpcomm_group_signature_t **sig);

/*
 * One group ID, two memberships.
 *
 * A tracker is keyed by group ID, op and generation, and every contribution
 * of that key joins it. The PMIx server makes sure the calls it collects on
 * one node name the same members (grp_lists_match), but each daemon's PMIx
 * server sees only its own node's calls: two jobs on different nodes naming
 * one ID, each a group of its own procs, pass both of those checks and met
 * here, on one tracker. The first contribution decided which daemons were
 * expected, the other's was still counted, and the two sets of procs were
 * released into one group, each handed the other's group info and
 * endpoints.
 *
 * So a contribution must name the tracker's members. When it does not, the
 * tracker is marked: it waits for the daemons of both memberships, so that
 * every subtree is accounted for exactly once, and it then fails for every
 * participant of either - PMIX_ERR_BAD_PARAM, which is what the PMIx server
 * answers a local call that names the members differently. A call that
 * arrives after the tracker has converged is too late to fail it; it is
 * answered on its own, and never with the group the others form.
 *
 * All of them fail, not all but the first: which call is "first" depends
 * on where you look from - each daemon sees its own order - and an outcome
 * that depended on it would be one nobody could reconstruct afterwards.
 *
 * This closes the window only while the calls overlap. Once the colliding
 * operation has been failed and its trackers are gone, a construct of the
 * same ID that arrives afterwards finds nothing to collide with and goes
 * ahead normally: whether a late call fails or succeeds depends on how late
 * it is. Refusing the ID for good instead would leave it unusable for every
 * later, legitimate group, so this is accepted as is - and is the thing to
 * suspect when one of several runs reusing a group ID fails and another
 * does not.
 *
 * A bootstrap, a follower or an "add members" call lists only some of its
 * members, or none, and builds its membership up as calls arrive, so there
 * is nothing to compare - the PMIx server exempts the same three.
 */
static bool membership_listed(const prte_grpcomm_group_signature_t *sig)
{
    return 0 == sig->bootstrap && !sig->follower && 0 == sig->naddmembers;
}

static bool members_conflict(const prte_grpcomm_group_t *coll,
                             const prte_grpcomm_group_signature_t *sig)
{
    if (coll->bootstrap || !membership_listed(coll->sig) || !membership_listed(sig)) {
        return false;
    }
    return !prte_grpcomm_same_members(coll->sig->members, coll->sig->nmembers,
                                      sig->members, sig->nmembers);
}

/* A destruct refused - for naming other members than the group's, or for
 * meeting another of the same ID that did - ends no group: not in the
 * controller's record, nor in any daemon's. Every other outcome ends it, as
 * a destruct always has. */
static bool destruct_refused(pmix_status_t st)
{
    return PMIX_ERR_NOT_A_MEMBER == st || PMIX_ERR_BAD_PARAM == st;
}

/* mark the tracker, and expect the other membership's daemons as well */
static int add_conflict(prte_grpcomm_group_t *coll, prte_grpcomm_group_signature_t *sig)
{
    pmix_rank_t *dmns = NULL, *all;
    size_t ndmns = 0, n, m, nall;
    bool found;
    int rc;

    coll->conflict = true;
    if (PMIX_SUCCESS == coll->status) {
        coll->status = PMIX_ERR_BAD_PARAM;
    }
    rc = create_dmns(sig, &dmns, &ndmns);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }
    all = (pmix_rank_t *) malloc((coll->ndmns + ndmns) * sizeof(pmix_rank_t));
    if (NULL == all) {
        free(dmns);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    if (0 < coll->ndmns) {
        memcpy(all, coll->dmns, coll->ndmns * sizeof(pmix_rank_t));
    }
    nall = coll->ndmns;
    for (n = 0; n < ndmns; n++) {
        found = false;
        for (m = 0; m < nall; m++) {
            if (all[m] == dmns[n]) {
                found = true;
                break;
            }
        }
        if (!found) {
            all[nall++] = dmns[n];
        }
    }
    free(dmns);
    free(coll->dmns);
    coll->dmns = all;
    coll->ndmns = nall;
    /* as get_tracker() counts them */
    coll->nexpected = prte_rml_get_num_contributors(coll->dmns, coll->ndmns);
    for (n = 0; n < coll->ndmns; n++) {
        if (coll->dmns[n] == PRTE_PROC_MY_NAME->rank) {
            coll->nexpected++;
            break;
        }
    }
    return PRTE_SUCCESS;
}

int prte_grpcomm_group(pmix_group_operation_t op, char *grpid,
                              const pmix_proc_t procs[], size_t nprocs,
                              const pmix_info_t directives[], size_t ndirs,
                              pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_grp_caddy_t *cd;

    PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                         "%s grpcomm:group %s for \"%s\" with %lu procs",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         PMIx_Group_operation_string(op), grpid, nprocs));

    cd = PMIX_NEW(prte_pmix_grp_caddy_t);
    cd->op = op;
    cd->grpid = strdup(grpid);
    cd->procs = procs;
    cd->nprocs = nprocs;
    cd->directives = directives;
    cd->ndirs = ndirs;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;
    /* Who took part here, packed now rather than copied: nothing on this
     * daemon reads the list, so it goes straight into the blob our
     * contribution will carry (prte_grpcomm_participant_blob). Packing
     * touches no PRRTE object, so it is safe on the PMIx thread. */
    {
        /* a bootstrap leader's or a follower's call is one proc, counted by
         * who it is - so its list always goes. So does that of a construct
         * that lost a member here: see settle_lost_members() */
        bool send = (NULL == procs);
        size_t n;

        for (n = 0; !send && NULL != directives && n < ndirs; n++) {
            send = PMIX_CHECK_KEY(&directives[n], PMIX_GROUP_BOOTSTRAP) ||
                   (PMIX_GROUP_CONSTRUCT == op &&
                    PMIX_CHECK_KEY(&directives[n], PMIX_LOCAL_COLLECTIVE_STATUS) &&
                    PMIX_STATUS == directives[n].value.type &&
                    PMIX_ERR_LOST_CONNECTION == directives[n].value.data.status);
        }
        if (PMIX_SUCCESS != prte_grpcomm_participant_blob(directives, ndirs, send, &cd->pbo,
                                                          &cd->pknown)) {
            cd->pknown = false;
        }
    }

    /* must push this into the event library to ensure we can
     * access framework-global data safely */
    prte_event_set(prte_event_base, &cd->ev, -1, PRTE_EV_WRITE, group, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&cd->ev, PRTE_EV_WRITE, 1);
    return PRTE_SUCCESS;
}

/* Abort an in-flight group collective cleanly instead of tearing down the DVM.
 * Only the HNP calls this - it is the master of every group op (rollups
 * converge there) and the sole xcast source. It broadcasts a GROUP_RELEASE
 * carrying just the signature and a completion status; that drives each
 * daemon's prte_grpcomm_grp_release to complete its local participants
 * with that status and delete the tracker (see the PMIX_SUCCESS != st path
 * there). No membership/grpinfo/endpts payload is needed: the release reader
 * skips all of that for a non-success construct, and a destruct never reads it. */
/* the members that never took part, in a construct's release */
static pmix_status_t pack_nonparticipants(pmix_data_buffer_t *buf, const pmix_proc_t *procs,
                                          size_t nprocs)
{
    pmix_status_t rc;

    rc = PMIx_Data_pack(NULL, buf, &nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc && 0 < nprocs) {
        rc = PMIx_Data_pack(NULL, buf, (void *) procs, nprocs, PMIX_PROC);
    }
    return rc;
}

static int proc_cmp(const void *a, const void *b)
{
    const pmix_proc_t *p = (const pmix_proc_t *) a, *q = (const pmix_proc_t *) b;
    int c = strncmp(p->nspace, q->nspace, PMIX_MAX_NSLEN);

    if (0 != c) {
        return c;
    }
    return (p->rank < q->rank) ? -1 : (p->rank > q->rank);
}

/* put the added members that have yet to call on the end of the list, but
 * not one that has exited: not taking part is something only the living can
 * do */
static pmix_status_t add_added_due(prte_grpcomm_group_t *coll, pmix_proc_t **procs,
                                   size_t *nprocs)
{
    const solo_key_t *key;
    pmix_proc_t *all, p;
    prte_proc_t *proc;
    void *k, *val, *node = NULL, *next = NULL;
    size_t n = *nprocs, ks;
    int rc;

    if (NULL == coll->added_due || 0 == pmix_hash_table_get_size(coll->added_due)) {
        return PMIX_SUCCESS;
    }
    all = (pmix_proc_t *) realloc(*procs, (n + pmix_hash_table_get_size(coll->added_due)) *
                                              sizeof(pmix_proc_t));
    if (NULL == all) {
        return PMIX_ERR_NOMEM;
    }
    *procs = all;
    rc = pmix_hash_table_get_first_key_ptr(coll->added_due, &k, &ks, &val, &node);
    while (PMIX_SUCCESS == rc) {
        key = (const solo_key_t *) k;
        PMIX_LOAD_PROCID(&p, key->nspace, key->rank);
        proc = prte_get_proc_object(&p);
        if (NULL != proc && PRTE_PROC_STATE_UNTERMINATED >= proc->state) {
            all[n++] = p;
        }
        rc = pmix_hash_table_get_next_key_ptr(coll->added_due, &k, &ks, &val, node, &next);
        node = next;
    }
    qsort(&all[*nprocs], n - *nprocs, sizeof(pmix_proc_t), proc_cmp);
    *nprocs = n;
    return PMIX_SUCCESS;
}

/* On the controller, for an operation that ran out of time: the members
 * that never took part - alive, and named by no daemon's participant list -
 * said in a show_help and the verbose output, and returned for the release.
 * Only when every daemon sent its list: without one, who took part on that
 * node is not known, and a guess would name members that did. An added
 * member is on no daemon's list: it calls for itself, and the controller
 * holds those that have not (find_added_due()). */
static void report_nonparticipants(prte_grpcomm_group_t *coll, pmix_proc_t **nonpart,
                                   size_t *nnonpart)
{
    pmix_status_t rc;
    char *list;

    *nonpart = NULL;
    *nnonpart = 0;
    if (coll->bootstrap) {
        /* it completes only when all of them have called */
        return;
    }
    if (coll->punknown || 0 < coll->nunnamed) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group \"%s\" timed out - which members took part "
                            "is not known",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID);
        return;
    }
    rc = prte_grpcomm_nonparticipants(coll->sig->members, coll->sig->nmembers,
                                      NULL, 0, coll->pblobs, coll->npblobs, nonpart, nnonpart);
    if (PMIX_SUCCESS == rc) {
        rc = add_added_due(coll, nonpart, nnonpart);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    if (0 == *nnonpart) {
        return;
    }
    list = prte_grpcomm_procs_string(*nonpart, *nnonpart, 32);
    pmix_output_verbose(1, prte_grpcomm_globals.output,
                        "%s grpcomm:group \"%s\" timed out - %lu member(s) did not take part: %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID,
                        (unsigned long) *nnonpart, list);
    prte_show_help_procs(coll->sig->members, coll->sig->nmembers, "help-prte-grpcomm.txt",
                         "collective-nonparticipants", true,
                         (PMIX_GROUP_CONSTRUCT == coll->sig->op) ? "group construct"
                                                                 : "group destruct",
                         coll->sig->groupID, (unsigned long) *nnonpart, list);
    free(list);
}

/* The controller, about to release a round nobody has named: every daemon
 * that contributed has dropped the count for this name, or never had one, and
 * so have we. Give it a number above any we have dropped, which puts it above
 * any this name has had. It is done as the release leaves and no sooner,
 * because until then a contribution can still arrive that names the round. */
static void number_round(prte_grpcomm_group_t *coll)
{
    if (!PRTE_PROC_IS_MASTER ||
        PRTE_GRPCOMM_GROUP_GEN_UNKNOWN != coll->sig->generation) {
        return;
    }
    coll->sig->generation = prte_grpcomm_group_gen_next(coll->sig);
    if (PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == coll->sig->generation) {
        coll->sig->generation = prte_grpcomm_globals.group_gen_floor;
    }
}

static void abort_group_op(prte_grpcomm_group_t *coll, pmix_status_t st)
{
    pmix_data_buffer_t *reply;
    pmix_status_t rc;

    number_round(coll);
    PMIX_DATA_BUFFER_CREATE(reply);
    /* pack the signature */
    rc = pack_signature(reply, coll->sig);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }
    /* pack the completion status */
    rc = PMIx_Data_pack(NULL, reply, &st, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }
    /* a construct's release always names its non-participants - none
     * known, here */
    if (PMIX_GROUP_CONSTRUCT == coll->sig->op) {
        rc = pack_nonparticipants(reply, NULL, 0);
        if (PMIX_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }
    }
    /* send the release via xcast to all daemons (ourselves included).
     * xcast copies the payload, so the buffer is still ours to free */
    (void) prte_grpcomm_release_bcast(PRTE_RML_TAG_GROUP_RELEASE, reply);
    PMIX_DATA_BUFFER_RELEASE(reply);
    /* the tracker is not deleted here - it goes when the release we just
     * broadcast comes back around - so mark it, both to keep the rollup from
     * being driven any further and to keep a second abort from broadcasting */
    coll->aborting = true;
}

/*
 * One deadline.
 *
 * A PMIx server hands an operation up only once every local member has
 * called, so the nodes holding a member that never calls send nothing, and
 * a relay above one holds its whole subtree back. Each server's own
 * PMIX_TIMEOUT starts when its first local member calls, so they disagree
 * about when the deadline is. So the controller decides, once: on its own
 * timer, or on the first word that a server ran out of time - a
 * contribution carrying PMIX_ERR_TIMEOUT, or a daemon's request, which a
 * daemon sends the moment it sees one, since its parent may hold it back.
 * It then orders every daemon to expire the operation: each one hosting a
 * member whose own contribution is not yet in asks its PMIx server to hand
 * up what it has (PMIx_server_collective_expire), or, if the server holds
 * nothing - no member there called - contributes an empty list itself.
 * Every subtree then completes, and the controller hears from every node
 * who had called by the time the order reached it.
 */
#define PRTE_GRP_EXPIRE_REQUEST PRTE_GRPCOMM_EXPIRE_REQUEST
#define PRTE_GRP_EXPIRE_ORDER   PRTE_GRPCOMM_EXPIRE_ORDER

static pmix_status_t send_expire(uint8_t kind, prte_grpcomm_group_t *coll)
{
    pmix_data_buffer_t *buf;
    pmix_status_t rc;
    int rrc;

    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &kind, 1, PMIX_UINT8);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, &coll->timeout, 1, PMIX_INT);
    }
    if (PMIX_SUCCESS == rc) {
        rrc = pack_signature(buf, coll->sig);
        rc = (PRTE_SUCCESS == rrc) ? PMIX_SUCCESS : prte_pmix_convert_rc(rrc);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DATA_BUFFER_RELEASE(buf);
        return rc;
    }
    if (PRTE_GRP_EXPIRE_ORDER == kind) {
        /* xcast copies the payload */
        (void) prte_grpcomm_release_bcast(PRTE_RML_TAG_GROUP_EXPIRE, buf);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return PMIX_SUCCESS;
    }
    if (PRTE_GRPCOMM_ENDED_REQUEST == kind) {
        /* nothing asks again if this one is lost with a daemon on the way */
        PRTE_RML_RELIABLE_SEND(rrc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_GROUP_EXPIRE);
    } else {
        PRTE_RML_SEND(rrc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_GROUP_EXPIRE);
    }
    if (PRTE_SUCCESS != rrc) {
        PMIX_DATA_BUFFER_RELEASE(buf);
        return prte_pmix_convert_rc(rrc);
    }
    return PMIX_SUCCESS;
}

/* on the controller: order the expiry, once */
static void expire_group_op(prte_grpcomm_group_t *coll)
{
    pmix_status_t rc;

    if (coll->expired || coll->converged || coll->aborting || coll->bootstrap ||
        !coll->rollup) {
        return;
    }
    coll->expired = true;
    pmix_output_verbose(1, prte_grpcomm_globals.output,
                        "%s grpcomm:group \"%s\" ran out of time - expiring it on every daemon",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID);
    rc = send_expire(PRTE_GRP_EXPIRE_ORDER, coll);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    /* The backstop starts now, whatever ordered the expiry. A timer still
     * pending from the first contribution - when a server's own deadline
     * came first and asked for this - would otherwise fire while the
     * expiry's rollup is on its way, and abort the operation with nobody
     * named. */
    if (coll->tev_active) {
        prte_event_del(&coll->tev);
        coll->tev_active = false;
    }
    if (0 < coll->timeout) {
        struct timeval tv = {coll->timeout, 0};

        prte_event_evtimer_set(prte_event_base, &coll->tev, group_timeout, coll);
        coll->tev_active = true;
        PMIX_POST_OBJECT(coll);
        prte_event_evtimer_add(&coll->tev, &tv);
    }
}

/* anywhere: a contribution has said a server ran out of time */
static void note_timed_out(prte_grpcomm_group_t *coll)
{
    pmix_status_t rc;

    if (coll->bootstrap || !coll->rollup) {
        return;
    }
    if (PRTE_PROC_IS_MASTER) {
        expire_group_op(coll);
        return;
    }
    if (coll->expired) {
        return;
    }
    /* latched here as "asked": the controller decides, and orders */
    coll->expired = true;
    rc = send_expire(PRTE_GRP_EXPIRE_REQUEST, coll);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
}

/* Contribute for a daemon whose PMIx server held nothing of an operation
 * that ran out of time: no member here called, so none took part. */
static void contribute_nothing(prte_grpcomm_group_signature_t *sig)
{
    prte_grpcomm_group_t *coll;
    pmix_data_buffer_t *relay, *framed;
    pmix_byte_object_t bo;
    pmix_status_t rc, st = PMIX_ERR_TIMEOUT;
    size_t zero = 0;
    int timeout = 0, rrc;

    coll = get_tracker(sig, PRTE_GRPCOMM_FROM_ANY, true);
    if (NULL == coll || NULL != coll->my_contribution) {
        return;
    }
    PMIX_DATA_BUFFER_CREATE(relay);
    rrc = pack_signature(relay, sig);
    rc = (PRTE_SUCCESS == rrc) ? PMIX_SUCCESS : prte_pmix_convert_rc(rrc);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, relay, &st, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, relay, &timeout, 1, PMIX_INT);
    }
    if (PMIX_SUCCESS == rc && PMIX_GROUP_CONSTRUCT == sig->op) {
        /* no group info, no endpoints */
        rc = PMIx_Data_pack(NULL, relay, &zero, 1, PMIX_SIZE);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Data_pack(NULL, relay, &zero, 1, PMIX_SIZE);
        }
    }
    if (PMIX_SUCCESS == rc) {
        rc = prte_grpcomm_empty_participant_blob(&bo);
        if (PMIX_SUCCESS == rc) {
            rc = pack_own_participants(relay, true, &bo);
            PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        }
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_DATA_BUFFER_CREATE(coll->my_contribution);
        rc = PMIx_Data_copy_payload(coll->my_contribution, relay);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(relay);
        return;
    }
    PMIX_DATA_BUFFER_CREATE(framed);
    rrc = pack_epoch_frame(framed, relay);
    PMIX_DATA_BUFFER_RELEASE(relay);
    if (PRTE_SUCCESS != rrc) {
        PMIX_DATA_BUFFER_RELEASE(framed);
        return;
    }
    PRTE_RML_SEND(rrc, PRTE_PROC_MY_NAME->rank, framed, PRTE_RML_TAG_GROUP);
    if (PRTE_SUCCESS != rrc) {
        PRTE_ERROR_LOG(rrc);
        PMIX_DATA_BUFFER_RELEASE(framed);
    }
}

typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    prte_grpcomm_group_signature_t *sig;
    pmix_status_t status;
} prte_grp_expire_caddy_t;
static void ecdes(prte_grp_expire_caddy_t *p)
{
    if (NULL != p->sig) {
        PMIX_RELEASE(p->sig);
    }
}
static PMIX_CLASS_INSTANCE(prte_grp_expire_caddy_t, pmix_object_t, NULL, ecdes);

/* back on our progress thread: if the server handed nothing up, nobody here
 * called - unless what it holds was already handed up, in which case our
 * contribution went before this did */
static void expire_done(int sd, short args, void *cbdata)
{
    prte_grp_expire_caddy_t *cd = (prte_grp_expire_caddy_t *) cbdata;
    prte_grpcomm_group_t *coll;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);
    if (PMIX_SUCCESS != cd->status) {
        coll = get_tracker(cd->sig, PRTE_GRPCOMM_FROM_ANY, false);
        if (NULL == coll || NULL == coll->my_contribution) {
            contribute_nothing(cd->sig);
        }
    }
    PMIX_RELEASE(cd);
}

/* PMIx thread: capture and shift, nothing more */
static void expire_cbfunc(pmix_status_t status, void *cbdata)
{
    prte_grp_expire_caddy_t *cd = (prte_grp_expire_caddy_t *) cbdata;

    cd->status = status;
    PRTE_PMIX_THREADSHIFT(cd, prte_event_base, expire_done);
}

/* does a member of this operation run here? */
static bool daemon_hosts_member(prte_grpcomm_group_signature_t *sig, pmix_rank_t daemon)
{
    pmix_rank_t *dmns = NULL;
    size_t ndmns = 0, n;
    bool found = false;

    if (PRTE_SUCCESS != create_dmns(sig, &dmns, &ndmns)) {
        return false;
    }
    for (n = 0; n < ndmns; n++) {
        if (daemon == dmns[n]) {
            found = true;
            break;
        }
    }
    free(dmns);
    return found;
}

static bool hosts_member(prte_grpcomm_group_signature_t *sig)
{
    return daemon_hosts_member(sig, PRTE_PROC_MY_NAME->rank);
}

/* A bootstrap, a follower or an "add members" construct builds its
 * membership up as calls arrive (membership_listed), so there the daemon is
 * all there is to check. */
bool prte_grpcomm_group_cancel_permitted(const pmix_proc_t *sender,
                                         prte_grpcomm_group_signature_t *sig)
{
    if (!PMIX_CHECK_PROCID_STRICT(sender, PRTE_PROC_MY_NAME) &&
        !prte_grpcomm_live_daemon(sender)) {
        return false;
    }
    return !membership_listed(sig) || daemon_hosts_member(sig, sender->rank);
}

void prte_grpcomm_grp_expire(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                             prte_rml_tag_t tag, void *cbdata)
{
    prte_grpcomm_group_signature_t *sig = NULL;
    prte_grpcomm_group_t *coll;
    prte_grp_expire_caddy_t *cd;
    uint8_t kind = 0;
    int timeout = 0, rrc;
    int32_t cnt;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(status, tag, cbdata);

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &kind, &cnt, PMIX_UINT8);
    if (PMIX_SUCCESS == rc) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &timeout, &cnt, PMIX_INT);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    if (!prte_grpcomm_expire_permitted(kind, sender)) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group expiry of kind %u from %s refused",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (unsigned) kind,
                            PRTE_NAME_PRINT(sender));
        return;
    }
    rrc = unpack_signature(buffer, &sig);
    if (PRTE_SUCCESS != rrc) {
        PRTE_ERROR_LOG(rrc);
        return;
    }
    if (PRTE_GRPCOMM_ENDED_REQUEST == kind) {
        group_ended_request(sig);
        PMIX_RELEASE(sig);
        return;
    }
    if (solo_call(sig)) {
        PMIX_RELEASE(sig);
        return;
    }

    if (PRTE_GRP_EXPIRE_REQUEST == kind) {
        /* the controller, asked: it may have heard nothing of the operation
         * yet - its subtrees are still waiting - so it may need the tracker
         * the rollup will land on, and the backstop the timer would have
         * armed */
        if (PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == sig->generation) {
            /* asked by a daemon that does not know the round's number: it
             * means the one we have open, as it does on a contribution */
            sig->generation = prte_grpcomm_group_gen_next(sig);
        }
        if (prte_grpcomm_group_gen_is_stale(sig, sig->generation) ||
            NULL == (coll = get_tracker(sig, PRTE_GRPCOMM_FROM_ANY, true))) {
            PMIX_RELEASE(sig);
            return;
        }
        if (coll->timeout < timeout) {
            coll->timeout = timeout;
        }
        /* which arms the backstop, from now */
        expire_group_op(coll);
        /* it may be only added members that have not called */
        check_complete(coll);
        PMIX_RELEASE(sig);
        return;
    }

    /* the order: hand up what our server holds, or say it holds nothing */
    coll = get_tracker(sig, PRTE_GRPCOMM_FROM_ANY, false);
    if ((NULL != coll && NULL != coll->my_contribution) || !hosts_member(sig)) {
        PMIX_RELEASE(sig);
        return;
    }
    cd = PMIX_NEW(prte_grp_expire_caddy_t);
    cd->sig = sig;
    rc = PMIx_server_collective_expire((PMIX_GROUP_CONSTRUCT == sig->op)
                                           ? PMIX_COLLECTIVE_GROUP_CONSTRUCT
                                           : PMIX_COLLECTIVE_GROUP_DESTRUCT,
                                       sig->groupID, NULL, 0, NULL, 0, expire_cbfunc, cd);
    if (PMIX_SUCCESS != rc) {
        /* no callback is coming */
        contribute_nothing(sig);
        PMIX_RELEASE(cd);
    }
}

/* The controller's guard timer for a collective a participant put a deadline
 * on. Firing it completes every participant with PMIX_ERR_TIMEOUT rather than
 * leaving them blocked in PMIx_Group_construct forever. */
static void group_timeout(int sd, short args, void *cbdata)
{
    prte_grpcomm_group_t *coll = (prte_grpcomm_group_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(coll);
    coll->tev_active = false;
    if (coll->converged || coll->aborting) {
        return;
    }
    pmix_output_verbose(1, prte_grpcomm_globals.output,
                        "%s grpcomm:group timeout on \"%s\" after %d seconds",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID,
                        coll->timeout);
    /* The deadline: have every daemon hand up what it has, so the rollup
     * completes and says who took part - and keep the timer as a backstop,
     * in case it cannot (a daemon lost meanwhile, or a bootstrap, whose
     * calls go up one at a time and have nothing collecting to expire) */
    if (!coll->bootstrap && coll->rollup && !coll->expired) {
        /* arms the backstop too */
        expire_group_op(coll);
        /* if it is only added members that have not called, the rollup is in
         * and there is nothing more to come */
        check_complete(coll);
        return;
    }
    coll->status = PMIX_ERR_TIMEOUT;
    abort_group_op(coll, PMIX_ERR_TIMEOUT);
}

#if PRTE_PMIX_HAVE_GROUP_FT
/* Locate the in-flight construct tracker for a group by name. Used when a
 * cancel arrives: the cancel carries op == PMIX_GROUP_CANCEL, which by design
 * does not match the construct tracker's op, so we look it up by groupID. */
static prte_grpcomm_group_t* find_construct_op(const char *groupID)
{
    prte_grpcomm_group_t *coll;

    PMIX_LIST_FOREACH(coll, &prte_grpcomm_globals.group_ops, prte_grpcomm_group_t) {
        if (PMIX_GROUP_CONSTRUCT == coll->sig->op &&
            0 == strcmp(groupID, coll->sig->groupID)) {
            return coll;
        }
    }
    return NULL;
}

/* Route a group-cancel request to the HNP. Called on the daemon whose PMIx
 * server requested the cancel (e.g. its client hit the construct timeout). We
 * carry just a signature (op == PMIX_GROUP_CANCEL + groupID) up to the HNP,
 * which locates the in-flight construct and aborts it (see the CANCEL branch in
 * prte_grpcomm_grp_recv). That abort completes every participant's
 * PMIx_Group_construct with PMIX_GROUP_CONSTRUCT_ABORT via the normal release
 * path, so the cancel itself is simply acknowledged once dispatched. */
static void request_group_cancel(prte_pmix_grp_caddy_t *cd)
{
    prte_grpcomm_group_signature_t sig;
    pmix_data_buffer_t *relay;
    pmix_status_t rc;

    PMIX_CONSTRUCT(&sig, prte_grpcomm_group_signature_t);
    sig.op = PMIX_GROUP_CANCEL;
    sig.groupID = strdup(cd->grpid);

    PMIX_DATA_BUFFER_CREATE(relay);
    /* every message on the GROUP tag opens with the epoch, so the receiver
     * can read it before it knows what kind of message this is - a cancel
     * carries one even though nothing filters it against the epoch */
    rc = PMIx_Data_pack(NULL, relay, &prte_grpcomm_globals.recovery_epoch, 1, PMIX_UINT32);
    if (PMIX_SUCCESS == rc) {
        /* note this one answers in PRTE codes, and we acknowledge in PMIx
         * statuses - the two agree only on success */
        rc = pack_signature(relay, &sig);
        if (PRTE_SUCCESS != rc) {
            rc = prte_pmix_convert_rc(rc);
        }
    }
    PMIX_DESTRUCT(&sig);
    if (PMIX_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(relay);
        goto ack;
    }
    PRTE_RML_SEND(rc, PRTE_PROC_MY_HNP->rank, relay, PRTE_RML_TAG_GROUP);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(relay);
        rc = prte_pmix_convert_rc(rc);
        goto ack;
    }
    /* the cancel has been dispatched - acknowledge success. The construct abort
     * is delivered separately through the construct's own release. */
    rc = PMIX_SUCCESS;

ack:
    if (NULL != cd->cbfunc) {
        cd->cbfunc(rc, NULL, 0, cd->cbdata, NULL, NULL);
    }
}
#endif /* PRTE_PMIX_HAVE_GROUP_FT */

/* Is any daemon hosting a member of this operation known to have failed? Keyed
 * on the membership rather than on the resolved daemon set, because the
 * membership is stable and present on every daemon while the daemon set is
 * derived state that a torn-down node can make unresolvable. */
static bool group_lost_member(prte_grpcomm_group_t *coll)
{
    bool all;

    /* a job that has ended took its members with it just the same */
    return prte_grpcomm_procs_lost(coll->sig->members, coll->sig->nmembers)
           || prte_grpcomm_procs_lost(coll->sig->addmembers, coll->sig->naddmembers)
           || group_job_ended(coll->sig, &all);
}

/* has a job taking part in this operation ended - and has every one? */
static bool group_job_ended(const prte_grpcomm_group_signature_t *sig, bool *all)
{
    bool any = false;

    *all = (0 < sig->nmembers + sig->naddmembers);
    prte_grpcomm_procs_ended(sig->members, sig->nmembers, &any, all);
    prte_grpcomm_procs_ended(sig->addmembers, sig->naddmembers, &any, all);
    return any;
}

/* Does this operation go on without the members whose job has ended? A
 * destruct does, as it does without those of a failed daemon: the members
 * that are left may not all have called yet, and one that calls after it was
 * ended for the others would wait for them. So does a fault-tolerant
 * construct. A bootstrap does not, whatever it is - it counts its leaders
 * and followers, and cannot tell which are missing. */
static bool survives_job_end(const prte_grpcomm_group_signature_t *sig)
{
    if (solo_call(sig)) {
        return false;
    }
#if PRTE_PMIX_HAVE_GROUP_FT
    return PMIX_GROUP_DESTRUCT == sig->op || sig->ft_collective;
#else
    return PMIX_GROUP_DESTRUCT == sig->op;
#endif
}

/* Have the members that are left been heard from? What a tracker counts
 * cannot say, once a job in it has ended: contributions that came before may
 * be from daemons it no longer waits for. */
static bool survivors_reported(prte_grpcomm_group_t *coll)
{
    size_t n;
    int slot;

    for (n = 0; n < coll->ndmns; n++) {
        if (coll->dmns[n] == PRTE_PROC_MY_NAME->rank) {
            if (!coll->self_reported) {
                return false;
            }
            continue;
        }
        if (pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns, coll->dmns[n])) {
            continue;
        }
        slot = prte_rml_get_subtree_index(coll->dmns[n]);
        if (0 <= slot && !pmix_bitmap_is_set_bit(&coll->reported_slots, slot)) {
            return false;
        }
    }
    return true;
}

/* stop waiting for the daemons that host only members whose job has ended */
static void drop_ended_daemons(prte_grpcomm_group_t *coll)
{
    pmix_rank_t *dmns = NULL;
    size_t ndmns = 0, n;
    int rc;

    rc = create_dmns(coll->sig, &dmns, &ndmns);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        free(dmns);
        return;
    }
    free(coll->dmns);
    coll->dmns = dmns;
    coll->ndmns = ndmns;
    coll->job_ended = true;
    coll->nexpected = prte_rml_get_num_contributors(coll->dmns, coll->ndmns);
    for (n = 0; n < coll->ndmns; n++) {
        if (coll->dmns[n] == PRTE_PROC_MY_NAME->rank) {
            coll->nexpected++;
            break;
        }
    }
}

void prte_grpcomm_group_job_done(const pmix_nspace_t nspace)
{
    prte_grpcomm_group_t *coll, *nxt;
    prte_grpcomm_grp_pending_t *pnd;
    pmix_status_t rc, st;
    bool all;

    PMIX_LIST_FOREACH_SAFE(coll, nxt, &prte_grpcomm_globals.group_ops, prte_grpcomm_group_t) {
        if (!prte_grpcomm_procs_name_job(coll->sig->members, coll->sig->nmembers, nspace) &&
            !prte_grpcomm_procs_name_job(coll->sig->addmembers, coll->sig->naddmembers, nspace)) {
            continue;
        }
        if (coll->aborting || (PRTE_PROC_IS_MASTER && coll->converged)) {
            /* its release is on the way */
            continue;
        }
        st = (PMIX_GROUP_CONSTRUCT == coll->sig->op) ? PMIX_GROUP_CONSTRUCT_ABORT : PMIX_SUCCESS;
        (void) group_job_ended(coll->sig, &all);
        if (all) {
            /* Nobody is left to wait for it, and every daemon holding it is
             * being told the same, so each just lets it go - without counting
             * it as released, so that they still agree on the number of the
             * next operation of this name. The PMIx server holds a tracker of
             * its own for each callback it gave us until it is called. */
            pmix_list_remove_item(&prte_grpcomm_globals.group_ops, &coll->super);
            while (NULL != (pnd = (prte_grpcomm_grp_pending_t *)
                                pmix_list_remove_first(&coll->pending))) {
                pnd->cbfunc(st, NULL, 0, pnd->cbdata, NULL, NULL);
                PMIX_RELEASE(pnd);
            }
            PMIX_RELEASE(coll);
            continue;
        }
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group \"%s\" has lost job %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID,
                            PRTE_JOBID_PRINT(nspace));
        if (!coll->bootstrap && survives_job_end(coll->sig)) {
            /* as every daemon does, on this same notice */
            drop_ended_daemons(coll);
            find_added_due(coll);
            check_complete(coll);
            continue;
        }
        /* The master ends it, for every daemon - it may never have heard of
         * it, though, if what we hold has yet to be passed up, so tell it. */
        if (PRTE_PROC_IS_MASTER) {
            abort_group_op(coll, st);
            continue;
        }
        rc = send_expire(PRTE_GRPCOMM_ENDED_REQUEST, coll);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
    }
}

/* the master, told that a daemon holds an operation that cannot go on
 * without a job which has ended */
static void group_ended_request(prte_grpcomm_group_signature_t *sig)
{
    prte_grpcomm_group_t *coll;
    bool all;

    /* not if it is news to us, and if they have all ended every daemon drops
     * it by itself */
    if (!group_job_ended(sig, &all) || all) {
        return;
    }
    if (PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == sig->generation) {
        sig->generation = prte_grpcomm_group_gen_next(sig);
    }
    if (prte_grpcomm_group_gen_is_stale(sig, sig->generation)) {
        return;
    }
    coll = find_tracker(sig, PRTE_GRPCOMM_FROM_ANY);
    if (NULL == coll) {
        /* a tracker for the release to find, so that the next daemon to ask
         * does not have it sent again */
        coll = new_tracker(sig);
    } else if (coll->aborting || coll->converged) {
        return;
    }
    abort_group_op(coll, (PMIX_GROUP_CONSTRUCT == sig->op) ? PMIX_GROUP_CONSTRUCT_ABORT
                                                           : PMIX_SUCCESS);
}

/* Is this entry one of the members we have determined to be lost? Used to keep
 * them out of the final membership. A wildcard entry never matches: it names a
 * whole namespace, so it stays in the membership until that job has ended,
 * even when some of the namespace has gone, and expanding it here would change what the caller
 * asked for. */
static bool member_is_departed(prte_grpcomm_group_t *coll, const pmix_proc_t *member)
{
    size_t n;

    if (0 == coll->ndeparted && 0 == coll->nlost) {
        return false;
    }
    if (prte_grpcomm_job_ended(member->nspace)) {
        return true;
    }
    if (PMIX_RANK_WILDCARD == member->rank) {
        return false;
    }
    for (n = 0; n < coll->ndeparted; n++) {
        if (PMIX_CHECK_PROCID(member, &coll->departed[n])) {
            return true;
        }
    }
    for (n = 0; n < coll->nlost; n++) {
        if (PMIX_CHECK_PROCID(member, &coll->lost[n])) {
            return true;
        }
    }
    return false;
}

/* Restart every in-flight group rollup at the epoch the component has just
 * moved to. The caller is prte_grpcomm_advance_epoch(), which is what
 * guarantees every daemon does this on the same broadcast - a partial restart,
 * where one daemon re-sends into a parent that did not reset, would
 * double-count that subtree and complete the collective with another one
 * missing. */
void prte_grpcomm_group_restart(void)
{
    prte_grpcomm_group_t *coll, *nxt;
    pmix_data_buffer_t *framed;
    size_t n;
    int rc;

    PMIX_LIST_FOREACH_SAFE(coll, nxt, &prte_grpcomm_globals.group_ops,
                           prte_grpcomm_group_t) {
        /* a bootstrap has no rollup to restart, nor has a construct only
         * added members have called for, and an operation already being
         * torn down by an abort is not going to converge either way */
        if (coll->bootstrap || !coll->rollup || coll->aborting) {
            continue;
        }
        /* A collective the controller has already answered is finished:
         * its release is on the wire, ordered ahead of anything we could
         * send now, and every daemon will retire its tracker when that
         * release lands. Re-running the rollup here would answer it a
         * second time - a second release broadcast, a second context id
         * consumed, and a second registration of the same group on every
         * daemon. Note this is a test only the controller can apply:
         * "converged" on any other daemon means it rolled its aggregate up
         * to its parent, and re-sending that aggregate is precisely what
         * recovery is for, since the failure may have been what swallowed
         * it. */
        if (PRTE_PROC_IS_MASTER && coll->converged) {
            continue;
        }

        /* discard everything gathered under the old tree - which is not
         * what the added members' calls carried: those did not come up it,
         * and nobody sends them again */
        pmix_bitmap_clear_all_bits(&coll->reported_slots);
        coll->self_reported = false;
        coll->nreported = 0;
        coll->converged = false;
        coll->status = PMIX_SUCCESS;
        PMIx_Info_list_release(coll->grpinfo);
        PMIx_Info_list_release(coll->endpts);
        coll->grpinfo = PMIx_Info_list_start();
        coll->endpts = PMIx_Info_list_start();
        PMIX_DATA_BUFFER_RELEASE(coll->pblobs);
        PMIX_DATA_BUFFER_CREATE(coll->pblobs);
        coll->npblobs = 0;
        coll->punknown = false;
        if (!PRTE_PROC_IS_MASTER) {
            /* the failure may have been what swallowed our request for its
             * expiry, so let the contributions offered again repeat it */
            coll->expired = false;
        }

        /* recompute what the repaired tree owes us. dmns deliberately stays
         * the full pre-fault set - it is the record of who was supposed to
         * take part, and prte_rml_get_num_contributors() already skips the
         * daemons now known to have failed */
        coll->nexpected = prte_rml_get_num_contributors(coll->dmns, coll->ndmns);
        for (n = 0; n < coll->ndmns; n++) {
            if (coll->dmns[n] == PRTE_PROC_MY_NAME->rank) {
                coll->nexpected++;
                break;
            }
        }

        /* and which added members are left to wait for */
        find_added_due(coll);

        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group restarting \"%s\" at epoch %u, "
                            "nexpected now %d",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID,
                            (unsigned) prte_grpcomm_globals.recovery_epoch, (int) coll->nexpected);

        if (NULL == coll->my_contribution) {
            /* nothing of our own to re-offer - we are relaying for our
             * subtree. If that subtree just went away, nexpected is now zero
             * and this completes the operation on the spot, which is what
             * keeps the loss of a pure relay from stalling the collective */
            check_complete(coll);
            continue;
        }

        /* re-offer our own contribution at the new epoch. Sending to ourselves
         * defers to the event loop, so we never re-enter grp_recv while
         * walking the tracker list */
        PMIX_DATA_BUFFER_CREATE(framed);
        rc = pack_epoch_frame(framed, coll->my_contribution);
        if (PRTE_SUCCESS != rc) {
            PMIX_DATA_BUFFER_RELEASE(framed);
            continue;
        }
        PRTE_RML_SEND(rc, PRTE_PROC_MY_NAME->rank, framed, PRTE_RML_TAG_GROUP);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(framed);
        }
    }
}

void prte_grpcomm_group_fault_handler(const prte_rml_recovery_status_t* status)
{
    prte_grpcomm_group_t *coll, *nxt;

    if (0 == pmix_list_get_size(&prte_grpcomm_globals.group_ops)) {
        return;
    }

    if (PRTE_RML_FAULT_SCOPE_GLOBAL != status->scope) {
        /* A revival reaches us here: it leaves the scope at its local default
         * and carries no failed ranks, whereas a death's local pass returns
         * early when it has nothing new to report, so an empty rank list is an
         * unambiguous discriminator.
         *
         * A revival reshapes the tree and invalidates the expected counts just
         * as a death does, but it cannot be recovered the same way: it is
         * driven by DAEMON_REVIVED, which is deliberately forward-first in the
         * xcast, so a daemon can forward the notice to a child before acting on
         * it and the simultaneous restart an epoch advance depends on is not
         * available. Abort instead. Today this path does nothing at all, which
         * means a group operation in flight across an unheal simply hangs, so
         * failing it cleanly is the better of the two. */
        if (PRTE_PROC_IS_MASTER && 0 == status->failed_ranks.size) {
            PMIX_LIST_FOREACH_SAFE(coll, nxt, &prte_grpcomm_globals.group_ops,
                                   prte_grpcomm_group_t) {
                if (coll->aborting || coll->converged) {
                    continue;
                }
                pmix_output_verbose(1, prte_grpcomm_globals.output,
                                    "%s grpcomm:group aborting \"%s\" - a daemon "
                                    "returned and reshaped the tree",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID);
                abort_group_op(coll,
                               (PMIX_GROUP_CONSTRUCT == coll->sig->op)
                                   ? PMIX_GROUP_CONSTRUCT_ABORT : PMIX_SUCCESS);
            }
        }
        return;
    }

    /* Global scope: the tree is repaired, and this notice reached every daemon
     * from a single broadcast in the same order, which is what lets all of
     * them restart their rollups together. */
    if (PRTE_PROC_IS_MASTER) {
        /* Fail fast the operations that provably cannot survive, so their
         * participants are not made to wait out a re-convergence whose only
         * possible outcome is the abort below. This is an optimization: the
         * controller applies the same policy when the rollup completes, which
         * is what covers an operation it holds no tracker for yet. */
        PMIX_LIST_FOREACH_SAFE(coll, nxt, &prte_grpcomm_globals.group_ops,
                               prte_grpcomm_group_t) {
            /* already answered, or already being torn down */
            if (coll->aborting || coll->converged) {
                continue;
            }
            if (coll->bootstrap || !coll->rollup) {
                /* A bootstrap has no resolved daemon set to test, and its
                 * leader count is a number with no identities attached, so
                 * there is no way to work out how much of it died. A
                 * construct only added members have called for may be one. */
                abort_group_op(coll,
                               (PMIX_GROUP_CONSTRUCT == coll->sig->op)
                                   ? PMIX_GROUP_CONSTRUCT_ABORT : PMIX_SUCCESS);
                continue;
            }
            if (PMIX_GROUP_CONSTRUCT == coll->sig->op &&
                !coll->sig->ft_collective &&
                group_lost_member(coll)) {
                pmix_output_verbose(1, prte_grpcomm_globals.output,
                                    "%s grpcomm:group aborting \"%s\" - a member's "
                                    "daemon failed and the group is not fault tolerant",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID);
                abort_group_op(coll, PMIX_GROUP_CONSTRUCT_ABORT);
            }
        }
    }
}


/* Fault injection: carry a held-back contribution across the delay timer.
 * Plain storage rather than a reference-counted object - it lives from the
 * moment the timer is armed until it fires, exactly once, and nothing else
 * ever looks at it. Zeroed on allocation because the embedded event must
 * start clean.
 *
 * Unlike the fence's twin this carries its destination: a group contribution
 * goes to the HNP for a bootstrap and to ourselves otherwise, and the delay
 * has to be available on both paths. */
typedef struct {
    prte_event_t ev;
    pmix_data_buffer_t *framed;
    pmix_rank_t dest;
} group_delay_caddy_t;

static void group_delay_fire(int sd, short args, void *cbdata)
{
    group_delay_caddy_t *dc = (group_delay_caddy_t *) cbdata;
    int rc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                         "%s grpcomm:group releasing the held-back contribution",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
    PRTE_RML_SEND(rc, dc->dest, dc->framed, PRTE_RML_TAG_GROUP);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(dc->framed);
    }
    free(dc);
}

/* Should this daemon hold its contribution back? Only when a delay was asked
 * for and either no vpid was named or this is the one named. */
static bool group_should_delay(void)
{
    if (0 >= prte_grpcomm_globals.group_delay_ms) {
        return false;
    }
    if (0 > prte_grpcomm_globals.group_delay_vpid) {
        return true;
    }
    return ((pmix_rank_t) prte_grpcomm_globals.group_delay_vpid
            == PRTE_PROC_MY_NAME->rank);
}

/* Arm the delay timer for a contribution bound for `dest`. Answers false if
 * the caddy could not be allocated, in which case the caller still owns the
 * buffer and sends it the ordinary way - a fault-injection hook must never
 * be the reason an operation fails. */
static bool group_delay_send(pmix_data_buffer_t *framed, pmix_rank_t dest)
{
    group_delay_caddy_t *dc;
    struct timeval tv;

    dc = (group_delay_caddy_t *) calloc(1, sizeof(*dc));
    if (NULL == dc) {
        return false;
    }
    dc->framed = framed;
    dc->dest = dest;
    PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                         "%s grpcomm:group holding its contribution back %d ms",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         prte_grpcomm_globals.group_delay_ms));
    tv.tv_sec = prte_grpcomm_globals.group_delay_ms / 1000;
    tv.tv_usec = (prte_grpcomm_globals.group_delay_ms % 1000) * 1000;
    prte_event_evtimer_set(prte_event_base, &dc->ev, group_delay_fire, dc);
    PMIX_POST_OBJECT(dc);
    prte_event_evtimer_add(&dc->ev, &tv);
    return true;
}

/* The participant blobs that end every contribution and rollup: whether
 * every daemon below sent its list, how many blobs there are, and the
 * blobs, as packed byte objects - see prte_grpcomm_participant_blob(). A
 * relay copies the ones it received into its own rollup without opening
 * them; only the controller reads them. */
static pmix_status_t pack_participants(pmix_data_buffer_t *buf, bool known,
                                       pmix_data_buffer_t *blobs, size_t nblobs)
{
    pmix_status_t rc;

    rc = PMIx_Data_pack(NULL, buf, &known, 1, PMIX_BOOL);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, &nblobs, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < nblobs && NULL != blobs) {
        rc = PMIx_Data_copy_payload(buf, blobs);
    }
    return rc;
}

/* this daemon's own: its one blob, if it has one - see
 * prte_grpcomm_participant_blob() */
static pmix_status_t pack_own_participants(pmix_data_buffer_t *buf, bool known,
                                           pmix_byte_object_t *bo)
{
    pmix_data_buffer_t one;
    bool have = (known && NULL != bo->bytes && 0 < bo->size);
    pmix_status_t rc = PMIX_SUCCESS;

    PMIX_DATA_BUFFER_CONSTRUCT(&one);
    if (have) {
        rc = PMIx_Data_pack(NULL, &one, bo, 1, PMIX_BYTE_OBJECT);
    }
    if (PMIX_SUCCESS == rc) {
        rc = pack_participants(buf, known, &one, have ? 1 : 0);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&one);
    return rc;
}

/* Is the proc this bootstrap leader's or follower's blob names one not yet
 * counted? Then note it, and count the contribution. A blob that names
 * nobody, or cannot be read, is counted as before: a server that sent no
 * list cannot have its calls told apart. A blob naming more than one is
 * not counted at all: such a call is one proc's, and its server hands it up
 * alone, so no server makes one. The procs counted are kept in a hash table,
 * since a bootstrap of N leaders and followers counts N of them. */
bool prte_grpcomm_solo_is_new(prte_grpcomm_group_t *coll, pmix_byte_object_t *bo)
{
    pmix_proc_t *procs = NULL;
    size_t n = 0;
    solo_key_t key;
    void *val = NULL;
    bool isnew = true;

    if (PMIX_SUCCESS != prte_grpcomm_blob_procs(bo, &procs, &n) || 0 == n) {
        return true;
    }
    if (1 < n) {
        PMIX_PROC_FREE(procs, n);
        return false;
    }
    if (NULL == coll->solo_seen) {
        coll->solo_seen = PMIX_NEW(pmix_hash_table_t);
        if (NULL != coll->solo_seen) {
            pmix_hash_table_init(coll->solo_seen, 64);
        }
    }
    if (NULL != coll->solo_seen) {
        solo_key(&procs[0], &key);
        if (PMIX_SUCCESS == pmix_hash_table_get_value_ptr(coll->solo_seen, &key, sizeof(key),
                                                          &val)) {
            isnew = false;
        } else {
            /* the value is never read: being there is what counts */
            (void) pmix_hash_table_set_value_ptr(coll->solo_seen, &key, sizeof(key), coll);
        }
    }
    PMIX_PROC_FREE(procs, n);
    return isnew;
}

/* the added member this blob names has called: stop waiting for it */
static void added_called(prte_grpcomm_group_t *coll, pmix_byte_object_t *bo)
{
    pmix_proc_t *procs = NULL;
    size_t n = 0;
    solo_key_t key;

    if (NULL == coll->added_due ||
        PMIX_SUCCESS != prte_grpcomm_blob_procs(bo, &procs, &n) || 0 == n) {
        return;
    }
    if (1 == n) {
        solo_key(&procs[0], &key);
        (void) pmix_hash_table_remove_value_ptr(coll->added_due, &key, sizeof(key));
    }
    PMIX_PROC_FREE(procs, n);
}

/* Which added members has the controller yet to hear from? Worked out again
 * whenever the answer may have changed: a call named the members or added
 * some, or a daemon or a job was lost. One that is also listed as a member
 * takes part as such, with its daemon's contribution, and one that is gone
 * will not call. Not for a bootstrap, which counts its followers. */
static void find_added_due(prte_grpcomm_group_t *coll)
{
    prte_grpcomm_procidx_t *idx;
    pmix_hash_table_t *due;
    const pmix_proc_t *add;
    pmix_proc_t p;
    prte_job_t *jdata;
    prte_proc_t *proc;
    solo_key_t key;
    void *val;
    size_t n;
    int i;

    if (!PRTE_PROC_IS_MASTER || coll->bootstrap || !coll->rollup) {
        return;
    }
    if (NULL != coll->added_due) {
        PMIX_RELEASE(coll->added_due);
        coll->added_due = NULL;
    }
    if (0 == coll->sig->naddmembers) {
        return;
    }
    due = PMIX_NEW(pmix_hash_table_t);
    pmix_hash_table_init(due, 64);
    /* the procs accounted for */
    idx = PMIX_NEW(prte_grpcomm_procidx_t);
    for (n = 0; n < coll->sig->nmembers; n++) {
        (void) prte_grpcomm_procidx_add(idx, &coll->sig->members[n]);
    }

    for (n = 0; n < coll->sig->naddmembers; n++) {
        add = &coll->sig->addmembers[n];
        if (prte_grpcomm_job_ended(add->nspace)) {
            continue;
        }
        if (PMIX_RANK_WILDCARD != add->rank) {
            if (0 < prte_grpcomm_procidx_find(idx, add)) {
                continue;
            }
            (void) prte_grpcomm_procidx_add(idx, add);
            solo_key(add, &key);
            if (!prte_grpcomm_proc_departed(add) &&
                (NULL == coll->solo_seen ||
                 PMIX_SUCCESS != pmix_hash_table_get_value_ptr(coll->solo_seen, &key,
                                                               sizeof(key), &val))) {
                (void) pmix_hash_table_set_value_ptr(due, &key, sizeof(key), coll);
            }
            continue;
        }
        /* every proc of the job calls, but those accounted for: a WILDCARD
         * matches an entry for any one of them, so look for each */
        jdata = prte_get_job_data_object(add->nspace);
        for (i = 0; NULL != jdata && i < jdata->procs->size; i++) {
            proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, i);
            if (NULL == proc) {
                continue;
            }
            PMIX_LOAD_PROCID(&p, add->nspace, proc->name.rank);
            if (0 < prte_grpcomm_procidx_find(idx, &p) || prte_grpcomm_proc_departed(&p)) {
                continue;
            }
            solo_key(&p, &key);
            if (NULL == coll->solo_seen ||
                PMIX_SUCCESS != pmix_hash_table_get_value_ptr(coll->solo_seen, &key,
                                                              sizeof(key), &val)) {
                (void) pmix_hash_table_set_value_ptr(due, &key, sizeof(key), coll);
            }
        }
        (void) prte_grpcomm_procidx_add(idx, add);
    }
    PMIX_RELEASE(idx);
    coll->added_due = due;
}

/* have the added members the controller waits for all called? */
static bool added_reported(const prte_grpcomm_group_t *coll)
{
    return NULL == coll->added_due ||
           pmix_hash_table_get_size(coll->added_due) <= coll->nunnamed;
}

/* the operation is complete: put what the added members sent with the rest */
static void fold_added(prte_grpcomm_group_t *coll)
{
    void *from[2] = {coll->added_grpinfo, coll->added_endpts};
    void *to[2] = {coll->grpinfo, coll->endpts};
    pmix_data_array_t darray;
    pmix_info_t *info;
    size_t ninfo, n;
    pmix_status_t rc;
    int i;

    for (i = 0; i < 2; i++) {
        convert_info_list(from[i], &darray, &info, &ninfo);
        for (n = 0; n < ninfo; n++) {
            rc = PMIx_Info_list_xfer(to[i], &info[n]);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
        }
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
    }
}

/* add a contribution's blobs to the tracker's. A contribution without them
 * - or one they cannot be read from - leaves who took part unknown, and
 * the operation goes on without the list. For a bootstrap leader's or an
 * added member's contribution (solo), *counts says whether it names a proc
 * not yet counted (prte_grpcomm_solo_is_new()).
 *
 * An added member's is counted and not kept. The rest say which of a
 * daemon's members took part, so a list naming just the one that made this
 * call would say that the others there did not. */
static void unpack_participants(pmix_data_buffer_t *buf, prte_grpcomm_group_t *coll,
                                const prte_grpcomm_group_signature_t *sig, bool *counts)
{
    pmix_byte_object_t bo;
    bool known = false, any = false, isnew = false, solo = solo_call(sig);
    size_t n = 0, i;
    size_t nseen = (NULL == coll->solo_seen) ? 0 : pmix_hash_table_get_size(coll->solo_seen);
    int32_t cnt;
    pmix_status_t rc;

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buf, &known, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS == rc) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buf, &n, &cnt, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && !prte_pmix_count_fits(buf, n)) {
        rc = PMIX_ERR_BAD_PARAM;
    }
    for (i = 0; PMIX_SUCCESS == rc && i < n; i++) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buf, &bo, &cnt, PMIX_BYTE_OBJECT);
        if (PMIX_SUCCESS != rc) {
            break;
        }
        if (solo) {
            any = true;
            if (prte_grpcomm_solo_is_new(coll, &bo)) {
                isnew = true;
            }
        }
        if (sig->follower) {
            added_called(coll, &bo);
            PMIX_BYTE_OBJECT_DESTRUCT(&bo);
            continue;
        }
        rc = PMIx_Data_pack(NULL, coll->pblobs, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        if (PMIX_SUCCESS == rc) {
            coll->npblobs++;
        }
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        known = false;
    }
    /* nothing to tell calls apart by - count it, as before */
    *counts = (!any || isnew);
    if (!sig->follower) {
        if (!known) {
            coll->punknown = true;
        }
        return;
    }
    if (*counts &&
        nseen == ((NULL == coll->solo_seen) ? 0 : pmix_hash_table_get_size(coll->solo_seen))) {
        /* counted, without a name */
        coll->nunnamed++;
    }
}

static void group(int sd, short args, void *cbdata)
{
    prte_pmix_grp_caddy_t *cd = (prte_pmix_grp_caddy_t*)cbdata;
    prte_grpcomm_group_signature_t sig;
    prte_grpcomm_group_t *coll = NULL;
    prte_grpcomm_grp_pending_t *pnd = NULL;
    pmix_data_buffer_t *relay, *framed;
    pmix_status_t rc, st = PMIX_SUCCESS;
    int timeout = 0;
    void *endpts, *grpinfo;
    pmix_data_array_t darray;
    pmix_info_t *info;
    size_t ninfo;
    bool solo;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

#if PRTE_PMIX_HAVE_GROUP_FT
    /* a cancel is not a rollup collective - route it to the HNP to abort the
     * in-flight construct, then we are done */
    if (PMIX_GROUP_CANCEL == cd->op) {
        request_group_cancel(cd);
        PMIX_RELEASE(cd);
        return;
    }
#endif

    /* compute the signature of this collective */
    PMIX_CONSTRUCT(&sig, prte_grpcomm_group_signature_t);
    sig.groupID = strdup(cd->grpid);
    if (NULL != cd->procs) {
        sig.nmembers = cd->nprocs;
        PMIX_PROC_CREATE(sig.members, sig.nmembers);
        memcpy(sig.members, cd->procs, sig.nmembers * sizeof(pmix_proc_t));
    } else {
        // if no procs were given, then this must be an added member
        sig.follower = true;
    }
    sig.op = cd->op;

    // setup to track endpts and grpinfo
    endpts = PMIx_Info_list_start();
    grpinfo = PMIx_Info_list_start();

    /* check the directives */
    rc = prte_grpcomm_group_parse_directives(&sig, cd->directives, cd->ndirs,
                                                    &timeout, &st, grpinfo, endpts);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&sig);
        goto error;
    }

    /* Which round of this (groupID, op) our client is taking part in. Every
     * daemon sees every release of it - they are full-DVM broadcasts - so
     * each one arrives at the same number independently, and the daemon
     * whose client starts the operation is the one that names it. A daemon
     * grown into the DVM stamps UNKNOWN and adopts a real number from the
     * release; see prte_grpcomm_group_gen_baseline(). */
    sig.generation = prte_grpcomm_group_gen_next(&sig);

    /* create a tracker for this operation. A failure here has to leave by the
     * error label like any other: the two info lists are open, and - more to
     * the point - nothing else is going to answer the participant. This entry
     * point already returned PRTE_SUCCESS to the PMIx server, so a silent
     * return leaves the client blocked in PMIx_Group_construct with no
     * collective in flight to ever release it. */
    solo = solo_call(&sig);
    if (NULL == (coll = get_tracker(&sig, solo ? PRTE_GRPCOMM_FROM_ANY : PRTE_GRPCOMM_FROM_SELF,
                                    true))) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        PMIX_DESTRUCT(&sig);
        rc = PMIX_ERR_NOT_FOUND;
        goto error;
    }
    /* a child may have named the round before we got here */
    sig.generation = coll->sig->generation;
    /* Queue this call's completion rather than storing it. get_tracker()
     * keys on {groupID, op}, so several up-calls land on one tracker - a
     * bootstrap group makes one per participating proc - and assigning here
     * discarded every completion but the last. The PMIx server library
     * covers for that by answering all of its blocks off whichever
     * completion does arrive, but the callbacks we drop are ones we took
     * ownership of, and the blocks behind them are then never released. */
    if (NULL != cd->cbfunc) {
        pnd = PMIX_NEW(prte_grpcomm_grp_pending_t);
        if (NULL == pnd) {
            PMIX_DESTRUCT(&sig);
            rc = PMIX_ERR_NOMEM;
            goto error;
        }
        pnd->cbfunc = cd->cbfunc;
        pnd->cbdata = cd->cbdata;
        /* another node's call opened this tracker naming other members:
         * this one is answered PMIX_ERR_BAD_PARAM whatever else happens -
         * see members_conflict() */
        pnd->conflict = members_conflict(coll, &sig);
        pmix_list_append(&coll->pending, &pnd->super);
    }

    // create the relay buffer
    PMIX_DATA_BUFFER_CREATE(relay);

    /* pack the signature */
    rc = pack_signature(relay, &sig);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(relay);
        PMIX_DESTRUCT(&sig);
        /* the error label answers our caller, which reads PMIx statuses -
         * and this one is a PRTE code */
        rc = prte_pmix_convert_rc(rc);
        goto error;
    }

    // pack the local collective status
    rc = PMIx_Data_pack(NULL, relay, &st, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(relay);
        PMIX_DESTRUCT(&sig);
        goto error;
    }

    // pack any timeout directive
    rc = PMIx_Data_pack(NULL, relay, &timeout, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(relay);
        PMIX_DESTRUCT(&sig);
        goto error;
    }

    if (PMIX_GROUP_CONSTRUCT == sig.op) {
        // pack any group info
        convert_info_list(grpinfo, &darray, &info, &ninfo);
        rc = PMIx_Data_pack(NULL, relay, &ninfo, 1, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(relay);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            PMIX_DESTRUCT(&sig);
            goto error;
        }
        if (0 < ninfo) {
            rc = PMIx_Data_pack(NULL, relay, info, ninfo, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(relay);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                PMIX_DESTRUCT(&sig);
                goto error;
            }
        }
        PMIX_DATA_ARRAY_DESTRUCT(&darray);

        // pack any endpts
        convert_info_list(endpts, &darray, &info, &ninfo);
        rc = PMIx_Data_pack(NULL, relay, &ninfo, 1, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(relay);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            PMIX_DESTRUCT(&sig);
            goto error;
        }
        if (0 < ninfo) {
            rc = PMIx_Data_pack(NULL, relay, info, ninfo, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(relay);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                PMIX_DESTRUCT(&sig);
                goto error;
            }
        }
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
    }
    PMIx_Info_list_release(grpinfo);
    PMIx_Info_list_release(endpts);
    /* consumed - NULL them so the error label below does not double-release
     * if a send fails past this point */
    grpinfo = NULL;
    endpts = NULL;

    /* who took part here - see pack_participants() */
    rc = pack_own_participants(relay, cd->pknown, &cd->pbo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(relay);
        PMIX_DESTRUCT(&sig);
        goto error;
    }

    /* Keep our own contribution so a fault can replay it. Recovery resets
     * every tracker and has each daemon re-inject what it originally
     * contributed; without a copy here there would be nothing to re-inject,
     * since PRTE_RML_SEND takes ownership of the buffer we hand it.
     *
     * Not a call that goes straight to the controller: the controller keeps
     * what that carried, and an added member's is not this daemon's
     * contribution - its members here may have yet to call. */
    if (!solo) {
        if (NULL != coll->my_contribution) {
            PMIX_DATA_BUFFER_RELEASE(coll->my_contribution);
        }
        PMIX_DATA_BUFFER_CREATE(coll->my_contribution);
        rc = PMIx_Data_copy_payload(coll->my_contribution, relay);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(coll->my_contribution);
            coll->my_contribution = NULL;
            PMIX_DATA_BUFFER_RELEASE(relay);
            PMIX_DESTRUCT(&sig);
            goto error;
        }
    }

    /* stamp it with the current epoch and send that */
    PMIX_DATA_BUFFER_CREATE(framed);
    rc = pack_epoch_frame(framed, relay);
    PMIX_DATA_BUFFER_RELEASE(relay);
    if (PRTE_SUCCESS != rc) {
        PMIX_DATA_BUFFER_RELEASE(framed);
        PMIX_DESTRUCT(&sig);
        rc = prte_pmix_convert_rc(rc);
        goto error;
    }
    relay = framed;

    /* a bootstrap leader's or an added member's goes directly to the HNP */
    if (solo) {
        PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                             "%s grpcomm:grp solo call sending %lu bytes to HNP",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), relay->bytes_used));

        /* Hold it back, so that an operation ended without it - by a
         * PMIX_TIMEOUT, or by losing a participant - has this contribution
         * still on the wire when its release lands. That is the straggler the
         * generation has to recognize, and it is otherwise unreachable from a
         * test.
         *
         * The entry point already answered PRTE_SUCCESS, so nothing upstream
         * is waiting on this send; if the operation is aborted meanwhile our
         * own participants are completed by the release, exactly as they
         * would be for a contribution genuinely lost in the network. */
        if (!group_should_delay() ||
            !group_delay_send(relay, PRTE_PROC_MY_HNP->rank)) {
            PRTE_RML_SEND(rc, PRTE_PROC_MY_HNP->rank, relay,
                          PRTE_RML_TAG_GROUP);
            if (PRTE_SUCCESS != rc) {
                PMIX_DATA_BUFFER_RELEASE(relay);
                rc = prte_pmix_convert_rc(rc);
                PMIX_DESTRUCT(&sig);
                goto error;
            }
        }
        PMIX_DESTRUCT(&sig);
        PMIX_RELEASE(cd);
        return;
    }
    PMIX_DESTRUCT(&sig);

    /* send this to ourselves for processing */
    PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                         "%s grpcomm:grp sending to ourself",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    /* the same hold-back as the bootstrap path above - see the note there */
    if (!group_should_delay() ||
        !group_delay_send(relay, PRTE_PROC_MY_NAME->rank)) {
        PRTE_RML_SEND(rc, PRTE_PROC_MY_NAME->rank, relay,
                      PRTE_RML_TAG_GROUP);
        if (PRTE_SUCCESS != rc) {
            PMIX_DATA_BUFFER_RELEASE(relay);
            rc = prte_pmix_convert_rc(rc);
            goto error;
        }
    }
    PMIX_RELEASE(cd);
    return;

error:
    /* the grpinfo/endpts trackers are released (and NULLed) on the success
     * path above; on any error jump to here before that point they are still
     * open, so release them now.  The NULL guard makes this safe for the
     * post-release send-failure jumps too. */
    if (NULL != grpinfo) {
        PMIx_Info_list_release(grpinfo);
    }
    if (NULL != endpts) {
        PMIx_Info_list_release(endpts);
    }
    /* Our contribution never entered the rollup, so nothing upstream knows to
     * fail this participant - we have to, right here. Take it off the tracker
     * first: the tracker itself stays (a release from the controller, which
     * can still abort the operation, has to find it), and a release arriving
     * later would otherwise complete the same client a second time with the
     * same cbdata. This is the same rule the fence entry point follows.
     *
     * Only OUR entry comes off. Clearing the tracker's callback outright
     * took every other queued participant's with it, so one participant
     * failing here left the rest of a bootstrap group waiting on a
     * collective that would complete and have nobody left to tell. */
    if (NULL != pnd) {
        pmix_list_remove_item(&coll->pending, &pnd->super);
        PMIX_RELEASE(pnd);
    }
    if (NULL != cd->cbfunc) {
        cd->cbfunc(rc, NULL, 0, cd->cbdata, NULL, NULL);
    }
    PMIX_RELEASE(cd);
}

void prte_grpcomm_grp_recv(int status, pmix_proc_t *sender,
                                  pmix_data_buffer_t *buffer,
                                  prte_rml_tag_t tag, void *cbdata)
{
    bool counts = true;
    int32_t cnt;
    int rc, timeout, slot;
    uint32_t stamp;
    struct timeval tv;
    size_t n, nendpts, ngrpinfo;
    pmix_status_t st;
    pmix_info_t *endpts = NULL, *grpinfo = NULL;
    prte_grpcomm_group_signature_t *sig = NULL;
    prte_grpcomm_group_t *coll;
    PRTE_HIDE_UNUSED_PARAMS(status, tag, cbdata);

    PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                         "%s grpcomm grp recvd from %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender)));

    // empty buffer indicates lost connection
    if (NULL == buffer || NULL == buffer->unpack_ptr) {
        PMIX_ERROR_LOG(PMIX_ERR_EMPTY);
        return;
    }

    /* every message on this tag opens with the sender's recovery epoch */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &stamp, &cnt, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    /* unpack the signature */
    rc = unpack_signature(buffer, &sig);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        /* sig is NULL on failure - bail rather than deref it below */
        return;
    }

#if PRTE_PMIX_HAVE_GROUP_FT
    /* a cancel request carries only the signature. Only the HNP acts - it is
     * the sole xcast source. Find the in-flight construct for this group and
     * abort it; the resulting release completes every participant's
     * PMIx_Group_construct with PMIX_GROUP_CONSTRUCT_ABORT. A missing tracker
     * means the construct already resolved, so there is nothing to cancel.
     * Note we must handle this before get_tracker, which would otherwise create
     * a spurious cancel tracker. */
    if (PMIX_GROUP_CANCEL == sig->op) {
        if (PRTE_PROC_IS_MASTER) {
            coll = find_construct_op(sig->groupID);
            if (NULL != coll && prte_grpcomm_group_cancel_permitted(sender, coll->sig)) {
                abort_group_op(coll, PMIX_GROUP_CONSTRUCT_ABORT);
            } else if (NULL != coll) {
                pmix_output_verbose(1, prte_grpcomm_globals.output,
                                    "%s grpcomm: cancel of group %s from %s refused: "
                                    "not the daemon of a member",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sig->groupID,
                                    PRTE_NAME_PRINT(sender));
            }
        }
        PMIX_RELEASE(sig);
        return;
    }
#endif

    /* Reconcile the sender's recovery epoch with ours. Bootstrap operations
     * are exempt: they bypass the rollup tree entirely, so a tree repair does
     * not invalidate them and there is nothing to restart. */
    if (!solo_call(sig)) {
        if (stamp < prte_grpcomm_globals.recovery_epoch) {
            /* sent before the failure this daemon has already recovered from,
             * so it belongs to a round that no longer exists */
            pmix_output_verbose(1, prte_grpcomm_globals.output,
                                "%s grpcomm group recv stale epoch %u (at %u) - dropping",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                (unsigned) stamp, (unsigned) prte_grpcomm_globals.recovery_epoch);
            PMIX_RELEASE(sig);
            return;
        }
        if (stamp > prte_grpcomm_globals.recovery_epoch) {
            /* Should be unreachable - see the recovery_epoch commentary in grpcomm_internal.h. Adopt
             * it rather than dropping the contribution: that is precisely
             * what our own fault notice would do, just sooner. Log it so the
             * ordering assumption stays falsifiable. */
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_ORDER_MSG);
            prte_grpcomm_advance_epoch(stamp);
        }
    }

    pmix_output_verbose(2, prte_grpcomm_globals.output,
                        "%s grpcomm group contribution for \"%s\" gen %u",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sig->groupID,
                        (unsigned) sig->generation);

    /* A contribution from a round of this name we have already released.
     * This is the straggler abort_group_op() makes possible: its operation
     * was ended early, the release retired our tracker, and this was still
     * climbing the tree.
     *
     * Dropping it here, before get_tracker(), is the whole point: creating a
     * tracker for it and then discarding the message would strand one
     * nothing will ever complete.
     *
     * What this must NOT do is drop a contribution to the *next* operation
     * of the same name, which is what the boolean memo this replaced did on
     * any daemon with no local client to forget it. The generation is what
     * tells the two apart. */
    if (prte_grpcomm_group_gen_is_stale(sig, sig->generation)) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm group dropping a contribution to \"%s\" "
                            "from generation %u (now at %u)",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sig->groupID,
                            (unsigned) sig->generation,
                            (unsigned) prte_grpcomm_group_gen_next(sig));
        PMIX_RELEASE(sig);
        return;
    }

    /* Which round this contribution belongs to, and so which tracker it
     * joins.
     *
     * A sender that named a round gets that round - including one AHEAD of
     * where we are. That happens routinely rather than exceptionally: xcast
     * hands a release to our children before we process it ourselves, so a
     * child can be released, have its clients start the next operation of
     * the same name, and reach us while we are still finishing this one. Its
     * contribution gets a tracker of its own and accumulates there until our
     * own release arrives and we catch up. Folding it into the round we are
     * still in would put the next operation's data in a tracker holding this
     * one's.
     *
     * A sender that named no round is a daemon a grow added, which has not
     * learned this name's numbering yet. It joins whatever round we think is
     * current, which is the right answer for a joiner and cannot be a
     * straggler: it has no earlier operation of this name here to have
     * straggled from. Without this the joiner's contribution would open an
     * UNKNOWN tracker up here beside the real one, and neither would ever
     * converge.
     *
     * We may not know the number either, having joined late ourselves. Then
     * it stays UNKNOWN, and find_tracker() matches it to the round somebody
     * else has named here, or a name that comes later to the tracker it
     * opens. */
    if (PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == sig->generation) {
        sig->generation = prte_grpcomm_group_gen_next(sig);
    }

    /* Which child subtree it comes from. One from a daemon in none of them is
     * not ours to aggregate - we are not its parent - and is refused before
     * the lookup, because the lookup creates: a tracker built for it is one
     * nothing else will ever report to. Bootstrap contributions do not follow
     * the tree - see below. */
    slot = PRTE_GRPCOMM_FROM_SELF;
    if (solo_call(sig)) {
        slot = PRTE_GRPCOMM_FROM_ANY;
    } else if (sender->rank != PRTE_PROC_MY_NAME->rank) {
        slot = prte_rml_get_subtree_index(sender->rank);
        if (0 > slot) {
            PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
            PMIX_RELEASE(sig);
            return;
        }
    }

    /* check for the tracker and create it if not found */
    if (NULL == (coll = get_tracker(sig, slot, true))) {
        bool all;

        /* a job of it having ended is no error: the daemon this came from
         * holds the operation, and asks for its end when it is told */
        if (!group_job_ended(sig, &all)) {
            PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        }
        PMIX_RELEASE(sig);
        return;
    }

    /* the same ID, other members - see members_conflict() */
    if (members_conflict(coll, sig)) {
        if (coll->converged) {
            /* too late to fail the operation: the participants behind
             * this contribution are answered by the release, which
             * compares the members it names with theirs */
            pmix_output_verbose(1, prte_grpcomm_globals.output,
                                "%s grpcomm:group \"%s\" contribution naming other "
                                "members arrived after the operation converged - dropped",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sig->groupID);
            PMIX_RELEASE(sig);
            return;
        }
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group \"%s\" contributions name different members "
                            "- the operation fails for all of them",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sig->groupID);
        rc = add_conflict(coll, sig);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
        }
    }

    /* Account for this contribution by *which* child subtree it came from
     * rather than simply counting it, and drop it whole if that subtree has
     * already been heard from. This has to happen before anything is merged
     * into the tracker: the group-info and endpoint accumulation below appends
     * with no key de-duplication, so a contribution counted twice is also a
     * payload duplicated twice.
     *
     * Bootstrap contributions are exempt - they are sent straight to the
     * controller from arbitrary daemons rather than up the routing tree, so a
     * subtree index is meaningless for them and they keep the leader/follower
     * counters. */
    if (!coll->bootstrap && from_reported(coll, slot)) {
        PMIX_RELEASE(sig);
        return;
    }

    // unpack the local collective status
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &st, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(sig);
        return;
    }
    /* any other failure takes the place of a lost member, which a
     * fault-tolerant construct goes on without */
    if (PMIX_SUCCESS != st &&
        (PMIX_SUCCESS == coll->status || PMIX_ERR_LOST_CONNECTION == coll->status)) {
        coll->status = st;
    }

    // unpack any timeout directive
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &timeout, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(sig);
        return;
    }
    if (coll->timeout < timeout) {
        coll->timeout = timeout;
    }
    /* A group op has never been bounded in time: the timeout directive is
     * collected and relayed but nothing ever armed it, so an op that can no
     * longer converge hangs its participants indefinitely. Arm it here, on the
     * controller, which is the one daemon every rollup reaches. Only when a
     * participant actually asked for a timeout - with no directive there is no
     * deadline to impose, and the behavior is exactly as before. */
    if (PRTE_PROC_IS_MASTER && !coll->tev_active && 0 < coll->timeout) {
        prte_event_evtimer_set(prte_event_base, &coll->tev, group_timeout, coll);
        tv.tv_sec = coll->timeout;
        tv.tv_usec = 0;
        coll->tev_active = true;
        PMIX_POST_OBJECT(coll);
        prte_event_evtimer_add(&coll->tev, &tv);
    }

    /* a server ran out of time: the controller sets one deadline for all
     * of them - see "One deadline". Only once the timeout has been read, as
     * the request for it carries that to the controller */
    if (PMIX_ERR_TIMEOUT == st) {
        note_timed_out(coll);
    }

    if (PMIX_GROUP_CONSTRUCT == sig->op) {
        /* unpack the number of group infos */
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &ngrpinfo, &cnt, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(sig);
            return;
        }
        if (!prte_pmix_count_fits_type(buffer, ngrpinfo, PMIX_INFO)) {
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(sig);
            return;
        }
        if (0 < ngrpinfo) {
            PMIX_INFO_CREATE(grpinfo, ngrpinfo);
            cnt = ngrpinfo;
            rc = PMIx_Data_unpack(NULL, buffer, grpinfo, &cnt, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_INFO_FREE(grpinfo, ngrpinfo);
                PMIX_RELEASE(sig);
                return;
            }
            for (n=0; n < ngrpinfo; n++) {
                rc = PMIx_Info_list_xfer(sig->follower ? coll->added_grpinfo : coll->grpinfo,
                                         &grpinfo[n]);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                }
            }
            PMIX_INFO_FREE(grpinfo, ngrpinfo);
        }

        /* unpack the number of endpoints */
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &nendpts, &cnt, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            if (NULL != grpinfo) {
                PMIX_INFO_FREE(grpinfo, ngrpinfo);
            }
            PMIX_RELEASE(sig);
            return;
        }
        if (!prte_pmix_count_fits_type(buffer, nendpts, PMIX_INFO)) {
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            if (NULL != grpinfo) {
                PMIX_INFO_FREE(grpinfo, ngrpinfo);
            }
            PMIX_RELEASE(sig);
            return;
        }
        if (0 < nendpts) {
            PMIX_INFO_CREATE(endpts, nendpts);
            cnt = nendpts;
            rc = PMIx_Data_unpack(NULL, buffer, endpts, &cnt, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                if (NULL != grpinfo) {
                    PMIX_INFO_FREE(grpinfo, ngrpinfo);
                }
                PMIX_INFO_FREE(endpts, nendpts);
                PMIX_RELEASE(sig);
                return;
            }
            for (n=0; n < nendpts; n++) {
                rc = PMIx_Info_list_xfer(sig->follower ? coll->added_endpts : coll->endpts,
                                         &endpts[n]);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                }
            }
            PMIX_INFO_FREE(endpts, nendpts);
        }
    }

    /* who took part below - see pack_participants() */
    unpack_participants(buffer, coll, sig, &counts);

    /* track procs reported for collective */
    if (solo_call(sig) && !counts) {
        /* a leader or follower already counted, calling again: it must not
         * stand in for one that has not called */
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm group recv repeat bootstrap contribution - not counted",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
    } else if (0 < sig->bootstrap) {
        // this came from a bootstrap leader
        coll->nleaders_reported++;
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                             "%s grpcomm group recv leader nrep %d of %d",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) coll->nleaders_reported,
                             (int) coll->nleaders);
    } else if (sig->follower) {
        // came from an added member - a bootstrap counts them, and is not
        // known to be one until a leader has called
        coll->nfollowers_reported++;
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                             "%s grpcomm group recv follower nrep %d of %d",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) coll->nfollowers_reported,
                             (int) coll->nfollowers);
    } else {
        /* the contribution is in - now commit the per-slot accounting for it.
         * Doing it here rather than at the test above means a message that
         * failed to parse cannot leave a subtree counted with none of its
         * data merged. */
        if (0 > slot) {
            coll->self_reported = true;
        } else {
            pmix_bitmap_set_bit(&coll->reported_slots, slot);
        }
        coll->nreported++;
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                             "%s grpcomm group recv nexpected %d nrep %d",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) coll->nexpected,
                             (int) coll->nreported);
    }

    check_complete(coll);
    PMIX_RELEASE(sig);
}

/* Test whether this tracker's rollup is complete and, if so, answer it: the
 * controller broadcasts the release, everyone else rolls their aggregate up
 * to their parent. Factored out of grp_recv() because a contribution arriving
 * is no longer the only thing that can complete a collective - a fault can
 * lower the number of contributions we are waiting for, and the tracker has
 * to be re-tested against the new count with no message in hand.
 *
 * The completion test is ">=", not "==", precisely because nexpected can now
 * shrink underneath a tracker that has already counted more than it ends up
 * needing. The "converged" latch is what keeps that safe: without it a
 * straggler arriving after completion would drive a second release broadcast,
 * consuming another context id, or a second rollup to our parent.
 *
 * A bootstrap needs one more guard than that. Its two expected counts are not
 * known when the tracker is created - they are filled in from the first
 * *leader* to arrive, which is the only contribution that carries the leader
 * count (PMIX_GROUP_BOOTSTRAP) and the add-members that set nfollowers. A
 * tracker created by a follower therefore starts with both counts at zero, and
 * a ">=" test against zero is satisfied by that single follower: the operation
 * would converge on one contribution, before any leader has been heard from,
 * and answer with the empty membership it has assembled so far. nleaders is
 * the discriminator because a bootstrap always has at least one leader by
 * definition, whereas nfollowers is legitimately zero for a bootstrap with no
 * add-members.
 *
 * A construct that is not a bootstrap can have added members too. Its
 * contributions come up the tree and the added members' calls straight here,
 * in any order, so the controller needs both: the rollup, and a call from
 * every added member it is waiting for (find_added_due()). Until a call has
 * named the members, all there is to go on is that some added member called,
 * for a construct of either kind. Once it has run out of time it waits for
 * the rollup alone, and it is the added members it says did not call. */
static bool all_reported(prte_grpcomm_group_t *coll)
{
    if (coll->bootstrap) {
        return 0 < coll->nleaders && coll->nleaders_reported >= coll->nleaders &&
               coll->nfollowers_reported >= coll->nfollowers;
    }
    if (!coll->rollup ||
        !(coll->job_ended ? survivors_reported(coll) : coll->nreported >= coll->nexpected)) {
        return false;
    }
    return coll->expired || added_reported(coll);
}

/* On the controller: a PMIx server reports PMIX_ERR_LOST_CONNECTION when one
 * of its clients went before it called and the rest have all called. To a
 * construct that asked for PMIX_GROUP_FT_COLLECTIVE that is not a failure: it
 * is of the survivors. So note who was lost, for the final membership to leave
 * out, and go on. The survivors hear of the loss from the PMIx server that
 * saw it.
 *
 * A bootstrap has no list of members to leave anyone out of, and without the
 * participants from every such server we cannot say who was lost: both fail,
 * as does a construct that did not ask. */
static void settle_lost_members(prte_grpcomm_group_t *coll)
{
    pmix_status_t rc;

    if (PMIX_ERR_LOST_CONNECTION != coll->status || PMIX_GROUP_CONSTRUCT != coll->sig->op ||
        !coll->sig->ft_collective || coll->bootstrap || coll->punknown) {
        return;
    }
    rc = prte_grpcomm_lost_members(coll->sig->members, coll->sig->nmembers, coll->pblobs,
                                   coll->npblobs, &coll->lost, &coll->nlost);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    pmix_output_verbose(1, prte_grpcomm_globals.output,
                        "%s grpcomm:group \"%s\" going on without %d lost member(s)",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID,
                        (int) coll->nlost);
    coll->status = PMIX_SUCCESS;
}

static void check_complete(prte_grpcomm_group_t *coll)
{
    int rc;
    size_t m, ninfo, nfinal = 0, nnonpart = 0;
    pmix_proc_t *nonpart = NULL;
    pmix_proc_t *finalmembership = NULL;
    pmix_data_array_t darray;
    pmix_info_t *info = NULL;
    pmix_data_buffer_t *reply, *framed;

    /* an op we have already answered, or one an abort is tearing down, must
     * not be driven again */
    if (coll->converged || coll->aborting) {
        return;
    }

    /* see if everyone has reported */
    if (!all_reported(coll)) {
        return;
    }
    coll->converged = true;
    if (PRTE_PROC_IS_MASTER) {
        fold_added(coll);
        settle_lost_members(coll);
        if (!coll->bootstrap && !added_reported(coll) && PMIX_SUCCESS == coll->status) {
            /* the time ran out on them */
            coll->status = PMIX_ERR_TIMEOUT;
        }
    }
    /* contributions that named different members fail it - set again here,
     * since a recovery restart clears the status the conflict set */
    if (coll->conflict && PMIX_SUCCESS == coll->status) {
        coll->status = PMIX_ERR_BAD_PARAM;
    }
    /* the collective resolved, so the guard timer has done its job */
    if (coll->tev_active) {
        prte_event_del(&coll->tev);
        coll->tev_active = false;
    }

    if (PRTE_PROC_IS_MASTER) {
        number_round(coll);
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                             "%s grpcomm group HNP reports complete for %s gen %u",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID,
                             (unsigned) coll->sig->generation);

        /* the allgather is complete - send the xcast */
        if (coll->conflict) {
            /* no group is formed, so there is nothing more to decide */
            goto answer;
        }
        /* A destruct must name the group's own members. The PMIx server
         * that holds a record of the group hands us its recorded members,
         * whatever its client named; one with no record of it - a node on
         * which the group has no member - hands us the caller's list, and
         * a destruct of that would end the group everywhere for procs that
         * never asked. */
        if (PMIX_GROUP_DESTRUCT == coll->sig->op && PMIX_SUCCESS == coll->status &&
            prte_grpcomm_group_members_differ(coll->sig->groupID, coll->sig->members,
                                              coll->sig->nmembers)) {
            pmix_output_verbose(1, prte_grpcomm_globals.output,
                                "%s grpcomm:group destruct of \"%s\" refused - it does not "
                                "name the group's members",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID);
            coll->status = PMIX_ERR_NOT_A_MEMBER;
            goto answer;
        }
        if (PMIX_GROUP_CONSTRUCT == coll->sig->op) {
            /* An ID that names a job, or a group still in use, is refused
             * to every participant. Formed again, a group would take over
             * the old one's record wherever both have members - the PMIx
             * servers', and ours - and a group named as a namespace would
             * stand in for that job's procs */
            if (prte_grpcomm_group_id_taken(coll->sig->groupID)) {
                pmix_output_verbose(1, prte_grpcomm_globals.output,
                                    "%s grpcomm:group \"%s\" refused - the ID is a job's "
                                    "namespace or a group still in use",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), coll->sig->groupID);
                coll->status = PMIX_ERR_EXISTS;
                goto answer;
            }
            /* Decide what a construct that lost a member should do. This
             * is the one place with the whole picture, it runs exactly
             * once, and unlike the fault handler it also covers an
             * operation the controller held no tracker for when the
             * failure landed. */
            if (group_lost_member(coll)) {
#if PRTE_PMIX_HAVE_GROUP_FT
                if (!coll->sig->ft_collective) {
                    coll->status = PMIX_GROUP_CONSTRUCT_ABORT;
                    goto answer;
                }
                collect_departed(coll);
                pmix_output_verbose(1, prte_grpcomm_globals.output,
                                    "%s grpcomm:group \"%s\" completing on the "
                                    "survivors - %d member(s) lost",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    coll->sig->groupID, (int) coll->ndeparted);
#else
                /* built against a PMIx with no notion of a fault-tolerant
                 * group collective, so there is no way to have asked for
                 * one - the loss of a member ends the construct */
                coll->status = PMIX_GROUP_CONSTRUCT_ABORT;
                goto answer;
#endif
            }
            /* if we were asked to provide a context id, do so. This runs
             * only on the master (see the guard above), which is what
             * prte_grpcomm_assign_context_id() requires - it is shared with
             * the job-control path an invited group's leader uses, so that
             * the two cannot hand out the same number */
            if (coll->sig->assignID) {
                if (PRTE_SUCCESS == prte_grpcomm_assign_context_id(&coll->sig->ctxid)) {
                    coll->sig->ctxid_assigned = true;
                }
            }

            // construct the final membership: the members and then the
            // added members, each proc once, a WILDCARD rank kept on the
            // entry it matched - indexed, as a bootstrap's membership is as
            // long as its job
            nfinal = 0;
            finalmembership = NULL;
            if (0 < coll->sig->nmembers + coll->sig->naddmembers) {
                prte_grpcomm_procidx_t *fidx = PMIX_NEW(prte_grpcomm_procidx_t);
                const pmix_proc_t *src;
                size_t f, total = coll->sig->nmembers + coll->sig->naddmembers;

                PMIX_PROC_CREATE(finalmembership, total);
                if (NULL == fidx || NULL == finalmembership) {
                    if (NULL != fidx) {
                        PMIX_RELEASE(fidx);
                    }
                    if (NULL != finalmembership) {
                        PMIX_PROC_FREE(finalmembership, total);
                    }
                    coll->status = PMIX_ERR_NOMEM;
                    goto answer;
                }
                for (m = 0; m < total; m++) {
                    src = (m < coll->sig->nmembers) ? &coll->sig->members[m]
                                                     : &coll->sig->addmembers[m - coll->sig->nmembers];
                    if (member_is_departed(coll, src)) {
                        continue;
                    }
                    f = prte_grpcomm_procidx_find(fidx, src);
                    if (0 < f) {
                        if (PMIX_RANK_WILDCARD == src->rank) {
                            finalmembership[f - 1].rank = PMIX_RANK_WILDCARD;
                            prte_grpcomm_procidx_widen(fidx, &finalmembership[f - 1], f - 1);
                        }
                        continue;
                    }
                    memcpy(&finalmembership[nfinal], src, sizeof(pmix_proc_t));
                    if (PMIX_SUCCESS != prte_grpcomm_procidx_add(fidx, src)) {
                        PMIX_RELEASE(fidx);
                        PMIX_PROC_FREE(finalmembership, total);
                        coll->status = PMIX_ERR_NOMEM;
                        goto answer;
                    }
                    ++nfinal;
                }
                PMIX_RELEASE(fidx);
                if (0 == nfinal) {
                    PMIX_PROC_FREE(finalmembership, total);
                    finalmembership = NULL;
                }
                /* the array is larger than what it holds: PMIX_PROC_FREE
                 * needs only the pointer, so nfinal is what is passed on */
            }

            /* The membership stays in the order the participants gave it:
             * the union above keeps each proc where it was first seen, so
             * callers that all pass the same array get it back as they
             * passed it. It is not sorted - every member receives this one
             * array in the release, so they agree on its order without
             * that, and trackers are keyed by group ID rather than by
             * membership. */

            /* a group of nobody is not a group - if the failure took every
             * member, there is nothing left to construct */
            if (0 == nfinal) {
                coll->status = PMIX_GROUP_CONSTRUCT_ABORT;
                goto answer;
            }
        }

answer:
        /* run out of time: say who never took part, if every daemon told us
         * who did - see report_nonparticipants() */
        if (PMIX_ERR_TIMEOUT == coll->status) {
            report_nonparticipants(coll, &nonpart, &nnonpart);
        }

        // CONSTRUCT THE RELEASE MESSAGE
        PMIX_DATA_BUFFER_CREATE(reply);

        /* pack the signature */
        /* pack_signature answers in PRTE codes - log it through the
         * decoder that knows them */
        rc = pack_signature(reply, coll->sig);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            /* the abort below puts this on the wire as a PMIx status */
            rc = prte_pmix_convert_rc(rc);
            goto failed;
        }
        /* pack the status */
        rc = PMIx_Data_pack(NULL, reply, &coll->status, 1, PMIX_STATUS);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            goto failed;
        }
        /* a construct's release names the members that never took part,
         * first, so a daemon reads them whatever the outcome */
        if (PMIX_GROUP_CONSTRUCT == coll->sig->op) {
            rc = pack_nonparticipants(reply, nonpart, nnonpart);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                goto failed;
            }
        }

        if (PMIX_GROUP_CONSTRUCT == coll->sig->op) {
            // pack the final membership
            rc = PMIx_Data_pack(NULL, reply, &nfinal, 1, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                goto failed;
            }
            if (0 < nfinal) {
                rc = PMIx_Data_pack(NULL, reply, finalmembership, nfinal, PMIX_PROC);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(reply);
                    goto failed;
                }
            }

            /* pack the members lost to a failed daemon, so each daemon can
             * tell its own clients who is missing from the membership */
            rc = PMIx_Data_pack(NULL, reply, &coll->ndeparted, 1, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                goto failed;
            }
            if (0 < coll->ndeparted) {
                rc = PMIx_Data_pack(NULL, reply, coll->departed,
                                    coll->ndeparted, PMIX_PROC);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(reply);
                    goto failed;
                }
            }

            // pack any group info
            convert_info_list(coll->grpinfo, &darray, &info, &ninfo);
            rc = PMIx_Data_pack(NULL, reply, &ninfo, 1, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                goto failed;
            }
            if (0 < ninfo) {
               rc = PMIx_Data_pack(NULL, reply, info, ninfo, PMIX_INFO);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(reply);
                    PMIX_DATA_ARRAY_DESTRUCT(&darray);
                    goto failed;
                }
            }
            PMIX_DATA_ARRAY_DESTRUCT(&darray);

            // pack any endpts
            convert_info_list(coll->endpts, &darray, &info, &ninfo);
            rc = PMIx_Data_pack(NULL, reply, &ninfo, 1, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                goto failed;
            }
            if (0 < ninfo) {
                rc = PMIx_Data_pack(NULL, reply, info, ninfo, PMIX_INFO);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(reply);
                    PMIX_DATA_ARRAY_DESTRUCT(&darray);
                    goto failed;
                }
            }
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
        }

        /* send the release via xcast - it copies the payload, so the
         * buffer is still ours to free */
        (void) prte_grpcomm_release_bcast(PRTE_RML_TAG_GROUP_RELEASE, reply);
        PMIX_DATA_BUFFER_RELEASE(reply);
        /* what the controller holds of the DVM's groups - here, as the
         * release leaves, not when the master processes its own copy: see
         * prte_grpcomm_globals.live_groups. A destruct ends the group
         * whatever it reports, as it does on each daemon - unless it was
         * refused, which ends nothing (destruct_refused()) */
        if (PMIX_GROUP_CONSTRUCT == coll->sig->op && PMIX_SUCCESS == coll->status) {
            prte_grpcomm_group_formed(coll->sig->groupID, finalmembership, nfinal);
        } else if (PMIX_GROUP_DESTRUCT == coll->sig->op && !destruct_refused(coll->status)) {
            prte_grpcomm_group_ended(coll->sig->groupID);
        }
        if (NULL != finalmembership) {
            PMIX_PROC_FREE(finalmembership, nfinal);
        }
        free(nonpart);
        return;

failed:
        /* We could not build the release. "converged" is already latched, so
         * nothing will drive this tracker again, and on the controller there
         * is no recovery either - the restart deliberately skips a converged
         * tracker here because its release is supposed to be on the wire. So
         * a bare return leaves every participant in the DVM blocked in
         * PMIx_Group_construct forever. Fail them instead: the abort carries
         * only the signature and a status, which is far the smallest message
         * we could still manage to build, and it drives each daemon's release
         * path to complete its own clients and retire the tracker. */
        PMIX_PROC_FREE(finalmembership, nfinal);
        free(nonpart);
        abort_group_op(coll, (PMIX_SUCCESS == rc) ? PMIX_ERROR : rc);
        return;

    } else {
        PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                             "%s grpcomm allgather rollup complete - sending to %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_NAME_PRINT(PRTE_PROC_MY_PARENT)));

        // setup to relay our rollup results
        PMIX_DATA_BUFFER_CREATE(reply);

        /* pack the signature */
        /* pack_signature answers in PRTE codes - see the note above */
        rc = pack_signature(reply, coll->sig);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }

        // pack the local collective status
        rc = PMIx_Data_pack(NULL, reply, &coll->status, 1, PMIX_STATUS);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }

        // pack any timeout directive
        rc = PMIx_Data_pack(NULL, reply, &coll->timeout, 1, PMIX_INT);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }

        if (PMIX_GROUP_CONSTRUCT == coll->sig->op) {
            // pack any group info
            convert_info_list(coll->grpinfo, &darray, &info, &ninfo);
            rc = PMIx_Data_pack(NULL, reply, &ninfo, 1, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                return;
            }
            if (0 < ninfo) {
                rc = PMIx_Data_pack(NULL, reply, info, ninfo, PMIX_INFO);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(reply);
                    PMIX_DATA_ARRAY_DESTRUCT(&darray);
                    return;
                }
            }
            PMIX_DATA_ARRAY_DESTRUCT(&darray);

            // pack any endpts
            convert_info_list(coll->endpts, &darray, &info, &ninfo);
            rc = PMIx_Data_pack(NULL, reply, &ninfo, 1, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(reply);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
                return;
            }
            if (0 < ninfo) {
                rc = PMIx_Data_pack(NULL, reply, info, ninfo, PMIX_INFO);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DATA_BUFFER_RELEASE(reply);
                    PMIX_DATA_ARRAY_DESTRUCT(&darray);
                    return;
                }
            }
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
        }

        /* who took part in our subtree, carried up unopened */
        rc = pack_participants(reply, !coll->punknown, coll->pblobs, coll->npblobs);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }

        /* stamp our aggregate with the epoch it belongs to, so a parent
         * that has already recovered past it can tell it is stale */
        PMIX_DATA_BUFFER_CREATE(framed);
        rc = pack_epoch_frame(framed, reply);
        PMIX_DATA_BUFFER_RELEASE(reply);
        if (PRTE_SUCCESS != rc) {
            PMIX_DATA_BUFFER_RELEASE(framed);
            return;
        }

        /* send the info to our parent */
        PRTE_RML_SEND(rc, PRTE_PROC_MY_PARENT->rank, framed,
                      PRTE_RML_TAG_GROUP);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(framed);
            return;
        }
    }
}

static void relcb(void *cbdata)
{
    prte_pmix_grp_caddy_t *cd = (prte_pmix_grp_caddy_t*)cbdata;
    PMIX_RELEASE(cd);
}

/* Carrier for the second half of grp_release.
 *
 * A construct's resources are registered with our local PMIx server BEFORE
 * we tell our local clients the construct completed, so that anything asking
 * that server about the group finds it already there.  That ordering used to
 * be enforced by waiting on the registration, but we must not wait here:
 * grp_release runs on the progress thread, and prte_event_base
 * has no thread of its own (event.c: "PRTE tools block in their own loop over
 * the event base"), so parking it makes the daemon deaf - no RML, no IOF, no
 * other job's state transitions - for the duration of the registration.  That
 * is not a once-per-job teardown cost either: this path runs on every daemon
 * for every group construct, so a session-heavy job pays it repeatedly.
 *
 * The ordering is therefore expressed as a continuation: the caddy carries
 * everything the remainder of grp_release needs, and the registration's
 * completion callback hands it back to our progress thread.
 */
typedef struct {
    pmix_object_t super;
    prte_event_t ev;
    prte_grpcomm_group_signature_t *sig;
    pmix_status_t st;
    void *nlist;
    pmix_info_t *info;
    size_t ninfo;
    pmix_proc_t *finalmembership;
    size_t nfinal;
    pmix_proc_t *departed;
    size_t ndeparted;
    pmix_info_t *grpinfo;
    size_t ngrpinfo;
    pmix_info_t *endpts;
    size_t nendpts;
    /* nlist names the members that never took part, so the participants
     * are given it whatever the outcome */
    bool nonpart;
} prte_grpcomm_release_caddy_t;

static void rlcon(prte_grpcomm_release_caddy_t *p)
{
    p->sig = NULL;
    p->st = PMIX_SUCCESS;
    p->nlist = NULL;
    p->info = NULL;
    p->ninfo = 0;
    p->finalmembership = NULL;
    p->departed = NULL;
    p->ndeparted = 0;
    p->nfinal = 0;
    p->grpinfo = NULL;
    p->ngrpinfo = 0;
    p->endpts = NULL;
    p->nendpts = 0;
    p->nonpart = false;
}
static void rldes(prte_grpcomm_release_caddy_t *p)
{
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (NULL != p->grpinfo) {
        PMIX_INFO_FREE(p->grpinfo, p->ngrpinfo);
    }
    if (NULL != p->endpts) {
        PMIX_INFO_FREE(p->endpts, p->nendpts);
    }
    if (NULL != p->finalmembership) {
        PMIX_PROC_FREE(p->finalmembership, p->nfinal);
    }
    if (NULL != p->departed) {
        PMIX_PROC_FREE(p->departed, p->ndeparted);
    }
    if (NULL != p->nlist) {
        PMIX_INFO_LIST_RELEASE(p->nlist);
    }
    if (NULL != p->sig) {
        PMIX_RELEASE(p->sig);
    }
}
static PMIX_CLASS_INSTANCE(prte_grpcomm_release_caddy_t, pmix_object_t,
                           rlcon, rldes);

static void grp_release_complete(prte_grpcomm_release_caddy_t *cd);

/* Resumption point for the continuation - runs on the PRRTE progress
 * thread, where every object the completion touches belongs. */
static void grp_release_resume(int fd, short args, void *cbdata)
{
    prte_grpcomm_release_caddy_t *cd = (prte_grpcomm_release_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    PMIX_ACQUIRE_OBJECT(cd);
    grp_release_complete(cd);
}

/* Completion of the resource registration.  Runs on the PMIx progress
 * thread, so it does nothing but record the status and hand the caddy
 * back to ours. */
static void grp_release_regcbfunc(pmix_status_t status, void *cbdata)
{
    prte_grpcomm_release_caddy_t *cd = (prte_grpcomm_release_caddy_t *) cbdata;

    /* a group whose resources did not make it into our server is not a
     * group our local clients can use - report the failure rather than
     * handing them one whose endpoint lookups will quietly come up empty */
    if (PMIX_SUCCESS != status) {
        cd->st = status;
    }
    PRTE_PMIX_THREADSHIFT(cd, prte_event_base, grp_release_resume);
}

/* ------------------------------------------------------------------ *
 * Telling one operation over a (groupID, op) from the next.
 *
 * Nothing about a contribution says which operation of a reused name it
 * belongs to. In the ordinary flow that costs nothing, because a daemon
 * converges only once everything it expects has arrived and so nothing *can*
 * arrive afterwards. But abort_group_op() ends an operation early - on a
 * PMIX_TIMEOUT, and on a participant lost with a failed daemon - and a
 * contribution still climbing the tree then reaches a daemon whose tracker
 * the release already retired.
 *
 * This used to be a boolean memo of released operations, dropped again by
 * group_op_forget() when a local client started another of the same name.
 * The fence declined to copy that scheme, and gave the reason (see the
 * commentary in grpcomm_fence.c): a daemon relaying for its subtree has no
 * local client to do the forgetting, so the entry stays for ever and the
 * next legitimate contribution is dropped - a hang in place of a wrong
 * answer. A group rollup has exactly such daemons; get_tracker() says so in
 * its own comment on testing whether this daemon is among the participants.
 * On one of those, a second PMIx_Group_construct over a name already used
 * once had every contribution discarded. So this counts releases, as the
 * fence's does, and the number rides the wire in the signature.
 * ------------------------------------------------------------------ */

static prte_grpcomm_group_memo_t *group_gen_find(prte_grpcomm_group_signature_t *sig)
{
    prte_grpcomm_group_memo_t *memo;

    PMIX_LIST_FOREACH(memo, &prte_grpcomm_globals.completed_group_ops,
                      prte_grpcomm_group_memo_t) {
        if (sig->op == memo->op && 0 == strcmp(sig->groupID, memo->groupID)) {
            return memo;
        }
    }
    return NULL;
}

uint32_t prte_grpcomm_group_gen_baseline(void)
{
    /* A daemon added to a running DVM cannot claim round 0: every daemon that
     * has been present has released more of these than it has, and would
     * drop a 0 as ancient. It says it does not know instead, which a
     * receiver takes into whatever round is current - safe precisely because
     * a joiner has no earlier operation of this name to have straggled from,
     * so its first contribution cannot be one.
     *
     * "Joined late" is a property of the daemon, not of either collective,
     * and is recorded once from the first wireup. The accessor is named for
     * the fence because that is where the question was first asked; this
     * reads the same flag rather than keeping a second copy of it. */
    if (prte_grpcomm_globals.joined_late) {
        return PRTE_GRPCOMM_GROUP_GEN_UNKNOWN;
    }
    /* Nor can one that has dropped a count to make room for another - see
     * prte_grpcomm_group_gen_record(). The name may be one it dropped. */
    if (0 < prte_grpcomm_globals.group_gen_floor) {
        return PRTE_GRPCOMM_GROUP_GEN_UNKNOWN;
    }
    /* ...and a daemon that has been here since the start says 0, which is
     * what bootstraps the counter. Without this nothing ever establishes a
     * first round, every contribution is stamped UNKNOWN for ever, and the
     * whole mechanism is inert. */
    return 0;
}

uint32_t prte_grpcomm_group_gen_next(prte_grpcomm_group_signature_t *sig)
{
    prte_grpcomm_group_memo_t *memo = group_gen_find(sig);

    if (NULL == memo) {
        return prte_grpcomm_group_gen_baseline();
    }
    return memo->next_generation;
}

bool prte_grpcomm_group_gen_is_stale(prte_grpcomm_group_signature_t *sig, uint32_t gen)
{
    uint32_t next;

    /* a contribution that names no round makes no claim to be from an old
     * one either - see the UNKNOWN commentary above */
    if (PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == gen) {
        return false;
    }
    next = prte_grpcomm_group_gen_next(sig);
    if (PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == next) {
        return false;
    }
    return (gen < next);
}

void prte_grpcomm_group_gen_record(prte_grpcomm_group_signature_t *sig, uint32_t gen)
{
    prte_grpcomm_group_memo_t *memo;

    if (PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == gen) {
        return;
    }

    memo = group_gen_find(sig);
    if (NULL != memo) {
        /* Adopt rather than increment. A daemon grown into the DVM after k
         * operations of this name have run has counted none of them, and
         * incrementing would leave it one behind for ever; taking the
         * released generation from the wire puts it in step after its first
         * one instead. The test is written so a release that arrives out of
         * order cannot walk the counter backwards. */
        if (memo->next_generation < gen + 1) {
            memo->next_generation = gen + 1;
        }
        /* the list is in order of last use, so that a name still being used
         * is not the next one dropped */
        pmix_list_remove_item(&prte_grpcomm_globals.completed_group_ops, &memo->super);
        pmix_list_append(&prte_grpcomm_globals.completed_group_ops, &memo->super);
        return;
    }

    /* Bounded, because nothing says when a name is finished with: any later
     * job may use it again. So one dropped here may be in use, even with an
     * operation under way, and must not then be taken for a new name and
     * numbered from 0 - the daemons that contributed before it was dropped
     * named another round. Keep the highest count dropped instead: once there
     * is one, a name with no entry gets no number from us
     * (prte_grpcomm_group_gen_baseline()), which joins the round others have
     * named, and the controller numbers a round nobody has
     * (number_round()). What is lost is only that the first operation of such
     * a name cannot tell a straggler of an earlier one. */
    while (PRTE_GRPCOMM_GROUP_MEMO_MAX <=
           pmix_list_get_size(&prte_grpcomm_globals.completed_group_ops)) {
        memo = (prte_grpcomm_group_memo_t *)
            pmix_list_remove_first(&prte_grpcomm_globals.completed_group_ops);
        /* answers NULL for an empty list, and the loop bound above is the
         * only thing that says this one is not - screen it rather than hand
         * a NULL to the reference count */
        if (NULL == memo) {
            break;
        }
        if (prte_grpcomm_globals.group_gen_floor < memo->next_generation) {
            prte_grpcomm_globals.group_gen_floor = memo->next_generation;
        }
        PMIX_RELEASE(memo);
    }

    memo = PMIX_NEW(prte_grpcomm_group_memo_t);
    if (NULL == memo) {
        return;
    }
    memo->groupID = strdup(sig->groupID);
    if (NULL == memo->groupID) {
        PMIX_RELEASE(memo);
        return;
    }
    memo->op = sig->op;
    memo->next_generation = gen + 1;
    pmix_list_append(&prte_grpcomm_globals.completed_group_ops, &memo->super);
}

static void find_delete_tracker(prte_grpcomm_group_signature_t *sig)
{
    prte_grpcomm_group_t *coll;

    /* Note the round we are retiring before the tracker goes, so a
     * contribution that outlived it can be recognized as stale. This runs on
     * every daemon the release reaches, tracker or not: one that merely
     * relayed for a subtree this time may relay for it again next time, and
     * needs the count to tell the two apart. */
    prte_grpcomm_group_gen_record(sig, sig->generation);

    PMIX_LIST_FOREACH(coll, &prte_grpcomm_globals.group_ops, prte_grpcomm_group_t) {
        // must match groupID, operation AND generation - the same key
        // get_tracker uses. A groupID alone does not identify a tracker: a
        // construct and a destruct of the same group are distinct
        // operations, and matching on the name alone lets one operation's
        // release delete the other's tracker. The generation is here for the
        // same reason one round of a reused name must not be mistaken for
        // the next; the caller has already adopted a real number onto an
        // UNKNOWN tracker by the time we run, so there is exactly one
        // tracker this can match.
        if (0 == strcmp(sig->groupID, coll->sig->groupID) &&
            sig->op == coll->sig->op &&
            sig->generation == coll->sig->generation) {
            pmix_list_remove_item(&prte_grpcomm_globals.group_ops, &coll->super);
            PMIX_RELEASE(coll);
            return;
        }
    }
}

static void grp_release_process(pmix_data_buffer_t *buffer);

/* Fault injection: carry a release across the delay timer. The buffer is a
 * copy - the one the RML handed us goes back when that callback returns. */
typedef struct {
    prte_event_t ev;
    pmix_data_buffer_t *buf;
} group_release_delay_caddy_t;

static void group_release_delay_fire(int sd, short args, void *cbdata)
{
    group_release_delay_caddy_t *dc = (group_release_delay_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                         "%s grpcomm:group processing the held-back release",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
    grp_release_process(dc->buf);
    PMIX_DATA_BUFFER_RELEASE(dc->buf);
    free(dc);
}

static bool group_release_should_delay(void)
{
    if (0 >= prte_grpcomm_globals.group_release_delay_ms) {
        return false;
    }
    if (0 > prte_grpcomm_globals.group_release_delay_vpid) {
        return true;
    }
    return ((pmix_rank_t) prte_grpcomm_globals.group_release_delay_vpid
            == PRTE_PROC_MY_NAME->rank);
}

void prte_grpcomm_grp_release(int status, pmix_proc_t *sender,
                                     pmix_data_buffer_t *buffer,
                                     prte_rml_tag_t tag, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(status, tag, cbdata);

    if (!prte_grpcomm_from_broadcast(sender)) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group release sent by %s, not broadcast - ignored",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender));
        return;
    }

    if (group_release_should_delay()) {
        /* Hold our own processing back while our children get theirs on time
         * - xcast forwarded to them before handing this up, so they are
         * already going. Their clients will start the next operation of this
         * group ID and their contributions will arrive here while this
         * daemon still has the previous one open. That is the window the
         * boolean memo answered "already released" to, and it is otherwise
         * microseconds wide. */
        group_release_delay_caddy_t *dc;
        struct timeval tv;
        pmix_status_t prc;

        dc = (group_release_delay_caddy_t *) calloc(1, sizeof(*dc));
        if (NULL == dc) {
            grp_release_process(buffer);
            return;
        }
        PMIX_DATA_BUFFER_CREATE(dc->buf);
        prc = PMIx_Data_copy_payload(dc->buf, buffer);
        if (PMIX_SUCCESS != prc) {
            PMIX_ERROR_LOG(prc);
            PMIX_DATA_BUFFER_RELEASE(dc->buf);
            free(dc);
            grp_release_process(buffer);
            return;
        }
        PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                             "%s grpcomm:group holding its release back %d ms",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             prte_grpcomm_globals.group_release_delay_ms));
        tv.tv_sec = prte_grpcomm_globals.group_release_delay_ms / 1000;
        tv.tv_usec = (prte_grpcomm_globals.group_release_delay_ms % 1000) * 1000;
        prte_event_evtimer_set(prte_event_base, &dc->ev,
                               group_release_delay_fire, dc);
        PMIX_POST_OBJECT(dc);
        prte_event_evtimer_add(&dc->ev, &tv);
        return;
    }
    grp_release_process(buffer);
}

static void grp_release_process(pmix_data_buffer_t *buffer)
{
    prte_grpcomm_group_t *coll;
    prte_grpcomm_grp_pending_t *pnd, *pnext;
    prte_grpcomm_group_signature_t *sig = NULL;
    prte_grpcomm_release_caddy_t *cd;
    int32_t cnt;
    pmix_status_t rc = PMIX_SUCCESS, st = PMIX_SUCCESS;
    size_t n;
    pmix_data_array_t darray;
    prte_pmix_server_pset_t *pset;
    void *ilist;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s group release recvd",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    // unpack the signature
    rc = unpack_signature(buffer, &sig);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        return;
    }

    // unpack the status
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &st, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        st = rc;
    }

    /* if this was a destruct operation, then there is nothing
     * further to unpack */
    if (PMIX_GROUP_DESTRUCT == sig->op) {
        bool other;

        /* check for the tracker - okay if not found, it just
         * means that we had no local participants */
        coll = released_tracker(sig);
        /* find this group ID on our list of groups - a refused destruct
         * leaves it there */
        if (!destruct_refused(st)) {
            PMIX_LIST_FOREACH(pset, &prte_pmix_server_globals.groups, prte_pmix_server_pset_t)
            {
                if (0 == strcmp(pset->name, sig->groupID)) {
                    pmix_list_remove_item(&prte_pmix_server_globals.groups, &pset->super);
                    PMIX_RELEASE(pset);
                    break;
                }
            }
        }
        if (NULL != coll) {
            /* return to the local procs in the collective - every up-call
             * this tracker absorbed is owed its own completion. Ours named
             * other members than the operation released, if the tracker
             * here was opened by a call of ours that never reached it in
             * time: that is not our destruct - see members_conflict() */
            other = members_conflict(coll, sig);
            PMIX_LIST_FOREACH_SAFE(pnd, pnext, &coll->pending,
                                   prte_grpcomm_grp_pending_t) {
                pmix_list_remove_item(&coll->pending, &pnd->super);
                pnd->cbfunc((PMIX_SUCCESS == st && (other || pnd->conflict)) ? PMIX_ERR_BAD_PARAM
                                                                            : st,
                            NULL, 0, pnd->cbdata, NULL, NULL);
                PMIX_RELEASE(pnd);
            }
        }
        // remove the tracker, if found
        find_delete_tracker(sig);
        PMIX_RELEASE(sig);
        return;
    }

    // setup to cache info
    ilist = PMIx_Info_list_start();

    /* everything from here on has to survive the registration of the
     * group's resources with our local PMIx server, which we are not
     * allowed to wait for - hand it to the continuation caddy, which
     * takes over ownership of the signature as well */
    cd = PMIX_NEW(prte_grpcomm_release_caddy_t);
    cd->sig = sig;
    cd->st = st;
    cd->nlist = PMIx_Info_list_start();

    /* the members that never took part - read whatever the outcome, and
     * handed to our participants with it */
    {
        size_t nnp = 0;
        pmix_proc_t *np = NULL;

        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &nnp, &cnt, PMIX_SIZE);
        if (PMIX_SUCCESS == rc && 0 < nnp) {
            if (!prte_pmix_count_fits_type(buffer, nnp, PMIX_PROC)) {
                rc = PMIX_ERR_BAD_PARAM;
            } else {
                PMIX_PROC_CREATE(np, nnp);
                cnt = (int32_t) nnp;
                rc = (NULL == np) ? PMIX_ERR_NOMEM
                                  : PMIx_Data_unpack(NULL, buffer, np, &cnt, PMIX_PROC);
            }
            if (PMIX_SUCCESS == rc) {
                darray.type = PMIX_PROC;
                darray.array = np;
                darray.size = nnp;
                PMIX_INFO_LIST_ADD(rc, cd->nlist, PMIX_COLLECTIVE_NONPARTICIPANTS, &darray,
                                   PMIX_DATA_ARRAY);
                cd->nonpart = (PMIX_SUCCESS == rc);
            }
            if (NULL != np) {
                PMIX_PROC_FREE(np, nnp);
            }
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            if (PMIX_SUCCESS == cd->st) {
                cd->st = rc;
            }
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
    }

    // must be a construct operation - continue unpacking
    if (PMIX_SUCCESS != cd->st) {
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }

    if (sig->ctxid_assigned) {
        PMIX_INFO_LIST_ADD(rc, ilist, PMIX_GROUP_CONTEXT_ID, &sig->ctxid, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
        PMIX_INFO_LIST_ADD(rc, cd->nlist, PMIX_GROUP_CONTEXT_ID, &sig->ctxid, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
    }

    // unpack the final membership
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &cd->nfinal, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->nfinal = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (!prte_pmix_count_fits(buffer, cd->nfinal)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->nfinal = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (0 < cd->nfinal) {
        PMIX_PROC_CREATE(cd->finalmembership, cd->nfinal);
        if (NULL == cd->finalmembership) {
            /* keep the count honest: everything downstream sizes its walk
             * of the membership by it */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            cd->st = PMIX_ERR_NOMEM;
            cd->nfinal = 0;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
        cnt = cd->nfinal;
        rc = PMIx_Data_unpack(NULL, buffer, cd->finalmembership, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
        // pass back the final group membership
        darray.type = PMIX_PROC;
        darray.array = cd->finalmembership;
        darray.size = cd->nfinal;
        // load the array - note: this copies the array!
        PMIX_INFO_LIST_ADD(rc, cd->nlist, PMIX_GROUP_MEMBERSHIP, &darray, PMIX_DATA_ARRAY);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
    }

    /* unpack the members lost to a failed daemon, if any */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &cd->ndeparted, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->ndeparted = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (!prte_pmix_count_fits(buffer, cd->ndeparted)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->ndeparted = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (0 < cd->ndeparted) {
        PMIX_PROC_CREATE(cd->departed, cd->ndeparted);
        cnt = cd->ndeparted;
        rc = PMIx_Data_unpack(NULL, buffer, cd->departed, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
    }

    // unpack group info
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &cd->ngrpinfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->ngrpinfo = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (!prte_pmix_count_fits(buffer, cd->ngrpinfo)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->ngrpinfo = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (0 < cd->ngrpinfo) {
        PMIX_INFO_CREATE(cd->grpinfo, cd->ngrpinfo);
        cnt = cd->ngrpinfo;
        rc = PMIx_Data_unpack(NULL, buffer, cd->grpinfo, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
        // transfer them to both lists
        for (n=0; n < cd->ngrpinfo; n++) {
            rc = PMIx_Info_list_add_value(ilist, PMIX_GROUP_INFO, &cd->grpinfo[n].value);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                cd->st = rc;
                PMIX_INFO_LIST_RELEASE(ilist);
                goto notify;
            }
            rc = PMIx_Info_list_add_value(cd->nlist, PMIX_GROUP_INFO, &cd->grpinfo[n].value);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                cd->st = rc;
                PMIX_INFO_LIST_RELEASE(ilist);
                goto notify;
            }
        }
        PMIX_INFO_FREE(cd->grpinfo, cd->ngrpinfo);
    }


    // unpack endpts
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &cd->nendpts, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->nendpts = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (!prte_pmix_count_fits(buffer, cd->nendpts)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
        cd->nendpts = 0;
        PMIX_INFO_LIST_RELEASE(ilist);
        goto notify;
    }
    if (0 < cd->nendpts) {
        PMIX_INFO_CREATE(cd->endpts, cd->nendpts);
        cnt = cd->nendpts;
        rc = PMIx_Data_unpack(NULL, buffer, cd->endpts, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
            PMIX_INFO_LIST_RELEASE(ilist);
            goto notify;
        }
        // transfer them to both lists
        for (n=0; n < cd->nendpts; n++) {
            rc = PMIx_Info_list_add_value(ilist, PMIX_GROUP_ENDPT_DATA, &cd->endpts[n].value);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                cd->st = rc;
                PMIX_INFO_LIST_RELEASE(ilist);
                goto notify;
            }
            rc = PMIx_Info_list_add_value(cd->nlist, PMIX_GROUP_ENDPT_DATA, &cd->endpts[n].value);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                cd->st = rc;
                PMIX_INFO_LIST_RELEASE(ilist);
                goto notify;
            }
        }
        PMIX_INFO_FREE(cd->endpts, cd->nendpts);
    }

    // PRRTE automatically ensures that all daemons register all jobs
    // with their local PMIx server, regardless of whether or not
    // that daemon hosts any local clients of that job. So we
    // do not need to collect/pass job data for participants
    // in the group construct

    /* pass the information down to the PMIx server.  This completes before
     * we service our local clients, so that anything asking that server
     * about the group finds it already there - but the rest of this
     * operation runs as a continuation off the registration rather than
     * waiting on it here. */
    PMIX_INFO_LIST_CONVERT(rc, ilist, &darray);
    PMIX_INFO_LIST_RELEASE(ilist);
    if (PMIX_SUCCESS != rc) {
        /* an empty list just means the construct carried nothing the server
         * needs to cache, so there is simply nothing to register - anything
         * else is a real failure.  Either way darray was left untouched, so
         * we must not reach for it. */
        if (PMIX_ERR_EMPTY != rc) {
            PMIX_ERROR_LOG(rc);
            cd->st = rc;
        }
        goto notify;
    }
    cd->info = (pmix_info_t *) darray.array;
    cd->ninfo = darray.size;

    rc = PMIx_server_register_resources(cd->info, cd->ninfo,
                                        grp_release_regcbfunc, cd);
    if (PMIX_SUCCESS == rc) {
        /* the completion callback owns the caddy now */
        return;
    }
    if (PMIX_OPERATION_SUCCEEDED != rc) {
        PMIX_ERROR_LOG(rc);
        cd->st = rc;
    }
    /* it completed immediately, and we are already on the progress
     * thread - so just carry straight on */

notify:
    grp_release_complete(cd);
}

#if PRTE_PMIX_HAVE_GROUP_FT
/* Raise PMIX_GROUP_MEMBER_FAILED, once per lost member, to this node's members
 * of the group.
 *
 * The range is custom rather than local: PMIX_RANGE_LOCAL would reach every
 * client on the node, including those belonging to jobs with no interest in
 * this group. Build the target list from the final membership, keeping the
 * procs that are actually running here.
 *
 * "prte.notify.donotloop" is required, not optional: without it PMIx hands the
 * event back to our own notify_event upcall, which thread-shifts onto the
 * progress thread - the thread we are on and are blocking inside
 * PMIx_Notify_event - and the daemon deadlocks. */
static void notify_members_lost(prte_grpcomm_release_caddy_t *cd)
{
    pmix_proc_t *targets;
    size_t ntargets = 0, n;
    prte_proc_t *p;
    pmix_data_array_t darray;
    pmix_info_t info[4];
    pmix_status_t rc;

    if (0 == cd->nfinal || NULL == cd->finalmembership) {
        return;
    }
    PMIX_PROC_CREATE(targets, cd->nfinal);
    if (NULL == targets) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    for (n = 0; n < cd->nfinal; n++) {
        if (PMIX_RANK_WILDCARD == cd->finalmembership[n].rank) {
            continue;
        }
        p = prte_get_proc_object(&cd->finalmembership[n]);
        if (NULL == p || !PRTE_FLAG_TEST(p, PRTE_PROC_FLAG_LOCAL)) {
            continue;
        }
        memcpy(&targets[ntargets], &cd->finalmembership[n], sizeof(pmix_proc_t));
        ++ntargets;
    }
    if (0 == ntargets) {
        PMIX_PROC_FREE(targets, cd->nfinal);
        return;
    }

    for (n = 0; n < cd->ndeparted; n++) {
        darray.type = PMIX_PROC;
        darray.array = targets;
        darray.size = ntargets;
        PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, &cd->departed[n], PMIX_PROC);
        PMIX_INFO_LOAD(&info[1], PMIX_GROUP_ID, cd->sig->groupID, PMIX_STRING);
        PMIX_INFO_LOAD(&info[2], PMIX_EVENT_CUSTOM_RANGE, &darray, PMIX_DATA_ARRAY);
        PMIX_INFO_LOAD(&info[3], "prte.notify.donotloop", NULL, PMIX_BOOL);
        rc = PMIx_Notify_event(PMIX_GROUP_MEMBER_FAILED, &prte_process_info.myproc,
                               PMIX_RANGE_CUSTOM, info, 4, NULL, NULL);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            PMIX_ERROR_LOG(rc);
        }
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_DESTRUCT(&info[1]);
        PMIX_INFO_DESTRUCT(&info[2]);
        PMIX_INFO_DESTRUCT(&info[3]);
    }
    PMIX_PROC_FREE(targets, cd->nfinal);
}
#endif /* PRTE_PMIX_HAVE_GROUP_FT */

/* The remainder of grp_release, run once the group's resources are in our
 * local PMIx server.  Always executes on the PRRTE progress thread. */
static void grp_release_complete(prte_grpcomm_release_caddy_t *cd)
{
    prte_grpcomm_group_t *coll;
    prte_grpcomm_grp_pending_t *pnd, *pnext;
    prte_pmix_grp_caddy_t *ccd;
    prte_pmix_server_pset_t *pset, *pold;
    pmix_data_array_t darray;
    pmix_status_t rc;

    if (PMIX_SUCCESS == cd->st) {
        /* add it to our list of known groups - in place of a group of
         * that ID whose jobs all ended without destructing it, which the
         * controller let the ID go from: a destruct must find the group
         * that is, not the one that was */
        PMIX_LIST_FOREACH_SAFE(pset, pold, &prte_pmix_server_globals.groups,
                               prte_pmix_server_pset_t) {
            if (NULL != pset->name && 0 == strcmp(pset->name, cd->sig->groupID)) {
                pmix_list_remove_item(&prte_pmix_server_globals.groups, &pset->super);
                PMIX_RELEASE(pset);
            }
        }
        pset = PMIX_NEW(prte_pmix_server_pset_t);
        pset->name = strdup(cd->sig->groupID);
        if (NULL != cd->finalmembership) {
            pset->num_members = cd->nfinal;
            PMIX_PROC_CREATE(pset->members, pset->num_members);
            memcpy(pset->members, cd->finalmembership,
                   cd->nfinal * sizeof(pmix_proc_t));
        }
        pmix_list_append(&prte_pmix_server_globals.groups, &pset->super);
    }

    /* Look the tracker up now instead of carrying it across the
     * registration: the progress thread was free while PMIx worked, so an
     * abort or a duplicate release could have completed and deleted it in
     * the interim - in which case our local participants have already been
     * serviced and there is nothing left here to do.  It is equally fine
     * for it to have never existed, which simply means we had no local
     * participants. */
    coll = released_tracker(cd->sig);

    // regardless of prior error, we MUST notify any pending clients
    // so they don't hang

    if (NULL != coll && 0 < pmix_list_get_size(&coll->pending)) {
        /* ours named other members than the group released, if the tracker
         * here was opened by a call of ours that never reached it in time -
         * that is not our group (members_conflict()) */
        bool other = members_conflict(coll, cd->sig);

        // service the procs that are part of the collective

        /* One completion per up-call the PMIx server made for this
         * tracker, each with a release object of its own: the callback
         * takes ownership of what it is handed and discharges relcb
         * exactly once, so the converted array cannot be shared between
         * them. PMIx_Info_list_convert copies, so converting once per
         * entry is what produces independent arrays. */
        PMIX_LIST_FOREACH_SAFE(pnd, pnext, &coll->pending,
                               prte_grpcomm_grp_pending_t) {
            if (PMIX_SUCCESS == cd->st && (other || pnd->conflict)) {
                /* a group of other members - answered without it */
                pmix_list_remove_item(&coll->pending, &pnd->super);
                pnd->cbfunc(PMIX_ERR_BAD_PARAM, NULL, 0, pnd->cbdata, NULL, NULL);
                PMIX_RELEASE(pnd);
                continue;
            }
            // convert for returning to PMIx server library
            ccd = PMIX_NEW(prte_pmix_grp_caddy_t);
            if (NULL == ccd) {
                /* Without a release object we cannot hand back the group's
                 * info, but the completion needs none: answer it with the
                 * failure and no info, as the destruct path does. Skipping
                 * it left the client blocked in PMIx_Group_construct and
                 * the PMIx block behind it never released. */
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                pmix_list_remove_item(&coll->pending, &pnd->super);
                pnd->cbfunc(PMIX_ERR_NOMEM, NULL, 0, pnd->cbdata, NULL, NULL);
                PMIX_RELEASE(pnd);
                continue;
            }
            if (PMIX_SUCCESS == cd->st || cd->nonpart) {
                PMIX_INFO_LIST_CONVERT(rc, cd->nlist, &darray);
                if (PMIX_SUCCESS != rc) {
                    if (PMIX_ERR_EMPTY != rc) {
                        PMIX_ERROR_LOG(rc);
                    }
                } else {
                    ccd->info = (pmix_info_t*)darray.array;
                    ccd->ninfo = darray.size;
                }
            }

            /* return to the PMIx server library for relay to
             * local procs in the operation */
            pmix_list_remove_item(&coll->pending, &pnd->super);
            pnd->cbfunc(cd->st, ccd->info, ccd->ninfo, pnd->cbdata,
                        relcb, (void*)ccd);
            PMIX_RELEASE(pnd);
        }

        /* Tell our own participants who they lost. This is done after the
         * construct's completion has been dispatched, so a client sees
         * PMIx_Group_construct return before it hears about the casualties,
         * and only on a daemon that actually has participants - grp_release
         * runs on every daemon in the DVM, and an untargeted notification
         * would reach clients of unrelated jobs.
         *
         * PMIx cannot do this for us: its own equivalent walks the block's
         * list of departed members, which is filled in from local client
         * connections dropping, and a surviving server never learns anything
         * about a process on a daemon that died. */
#if PRTE_PMIX_HAVE_GROUP_FT
        if (PMIX_SUCCESS == cd->st && 0 < cd->ndeparted) {
            notify_members_lost(cd);
        }
#endif
    }

    // remove this collective from our tracker
    find_delete_tracker(cd->sig);
    /* the caddy owns the signature and everything we unpacked into it */
    PMIX_RELEASE(cd);
}


/* Has this tracker already counted the contribution `from` owes it? */
static bool from_reported(prte_grpcomm_group_t *coll, int from)
{
    if (PRTE_GRPCOMM_FROM_ANY == from) {
        return false;
    }
    if (PRTE_GRPCOMM_FROM_SELF == from) {
        return coll->self_reported;
    }
    return pmix_bitmap_is_set_bit(&coll->reported_slots, from);
}

/* Find the tracker for this round of this (groupID, op), if there is one.
 *
 * The generation has to agree as well as the name and the operation: without
 * it, a straggler from round k would be absorbed into round k+1's tracker,
 * inheriting its counts and its payload. The exception is a daemon that joined
 * late and does not know the name's numbering until something tells it. Its
 * own members open a round under UNKNOWN that others reach by name, and the
 * two are matched here - by the same rule, and for the same reasons, as the
 * fence's find_tracker(). */
static prte_grpcomm_group_t *find_tracker(prte_grpcomm_group_signature_t *sig, int from)
{
    prte_grpcomm_group_t *coll, *match = NULL;

    PMIX_LIST_FOREACH(coll, &prte_grpcomm_globals.group_ops, prte_grpcomm_group_t) {
        if (sig->op != coll->sig->op || 0 != strcmp(sig->groupID, coll->sig->groupID)) {
            continue;
        }
        if (sig->generation == coll->sig->generation) {
            return coll;
        }
        if ((PRTE_GRPCOMM_GROUP_GEN_UNKNOWN != sig->generation &&
             PRTE_GRPCOMM_GROUP_GEN_UNKNOWN != coll->sig->generation) ||
            from_reported(coll, from)) {
            continue;
        }
        /* the earliest, if an UNKNOWN contribution could join several */
        if (NULL == match || coll->sig->generation < match->sig->generation) {
            match = coll;
        }
    }
    if (NULL != match && PRTE_GRPCOMM_GROUP_GEN_UNKNOWN != sig->generation) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group \"%s\" learning that its round is %u",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sig->groupID,
                            (unsigned) sig->generation);
        match->sig->generation = sig->generation;
    }
    return match;
}

/* The tracker a release ends. The controller may have numbered the round
 * itself (number_round()), not having heard from us, while we hold it under
 * the lower number we knew it by. Releases arrive in the order they were
 * sent, so a lower round still open here is the one this release is for. */
static prte_grpcomm_group_t *released_tracker(prte_grpcomm_group_signature_t *sig)
{
    prte_grpcomm_group_t *coll;

    coll = find_tracker(sig, PRTE_GRPCOMM_FROM_ANY);
    if (NULL != coll || PRTE_GRPCOMM_GROUP_GEN_UNKNOWN == sig->generation) {
        return coll;
    }
    PMIX_LIST_FOREACH(coll, &prte_grpcomm_globals.group_ops, prte_grpcomm_group_t) {
        if (sig->op == coll->sig->op && 0 == strcmp(sig->groupID, coll->sig->groupID) &&
            coll->sig->generation < sig->generation) {
            coll->sig->generation = sig->generation;
            return coll;
        }
    }
    return NULL;
}

/* a tracker for this round, on the list, that knows nothing yet of which
 * daemons are to contribute to it */
static prte_grpcomm_group_t *new_tracker(prte_grpcomm_group_signature_t *sig)
{
    prte_grpcomm_group_t *coll;

    coll = PMIX_NEW(prte_grpcomm_group_t);
    coll->sig = PMIX_NEW(prte_grpcomm_group_signature_t);
    coll->sig->op = sig->op;
    coll->sig->groupID = strdup(sig->groupID);
    coll->sig->assignID = sig->assignID;
    /* the round we were asked for - the caller resolved it, because only the
     * caller knows whether it is opening one of its own or joining one
     * somebody else named */
    coll->sig->generation = sig->generation;
    // save the participating procs
    coll->sig->nmembers = sig->nmembers;
    if (0 < sig->nmembers) {
        PMIX_PROC_CREATE(coll->sig->members, coll->sig->nmembers);
        memcpy(coll->sig->members, sig->members, coll->sig->nmembers * sizeof(pmix_proc_t));
    }
    coll->sig->naddmembers = sig->naddmembers;
    if (0 < sig->naddmembers) {
        PMIX_PROC_CREATE(coll->sig->addmembers, coll->sig->naddmembers);
        memcpy(coll->sig->addmembers, sig->addmembers, coll->sig->naddmembers * sizeof(pmix_proc_t));
    }
    coll->nfollowers = coll->sig->naddmembers;
    // the accumulated signature is what we later pack onto the wire, so it
    // has to carry the bootstrap description too
    coll->sig->bootstrap = sig->bootstrap;
    coll->sig->follower = sig->follower;
    coll->sig->ft_collective = sig->ft_collective;
    // need to know the bootstrap in case one is ongoing
    coll->nleaders = coll->sig->bootstrap;
    coll->bootstrap = (0 < sig->bootstrap);
    pmix_list_append(&prte_grpcomm_globals.group_ops, &coll->super);
    return coll;
}

/* A call that names the members: which daemons are to contribute, and how
 * many contributions we should get */
static int start_rollup(prte_grpcomm_group_t *coll)
{
    size_t n;
    int rc;

    rc = create_dmns(coll->sig, &coll->dmns, &coll->ndmns);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }

    /* count the number of contributions we should get */
    coll->nexpected = prte_rml_get_num_contributors(coll->dmns, coll->ndmns);

    /* see if I am in the array of participants - note that I may
     * be in the rollup tree even though I'm not participating
     * in the collective itself */
    for (n = 0; n < coll->ndmns; n++) {
        if (coll->dmns[n] == PRTE_PROC_MY_NAME->rank) {
            coll->nexpected++;
            break;
        }
    }
    coll->rollup = true;
    return PRTE_SUCCESS;
}

/* Can an operation of this signature start? Not if a job in it has ended and
 * it cannot go on without that job: it could not complete, and the word that
 * the job ended, which ends the operations waiting for it, has been. *any
 * says whether a job in it has ended at all. */
static bool can_start(const prte_grpcomm_group_signature_t *sig, bool *any)
{
    bool all;

    *any = group_job_ended(sig, &all);
    if (all || (*any && !survives_job_end(sig))) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                            "%s grpcomm:group \"%s\" refused - a job taking part has ended",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sig->groupID);
        return false;
    }
    return true;
}

static prte_grpcomm_group_t *get_tracker(prte_grpcomm_group_signature_t *sig, int from,
                                         bool create)
{
    prte_grpcomm_group_t *coll;
    bool any;
    int rc;

    if (NULL == sig->groupID) {
        return NULL;
    }

    /* search the existing tracker list to see if this already exists */
    coll = find_tracker(sig, from);
    if (NULL != coll) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                             "%s grpcomm:group:returning existing collective %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             sig->groupID);
        // if this is a bootstrap, then we have to track the number of leaders
        if (0 < sig->bootstrap) {
            if (0 < coll->nleaders) {
                if (coll->nleaders != sig->bootstrap) {
                    // this is an error
                    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                    return NULL;
                }
            } else {
                // collective tracker could have been created by a follower,
                // which means nleaders will not have been set
                coll->nleaders = sig->bootstrap;
            }
            coll->bootstrap = true;
            // add this proc to the list of members, keeping any
            // WILDCARD rank it gives
            if (PMIX_SUCCESS != prte_grpcomm_merge_procs(&coll->sig->members,
                                                         &coll->sig->nmembers,
                                                         &coll->members_idx, sig->members,
                                                         sig->nmembers)) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return NULL;
            }

        } else if (!sig->follower && !coll->rollup && !coll->bootstrap && !coll->aborting) {
            /* the first call to name the members, of a construct that only
             * added members had called for until now */
            if (!can_start(sig, &any)) {
                return NULL;
            }
            if (0 < sig->nmembers) {
                PMIX_PROC_CREATE(coll->sig->members, sig->nmembers);
                memcpy(coll->sig->members, sig->members, sig->nmembers * sizeof(pmix_proc_t));
                coll->sig->nmembers = sig->nmembers;
            }
            rc = start_rollup(coll);
            if (PRTE_SUCCESS != rc) {
                PRTE_ERROR_LOG(rc);
                PMIX_PROC_FREE(coll->sig->members, coll->sig->nmembers);
                coll->sig->members = NULL;
                coll->sig->nmembers = 0;
                return NULL;
            }
            /* what we pass up the tree is no added member's call */
            coll->sig->follower = false;
            coll->job_ended = any;
        }

        // if we are adding members, aggregate them
        if (0 < sig->naddmembers) {
            size_t before = coll->sig->naddmembers;

            if (PMIX_SUCCESS != prte_grpcomm_merge_procs(&coll->sig->addmembers,
                                                         &coll->sig->naddmembers,
                                                         &coll->addmembers_idx,
                                                         sig->addmembers,
                                                         sig->naddmembers)) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return NULL;
            }
            if (before != coll->sig->naddmembers) {
                coll->nfollowers = coll->sig->naddmembers;
            }
            find_added_due(coll);
        }
        if (!coll->sig->assignID && sig->assignID) {
            coll->sig->assignID = true;
        }
        /* Sticky-OR: one participant asking for a fault-tolerant
         * collective makes the whole operation one. Note this is a
         * deliberate superset of the PMIx server's own rule, which takes
         * the first PMIX_GROUP_FT_COLLECTIVE it finds in the aggregated
         * block info and ignores the rest - accumulating is the more
         * predictable of the two when participants disagree. */
        if (!coll->sig->ft_collective && sig->ft_collective) {
            coll->sig->ft_collective = true;
        }
        return coll;
    }

    /* if we get here, then this is a new collective - so create
     * the tracker for it unless directed otherwise */
    if (!create) {
        pmix_output_verbose(1, prte_grpcomm_globals.output,
                             "%s grpcomm:base: not creating new coll",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

        return NULL;
    }

    if (!can_start(sig, &any)) {
        return NULL;
    }
    coll = new_tracker(sig);
    coll->job_ended = any;

    /* if this is a bootstrap operation, then there is no "rollup"
     * collective - each daemon reports directly to the DVM controller. An
     * added member's call does too, and does not say who the members are:
     * the rollup, if there is one, starts with the first call that does */
    if (solo_call(sig)) {
        return coll;
    }

    /* now get the daemons involved */
    if (PRTE_SUCCESS != (rc = start_rollup(coll))) {
        PRTE_ERROR_LOG(rc);
        pmix_list_remove_item(&prte_grpcomm_globals.group_ops, &coll->super);
        PMIX_RELEASE(coll);
        return NULL;
    }
    find_added_due(coll);

    return coll;
}

/* Collect the members lost with a failed daemon, or with their job. Wildcard members are expanded
 * through the job map here, because the final membership keeps the wildcard
 * entry as-is - we cannot prune a namespace proc-by-proc - but the clients
 * still deserve to be told which specific processes went away. */
#if PRTE_PMIX_HAVE_GROUP_FT
static void collect_departed(prte_grpcomm_group_t *coll)
{
    pmix_list_t dl;
    prte_namelist_t *nm;
    prte_job_t *jdata;
    prte_proc_t *proc;
    pmix_proc_t *set[2];
    size_t nset[2], k, n, m;
    int i;

    PMIX_CONSTRUCT(&dl, pmix_list_t);
    set[0] = coll->sig->members;
    nset[0] = coll->sig->nmembers;
    set[1] = coll->sig->addmembers;
    nset[1] = coll->sig->naddmembers;

    for (k = 0; k < 2; k++) {
        for (n = 0; n < nset[k]; n++) {
            /* A wildcard over a job that has ended is reported as it was
             * given: all of it has gone, and its map may have too. */
            if (PMIX_RANK_WILDCARD != set[k][n].rank ||
                prte_grpcomm_job_ended(set[k][n].nspace)) {
                if (prte_grpcomm_job_ended(set[k][n].nspace) ||
                    prte_grpcomm_proc_departed(&set[k][n])) {
                    nm = PMIX_NEW(prte_namelist_t);
                    memcpy(&nm->name, &set[k][n], sizeof(pmix_proc_t));
                    pmix_list_append(&dl, &nm->super);
                }
                continue;
            }
            /* a wildcard - walk the namespace for procs on failed daemons */
            jdata = prte_get_job_data_object(set[k][n].nspace);
            if (NULL == jdata) {
                continue;
            }
            for (i = 0; i < jdata->procs->size; i++) {
                proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, i);
                if (NULL == proc || NULL == proc->node || NULL == proc->node->daemon) {
                    continue;
                }
                if (!pmix_bitmap_is_set_bit(&prte_rml_base.failed_dmns,
                                            proc->node->daemon->name.rank)) {
                    continue;
                }
                nm = PMIX_NEW(prte_namelist_t);
                PMIX_LOAD_PROCID(&nm->name, set[k][n].nspace, proc->name.rank);
                pmix_list_append(&dl, &nm->super);
            }
        }
    }

    coll->ndeparted = pmix_list_get_size(&dl);
    if (0 < coll->ndeparted) {
        PMIX_PROC_CREATE(coll->departed, coll->ndeparted);
        m = 0;
        PMIX_LIST_FOREACH(nm, &dl, prte_namelist_t) {
            memcpy(&coll->departed[m], &nm->name, sizeof(pmix_proc_t));
            ++m;
        }
    }
    PMIX_LIST_DESTRUCT(&dl);
}
#endif /* PRTE_PMIX_HAVE_GROUP_FT */

static int create_dmns(prte_grpcomm_group_signature_t *sig,
                       pmix_rank_t **dmns, size_t *ndmns)
{
    size_t n;
    prte_job_t *jdata;
    prte_proc_t *proc;
    prte_node_t *node;
    prte_job_map_t *map;
    int i;
    pmix_list_t ds;
    prte_namelist_t *nm;
    pmix_rank_t vpid;
    bool found;
    size_t nds = 0;
    pmix_rank_t *dns = NULL;
    int rc = PRTE_SUCCESS;
    /* Once the DVM has known failures, a member we cannot resolve is most
     * likely one whose node is being torn down, and refusing to resolve the
     * whole set would strand the collective: the caller drops the
     * contribution with no completion path. Skip what we cannot resolve and
     * carry on with the survivors. With no failures on record an
     * unresolvable member is still a genuine error, and still fatal. */
    bool tolerate = !pmix_bitmap_is_clear(&prte_rml_base.failed_dmns);

    PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                         "%s grpcomm:group:create_dmns called with %s signature size %" PRIsize_t "",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         (NULL == sig->members) ? "NULL" : "NON-NULL", sig->nmembers));

    PMIX_CONSTRUCT(&ds, pmix_list_t);
    for (n = 0; n < sig->nmembers; n++) {
        if (prte_grpcomm_job_ended(sig->members[n].nspace)) {
            /* nobody there to wait for */
            continue;
        }
        if (NULL == (jdata = prte_get_job_data_object(sig->members[n].nspace))) {
            PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
            rc = PRTE_ERR_NOT_FOUND;
            break;
        }
        map = (prte_job_map_t*)jdata->map;
        if (NULL == map || 0 == map->num_nodes) {
            /* we haven't generated a job map yet - if we are the HNP,
             * then we should only involve ourselves. Otherwise, we have
             * no choice but to abort to avoid hangs */
            if (PRTE_PROC_IS_MASTER) {
                rc = PRTE_SUCCESS;
                break;
            }
            PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
            rc = PRTE_ERR_NOT_FOUND;
            break;
        }
        if (PMIX_RANK_WILDCARD == sig->members[n].rank) {
            PMIX_OUTPUT_VERBOSE((1, prte_grpcomm_globals.output,
                                 "%s grpcomm:group::create_dmns called for all procs in job %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 PRTE_JOBID_PRINT(sig->members[0].nspace)));
            /* all daemons hosting this jobid are participating */
            for (i = 0; i < map->nodes->size; i++) {
                if (NULL == (node = pmix_pointer_array_get_item(map->nodes, i))) {
                    continue;
                }
                if (NULL == node->daemon) {
                    if (tolerate) {
                        continue;
                    }
                    PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                    rc = PRTE_ERR_NOT_FOUND;
                    goto done;
                }
                found = false;
                PMIX_LIST_FOREACH(nm, &ds, prte_namelist_t)
                {
                    if (nm->name.rank == node->daemon->name.rank) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    PMIX_OUTPUT_VERBOSE((5, prte_grpcomm_globals.output,
                                         "%s grpcomm:group::create_dmns adding daemon %s to list",
                                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                         PRTE_NAME_PRINT(&node->daemon->name)));
                    nm = PMIX_NEW(prte_namelist_t);
                    PMIX_LOAD_PROCID(&nm->name, PRTE_PROC_MY_NAME->nspace, node->daemon->name.rank);
                    pmix_list_append(&ds, &nm->super);
                }
            }
        } else {
            /* lookup the daemon for this proc and add it to the list */
            PMIX_OUTPUT_VERBOSE((5, prte_grpcomm_globals.output,
                                 "%s sign: GETTING PROC OBJECT FOR %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                 PRTE_NAME_PRINT(&sig->members[n])));
            proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs,
                                                               sig->members[n].rank);
            if (NULL == proc) {
                if (tolerate) {
                    continue;
                }
                PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                rc = PRTE_ERR_NOT_FOUND;
                goto done;
            }
            if (NULL == proc->node || NULL == proc->node->daemon) {
                if (tolerate) {
                    continue;
                }
                PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                rc = PRTE_ERR_NOT_FOUND;
                goto done;
            }
            vpid = proc->node->daemon->name.rank;
            found = false;
            PMIX_LIST_FOREACH(nm, &ds, prte_namelist_t)
            {
                if (nm->name.rank == vpid) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                nm = PMIX_NEW(prte_namelist_t);
                PMIX_LOAD_PROCID(&nm->name, PRTE_PROC_MY_NAME->nspace, vpid);
                pmix_list_append(&ds, &nm->super);
            }
        }
    }

done:
    if (0 < pmix_list_get_size(&ds)) {
        dns = (pmix_rank_t *) malloc(pmix_list_get_size(&ds) * sizeof(pmix_rank_t));
        nds = 0;
        while (NULL != (nm = (prte_namelist_t *) pmix_list_remove_first(&ds))) {
            PMIX_OUTPUT_VERBOSE((5, prte_grpcomm_globals.output,
                                 "%s grpcomm:group::create_dmns adding daemon %s to array",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&nm->name)));
            dns[nds++] = nm->name.rank;
            PMIX_RELEASE(nm);
        }
    }
    PMIX_LIST_DESTRUCT(&ds);
    *dmns = dns;
    *ndmns = nds;
    return rc;
}

static int pack_signature(pmix_data_buffer_t *bkt,
                          prte_grpcomm_group_signature_t *sig)
{
    pmix_status_t rc;

    // pack the operation
    rc = PMIx_Data_pack(NULL, bkt, &sig->op, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }

    // add the groupID
    rc = PMIx_Data_pack(NULL, bkt, &sig->groupID, 1, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }

    /* pack the round this operation is. Part of the identity, so it travels
     * beside the name it qualifies - up the rollup and back down the
     * release. */
    rc = PMIx_Data_pack(NULL, bkt, &sig->generation, 1, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }

    // pack the flag to assign context ID
    rc = PMIx_Data_pack(NULL, bkt, &sig->assignID, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }

    // pack the context ID, if one was given
    rc = PMIx_Data_pack(NULL, bkt, &sig->ctxid_assigned, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }
    if (sig->ctxid_assigned) {
        rc = PMIx_Data_pack(NULL, bkt, &sig->ctxid, 1, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return prte_pmix_convert_status(rc);
        }
    }

    // pack members, if given
    rc = PMIx_Data_pack(NULL, bkt, &sig->nmembers, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }
    if (0 < sig->nmembers) {
        rc = PMIx_Data_pack(NULL, bkt, sig->members, sig->nmembers, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return prte_pmix_convert_status(rc);
        }
    }

    // pack bootstrap number
    rc = PMIx_Data_pack(NULL, bkt, &sig->bootstrap, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }

    // pack follower flag
    rc = PMIx_Data_pack(NULL, bkt, &sig->follower, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }

    // pack added membership, if given
    rc = PMIx_Data_pack(NULL, bkt, &sig->naddmembers, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }
    if (0 < sig->naddmembers) {
        rc = PMIx_Data_pack(NULL, bkt, sig->addmembers, sig->naddmembers, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return prte_pmix_convert_status(rc);
        }
    }

    /* pack the fault-tolerant-collective flag. Deliberately not guarded by
     * PRTE_PMIX_HAVE_GROUP_FT: the wire format has to be identical across the
     * DVM regardless of what the PMIx we built against advertises */
    rc = PMIx_Data_pack(NULL, bkt, &sig->ft_collective, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return prte_pmix_convert_status(rc);
    }

    return PRTE_SUCCESS;
}

static int unpack_signature(pmix_data_buffer_t *buffer,
                            prte_grpcomm_group_signature_t **sig)
{
    pmix_status_t rc;
    int32_t cnt;
    prte_grpcomm_group_signature_t *s;

    s = PMIX_NEW(prte_grpcomm_group_signature_t);

    // unpack the op
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->op, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }

    // unpack the groupID.  Every consumer compares or copies it as a string,
    // and an empty one - which unpacks as NULL - names no group
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->groupID, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS == rc && (NULL == s->groupID || '\0' == s->groupID[0])) {
        rc = PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }

    // unpack the round it belongs to
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->generation, &cnt, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }

    // unpack whether or not to assign a context ID
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->assignID, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }

    // unpack the context ID, if one was assigned
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->ctxid_assigned, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }
    if (s->ctxid_assigned) {
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &s->ctxid, &cnt, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(s);
            return prte_pmix_convert_status(rc);
        }
    }

    // unpack the membership
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->nmembers, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }
    if (!prte_pmix_count_fits_type(buffer, s->nmembers, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }
    if (0 < s->nmembers) {
        PMIX_PROC_CREATE(s->members, s->nmembers);
        cnt = s->nmembers;
        rc = PMIx_Data_unpack(NULL, buffer, s->members, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(s);
            return prte_pmix_convert_status(rc);
        }
    }

    // unpack the bootstrap count
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->bootstrap, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }

    // unpack the follower flag
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->follower, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }

    // unpack the added members
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->naddmembers, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }
    if (!prte_pmix_count_fits_type(buffer, s->naddmembers, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }
    if (0 < s->naddmembers) {
        PMIX_PROC_CREATE(s->addmembers, s->naddmembers);
        cnt = s->naddmembers;
        rc = PMIx_Data_unpack(NULL, buffer, s->addmembers, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(s);
            return prte_pmix_convert_status(rc);
        }
    }

    // unpack the fault-tolerant-collective flag - see pack_signature()
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &s->ft_collective, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return prte_pmix_convert_status(rc);
    }

    *sig = s;
    return PRTE_SUCCESS;
}
