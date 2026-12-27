/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011-2016 Los Alamos National Security, LLC. All rights
 *                         reserved.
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
 */

#include "prte_config.h"
#include "constants.h"

#include "src/mca/base/pmix_mca_base_var.h"
#include "src/runtime/prte_globals.h"

#include "src/util/proc_info.h"

#include "grpcomm_internal.h"

static void grpcon(prte_pmix_grp_caddy_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->op = PMIX_GROUP_NONE;
    p->grpid = NULL;
    p->procs = NULL;
    p->nprocs = 0;
    p->directives = NULL;
    p->ndirs = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->cbfunc = NULL;
    p->cbdata = NULL;
    PMIX_BYTE_OBJECT_CONSTRUCT(&p->pbo);
    p->pknown = false;
}
static void grpdes(prte_pmix_grp_caddy_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    if (NULL != p->grpid) {
        free(p->grpid);
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&p->pbo);
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
}
PMIX_CLASS_INSTANCE(prte_pmix_grp_caddy_t,
                    pmix_object_t,
                    grpcon, grpdes);

static void scon(prte_grpcomm_fence_signature_t *p)
{
    p->signature = NULL;
    p->sz = 0;
}
static void sdes(prte_grpcomm_fence_signature_t *p)
{
    /* PMIX_PROC_FREE, not free(): every populator of this array builds it
     * with PMIX_PROC_CREATE, which allocates inside the PMIx library */
    if (NULL != p->signature) {
        PMIX_PROC_FREE(p->signature, p->sz);
    }
}
PMIX_CLASS_INSTANCE(prte_grpcomm_fence_signature_t,
                    pmix_object_t,
                    scon, sdes);

static void sgcon(prte_grpcomm_group_signature_t *p)
{
    p->op = PMIX_GROUP_NONE;
    p->groupID = NULL;
    p->assignID = false;
    p->ctxid = 0;
    p->ctxid_assigned = false;
    p->members = NULL;
    p->nmembers = 0;
    p->bootstrap = 0;
    p->follower = false;
    p->addmembers = NULL;
    p->naddmembers = 0;
    p->ft_collective = false;
    /* 0 is a real round, and the right default: a signature built by hand
     * belongs to the first operation of its name until something says
     * otherwise. Every signature that goes on the wire has its generation
     * set explicitly - stamped by the daemon whose client started the
     * operation, or unpacked from the contribution it arrived in. */
    p->generation = 0;
}
static void sgdes(prte_grpcomm_group_signature_t *p)
{
    if (NULL != p->groupID) {
        free(p->groupID);
    }
    /* PMIX_PROC_FREE, not free(): see the note in sdes() above */
    if (NULL != p->members) {
        PMIX_PROC_FREE(p->members, p->nmembers);
    }
    if (NULL != p->addmembers) {
        PMIX_PROC_FREE(p->addmembers, p->naddmembers);
    }
}
PMIX_CLASS_INSTANCE(prte_grpcomm_group_signature_t,
                    pmix_object_t,
                    sgcon, sgdes);

static void mcon(prte_grpcomm_fence_memo_t *p)
{
    p->sig = NULL;
    p->next_generation = 0;
}
static void mdes(prte_grpcomm_fence_memo_t *p)
{
    if (NULL != p->sig) {
        PMIX_RELEASE(p->sig);
    }
}
PMIX_CLASS_INSTANCE(prte_grpcomm_fence_memo_t,
                    pmix_list_item_t,
                    mcon, mdes);

static void ccon(prte_grpcomm_fence_t *p)
{
    p->sig = NULL;
    p->status = PMIX_SUCCESS;
    p->op = PRTE_GRPCOMM_FENCE_OP_UNKNOWN;
    p->purpose = PRTE_GRPCOMM_FENCE_FOR_UNKNOWN;
    p->generation = PRTE_GRPCOMM_FENCE_GEN_UNKNOWN;
    p->step = 0;
    PMIX_DATA_BUFFER_CONSTRUCT(&p->bucket);
    p->dmns = NULL;
    p->ndmns = 0;
    p->nexpected = 0;
    p->nreported = 0;
    PMIX_CONSTRUCT(&p->reported_slots, pmix_bitmap_t);
    pmix_bitmap_init(&p->reported_slots, 1);
    p->self_reported = false;
    p->converged = false;
    p->pblobs = NULL;
    p->npblobs = 0;
    p->punknown = false;
    p->expired = false;
    p->aborting = false;
    p->my_contribution = NULL;
    p->timeout = 0;
    p->tev_active = false;
    p->cbfunc = NULL;
    p->cbdata = NULL;
}
static void cdes(prte_grpcomm_fence_t *p)
{
    if (p->tev_active) {
        prte_event_del(&p->tev);
        p->tev_active = false;
    }
    if (NULL != p->sig) {
        PMIX_RELEASE(p->sig);
    }
    PMIX_DESTRUCT(&p->reported_slots);
    if (NULL != p->pblobs) {
        PMIX_DATA_BUFFER_RELEASE(p->pblobs);
    }
    if (NULL != p->my_contribution) {
        PMIX_DATA_BUFFER_RELEASE(p->my_contribution);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&p->bucket);
    if (NULL != p->dmns) {
        free(p->dmns);
    }
}
PMIX_CLASS_INSTANCE(prte_grpcomm_fence_t,
                    pmix_list_item_t,
                    ccon, cdes);


static void gccon(prte_grpcomm_group_t *p)
{
    p->sig = NULL;
    p->status = PMIX_SUCCESS;
    p->dmns = NULL;
    p->ndmns = 0;
    p->bootstrap = false;
    p->nexpected = 0;
    p->nreported = 0;
    p->nleaders = 0;
    p->nleaders_reported = 0;
    p->nfollowers = 0;
    p->nfollowers_reported = 0;
    /* the bitmap grows on demand as slots are set, so size it minimally
     * here - a tracker can be constructed with no routing tree in place */
    PMIX_CONSTRUCT(&p->reported_slots, pmix_bitmap_t);
    pmix_bitmap_init(&p->reported_slots, 1);
    p->self_reported = false;
    p->converged = false;
    p->aborting = false;
    p->job_ended = false;
    p->conflict = false;
    PMIX_DATA_BUFFER_CREATE(p->pblobs);
    p->npblobs = 0;
    p->punknown = false;
    p->expired = false;
    p->solo_seen = NULL;
    p->rollup = false;
    p->added_due = NULL;
    p->nunnamed = 0;
    p->added_grpinfo = PMIx_Info_list_start();
    p->added_endpts = PMIx_Info_list_start();
    p->members_idx = NULL;
    p->addmembers_idx = NULL;
    p->timeout = 0;
    p->tev_active = false;
    p->my_contribution = NULL;
    p->departed = NULL;
    p->ndeparted = 0;
    p->lost = NULL;
    p->nlost = 0;
    p->grpinfo = PMIx_Info_list_start();
    p->endpts = PMIx_Info_list_start();
    PMIX_CONSTRUCT(&p->pending, pmix_list_t);
}
static void gcdes(prte_grpcomm_group_t *p)
{
    if (p->tev_active) {
        prte_event_del(&p->tev);
        p->tev_active = false;
    }
    PMIX_DESTRUCT(&p->reported_slots);
    if (NULL != p->my_contribution) {
        PMIX_DATA_BUFFER_RELEASE(p->my_contribution);
    }
    if (NULL != p->departed) {
        PMIX_PROC_FREE(p->departed, p->ndeparted);
    }
    free(p->lost);
    if (NULL != p->sig) {
        PMIX_RELEASE(p->sig);
    }
    PMIx_Info_list_release(p->grpinfo);
    PMIx_Info_list_release(p->endpts);
    if (NULL != p->pblobs) {
        PMIX_DATA_BUFFER_RELEASE(p->pblobs);
    }
    if (NULL != p->solo_seen) {
        PMIX_RELEASE(p->solo_seen);
    }
    if (NULL != p->added_due) {
        PMIX_RELEASE(p->added_due);
    }
    PMIx_Info_list_release(p->added_grpinfo);
    PMIx_Info_list_release(p->added_endpts);
    if (NULL != p->members_idx) {
        PMIX_RELEASE(p->members_idx);
    }
    if (NULL != p->addmembers_idx) {
        PMIX_RELEASE(p->addmembers_idx);
    }
    if (NULL != p->dmns) {
        free(p->dmns);
    }
    /* Anything still here is a completion nobody drove, which means the
     * client behind it is still blocked. Every path that finishes a
     * collective empties this list by invoking each entry; a tracker torn
     * down with entries left is a bug upstream of here, not something this
     * destructor can repair - it has no status to report and no ordering
     * guarantee about when it runs. */
    PMIX_LIST_DESTRUCT(&p->pending);
}
PMIX_CLASS_INSTANCE(prte_grpcomm_group_t,
                    pmix_list_item_t,
                    gccon, gcdes);

static void pendcon(prte_grpcomm_grp_pending_t *p)
{
    p->cbfunc = NULL;
    p->cbdata = NULL;
    p->conflict = false;
}
PMIX_CLASS_INSTANCE(prte_grpcomm_grp_pending_t,
                    pmix_list_item_t,
                    pendcon, NULL);

static void memocon(prte_grpcomm_group_memo_t *p)
{
    p->groupID = NULL;
    p->op = PMIX_GROUP_NONE;
    p->next_generation = 0;
}
static void memodes(prte_grpcomm_group_memo_t *p)
{
    if (NULL != p->groupID) {
        free(p->groupID);
    }
}
PMIX_CLASS_INSTANCE(prte_grpcomm_group_memo_t,
                    pmix_list_item_t,
                    memocon, memodes);

static void depcon(prte_grpcomm_departed_t *p)
{
    PMIX_LOAD_NSPACE(p->nspace, NULL);
    PMIX_CONSTRUCT(&p->ranks, pmix_bitmap_t);
}
static void depdes(prte_grpcomm_departed_t *p)
{
    PMIX_DESTRUCT(&p->ranks);
}
PMIX_CLASS_INSTANCE(prte_grpcomm_departed_t,
                    pmix_list_item_t,
                    depcon, depdes);

static void livecon(prte_grpcomm_live_group_t *p)
{
    p->groupID = NULL;
    p->members = NULL;
    p->nmembers = 0;
}
static void livedes(prte_grpcomm_live_group_t *p)
{
    if (NULL != p->groupID) {
        free(p->groupID);
    }
    if (NULL != p->members) {
        PMIX_PROC_FREE(p->members, p->nmembers);
    }
}
PMIX_CLASS_INSTANCE(prte_grpcomm_live_group_t,
                    pmix_list_item_t,
                    livecon, livedes);

static void mdcon(prte_pmix_fence_caddy_t *p)
{
    p->procs = NULL;
    p->nprocs = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->data = NULL;
    p->ndata = 0;
    p->purpose = PRTE_GRPCOMM_FENCE_FOR_UNKNOWN;
    p->cbfunc = NULL;
    p->cbdata = NULL;
    PMIX_BYTE_OBJECT_CONSTRUCT(&p->pbo);
    p->pknown = false;
}
static void mddes(prte_pmix_fence_caddy_t *p)
{
    PMIX_BYTE_OBJECT_DESTRUCT(&p->pbo);
    /* The modex bucket PMIx handed up with the fence.  Ownership transfers on
     * that call and cannot not: PMIx unloads the buffer into a bare pointer
     * and returns, while we park it here and read it later from another
     * thread, so PMIx has nothing left it could free it from.  Nothing copies
     * it out on our side either - PMIx_Data_embed() copies the bytes into the
     * relay and says in its own comment that it deliberately does not free
     * the source - so this is the only place it can go. */
    if (NULL != p->data) {
        free(p->data);
    }
}
PMIX_CLASS_INSTANCE(prte_pmix_fence_caddy_t,
                    pmix_object_t,
                    mdcon, mddes);
