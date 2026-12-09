/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2017 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2024      Triad National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#include "prte_config.h"

#include <stdlib.h>
#include <string.h>

#include "src/hwloc/hwloc-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_path.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_setop_server.h"
#include "src/util/name_fns.h"

#include "src/prted/pmix/pmix_server_internal.h"

/* A query's qualifiers are the requesting client's own: PMIx forwards the
 * array to the host without inspecting what any entry holds, so reading a
 * fixed member of the value union is reading whatever eight bytes the caller
 * chose to put there.  Every qualifier this function acts on other than the
 * two numeric ones is a string that it then hands to strlen(), strcmp() or
 * PMIx_Check_nspace(), so a mistyped one is a fault - which any process or
 * tool attached to a daemon could produce with a single PMIx_Query_info. */
static bool qual_string(const pmix_info_t *qual, char **str, bool nullok)
{
    if (PMIX_STRING != qual->value.type) {
        return false;
    }
    /* A PMIX_STRING carrying no string survives the wire as a NULL - the
     * packer writes a zero length and the unpacker hands back NULL - so
     * accepting it leaves the caller's variable at the value that means
     * "this qualifier was not given", which for every one of these is a
     * different answer rather than an error.  A NULL PMIX_HOSTNAME read as
     * unset makes the server-URI query answer about *this* node; a NULL
     * PMIX_ALLOC_ID makes an allocation query answer about the whole DVM.
     * Only PMIX_NSPACE has a meaning for it, and says so at its call. */
    if (NULL == qual->value.data.string && !nullok) {
        return false;
    }
    *str = qual->value.data.string;
    return true;
}

static void qrel(void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    if (NULL != cd->info) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
    }
    PMIX_RELEASE(cd);
}

/* ==================================================================== *
 * Queries a daemon cannot answer
 *
 * A prted holds the identity half of the DVM's node table and nothing
 * else - the nidmap ships node names, aliases, daemon vpids and pool
 * slots, never slot counts or node state - and holds no session but the
 * default one.  A key whose answer comes out of either therefore has to
 * be asked of the DVM master.
 *
 * A daemon's copy of a job is stale in the same way, in one place: it
 * holds a prte_proc_t for every proc of the job, but it advances pid,
 * state and exit_code for the procs it hosts and for nothing else.  No
 * message carries a peer daemon's proc states back down the tree,
 * because no daemon needs them - only the master is told.  So an entry
 * for a proc on another node reports the state the launch message
 * shipped, forever.
 *
 * Which keys those are is deliberately not written down anywhere.  Such
 * a list is a point-in-time snapshot that goes stale the first time
 * someone adds a key, and a stale entry does not fail loudly: it returns
 * a default-constructed zero that reads exactly like a real answer.  So
 * the decision is made by the *read* instead.  A branch reaches
 * allocation state only through prte_get_allocated_nodes() and its two
 * companions, and a proc's runtime fields only through
 * prte_get_proc_runtime_state(); all of them succeed where the answer is
 * authoritative and return PRTE_ERR_NOT_AUTHORITATIVE where it is not.
 * A branch that gets that back jumps to the "defer" label and its key is
 * forwarded.  A key added tomorrow that reads capacity, or that reports
 * whether a proc is still alive, is relayed with no edit here, and one
 * that reads only what the nidmap and the launch message already deliver
 * stays local with no edit either.
 *
 * Deferral is per key, not per query and not per request, because the
 * three things a daemon must answer for *itself* can arrive in the same
 * PMIx_Query_info as a key only the master can answer: PMIX_HWLOC_XML_*
 * exports this node's topology, PMIX_SERVER_URI is this daemon's own URI
 * (the only one it answers), and PMIX_QUERY_LOCAL_PROC_TABLE means the procs this
 * daemon is hosting.  Relaying a whole query would answer those about
 * the master.
 * ==================================================================== */

/* Finish a query: convert what was gathered, decide the status, and hand
 * it to the client.  Reached either directly, when every key was answered
 * here, or from the master's reply once its results have been merged in. */
/* DPP: the results of one PMIx_Query_info, kept per query.  The answer
 * returned to the client holds one PMIX_QUERY_RESULTS entry per query, in
 * query order, each a data array that starts with the query's
 * PMIX_QUERY_QUALIFIERS (if it had any) followed by its results - the
 * layout the PMIx Standard describes and the DPP MPI layer parses. */
typedef struct {
    size_t nq;            /* number of queries */
    void **lists;         /* per-query PMIx info lists */
    size_t *dq_origin;    /* for each deferred key, the query it came from */
} prte_query_results_t;

static prte_query_results_t *qresults_create(size_t nq, size_t ndefer)
{
    prte_query_results_t *qr;
    size_t m;

    qr = (prte_query_results_t *) calloc(1, sizeof(prte_query_results_t));
    if (NULL == qr) {
        return NULL;
    }
    qr->nq = nq;
    if (0 < nq) {
        qr->lists = (void **) calloc(nq, sizeof(void *));
        if (NULL == qr->lists) {
            free(qr);
            return NULL;
        }
        for (m = 0; m < nq; m++) {
            qr->lists[m] = PMIx_Info_list_start();
        }
    }
    if (0 < ndefer) {
        qr->dq_origin = (size_t *) calloc(ndefer, sizeof(size_t));
    }
    return qr;
}

static void qresults_free(prte_query_results_t *qr)
{
    size_t m;

    if (NULL == qr) {
        return;
    }
    for (m = 0; m < qr->nq; m++) {
        if (NULL != qr->lists[m]) {
            PMIx_Info_list_release(qr->lists[m]);
        }
    }
    free(qr->lists);
    free(qr->dq_origin);
    free(qr);
}

static void query_complete(prte_pmix_server_op_caddy_t *cd, void *results,
                           size_t nkeys, pmix_status_t ret)
{
    prte_query_results_t *qr = (prte_query_results_t *) results;
    prte_pmix_server_op_caddy_t *rcd;
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_data_array_t dry, entry;
    pmix_info_t *ip, *out = NULL;
    size_t m, k, nfound = 0, nout = 0;

    rcd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    if (NULL != qr && 0 < qr->nq) {
        PMIX_INFO_CREATE(out, qr->nq);
        nout = qr->nq;
    }
    for (m = 0; NULL != qr && m < qr->nq; m++) {
        PMIX_DATA_ARRAY_CONSTRUCT(&dry, 0, PMIX_INFO);
        rc = PMIx_Info_list_convert(qr->lists[m], &dry);
        if (PMIX_SUCCESS != rc && PMIX_ERR_EMPTY != rc) {
            PMIX_ERROR_LOG(rc);
            ret = rc;
        }
        k = 0;
        PMIX_DATA_ARRAY_CONSTRUCT(&entry, dry.size, PMIX_INFO);
        ip = (pmix_info_t *) entry.array;
        if (0 < dry.size) {
            pmix_info_t *res = (pmix_info_t *) dry.array;
            size_t r;
            for (r = 0; r < dry.size; r++) {
                PMIX_INFO_XFER(&ip[r], &res[r]);
                /* the echoed qualifiers are not an answer */
                if (!PMIX_CHECK_KEY(&res[r], PMIX_QUERY_QUALIFIERS)) {
                    ++nfound;
                }
            }
        }
        PMIX_DATA_ARRAY_DESTRUCT(&dry);
        PMIX_INFO_LOAD(&out[m], PMIX_QUERY_RESULTS, &entry, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_DESTRUCT(&entry);
    }
    qresults_free(qr);
    /* only decide the status here if no arm has already decided it.  An error
     * an arm set is what actually happened - a malformed qualifier, a job we
     * do not know - and reporting "not found" in its place tells the caller
     * the DVM looked. */
    if (PMIX_SUCCESS == ret) {
        if (0 == nfound) {
            ret = PMIX_ERR_NOT_FOUND;
        } else if (nfound < nkeys) {
            ret = PMIX_QUERY_PARTIAL_SUCCESS;
        }
    }
    rcd->ninfo = nout;
    rcd->info = out;
    // memory allocated here will be free'd when rcd is released
    cd->infocbfunc(ret, rcd->info, rcd->ninfo, cd->cbdata, qrel, rcd);
    PMIX_RELEASE(cd);
}

/* Record one key for the master, carrying the qualifiers of the query it
 * came from - they are what select the job, node or allocation it is
 * asking about, so the key is meaningless without them. */
static void defer_key(pmix_query_t *dq, size_t *ndq, pmix_query_t *q, char *key)
{
    pmix_query_t *d = &dq[*ndq];
    size_t i;

    PMIx_Argv_append_nosize(&d->keys, key);
    if (NULL != q->qualifiers && 0 < q->nqual) {
        PMIX_INFO_CREATE(d->qualifiers, q->nqual);
        for (i = 0; i < q->nqual; i++) {
            PMIX_INFO_XFER(&d->qualifiers[i], &q->qualifiers[i]);
        }
        d->nqual = q->nqual;
    }
    ++(*ndq);
}

/* Send the deferred keys to the master.  The results gathered locally ride
 * on the tracker and are merged with the master's reply, so the client sees
 * one answer covering every key it asked for. */
static pmix_status_t relay_query(prte_pmix_server_op_caddy_t *cd, void *results,
                                 size_t nkeys, pmix_query_t *dq, size_t ndq)
{
    prte_pmix_server_req_t *req;
    pmix_data_buffer_t *buf;
    pmix_status_t rc;
    int ret;

    req = PMIX_NEW(prte_pmix_server_req_t);
    pmix_asprintf(&req->operation, "QUERY");
    req->qcaddy = cd;
    req->qresults = results;
    req->nkeys = nkeys;
    req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.local_reqs, req);

    PMIX_DATA_BUFFER_CREATE(buf);
    /* our tracking room number, which the master echoes back */
    rc = PMIx_Data_pack(NULL, buf, &req->local_index, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    /* the client that asked - the master defaults a query to the requestor's
     * own job, so answering as ourselves would answer about the wrong one */
    rc = PMIx_Data_pack(NULL, buf, &cd->proct, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    rc = PMIx_Data_pack(NULL, buf, &ndq, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    rc = PMIx_Data_pack(NULL, buf, dq, ndq, PMIX_QUERY);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    PRTE_RML_RELIABLE_SEND(ret, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_QUERY);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(buf);
        rc = prte_pmix_convert_rc(ret);
        goto error_sent;
    }
    return PMIX_SUCCESS;

error:
    PMIX_DATA_BUFFER_RELEASE(buf);
error_sent:
    /* nothing will answer this tracker, and the caller is about to complete
     * the query itself - so let go of the caddy and the results it holds */
    req->qcaddy = NULL;
    req->qresults = NULL;
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                req->local_index, NULL);
    PMIX_RELEASE(req);
    return rc;
}

/* May the requester of this query access jdata? PMIx names the requester
 * in each query's qualifiers */
static bool query_permitted(prte_pmix_server_op_caddy_t *cd, pmix_query_t *q, prte_job_t *jdata)
{
    return prte_pmix_server_request_permitted(&cd->proct, q->qualifiers, q->nqual, jdata);
}

/* ==================================================================== *
 * Which nodes a query may tell its caller about.
 *
 * Every node in the pool came either with the DVM's own allocation, or
 * with nodes added to the general pool, which anyone may use - those
 * belong to no reservation, or to the default session - or with a
 * reservation granted to a user, whose nodes no one else may use. So a
 * reservation, and the nodes in it, are told only to those who may
 * use it (prte_pmix_server_session_usable: its owner, its group's members
 * where the group was named, root, our own user and the scheduler),
 * whether or not the query names it. Anyone else naming one
 * is refused with PMIX_ERR_NO_PERMISSIONS.
 *
 * Whether a caller may use a session can take a group lookup, so it
 * is decided once per session for the query (visible_build), not once per
 * node. Master-only, as the session table is.
 * ==================================================================== */
typedef struct {
    /* ok[i]: the session whose index is i in the session table */
    bool *ok;
    int size;
} prte_query_visible_t;

static bool session_visible(prte_pmix_server_op_caddy_t *cd, pmix_query_t *q,
                            prte_session_t *session)
{
    return (NULL == session || prte_default_session == session ||
            prte_pmix_server_session_usable(session, &cd->proct, q->qualifiers, q->nqual));
}

static int visible_build(prte_pmix_server_op_caddy_t *cd, pmix_query_t *q,
                         prte_query_visible_t *v)
{
    pmix_pointer_array_t *sessions;
    prte_session_t *session;
    int k, prc;

    v->ok = NULL;
    v->size = 0;
    prc = prte_get_allocation_sessions(&sessions);
    if (PRTE_SUCCESS != prc) {
        return prc;
    }
    if (NULL == sessions || 0 == sessions->size) {
        return PRTE_SUCCESS;
    }
    v->ok = (bool *) calloc((size_t) sessions->size, sizeof(bool));
    if (NULL == v->ok) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    v->size = sessions->size;
    for (k = 0; k < sessions->size; k++) {
        session = (prte_session_t *) pmix_pointer_array_get_item(sessions, k);
        if (NULL != session) {
            v->ok[k] = session_visible(cd, q, session);
        }
    }
    return PRTE_SUCCESS;
}

static bool visible_node(const prte_query_visible_t *v, const prte_node_t *node)
{
    prte_session_t *s = node->session;

    if (NULL == s || prte_default_session == s) {
        return true;
    }
    return 0 <= s->index && s->index < v->size && v->ok[s->index];
}

static void visible_free(prte_query_visible_t *v)
{
    free(v->ok);
    v->ok = NULL;
    v->size = 0;
}

/* The nodes allocid names (the whole pool when it names none), as
 * prte_get_allocated_nodes() gives them, with what the caller may be told
 * about in *v. PMIX_ERR_NO_PERMISSIONS for an allocation the caller may not
 * operate on; PRTE_ERR_NOT_AUTHORITATIVE, as a PRRTE code, off the master,
 * where the caller defers. Any other failure is converted. */
/* The PUs of a node the DVM can use and allocate, as a hwloc list - what
 * PMIX_AVAIL_CPUSET reports. This is not node->available: the mappers take
 * PUs out of that as they bind, so it says what is free at this moment, not
 * what the node offers. It is worked out the way node->available starts
 * out, from the topology the node's daemon reported - hwloc's allowed set,
 * which already leaves out what a cgroup or cpuset denies the daemon -
 * narrowed by the DVM's own cpu list. NULL when the node has no topology
 * yet, or the set cannot be rendered; the attribute is then left out. */
static char *node_avail_cpus(const prte_node_t *node)
{
    hwloc_cpuset_t avail;
    char *str = NULL;

    if (NULL == node->topology || NULL == node->topology->topo) {
        return NULL;
    }
    avail = prte_hwloc_base_filter_cpus(node->topology->topo);
    if (NULL == avail) {
        return NULL;
    }
    if (0 > hwloc_bitmap_list_asprintf(&str, avail)) {
        str = NULL;
    }
    hwloc_bitmap_free(avail);
    return str;
}

/* How a node differs from the topology it shares - what PMIX_TOPOLOGY_DIFF
 * reports, as hwloc's diff XML. Nodes whose hardware has the same structure
 * share one topology, and what tells them apart (a memory size, say) is kept
 * as the node's diff; without it a reader would take the first such node's
 * attributes for all of them. NULL when the node has no diff, which says it
 * is identical to the topology its index names. */
static char *node_topo_diff(const prte_node_t *node)
{
    char *xml = NULL, *str = NULL, refname[32];
    int len;

    if (NULL == node->topodiff || NULL == node->topology || NULL == node->topology->topo) {
        return NULL;
    }
    /* the reference name only labels the diff - the reader matches it to a
     * topology by the node's PMIX_TOPOLOGY_INDEX */
    snprintf(refname, sizeof(refname), "%d", node->topology->index);
    if (0 != hwloc_topology_diff_export_xmlbuffer(node->topodiff, refname, &xml, &len)) {
        /* leaving it out would say the node is identical to its topology,
         * which it is not - so say why it is missing */
        pmix_output(0, "%s could not export the topology differences of node %s",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name);
        return NULL;
    }
    str = strdup(xml);
    hwloc_free_xmlbuffer(node->topology->topo, xml);
    return str;
}

/* Is topology "index" the topology of any node in this answer? */
static bool topo_in_use(pmix_pointer_array_t *nodes, const prte_query_visible_t *visible,
                        int index)
{
    prte_node_t *node;
    int k;

    for (k = 0; k < nodes->size; k++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(nodes, k);
        if (NULL == node || !visible_node(visible, node) ||
            PRTE_NODE_STATE_DOWN == node->state ||
            PRTE_NODE_STATE_NOT_INCLUDED == node->state) {
            continue;
        }
        if (NULL != node->topology && index == node->topology->index) {
            return true;
        }
    }
    return false;
}

static int visible_alloc_nodes(prte_pmix_server_op_caddy_t *cd, pmix_query_t *q,
                               const char *allocid, pmix_pointer_array_t **nodes,
                               prte_query_visible_t *v, pmix_status_t *ret)
{
    prte_session_t *session;
    int prc;

    v->ok = NULL;
    v->size = 0;
    prc = prte_get_allocated_nodes(allocid, nodes);
    if (PRTE_SUCCESS != prc) {
        if (PRTE_ERR_NOT_AUTHORITATIVE != prc) {
            *ret = prte_pmix_convert_rc(prc);
        }
        return prc;
    }
    if (NULL != allocid) {
        prc = prte_get_allocation_session(allocid, &session);
        if (PRTE_SUCCESS != prc) {
            *ret = prte_pmix_convert_rc(prc);
            return prc;
        }
        if (!session_visible(cd, q, session)) {
            *ret = PMIX_ERR_NO_PERMISSIONS;
            return PRTE_ERR_PERM;
        }
    }
    prc = visible_build(cd, q, v);
    if (PRTE_SUCCESS != prc) {
        *ret = prte_pmix_convert_rc(prc);
    }
    return prc;
}

/* Queries for the allocation that reach the master before the DVM has
 * first started. Until then its nodes are not all known - the system
 * controller attaches to its scheduler while its PMIx server starts,
 * well before the allocation is read - so an answer then would describe
 * nodes without their slots, or none at all. They are held, and answered
 * once the DVM is first ready (prte_pmix_server_release_early_queries).
 * Only the DVM's progress thread touches the list. */
typedef struct {
    pmix_list_item_t super;
    prte_pmix_server_op_caddy_t *cd;
} prte_early_query_t;
static PMIX_CLASS_INSTANCE(prte_early_query_t, pmix_list_item_t, NULL, NULL);
static pmix_list_t early_queries = PMIX_LIST_STATIC_INIT(early_queries);

static void _query(int sd, short args, void *cbdata);

/* does the request ask for the allocation's nodes? */
static bool asks_for_allocation(prte_pmix_server_op_caddy_t *cd)
{
    size_t m, n;

    for (m = 0; m < cd->nqueries; m++) {
        for (n = 0; NULL != cd->queries[m].keys && NULL != cd->queries[m].keys[n]; n++) {
            if (PMIx_Check_key(cd->queries[m].keys[n], PMIX_QUERY_ALLOCATION)) {
                return true;
            }
        }
    }
    return false;
}

/* The DVM is going without ever having started: answer the held
 * queries, which otherwise would wait for an answer that never comes */
void prte_pmix_server_drop_early_queries(void)
{
    prte_early_query_t *eq;

    while (NULL != (eq = (prte_early_query_t *) pmix_list_remove_first(&early_queries))) {
        eq->cd->infocbfunc(PMIX_ERR_UNREACH, NULL, 0, eq->cd->cbdata, NULL, NULL);
        PMIX_RELEASE(eq->cd);
        PMIX_RELEASE(eq);
    }
}

void prte_pmix_server_release_early_queries(void)
{
    prte_early_query_t *eq;

    while (NULL != (eq = (prte_early_query_t *) pmix_list_remove_first(&early_queries))) {
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s answering a query held until the DVM was ready",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        prte_event_set(prte_event_base, &(eq->cd->ev), -1, PRTE_EV_WRITE, _query, eq->cd);
        PMIX_POST_OBJECT(eq->cd);
        prte_event_active(&(eq->cd->ev), PRTE_EV_WRITE, 1);
        PMIX_RELEASE(eq);
    }
}

static void _query(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    pmix_query_t *q;
    pmix_status_t ret = PMIX_SUCCESS;
    void *results, *plist, *stack, *cache;
    prte_query_results_t *qr = NULL;
    prte_setop_t *setop;
    prte_pset_t *dpset;
    char **psets;
    bool dflag;
    pmix_pointer_array_t *alloc_nodes, *dvm_nodes, *alloc_sessions;
    pmix_nspace_t jobid;
    prte_job_t *jdata;
    prte_node_t *node, *ndptr;
    int j, k, rc, prc;
    size_t m, n, p;
    /* keys this daemon cannot answer, bound for the master.  Sized to the
     * total number of keys asked for, so a deferral never has to grow it. */
    pmix_query_t *dq = NULL;
    size_t ndq = 0, nq_alloc = 0;
    uint32_t key, nodeid, sessionid = UINT32_MAX, nslots;
    char **nspaces, *hostname, *uri;
    char *hostbuf = NULL; /* our copy of a PMIX_HOSTNAME qualifier, in our form */
    char *cmdline;
    const char *allocid;
#ifdef PMIX_ALLOC_PROPERTY
    const char *allocprop;
#endif
    /* what the caller may be told about, for the arm answering a key -
     * built by visible_alloc_nodes() and freed when the key is done */
    prte_query_visible_t visible = {NULL, 0};
    char **ans, *tmp;
    size_t nkeys = 0;
    char *psetname;
    prte_app_context_t *app;
    prte_session_t *session;
    int matched;
    /* set when a qualifier names something only the master can resolve, so
     * every key of that query goes to the master rather than being answered
     * out of state this daemon does not have */
    bool defer_query;
    pmix_proc_info_t *procinfo;
    prte_proc_state_t pstate;
    pid_t ppid;
    prte_exit_code_t pexit;
    /* PMIx initializes this before anything in PMIx_Info_list_convert() can
     * fail, but every path to the done: label depends on that and the early
     * ones reach it having never touched this - so initialize it here rather
     * than rely on the callee to initialize its caller's stack */
    pmix_data_array_t dry = PMIX_DATA_ARRAY_STATIC_INIT;
    prte_proc_t *proct;
    pmix_proc_t *proc;
    size_t sz;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    /* the allocation is not known until the DVM has first started */
    if (PRTE_PROC_IS_MASTER && !prte_dvm_started && asks_for_allocation(cd)) {
        prte_early_query_t *eq = PMIX_NEW(prte_early_query_t);

        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s holding a query for the allocation until the DVM is ready",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        eq->cd = cd;
        pmix_list_append(&early_queries, &eq->super);
        return;
    }

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s processing query",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    /* On the master nothing ever defers, so do not pay for the array there.
     * Elsewhere, count the keys first: a deferral must not fail, and a
     * fixed-size array bounded by the key count cannot. */
    if (!PRTE_PROC_IS_MASTER) {
        for (m = 0; m < cd->nqueries; m++) {
            q = &cd->queries[m];
            if (NULL == q->keys) {
                continue;
            }
            for (n = 0; NULL != q->keys[n]; n++) {
                ++nq_alloc;
            }
        }
        if (0 < nq_alloc) {
            PMIX_QUERY_CREATE(dq, nq_alloc);
        }
    }

    /* DPP: one result list per query - see prte_query_results_t */
    qr = qresults_create(cd->nqueries, nq_alloc);
    if (NULL == qr || (0 < nq_alloc && NULL == qr->dq_origin)) {
        qresults_free(qr);
        if (NULL != dq) {
            PMIX_QUERY_FREE(dq, nq_alloc);
        }
        cd->infocbfunc(PMIX_ERR_OUT_OF_RESOURCE, NULL, 0, cd->cbdata, NULL, NULL);
        PMIX_RELEASE(cd);
        return;
    }
    results = NULL;

    /* see what they wanted */
    for (m = 0; m < cd->nqueries; m++) {
        q = &cd->queries[m];
        results = qr->lists[m];
        defer_query = false;
        hostname = NULL;
        free(hostbuf);
        hostbuf = NULL;
        nodeid = UINT32_MAX;
        /* every qualifier is scoped to the query that carried it, and this
         * one was the exception: initialized once at its declaration, a
         * session id given on one query went on selecting jobs for every
         * query behind it in the same PMIx_Query_info */
        sessionid = UINT32_MAX;
        psetname = NULL;
        allocid = NULL;
#ifdef PMIX_ALLOC_PROPERTY
        allocprop = NULL;
#endif
        /* default to the requestor's jobid */
        PMIX_LOAD_NSPACE(jobid, cd->proct.nspace);
        /* see if they provided any qualifiers */
        if (NULL != q->qualifiers && 0 < q->nqual) {
            for (n = 0; n < q->nqual; n++) {
                pmix_output_verbose(2, prte_pmix_server_globals.output,
                                    "%s qualifier key \"%s\" : value \"%s\"",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), q->qualifiers[n].key,
                                    (q->qualifiers[n].value.type == PMIX_STRING
                                         ? q->qualifiers[n].value.data.string
                                         : "(not a string)"));

                if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_NSPACE)) {
                    char *nsq;
                    if (!qual_string(&q->qualifiers[n], &nsq, true)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    // the nspace could be NULL, indicating that this is a
                    // wildcard request - if so, then ignore it here
                    if (NULL == nsq || 0 == strlen(nsq)) {
                        PMIX_LOAD_NSPACE(jobid, NULL);
                        continue;
                    }
                    /* Never trust the namespace string that is provided.
                     * First check to see if we know about this namespace. If
                     * not then return an error. If so then continue on.
                     */
                    /* Make sure the qualifier namespace exists */
                    matched = 0;
                    for (k = 0; k < prte_job_data->size; k++) {
                        jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, k);
                        if (NULL != jdata) {
                            if (PMIX_CHECK_NSPACE(nsq, jdata->nspace)) {
                                matched = 1;
                                break;
                            }
                        }
                    }
                    if (0 == matched) {
                        pmix_output_verbose(2, prte_pmix_server_globals.output,
                                            "%s qualifier key \"%s\" : value \"%s\" is an unknown namespace",
                                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), q->qualifiers[n].key,
                                            nsq);
                        /* Off the master "I have never heard of this namespace"
                         * is a statement about this daemon, not about the DVM:
                         * the launch message reaches every daemon, but a tool's
                         * job lives only on the master and the daemon the tool
                         * attached to, and a daemon may not have processed a
                         * launch yet, or joined the DVM after it - the same
                         * reason the proc-table arm below defers rather than
                         * answering NOT_FOUND.
                         * Rejecting it here as a client error made the answer
                         * to one query depend on which node the client landed
                         * on, and did it before any key could reach the
                         * deferral that exists for exactly this.  The master
                         * has heard of every job, so there the refusal is the
                         * truth and stands. */
                        if (PRTE_PROC_IS_MASTER) {
                            ret = PMIX_ERR_BAD_PARAM;
                            goto done;
                        }
                        defer_query = true;
                        PMIX_LOAD_NSPACE(jobid, nsq);
                        continue;
                    }

                    PMIX_LOAD_NSPACE(jobid, jdata->nspace);
                    if (PMIX_NSPACE_INVALID(jobid)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }

                } else if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_GROUP_ID)) {
                    char *grpq;
                    prte_pmix_server_pset_t *ps;
                    /* Never trust the group string that is provided.
                     * First check to see if we know about this group. If
                     * not then return an error. If so then continue on.
                     */
                    if (!qual_string(&q->qualifiers[n], &grpq, false)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    /* Make sure the qualifier group exists */
                    matched = 0;
                    PMIX_LIST_FOREACH(ps, &prte_pmix_server_globals.groups, prte_pmix_server_pset_t)
                    {
                        if (NULL != ps->name && PMIX_CHECK_NSPACE(grpq, ps->name)) {
                            matched = 1;
                            break;
                        }
                    }
                    if (0 == matched) {
                        pmix_output_verbose(2, prte_pmix_server_globals.output,
                                            "%s qualifier key \"%s\" : value \"%s\" is an unknown group",
                                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), q->qualifiers[n].key,
                                            grpq);
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    PMIX_LOAD_NSPACE(jobid, grpq);
                    if (PMIX_NSPACE_INVALID(jobid)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }

                } else if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_HOSTNAME)) {
                    if (!qual_string(&q->qualifiers[n], &hostname, false)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    /* a client's name for a host enters here, and is
                     * compared with node names that have already lost
                     * their domain - so it loses it too.  The qualifier is
                     * the client's, and a deferred key relays it as given,
                     * so work on a copy. */
                    free(hostbuf);
                    hostbuf = strdup(hostname);
                    if (NULL == hostbuf) {
                        ret = PMIX_ERR_NOMEM;
                        goto done;
                    }
                    prte_hostname_strip_domain(hostbuf);
                    hostname = hostbuf;

                } else if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_NODEID)) {
                    rc = PMIx_Value_get_number(&q->qualifiers[n].value, &nodeid, PMIX_UINT32);
                    if (PMIX_SUCCESS != rc) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }

                } else if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_PSET_NAME)) {
                    if (!qual_string(&q->qualifiers[n], &psetname, false)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    /* DPP: report the pset the query is about */
                    PMIX_INFO_LIST_ADD(rc, results, PMIX_PSET_NAME, psetname, PMIX_STRING);

                } else if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_SESSION_ID)) {
                    rc = PMIx_Value_get_number(&q->qualifiers[n].value, &sessionid, PMIX_UINT32);
                    if (PMIX_SUCCESS != rc) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }

                } else if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_ALLOC_ID)) {
                    if (!qual_string(&q->qualifiers[n], (char **) &allocid, false)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }

#ifdef PMIX_ALLOC_PROPERTY
                } else if (PMIX_CHECK_KEY(&q->qualifiers[n], PMIX_ALLOC_PROPERTY)) {
                    if (!qual_string(&q->qualifiers[n], (char **) &allocprop, false)) {
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
#endif
                }

            }
        }
        /* DPP: echo the qualifiers into this query's results, after any
         * PMIX_PSET_NAME echo above and before the answers - the layout
         * the DPP MPI layer parses */
        if (NULL != q->qualifiers && 0 < q->nqual) {
            pmix_data_array_t quals;
            quals.type = PMIX_INFO;
            quals.size = q->nqual;
            quals.array = q->qualifiers;
            PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_QUALIFIERS, &quals, PMIX_DATA_ARRAY);
        }
        /* A query about another job needs its requester to be allowed that
         * job. A job this daemon does not know goes to the master, which
         * does, and checks it there; a group name in place of a job names
         * no job at all */
        if (!defer_query && !PMIX_NSPACE_INVALID(jobid) &&
            !PMIX_CHECK_NSPACE(jobid, cd->proct.nspace) &&
            NULL != (jdata = prte_get_job_data_object(jobid)) &&
            !query_permitted(cd, q, jdata)) {
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s query refused: requester may not access %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), jobid);
            ret = PMIX_ERR_NO_PERMISSIONS;
            goto done;
        }
        /* The walk below runs to the array's NULL terminator, so a query
         * carrying no keys at all is a NULL dereference - and the counting
         * pass above already screens for it.  PMIx screens it too, in
         * pmix_parse_localquery(), which is why the upcall never delivers
         * one; but pmix_server_query_request() unpacks queries straight off
         * the wire, and the PMIX_QUERY unpacker leaves "keys" NULL whenever
         * the peer declared zero of them, reporting success. */
        if (NULL == q->keys) {
            continue;
        }
        for (n = 0; NULL != q->keys[n]; n++) {
            ++nkeys;
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s processing key %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), q->keys[n]);

            if (defer_query) {
                goto defer;
            }

            if (PMIx_Check_key(q->keys[n], PMIX_QUERY_NAMESPACES)) {
                /* get the current jobids */
                nspaces = NULL;
                for (k = 0; k < prte_job_data->size; k++) {
                    jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, k);
                    if (NULL == jdata) {
                        continue;
                    }
                    /* don't show the DVM's own daemon job, nor a job the
                     * requester may not access */
                    if (!PMIX_CHECK_NSPACE(PRTE_PROC_MY_NAME->nspace, jdata->nspace) &&
                        query_permitted(cd, q, jdata)) {
                        PMIx_Argv_append_nosize(&nspaces, jdata->nspace);
                    }
                }
                /* join the results into a single comma-delimited string */
                tmp = PMIx_Argv_join(nspaces, ',');
                PMIx_Argv_free(nspaces);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_NAMESPACES, tmp, PMIX_STRING);
                free(tmp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_NAMESPACE_INFO)) {
                PMIX_INFO_LIST_START(cache);
                /* get the current jobids */
                for (k = 0; k < prte_job_data->size; k++) {
                    jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, k);
                    if (NULL == jdata) {
                        continue;
                    }
                    // if the session ID was given, then ignore jobs not from that session.
                    // A job's session pointer is optional - the launch path falls back to
                    // prte_default_session where it finds none - so a job that has none
                    // belongs to no session the caller can have named
                    if (UINT32_MAX != sessionid &&
                        (NULL == jdata->session || jdata->session->session_id != sessionid)) {
                        continue;
                    }
                    /* nor jobs the requester may not access */
                    if (!query_permitted(cd, q, jdata)) {
                        continue;
                    }
                    PMIX_INFO_LIST_START(stack);
                    /* add the nspace name */
                    PMIX_INFO_LIST_ADD(rc, stack, PMIX_NSPACE, jdata->nspace, PMIX_STRING);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_INFO_LIST_RELEASE(stack);
                        PMIX_INFO_LIST_RELEASE(cache);
                        goto done;
                    }
                    /* add the cmd line */
                    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
                    if (NULL == app) {
                        ret = PMIX_ERR_NOT_FOUND;
                        PMIX_INFO_LIST_RELEASE(stack);
                        PMIX_INFO_LIST_RELEASE(cache);
                        goto done;
                    }
                    cmdline = PMIx_Argv_join(app->argv, ' ');
                    PMIX_INFO_LIST_ADD(rc, stack, PMIX_CMD_LINE, cmdline, PMIX_STRING);
                    free(cmdline);
                    /* add the job size */
                    PMIX_INFO_LIST_ADD(rc, stack, PMIX_JOB_SIZE, &jdata->num_procs, PMIX_UINT32);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_INFO_LIST_RELEASE(stack);
                        PMIX_INFO_LIST_RELEASE(cache);
                        goto done;
                    }
                    /* construct info on each process in the job */
                    for (j=0; j < jdata->procs->size; j++) {
                        proct = (prte_proc_t*)pmix_pointer_array_get_item(jdata->procs, j);
                        if (NULL == proct) {
                            continue;
                        }
                        PMIX_INFO_LIST_START(plist);
                        /* add the proc's rank */
                        PMIX_INFO_LIST_ADD(rc, plist, PMIX_RANK, &proct->name.rank, PMIX_PROC_RANK);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_ERROR_LOG(rc);
                            PMIX_INFO_LIST_RELEASE(stack);
                            PMIX_INFO_LIST_RELEASE(plist);
                            PMIX_INFO_LIST_RELEASE(cache);
                            goto done;
                        }
                        /* add the proc's hostname.  A proc has no node until the
                         * mapper places it, and this loop walks every job in the
                         * array including one still being mapped - the proc table
                         * below makes the same check and this did not */
                        if (NULL != proct->node && NULL != proct->node->name) {
                            PMIX_INFO_LIST_ADD(rc, plist, PMIX_HOSTNAME, proct->node->name,
                                               PMIX_STRING);
                            if (PMIX_SUCCESS != rc) {
                                PMIX_ERROR_LOG(rc);
                                PMIX_INFO_LIST_RELEASE(stack);
                                PMIX_INFO_LIST_RELEASE(plist);
                                PMIX_INFO_LIST_RELEASE(cache);
                                goto done;
                            }
                        }
                        /* add the proc's local rank */
                        PMIX_INFO_LIST_ADD(rc, plist, PMIX_LOCAL_RANK, &proct->local_rank, PMIX_UINT16);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_ERROR_LOG(rc);
                            PMIX_INFO_LIST_RELEASE(stack);
                            PMIX_INFO_LIST_RELEASE(plist);
                            PMIX_INFO_LIST_RELEASE(cache);
                            goto done;
                        }
                        /* add to the stack */
                        PMIX_INFO_LIST_CONVERT(rc, plist, &dry);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_ERROR_LOG(rc);
                            PMIX_INFO_LIST_RELEASE(stack);
                            PMIX_INFO_LIST_RELEASE(plist);
                            PMIX_INFO_LIST_RELEASE(cache);
                            goto done;
                        }
                        PMIX_INFO_LIST_RELEASE(plist);
                        PMIX_INFO_LIST_ADD(rc, stack, PMIX_PROC_INFO_ARRAY, &dry, PMIX_DATA_ARRAY);
                        PMIX_DATA_ARRAY_DESTRUCT(&dry);
                    }
                    /* add the result to our cache */
                    PMIX_INFO_LIST_CONVERT(rc, stack, &dry);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_INFO_LIST_RELEASE(stack);
                        PMIX_INFO_LIST_RELEASE(cache);
                        goto done;
                    }
                    PMIX_INFO_LIST_RELEASE(stack);
                    PMIX_INFO_LIST_ADD(rc, cache, PMIX_JOB_INFO_ARRAY, &dry, PMIX_DATA_ARRAY);
                    PMIX_DATA_ARRAY_DESTRUCT(&dry);
                }
                /* add our findings to the results */
                PMIX_INFO_LIST_CONVERT(rc, cache, &dry);
                if (PMIX_SUCCESS != rc && PMIX_ERR_EMPTY != rc) {
                    // if the array is empty, then there is nothing wrong - we
                    // simply didn't find any runnning jobs
                    // otherwise, report the error and abort
                    PMIX_ERROR_LOG(rc);
                    PMIX_INFO_LIST_RELEASE(cache);
                    goto done;
                }
                PMIX_INFO_LIST_RELEASE(cache);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_NAMESPACE_INFO, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_SPAWN_SUPPORT)) {
                ans = NULL;
                PMIx_Argv_append_nosize(&ans, PMIX_HOST);
                PMIx_Argv_append_nosize(&ans, PMIX_HOSTFILE);
                PMIx_Argv_append_nosize(&ans, PMIX_ADD_HOST);
                PMIx_Argv_append_nosize(&ans, PMIX_ADD_HOSTFILE);
                /* not a PMIx attribute: PMIx has no standard way to say
                 * "start a daemon on a node I already hold". It is still a
                 * spawn directive this DVM honors, and a tool that wants to
                 * know whether it can use it has nowhere else to ask. */
                PMIx_Argv_append_nosize(&ans, PRTE_ACTIVATE_HOSTS);
                PMIx_Argv_append_nosize(&ans, PMIX_PREFIX);
                PMIx_Argv_append_nosize(&ans, PMIX_WDIR);
                /* deliberately not PMIX_MAPPER: naming a mapping component
                 * is not a directive PRRTE can act on - the mapping policy
                 * IS the choice of mapper - and a spawn carrying it is
                 * refused, so advertising it here would be a promise we
                 * break at the next call */
                PMIx_Argv_append_nosize(&ans, PMIX_PPR);
                PMIx_Argv_append_nosize(&ans, PMIX_MAPBY);
                PMIx_Argv_append_nosize(&ans, PMIX_RANKBY);
                PMIx_Argv_append_nosize(&ans, PMIX_BINDTO);
                PMIx_Argv_append_nosize(&ans, PMIX_MEMBIND);
                PMIx_Argv_append_nosize(&ans, PMIX_COSPAWN_APP);
                /* create the return kv */
                tmp = PMIx_Argv_join(ans, ',');
                PMIx_Argv_free(ans);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_SPAWN_SUPPORT, tmp, PMIX_STRING);
                free(tmp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_DEBUG_SUPPORT)) {
                ans = NULL;
                PMIx_Argv_append_nosize(&ans, PMIX_DEBUG_STOP_IN_INIT);
                PMIx_Argv_append_nosize(&ans, PMIX_DEBUG_STOP_IN_APP);
#if PRTE_HAVE_STOP_ON_EXEC
                PMIx_Argv_append_nosize(&ans, PMIX_DEBUG_STOP_ON_EXEC);
#endif
                PMIx_Argv_append_nosize(&ans, PMIX_DEBUG_TARGET);
                /* create the return kv */
                tmp = PMIx_Argv_join(ans, ',');
                PMIx_Argv_free(ans);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_DEBUG_SUPPORT, tmp, PMIX_STRING);
                free(tmp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_HWLOC_XML_V1)) {
                if (NULL != prte_hwloc_topology) {
                    char *xmlbuffer = NULL;
                    int len;
                    /* get it from the v2 API */
                    if (0 != hwloc_topology_export_xmlbuffer(prte_hwloc_topology, &xmlbuffer, &len,
                                                             HWLOC_TOPOLOGY_EXPORT_XML_FLAG_V1)) {
                        continue;
                    }
                    PMIX_INFO_LIST_ADD(rc, results, PMIX_HWLOC_XML_V1, xmlbuffer, PMIX_STRING);
                    /* hwloc allocated it, and where hwloc was built against
                     * libxml2 it came from libxml2's allocator - which an
                     * application may replace with xmlMemSetup().  Only
                     * hwloc knows which of its two exporters produced this
                     * buffer, so only hwloc can release it. */
                    hwloc_free_xmlbuffer(prte_hwloc_topology, xmlbuffer);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        goto done;
                    }
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_HWLOC_XML_V2)) {
                if (NULL != prte_hwloc_topology) {
                    char *xmlbuffer = NULL;
                    int len;
                    if (0 != hwloc_topology_export_xmlbuffer(prte_hwloc_topology, &xmlbuffer, &len, 0)) {
                        continue;
                    }
                    PMIX_INFO_LIST_ADD(rc, results, PMIX_HWLOC_XML_V2, xmlbuffer, PMIX_STRING);
                    hwloc_free_xmlbuffer(prte_hwloc_topology, xmlbuffer);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        goto done;
                    }
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_PROC_URI)) {
                /* they want our URI */
                PMIX_INFO_LIST_ADD(rc, results, PMIX_PROC_URI, prte_process_info.my_hnp_uri, PMIX_STRING);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_SERVER_URI)) {
                /* they want the PMIx URI */
                if (NULL != hostname) {
                    /* find the node object */
                    node = NULL;
                    for (k = 0; k < prte_node_pool->size; k++) {
                        ndptr = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, k);
                        if (NULL == ndptr) {
                            continue;
                        }
                        if (0 == strcmp(hostname, ndptr->name)) {
                            node = ndptr;
                            break;
                        }
                    }
                    if (NULL == node) {
                        /* unknown node */
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    /* we want the info for the server on that node */
                    if (NULL == node->daemon) {
                        /* not found */
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    proct = node->daemon;
                } else if (UINT32_MAX != nodeid) {
                    /* get the node object at that index */
                    node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, nodeid);
                    if (NULL == node) {
                        /* bad index */
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    /* we want the info for the server on that node */
                    if (NULL == node->daemon) {
                        /* not found */
                        ret = PMIX_ERR_BAD_PARAM;
                        goto done;
                    }
                    proct = node->daemon;
                } else {
                    /* send them ours */
                    proct = prte_get_proc_object(PRTE_PROC_MY_NAME);
                    if (NULL == proct) {
                        ret = PMIX_ERR_NOT_FOUND;
                        goto done;
                    }
                }
                /* Only our own server is ours to describe. A PMIx server
                 * takes connections from its own node, over its local
                 * socket, so another node's address is of no use to the
                 * tool asking - and we no longer collect them */
                if (!PMIX_CHECK_PROCID(&proct->name, PRTE_PROC_MY_NAME)) {
                    ret = PMIX_ERR_NOT_SUPPORTED;
                    goto done;
                }
                /* get the server uri value - we can block here as we are in
                 * an PRTE progress thread. PMIX_MYSERVER_URI is the URI a
                 * tool of this PMIx release connects to: the local socket's.
                 * PMIX_SERVER_URI is the TCP one when the server also takes
                 * peers of earlier releases */
                PRTE_MODEX_RECV_VALUE_OPTIONAL(rc, PMIX_MYSERVER_URI, &proct->name,
                                               (char **) &uri, PMIX_STRING);
                if (PMIX_SUCCESS != rc) {
                    /* the macro yields a PMIx status - it is already in the
                     * space this function returns. Running it through
                     * prte_pmix_convert_rc() converts the wrong direction
                     * and turned every failure here into PMIX_ERROR. */
                    ret = rc;
                    goto done;
                }
                PMIX_INFO_LIST_ADD(rc, results, PMIX_SERVER_URI, uri, PMIX_STRING);
                free(uri);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_PROC_TABLE)) {
                /* construct a list of values with prte_proc_info_t
                 * entries for each proc in the indicated job */
                jdata = prte_get_job_data_object(jobid);
                if (NULL == jdata || 0 == jdata->num_procs) {
                    /* "I have never heard of this job" is a statement about
                     * this daemon, not about the DVM: a tool's job lives only
                     * on the master and the daemon it attached to, and a
                     * daemon may not have processed a launch yet, or joined
                     * after it. The master has heard of all of them. */
                    if (!PRTE_PROC_IS_MASTER) {
                        goto defer;
                    }
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                /* cycle thru the job and create an entry for each proc */
                PMIX_DATA_ARRAY_CONSTRUCT(&dry, jdata->num_procs, PMIX_PROC_INFO);
                procinfo = (pmix_proc_info_t*)dry.array;
                p = 0;
                for (k = 0; k < jdata->procs->size; k++) {
                    proct = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, k);
                    if (NULL == proct) {
                        continue;
                    }
                    /* this table spans the whole job, so off the master it
                     * reaches procs this daemon does not host - and their
                     * pid, state and exit code are the launch message's
                     * snapshot, which never changes again.  The first one
                     * ends the branch and the key goes to the master. */
                    prc = prte_get_proc_runtime_state(proct, &pstate, &ppid, &pexit);
                    if (PRTE_ERR_NOT_AUTHORITATIVE == prc) {
                        PMIX_DATA_ARRAY_DESTRUCT(&dry);
                        goto defer;
                    }
                    if (PRTE_SUCCESS != prc) {
                        PMIX_DATA_ARRAY_DESTRUCT(&dry);
                        ret = prte_pmix_convert_rc(prc);
                        goto done;
                    }
                    PMIX_LOAD_PROCID(&procinfo[p].proc, proct->name.nspace, proct->name.rank);
                    if (NULL != proct->node && NULL != proct->node->name) {
                        procinfo[p].hostname = strdup(proct->node->name);
                    }
                    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps,
                                                                             proct->app_idx);
                    if (NULL != app && NULL != app->app) {
                        if (pmix_path_is_absolute(app->app)) {
                            procinfo[p].executable_name = strdup(app->app);
                        } else {
                            procinfo[p].executable_name = pmix_os_path(false, app->cwd, app->app, NULL);
                        }
                    }
                    procinfo[p].pid = ppid;
                    procinfo[p].exit_code = pexit;
                    procinfo[p].state = prte_pmix_convert_state(pstate);
                    ++p;
                }
                /* num_procs is a vpid SPAN, not a count: a bootstrap DVM
                 * takes each daemon's vpid from its node's pool index, and a
                 * job caught part-way through mapping has not filled every
                 * rank yet.  Either way the array has holes, and the entries
                 * they leave behind are zero-constructed - an empty nspace
                 * at rank 0, in state and pid 0 - which a client cannot tell
                 * from a real proc.  Report the entries we filled.
                 *
                 * None at all is not an empty table: PMIx refuses to copy a
                 * zero-length array, and the destructor that would give the
                 * block back does nothing when it is told the size is zero.
                 * So that case answers, and frees, on its own. */
                if (0 == p) {
                    PMIX_DATA_ARRAY_DESTRUCT(&dry);
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                dry.size = p;
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_PROC_TABLE, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_LOCAL_PROC_TABLE)) {
                /* construct a list of values with prte_proc_info_t
                 * entries for each LOCAL proc in the indicated job */
                jdata = prte_get_job_data_object(jobid);
                if (NULL == jdata) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                /* Check if there are any entries in local proctable */
                if (0 == jdata->num_local_procs) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                /* cycle thru the job and create an entry for each proc */
                PMIX_DATA_ARRAY_CONSTRUCT(&dry, jdata->num_local_procs, PMIX_PROC_INFO);
                procinfo = (pmix_proc_info_t *) dry.array;
                p = 0;
                for (k = 0; k < jdata->procs->size; k++) {
                    proct = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, k);
                    if (NULL == proct) {
                        continue;
                    }
                    if (PRTE_FLAG_TEST(proct, PRTE_PROC_FLAG_LOCAL)) {
                        /* every entry here is a proc this daemon hosts, so
                         * the accessor cannot refuse - but it is still how
                         * the read is spelled, because "local" is exactly
                         * the condition under which it succeeds */
                        prc = prte_get_proc_runtime_state(proct, &pstate, &ppid, &pexit);
                        if (PRTE_SUCCESS != prc) {
                            PMIX_DATA_ARRAY_DESTRUCT(&dry);
                            ret = prte_pmix_convert_rc(prc);
                            goto done;
                        }
                        PMIX_LOAD_PROCID(&procinfo[p].proc, proct->name.nspace, proct->name.rank);
                        if (NULL != proct->node && NULL != proct->node->name) {
                            procinfo[p].hostname = strdup(proct->node->name);
                        }
                        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps,
                                                                                 proct->app_idx);
                        if (NULL != app && NULL != app->app) {
                            if (pmix_path_is_absolute(app->app)) {
                                procinfo[p].executable_name = strdup(app->app);
                            } else {
                                procinfo[p].executable_name = pmix_os_path(false, app->cwd, app->app, NULL);
                            }
                        }
                        procinfo[p].pid = ppid;
                        procinfo[p].exit_code = pexit;
                        procinfo[p].state = prte_pmix_convert_state(pstate);
                        ++p;
                    }
                }
                /* same as the table above: report the entries we filled,
                 * not the ones we allocated room for, and answer none of
                 * them as not-found rather than as an empty array */
                if (0 == p) {
                    PMIX_DATA_ARRAY_DESTRUCT(&dry);
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                dry.size = p;
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_LOCAL_PROC_TABLE, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_NUM_PSETS)) {
                sz = pmix_list_get_size(&prte_pmix_server_globals.psets);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_NUM_PSETS, &sz, PMIX_SIZE);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_PSET_NAMES)) {
                /* DPP: all psets known to the setop server, optionally only
                 * those whose range is the namespace given as qualifier */
                char *nspace = NULL;
                ans = NULL;
                for (p = 0; p < q->nqual; p++) {
                    if (PMIX_CHECK_KEY(&q->qualifiers[p], PMIX_NSPACE)) {
                        if (PMIX_PROC_NSPACE == q->qualifiers[p].value.type) {
                            nspace = (char *) q->qualifiers[p].value.data.nspace;
                        } else if (PMIX_STRING == q->qualifiers[p].value.type) {
                            nspace = q->qualifiers[p].value.data.string;
                        }
                        break;
                    }
                }
                for (k = 0; k < prte_psets->size; k++) {
                    dpset = (prte_pset_t *) pmix_pointer_array_get_item(prte_psets, k);
                    if (NULL == dpset) {
                        continue;
                    }
                    if (NULL == nspace || 0 == strlen(nspace) ||
                        (PRTE_FLAG_TEST(dpset, PRTE_PSET_FLAG_RANGE_NAMESPACE) &&
                         0 == strcmp(dpset->range_specifier, nspace))) {
                        PMIx_Argv_append_nosize(&ans, dpset->name);
                    }
                }
                if (NULL != ans) {
                    tmp = PMIx_Argv_join(ans, ',');
                    PMIx_Argv_free(ans);
                    ans = NULL;
                    PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_PSET_NAMES, tmp, PMIX_STRING);
                    free(tmp);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        goto done;
                    }
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_PSET_MEMBERSHIP)) {
                /* DPP: membership of the pset named as qualifier; an
                 * unknown pset simply gives no result */
                if (NULL == psetname || NULL == (dpset = prte_get_pset_object(psetname))) {
                    continue;
                }
                PMIX_DATA_ARRAY_CONSTRUCT(&dry, dpset->num_members, PMIX_PROC);
                if (0 < dpset->num_members) {
                    memcpy(dry.array, dpset->members, dpset->num_members * sizeof(pmix_proc_t));
                }
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_PSET_MEMBERSHIP, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_LAUNCH_PSET)) {
                /* DPP: the pset through which the given proc was launched */
                pmix_proc_t *qual_proc = NULL;
                for (p = 0; p < q->nqual; p++) {
                    if (PMIX_CHECK_KEY(&q->qualifiers[p], PMIX_PROCID) &&
                        PMIX_PROC == q->qualifiers[p].value.type) {
                        qual_proc = q->qualifiers[p].value.data.proc;
                        break;
                    }
                }
                if (NULL == qual_proc) {
                    continue;
                }
                dflag = false;
                for (k = 0; k < prte_psets->size && !dflag; k++) {
                    dpset = (prte_pset_t *) pmix_pointer_array_get_item(prte_psets, k);
                    if (NULL == dpset) {
                        continue;
                    }
                    if (!PRTE_FLAG_TEST(dpset, PRTE_PSET_FLAG_ADD) &&
                        !PRTE_FLAG_TEST(dpset, PRTE_PSET_FLAG_ORIGIN)) {
                        continue;
                    }
                    for (p = 0; p < dpset->num_members; p++) {
                        if (PMIX_CHECK_PROCID(&dpset->members[p], qual_proc)) {
                            PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_LAUNCH_PSET, dpset->name, PMIX_STRING);
                            dflag = true;
                            break;
                        }
                    }
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_PSET_SOURCE_OP)) {
                /* DPP: the set operation that created the pset */
                if (NULL != psetname && NULL != (dpset = prte_get_pset_object(psetname))) {
                    pmix_alloc_directive_t op = prte_pset_get_op(dpset);
                    PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_PSET_SOURCE_OP, &op, PMIX_UINT8);
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_PSETOP_TYPE) ||
                       PMIx_Check_key(q->keys[n], PMIX_QUERY_PSETOP_OUTPUT) ||
                       PMIx_Check_key(q->keys[n], PMIX_QUERY_PSETOP_INPUT)) {
                /* DPP: the pending set operation that involves the pset given
                 * as qualifier */
                if (0 == prte_num_setops || NULL == psetname ||
                    NULL == prte_get_pset_object(psetname)) {
                    continue;
                }
                dflag = false;
                setop = NULL;
                for (k = 0; k < prte_setops->size && !dflag; k++) {
                    setop = (prte_setop_t *) pmix_pointer_array_get_item(prte_setops, k);
                    if (NULL == setop || PRTE_SETOP_STATE_PENDING != setop->state) {
                        continue;
                    }
                    for (p = 0; p < setop->n_output_names && !dflag; p++) {
                        if (0 == strcmp(setop->output_names[p], psetname)) {
                            dflag = true;
                        }
                    }
                    for (p = 0; p < setop->n_input_names && !dflag; p++) {
                        if (0 == strcmp(setop->input_names[p], psetname)) {
                            dflag = true;
                        }
                    }
                }
                if (!dflag) {
                    /* no pending set operation for this pset */
                    continue;
                }
                if (PMIx_Check_key(q->keys[n], PMIX_QUERY_PSETOP_TYPE)) {
                    PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_PSETOP_TYPE, &setop->op, PMIX_UINT8);
                } else {
                    bool input = PMIx_Check_key(q->keys[n], PMIX_QUERY_PSETOP_INPUT);
                    size_t nn = input ? setop->n_input_names : setop->n_output_names;
                    char **names = input ? setop->input_names : setop->output_names;
                    psets = NULL;
                    for (p = 0; p < nn; p++) {
                        PMIx_Argv_append_nosize(&psets, names[p]);
                    }
                    tmp = (NULL == psets) ? strdup("") : PMIx_Argv_join(psets, ',');
                    PMIx_Argv_free(psets);
                    PMIX_INFO_LIST_ADD(rc, results, q->keys[n], tmp, PMIX_STRING);
                    free(tmp);
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_ALLOCATED_NODELIST)) {
                /* DPP: all nodes in the pool */
                ans = NULL;
                for (k = 0; k < prte_node_pool->size; k++) {
                    node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, k);
                    if (NULL != node) {
                        PMIx_Argv_append_nosize(&ans, node->name);
                    }
                }
                tmp = (NULL == ans) ? strdup("") : PMIx_Argv_join(ans, ',');
                PMIx_Argv_free(ans);
                ans = NULL;
                PMIX_INFO_LIST_ADD(rc, results, PMIX_ALLOCATED_NODELIST, tmp, PMIX_STRING);
                free(tmp);

            } else if (PMIx_Check_key(q->keys[n], PMIX_NODE_MAP) ||
                       PMIx_Check_key(q->keys[n], PMIX_PROC_MAP)) {
                /* DPP: the node list (NODE_MAP) or the per-node rank lists
                 * (PROC_MAP, ';'-separated) of the job given as qualifier */
                char *nspace = NULL;
                prte_proc_t *pptr;
                char **micro;
                for (p = 0; p < q->nqual; p++) {
                    if (PMIX_CHECK_KEY(&q->qualifiers[p], PMIX_NSPACE)) {
                        if (PMIX_PROC_NSPACE == q->qualifiers[p].value.type) {
                            nspace = (char *) q->qualifiers[p].value.data.nspace;
                        } else if (PMIX_STRING == q->qualifiers[p].value.type) {
                            nspace = q->qualifiers[p].value.data.string;
                        }
                        break;
                    }
                }
                if (NULL == nspace || NULL == (jdata = prte_get_job_data_object(nspace)) ||
                    NULL == jdata->map) {
                    continue;
                }
                ans = NULL;
                for (k = 0; k < jdata->map->nodes->size; k++) {
                    node = (prte_node_t *) pmix_pointer_array_get_item(jdata->map->nodes, k);
                    if (NULL == node) {
                        continue;
                    }
                    if (PMIx_Check_key(q->keys[n], PMIX_NODE_MAP)) {
                        PMIx_Argv_append_nosize(&ans, node->name);
                        continue;
                    }
                    micro = NULL;
                    for (j = 0; j < node->procs->size; j++) {
                        pptr = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, j);
                        if (NULL != pptr && PMIX_CHECK_NSPACE(jdata->nspace, pptr->name.nspace)) {
                            PMIx_Argv_append_nosize(&micro, PRTE_VPID_PRINT(pptr->name.rank));
                        }
                    }
                    if (NULL != micro) {
                        tmp = PMIx_Argv_join(micro, ',');
                        PMIx_Argv_free(micro);
                        PMIx_Argv_append_nosize(&ans, tmp);
                        free(tmp);
                    }
                }
                if (NULL == ans) {
                    continue;
                }
                tmp = PMIx_Argv_join(ans, PMIx_Check_key(q->keys[n], PMIX_NODE_MAP) ? ',' : ';');
                PMIx_Argv_free(ans);
                ans = NULL;
                PMIX_INFO_LIST_ADD(rc, results, q->keys[n], tmp, PMIX_STRING);
                free(tmp);

            } else if (PMIx_Check_key(q->keys[n], PMIX_JOB_SIZE)) {
                jdata = prte_get_job_data_object(jobid);
                if (NULL == jdata) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                /* setup the reply */
                key = jdata->num_procs;
                PMIX_INFO_LIST_ADD(rc, results, PMIX_JOB_SIZE, &key, PMIX_UINT32);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_NUM_GROUPS)) {
                sz = pmix_list_get_size(&prte_pmix_server_globals.groups);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_NUM_GROUPS, &sz, PMIX_SIZE);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_GROUP_NAMES)) {
                prte_pmix_server_pset_t *ps;
                ans = NULL;
                PMIX_LIST_FOREACH(ps, &prte_pmix_server_globals.groups, prte_pmix_server_pset_t)
                {
                    PMIx_Argv_append_nosize(&ans, ps->name);
                }
                tmp = PMIx_Argv_join(ans, ',');
                PMIx_Argv_free(ans);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_GROUP_NAMES, tmp, PMIX_STRING);
                free(tmp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_GROUP_MEMBERSHIP)) {
                /* construct a list of values with pmix_proc_t
                 * entries for each proc in the indicated group */
                prte_pmix_server_pset_t *ps, *grp = NULL;
                PMIX_LIST_FOREACH(ps, &prte_pmix_server_globals.groups, prte_pmix_server_pset_t)
                {
                    if (PMIX_CHECK_NSPACE(ps->name, jobid)) {
                        grp = ps;
                        break;
                    }
                }
                if (NULL == grp) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                /* Check if there are any entries in the group */
                if (0 == grp->num_members) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                /* cycle thru the job and create an entry for each proc */
                PMIX_DATA_ARRAY_CONSTRUCT(&dry, grp->num_members, PMIX_PROC);
                proc = (pmix_proc_t *) dry.array;
                memcpy(proc, grp->members, grp->num_members * sizeof(pmix_proc_t));
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_GROUP_MEMBERSHIP, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_ALLOCATION)) {
                /* collect all the node info */
                void *nodelist, *nodeinfolist;
                char *str;
                prte_topology_t *topo;

                /* slot counts and node state live only on the master; and
                 * only the nodes the caller may use are told to it */
                prc = visible_alloc_nodes(cd, q, allocid, &alloc_nodes, &visible, &ret);
                if (PRTE_ERR_NOT_AUTHORITATIVE == prc) {
                    goto defer;
                }
                if (PRTE_SUCCESS != prc) {
                    goto done;
                }
                PMIX_INFO_LIST_START(nodelist);
                for (k=0; k < alloc_nodes->size; k++) {
                    node = (prte_node_t*)pmix_pointer_array_get_item(alloc_nodes, k);
                    if (NULL == node || !visible_node(&visible, node)) {
                        continue;
                    }
                    // ignore nodes that are down
                    if (PRTE_NODE_STATE_DOWN == node->state) {
                        continue;
                    }
                    // ignore nodes the scheduler has taken back
                    if (PRTE_NODE_STATE_NOT_INCLUDED == node->state) {
                        continue;
                    }
                    PMIX_INFO_LIST_START(nodeinfolist);
                    /* start with the node name */
                    PMIX_INFO_LIST_ADD(rc, nodeinfolist, PMIX_HOSTNAME, node->name, PMIX_STRING);
                    /* add any aliases */
                    if (NULL != node->aliases) {
                        str = PMIx_Argv_join(node->aliases, ',');
                        PMIX_INFO_LIST_ADD(rc, nodeinfolist, PMIX_HOSTNAME_ALIASES, str, PMIX_STRING);
                        free(str);
                    }
                    /* add the number of slots allocated on this node */
                    nslots = (uint32_t) node->slots;
                    PMIX_INFO_LIST_ADD(rc, nodeinfolist, PMIX_NUM_SLOTS, &nslots, PMIX_UINT32);
                    /* add topology index */
                    if (NULL != node->topology) {
                        PMIX_INFO_LIST_ADD(rc, nodeinfolist, PMIX_TOPOLOGY_INDEX,
                                           &node->topology->index, PMIX_INT);
                    }
                    /* the PUs the node offers, and how it differs from
                     * the topology it shares */
                    str = node_avail_cpus(node);
                    if (NULL != str) {
                        PMIX_INFO_LIST_ADD(rc, nodeinfolist, PMIX_AVAIL_CPUSET, str, PMIX_STRING);
                        free(str);
                    }
                    str = node_topo_diff(node);
                    if (NULL != str) {
                        PMIX_INFO_LIST_ADD(rc, nodeinfolist, PMIX_TOPOLOGY_DIFF, str, PMIX_STRING);
                        free(str);
                    }
                    /* convert to array.  The list remembers the first add
                     * that failed and the conversion is where it says so -
                     * so this is the one status in the node loop that has to
                     * be tested.  Discarding it converted a node whose adds
                     * had failed into an empty PMIX_NODE_INFO entry and
                     * reported the allocation as successfully described. */
                    PMIX_INFO_LIST_CONVERT(rc, nodeinfolist, &dry);
                    PMIX_INFO_LIST_RELEASE(nodeinfolist);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_INFO_LIST_RELEASE(nodelist);
                        goto done;
                    }
                    /* now add the entry to the main list */
                    PMIX_INFO_LIST_ADD(rc, nodelist, PMIX_NODE_INFO, &dry, PMIX_DATA_ARRAY);
                    PMIX_DATA_ARRAY_DESTRUCT(&dry);
                }
                /* add the topologies of the nodes listed, each with the
                 * index the nodes name it by - so the reader matches them
                 * by that index and not by their order here, and a topology
                 * no listed node has is not sent at all */
                for (k=0; k < prte_node_topologies->size; k++) {
                    void *topolist;
                    pmix_topology_t ptopo;

                    topo = (prte_topology_t*)pmix_pointer_array_get_item(prte_node_topologies, k);
                    if (NULL == topo || NULL == topo->topo ||
                        !topo_in_use(alloc_nodes, &visible, topo->index)) {
                        continue;
                    }
                    ptopo.source = "hwloc";
                    ptopo.topology = topo->topo;
                    PMIX_INFO_LIST_START(topolist);
                    PMIX_INFO_LIST_ADD(rc, topolist, PMIX_TOPOLOGY_INDEX, &topo->index, PMIX_INT);
                    PMIX_INFO_LIST_ADD(rc, topolist, PMIX_TOPOLOGY2, &ptopo, PMIX_TOPO);
                    /* as for a node: the conversion reports any add that
                     * failed, and an entry without its topology must not be
                     * passed off as one */
                    PMIX_INFO_LIST_CONVERT(rc, topolist, &dry);
                    PMIX_INFO_LIST_RELEASE(topolist);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_INFO_LIST_RELEASE(nodelist);
                        goto done;
                    }
                    PMIX_INFO_LIST_ADD(rc, nodelist, PMIX_TOPOLOGY_INFO, &dry, PMIX_DATA_ARRAY);
                    PMIX_DATA_ARRAY_DESTRUCT(&dry);
                }
                /* convert list to array */
                PMIX_INFO_LIST_CONVERT(rc, nodelist, &dry);
                PMIX_INFO_LIST_RELEASE(nodelist);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }
                /* add to results */
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_ALLOCATION, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

#ifdef PMIX_QUERY_ALLOC_IDS
            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_ALLOC_IDS)) {
                void *alloclist;

                /* the session table is the master's - a daemon holds only
                 * the default session, so it would answer "none" */
                prc = prte_get_allocation_sessions(&alloc_sessions);
                if (PRTE_ERR_NOT_AUTHORITATIVE == prc) {
                    goto defer;
                }
                if (PRTE_SUCCESS != prc) {
                    ret = prte_pmix_convert_rc(prc);
                    goto done;
                }
                PMIX_INFO_LIST_START(alloclist);
                if (NULL != alloc_sessions) {
                    for (k = 0; k < alloc_sessions->size; k++) {
                        session = (prte_session_t *) pmix_pointer_array_get_item(alloc_sessions, k);
                        if (NULL == session || NULL == session->alloc_refid) {
                            continue;
                        }
                        /* the general pool, which everyone uses, and of
                         * the reservations only those the requester may
                         * operate on - its own, its group's, or any for
                         * root, our own user and the scheduler */
                        if (!session_visible(cd, q, session)) {
                            continue;
                        }
                        PMIX_INFO_LIST_ADD(rc, alloclist, PMIX_ALLOC_ID, session->alloc_refid, PMIX_STRING);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_ERROR_LOG(rc);
                            PMIX_INFO_LIST_RELEASE(alloclist);
                            goto done;
                        }
                    }
                }
                PMIX_INFO_LIST_CONVERT(rc, alloclist, &dry);
                PMIX_INFO_LIST_RELEASE(alloclist);
                if (PMIX_ERR_EMPTY == rc) {
                    PMIX_DATA_ARRAY_CONSTRUCT(&dry, 0, PMIX_INFO);
                } else if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_ALLOC_IDS, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }
#endif

#ifdef PMIX_QUERY_ALLOC_PROPERTIES
            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_ALLOC_PROPERTIES)) {
                void *proplist;
                bool releasable;

                prc = prte_get_allocation_session(allocid, &session);
                if (PRTE_ERR_NOT_AUTHORITATIVE == prc) {
                    goto defer;
                }
                if (PRTE_SUCCESS != prc) {
                    ret = prte_pmix_convert_rc(prc);
                    goto done;
                }
                /* an allocation's properties are told to those who may
                 * use it - as PMIX_QUERY_ALLOC_IDS lists it to them */
                if (!session_visible(cd, q, session)) {
                    ret = PMIX_ERR_NO_PERMISSIONS;
                    goto done;
                }
                PMIX_INFO_LIST_START(proplist);
                rc = PMIX_SUCCESS;
                /* a named property selects it; naming none returns all */
                if (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_ALLOC_RELEASABLE)) {
                    /* If we added the session dynamically to extend the DVM, we
                     * can release it fully - once it is granted: a pending one
                     * is cancelled (PMIX_ALLOC_REQ_CANCEL), not released */
                    releasable = PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_DYNAMIC) &&
                                 !PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_PENDING);
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_ALLOC_RELEASABLE, &releasable, PMIX_BOOL);
                }
                /* Whether the scheduler has granted it yet: in progress while
                 * it is queued (PRTE_SESSION_FLAG_PENDING), success once it
                 * is granted. A pending allocation holds no nodes, so this is
                 * what tells one apart from an allocation that has been
                 * granted and emptied. */
                if (PMIX_SUCCESS == rc &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_ALLOC_STATUS))) {
                    pmix_status_t astatus = PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_PENDING)
                                                ? PMIX_OPERATION_IN_PROGRESS : PMIX_SUCCESS;
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_ALLOC_STATUS, &astatus, PMIX_STATUS);
                }
                if (PMIX_SUCCESS == rc &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_ALLOC_SEQUENCE))) {
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_ALLOC_SEQUENCE,
                                       &session->acquisition, PMIX_UINT32);
                }
                /* when the scheduler granted it, where we know */
                if (PMIX_SUCCESS == rc && 0 != session->granted.tv_sec &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_ALLOC_GRANT_TIME))) {
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_ALLOC_GRANT_TIME,
                                       &session->granted, PMIX_TIMEVAL);
                }
                /* when we received the request, on the grant time's clock */
                if (PMIX_SUCCESS == rc && 0 != session->submitted.tv_sec &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_ALLOC_SUBMIT_TIME))) {
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_ALLOC_SUBMIT_TIME,
                                       &session->submitted, PMIX_TIMEVAL);
                }
                /* What lets a user tell its allocations apart: the
                 * PMIX_ALLOC_REQ_ID it was requested under, the process that
                 * requested it and that process's command line, and whose
                 * it is. Each only where it is known. */
                if (PMIX_SUCCESS == rc && NULL != session->user_refid &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_ALLOC_REQ_ID))) {
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_ALLOC_REQ_ID,
                                       session->user_refid, PMIX_STRING);
                }
                if (PMIX_SUCCESS == rc && '\0' != session->requested_by.nspace[0] &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_REQUESTOR))) {
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_REQUESTOR,
                                       &session->requested_by, PMIX_PROC);
                }
                if (PMIX_SUCCESS == rc && NULL != session->requested_cmd &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_CMD_LINE))) {
                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_CMD_LINE,
                                       session->requested_cmd, PMIX_STRING);
                }
                if (PMIX_SUCCESS == rc && PRTE_INVALID_UID != session->owner_uid &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_USERID))) {
                    uint32_t ouid = (uint32_t) session->owner_uid;

                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_USERID, &ouid, PMIX_UINT32);
                }
                if (PMIX_SUCCESS == rc && PRTE_INVALID_GID != session->owner_gid &&
                    (NULL == allocprop || PMIx_Check_key(allocprop, PMIX_GRPID))) {
                    uint32_t ogid = (uint32_t) session->owner_gid;

                    PMIX_INFO_LIST_ADD(rc, proplist, PMIX_GRPID, &ogid, PMIX_UINT32);
                }
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_INFO_LIST_RELEASE(proplist);
                    goto done;
                }
                PMIX_INFO_LIST_CONVERT(rc, proplist, &dry);
                PMIX_INFO_LIST_RELEASE(proplist);
                if (PMIX_ERR_EMPTY == rc) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_ALLOC_PROPERTIES, &dry, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }
#endif

            } else if (PMIx_Check_key(q->keys[n], PMIX_NUM_SLOTS)) {
                /* the slots allocated to a specific node, if one was named,
                 * otherwise the total across the allocation
                 */
                /* every arm below reads node->slots, which the nidmap does
                 * not ship - so settle authority once, before any of them.
                 * Only the nodes the caller may use are counted, or named */
                prc = visible_alloc_nodes(cd, q, allocid, &alloc_nodes, &visible, &ret);
                if (PRTE_ERR_NOT_AUTHORITATIVE == prc) {
                    goto defer;
                }
                if (PRTE_SUCCESS != prc) {
                    goto done;
                }
                if (NULL != hostname) {
                    node = prte_node_match(NULL, hostname);
                    if (NULL == node) {
                        ret = PMIX_ERR_NOT_FOUND;
                        goto done;
                    }
                    if (!visible_node(&visible, node)) {
                        ret = PMIX_ERR_NO_PERMISSIONS;
                        goto done;
                    }
                    nslots = (uint32_t) node->slots;
                } else if (UINT32_MAX != nodeid) {
                    /* a nodeid is a slot in the DVM-wide pool, not in the
                     * allocation the qualifier named */
                    prc = prte_get_allocated_nodes(NULL, &dvm_nodes);
                    if (PRTE_SUCCESS != prc) {
                        ret = prte_pmix_convert_rc(prc);
                        goto done;
                    }
                    node = (prte_node_t *) pmix_pointer_array_get_item(dvm_nodes, nodeid);
                    if (NULL == node) {
                        ret = PMIX_ERR_NOT_FOUND;
                        goto done;
                    }
                    if (!visible_node(&visible, node)) {
                        ret = PMIX_ERR_NO_PERMISSIONS;
                        goto done;
                    }
                    nslots = (uint32_t) node->slots;
                } else {
                    nslots = 0;
                    for (k = 0; k < alloc_nodes->size; k++) {
                        node = (prte_node_t *) pmix_pointer_array_get_item(alloc_nodes, k);
                        if (NULL == node || !visible_node(&visible, node)) {
                            continue;
                        }
                        nslots += (uint32_t) node->slots;
                    }
                }
                PMIX_INFO_LIST_ADD(rc, results, PMIX_NUM_SLOTS, &nslots, PMIX_UINT32);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_AVAILABLE_SLOTS)) {
                /* compute the slots currently available for assignment. Note that
                 * this is purely a point-in-time measurement as jobs may be working
                 * there way thru the state machine for mapping, and more jobs may
                 * be submitted at any moment.
                 */
                /* slots, slots_inuse, slots_max and node state are all
                 * master-only - a daemon would report every node as empty
                 * and every filter as inert */
                /* and a node in a reservation the caller may not use has no
                 * slot available to it */
                prc = visible_alloc_nodes(cd, q, NULL, &alloc_nodes, &visible, &ret);
                if (PRTE_ERR_NOT_AUTHORITATIVE == prc) {
                    goto defer;
                }
                if (PRTE_SUCCESS != prc) {
                    goto done;
                }
                nslots = 0;
                for (k=0; k < alloc_nodes->size; k++) {
                    node = (prte_node_t*)pmix_pointer_array_get_item(alloc_nodes, k);
                    if (NULL == node || !visible_node(&visible, node)) {
                        continue;
                    }
                    /* ignore nodes that are non-usable */
                    if (PRTE_FLAG_TEST(node, PRTE_NODE_NON_USABLE)) {
                        continue;
                    }
                    // ignore nodes that are down
                    if (PRTE_NODE_STATE_DOWN == node->state) {
                        continue;
                    }
                    // ignore nodes the scheduler has taken back
                    if (PRTE_NODE_STATE_NOT_INCLUDED == node->state) {
                        continue;
                    }
                    // ignore nodes that are at/above max
                    if (0 != node->slots_max && node->slots_inuse >= node->slots_max) {
                        continue;
                    }
                    /* if the hnp was not allocated, then ignore it here */
                    if (!prte_hnp_is_allocated && 0 == node->index) {
                            continue;
                    }
                    // ignore oversubscribed nodes
                    if (node->slots <= node->slots_inuse) {
                        continue;
                    }
                    nslots += (uint32_t)(node->slots - node->slots_inuse);
                }
                /* the count is handed to PMIx by address, so it has to be the
                 * width PMIx is told it is - a size_t read as a PMIX_UINT32
                 * takes the correct four bytes only on a little-endian machine */
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_AVAILABLE_SLOTS, &nslots, PMIX_UINT32);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_MEM_ALLOC_KIND)) {
                pmix_proc_t pproc;
                pmix_info_t info;
                pmix_value_t *value;
                jdata = prte_get_job_data_object(jobid);
                if (NULL == jdata) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                PMIX_LOAD_PROCID(&pproc, jobid, PMIX_RANK_WILDCARD);
                PMIX_INFO_LOAD(&info, PMIX_IMMEDIATE, NULL, PMIX_BOOL);
                ret = PMIx_Get(&pproc, PMIX_MEM_ALLOC_KIND, &info, 1, &value);
                if (PMIX_SUCCESS != ret) {
                    goto done;
                }
                /* What comes back is whatever was stored under this key, and
                 * what was stored is the requestor's own: the key is not one
                 * prte_pmix_xfer_job_info() recognizes, so its default arm
                 * caches the spawn directive verbatim and it is registered
                 * with that type.  Reading data.string off a value a client
                 * chose to send as, say, a PMIX_SIZE hands those eight bytes
                 * to the strdup inside the add.  Check the type, as every
                 * other crossing of this boundary does. */
                if (NULL == value) {
                    ret = PMIX_ERR_NOT_FOUND;
                    goto done;
                }
                if (PMIX_STRING != value->type || NULL == value->data.string) {
                    PMIX_VALUE_RELEASE(value);
                    ret = PMIX_ERR_TYPE_MISMATCH;
                    goto done;
                }
                PMIX_INFO_LIST_ADD(rc, results, PMIX_MEM_ALLOC_KIND, value->data.string, PMIX_STRING);
                PMIX_VALUE_RELEASE(value);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_RESOLVE_PEERS)) {
                char *nm;
                pmix_list_t procs;
                int idx;
                prte_proc_t *p2;
                bool found = false;
                // must at least have given us a hostname
                if (NULL == hostname) {
                    ret = PMIX_ERR_BAD_PARAM;
                    goto done;
                }
                /* does the name refer to me? */
                if (prte_check_host_is_local(hostname)) {
                    nm = prte_process_info.nodename;
                } else {
                    nm = hostname;
                }
                PMIX_CONSTRUCT(&procs, pmix_list_t);
                // could ask for info on all jobs, so have to check for that case
                for (k = 1; k < prte_job_data->size; k++) {
                    jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, k);
                    if (NULL == jdata) {
                        continue;
                    }
                    if (NULL == jdata->map) {
                        continue;
                    }
                    if (!PMIX_NSPACE_INVALID(jobid) &&
                        !PMIX_CHECK_NSPACE(jobid, jdata->nspace)) {
                        continue;
                    }
                    /* asked about every job: those the requester may access */
                    if (PMIX_NSPACE_INVALID(jobid) && !query_permitted(cd, q, jdata)) {
                        continue;
                    }
                    // see if this job has any procs on the indicated node
                    for (j=0; j < jdata->map->nodes->size; j++) {
                        node = (prte_node_t *) pmix_pointer_array_get_item(jdata->map->nodes, j);
                        if (NULL == node) {
                            continue;
                        }
                        if (0 != strcmp(node->name, nm)) {
                            if (NULL == node->aliases) {
                                continue;
                            }
                            found = false;
                            for (p = 0; NULL != node->aliases[p]; p++) {
                                if (0 == strcmp(nm, node->aliases[p])) {
                                    /* this is the node! */
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) {
                                continue;
                            }
                        }
                        // we want the procs from this node
                        for (idx=0; idx < node->procs->size; idx++) {
                            proct = (prte_proc_t*)pmix_pointer_array_get_item(node->procs, idx);
                            if (NULL == proct) {
                                continue;
                            }
                            if (PMIX_CHECK_NSPACE(jdata->nspace, proct->name.nspace)) {
                                pmix_list_append(&procs, &proct->super);
                            }
                        }
                    }
                }
                sz = pmix_list_get_size(&procs);
                if (0 < sz) {
                    PMIX_PROC_CREATE(proc, sz);
                    idx = 0;
                    PMIX_LIST_FOREACH_SAFE(proct, p2, &procs, prte_proc_t) {
                        memcpy(&proc[idx], &proct->name, sizeof(pmix_proc_t));
                        pmix_list_remove_item(&procs, &proct->super);
                        ++idx;
                    }
                } else {
                    proc = NULL;
                }
                dry.type = PMIX_PROC;
                dry.array = proc;
                dry.size = sz;
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_RESOLVE_PEERS, &dry, PMIX_DATA_ARRAY);
                /* the add copied it; drop our own without letting the shared
                 * scratch array go on naming freed storage, as every other
                 * arm that borrows into it does */
                dry.array = NULL;
                PMIX_DATA_ARRAY_DESTRUCT(&dry);
                free(proc);
                PMIX_DESTRUCT(&procs);

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_RESOLVE_NODE)) {
                char **nodes = NULL, *nodelist;
                // could ask for info on all jobs, so have to check for that case
                for (k = 1; k < prte_job_data->size; k++) {
                    jdata = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, k);
                    if (NULL == jdata) {
                        continue;
                    }
                    if (NULL == jdata->map) {
                        continue;
                    }
                    if (!PMIX_NSPACE_INVALID(jobid) &&
                        !PMIX_CHECK_NSPACE(jobid, jdata->nspace)) {
                        continue;
                    }
                    /* asked about every job: those the requester may access */
                    if (PMIX_NSPACE_INVALID(jobid) && !query_permitted(cd, q, jdata)) {
                        continue;
                    }
                    // assemble the nodes
                    for (j=0; j < jdata->map->nodes->size; j++) {
                        node = (prte_node_t *) pmix_pointer_array_get_item(jdata->map->nodes, j);
                        if (NULL == node) {
                            continue;
                        }
                        PMIx_Argv_append_unique_nosize(&nodes, node->name);
                    }
                }
                nodelist = PMIx_Argv_join(nodes, ',');
                PMIx_Argv_free(nodes);
                PMIX_INFO_LIST_ADD(rc, results, PMIX_QUERY_RESOLVE_NODE, nodelist, PMIX_STRING);
                if (NULL != nodelist) {
                    free(nodelist);
                }
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_PROC_RESOURCE_USAGE)) {

            } else if (PMIx_Check_key(q->keys[n], PMIX_QUERY_NODE_RESOURCE_USAGE)) {

            } else {
                pmix_output_verbose(2, prte_pmix_server_globals.output,
                                    "%s Query for unrecognized attribute: %s",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                    PMIx_Get_attribute_name(q->keys[n]));
                ret = PMIX_ERR_NOT_SUPPORTED;
                goto done;
            }
            visible_free(&visible);
            continue;

        defer:
            visible_free(&visible);
            /* this key wants state only the master holds - see the block
             * comment above query_complete().  The array was sized to hold
             * every key, so this cannot overrun. */
            pmix_output_verbose(2, prte_pmix_server_globals.output,
                                "%s deferring key %s to the DVM master",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), q->keys[n]);
            qr->dq_origin[ndq] = m;
            defer_key(dq, &ndq, q, q->keys[n]);
        } // for
    }     // for

done:
    visible_free(&visible);
    free(hostbuf);
    if (0 < ndq) {
        if (PMIX_SUCCESS == ret) {
            rc = relay_query(cd, qr, nkeys, dq, ndq);
            if (PMIX_SUCCESS == rc) {
                /* the client is answered when the master replies */
                PMIX_QUERY_FREE(dq, nq_alloc);
                return;
            }
            /* we never reached the master, so say why rather than reporting
             * the empty result as "not found" */
            ret = rc;
        }
    }
    if (NULL != dq) {
        PMIX_QUERY_FREE(dq, nq_alloc);
    }
    query_complete(cd, qr, nkeys, ret);
}


pmix_status_t pmix_server_query_fn(pmix_proc_t *proct, pmix_query_t *queries, size_t nqueries,
                                   pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;

    if (NULL == queries || NULL == cbfunc) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* need to threadshift this request */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    memcpy(&cd->proct, proct, sizeof(pmix_proc_t));
    cd->queries = queries;
    cd->nqueries = nqueries;
    cd->infocbfunc = cbfunc;
    cd->cbdata = cbdata;

    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _query, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);

    return PMIX_SUCCESS;
}

/* ---- the master's half of a relayed query ---------------------------- */

/* Ship the master's answer back to the daemon that asked.  Runs on the PRRTE
 * progress thread: query_complete() invokes it from _query, which is itself
 * an event handler, so there is nothing to thread-shift. */
static void send_query_resp(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                            void *cbdata, pmix_release_cbfunc_t release_fn,
                            void *release_cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) req->qcaddy;
    pmix_data_buffer_t *buf;
    pmix_status_t rc;
    int ret;

    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &status, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto cleanup;
    }
    /* the asking daemon's room number, not ours */
    rc = PMIx_Data_pack(NULL, buf, &req->remote_index, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto cleanup;
    }
    rc = PMIx_Data_pack(NULL, buf, &ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto cleanup;
    }
    if (0 < ninfo) {
        rc = PMIx_Data_pack(NULL, buf, info, ninfo, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(buf);
            goto cleanup;
        }
    }

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s sending query response to %s for their req %d",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_NAME_PRINT(&req->proxy), req->remote_index);
    PRTE_RML_RELIABLE_SEND(ret, req->proxy.rank, buf, PRTE_RML_TAG_QUERY_RESP);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }

cleanup:
    /* every exit comes through here - a pack failure that returned early
     * would strand the asking daemon's client for the life of the DVM */
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    /* the queries were unpacked into this caddy and are ours to free; the
     * caddy itself is released by query_complete() as we return */
    if (NULL != cd && NULL != cd->queries) {
        PMIX_QUERY_FREE(cd->queries, cd->nqueries);
        cd->queries = NULL;
        cd->nqueries = 0;
    }
    req->qcaddy = NULL;
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                req->local_index, NULL);
    PMIX_RELEASE(req);
}

/* A daemon could not answer some keys and has sent them here.  Answer them
 * with the very same _query() the daemon ran - on the master the accessors
 * always succeed, so nothing defers and it completes locally. */
void pmix_server_query_request(int status, pmix_proc_t *sender,
                               pmix_data_buffer_t *buffer,
                               prte_rml_tag_t tg, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    prte_pmix_server_req_t *req;
    pmix_query_t *queries = NULL;
    pmix_proc_t source;
    size_t nqueries = 0;
    pmix_status_t rc;
    int32_t cnt;
    int refid;
    PRTE_HIDE_UNUSED_PARAMS(status, tg, cbdata);

    /* unpack the asking daemon's room number first - with it we can at least
     * send back an error it can match to a waiting client */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &refid, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &source, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &nqueries, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    if (0 == nqueries) {
        rc = PMIX_ERR_BAD_PARAM;
        goto error;
    }
    /* The count arrives off the wire in a size_t, and the unpack below
     * consumes it as an int32_t - so one the unpack cannot hold, or one
     * larger than the message could carry, cannot describe this buffer, and
     * is refused before PMIX_QUERY_CREATE allocates and constructs that many
     * elements.  (The allocation itself cannot wrap: PMIx allocates with
     * calloc, which refuses a product that overflows.) */
    if (!prte_pmix_count_fits(buffer, nqueries)) {
        rc = PMIX_ERR_BAD_PARAM;
        goto error;
    }
    PMIX_QUERY_CREATE(queries, nqueries);
    if (NULL == queries) {
        rc = PMIX_ERR_NOMEM;
        goto error;
    }
    cnt = nqueries;
    rc = PMIx_Data_unpack(NULL, buffer, queries, &cnt, PMIX_QUERY);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_QUERY_FREE(queries, nqueries);
        queries = NULL;
        goto error;
    }

    req = PMIX_NEW(prte_pmix_server_req_t);
    pmix_asprintf(&req->operation, "QUERY");
    req->remote_index = refid;
    PMIX_PROC_LOAD(&req->proxy, sender->nspace, sender->rank);
    req->local_index = pmix_pointer_array_add(&prte_pmix_server_globals.local_reqs, req);

    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    /* answer about the job of the client that originally asked, not ours */
    memcpy(&cd->proct, &source, sizeof(pmix_proc_t));
    cd->queries = queries;
    cd->nqueries = nqueries;
    cd->infocbfunc = send_query_resp;
    cd->cbdata = req;
    req->qcaddy = cd;

    /* post it rather than calling inline: _query reaches back into the RML
     * to answer, and we are still inside the RML's dispatch */
    prte_event_set(prte_event_base, &(cd->ev), -1, PRTE_EV_WRITE, _query, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&(cd->ev), PRTE_EV_WRITE, 1);
    return;

error:
    /* the daemon is holding a tracker under refid and nothing else will ever
     * complete it - an error reply is what releases its client */
    {
        pmix_data_buffer_t *reply;
        size_t none = 0;
        int ret;

        PMIX_DATA_BUFFER_CREATE(reply);
        /* the empty info count keeps this reply the same shape as a real
         * one, so the receiver unpacks one format rather than guessing
         * which it got from the status */
        if (PMIX_SUCCESS != PMIx_Data_pack(NULL, reply, &rc, 1, PMIX_STATUS) ||
            PMIX_SUCCESS != PMIx_Data_pack(NULL, reply, &refid, 1, PMIX_INT) ||
            PMIX_SUCCESS != PMIx_Data_pack(NULL, reply, &none, 1, PMIX_SIZE)) {
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }
        PRTE_RML_RELIABLE_SEND(ret, sender->rank, reply, PRTE_RML_TAG_QUERY_RESP);
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            PMIX_DATA_BUFFER_RELEASE(reply);
        }
    }
}

/* ---- the asking daemon's half ---------------------------------------- */

/* The master has answered the keys we deferred.  Merge its results into the
 * ones we gathered locally and complete the client's query - it asked once
 * and gets one answer covering every key. */
void pmix_server_query_resp(int status, pmix_proc_t *sender,
                            pmix_data_buffer_t *buffer,
                            prte_rml_tag_t tg, void *cbdata)
{
    prte_pmix_server_req_t *req;
    prte_pmix_server_op_caddy_t *cd;
    pmix_info_t *info = NULL;
    size_t ninfo = 0, n;
    pmix_status_t ret, rc;
    int32_t cnt;
    int req_index;
    prte_query_results_t *qr;
    PRTE_HIDE_UNUSED_PARAMS(status, sender, tg, cbdata);

    /* the status is already a PMIx value - it is the one we report */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ret, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
    }

    /* fall through on the above in the hope the room number still unpacks,
     * which is the only thing that lets us answer the waiting client */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &req_index, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    req = pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, req_index);
    if (NULL == req || NULL == req->qcaddy) {
        /* the index came off the wire, but it is OUR index echoed back, so a
         * miss means the request was retired early and whoever waits on it
         * waits forever.  Say so rather than returning in silence. */
        pmix_output_verbose(2, prte_pmix_server_globals.output,
                            "%s query response names local req %d, which is gone",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), req_index);
        return;
    }
    cd = (prte_pmix_server_op_caddy_t *) req->qcaddy;

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
        ninfo = 0;
        goto complete;
    }
    if (!prte_pmix_count_fits(buffer, ninfo)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        ret = rc;
        ninfo = 0;
        goto complete;
    }
    if (0 < ninfo) {
        PMIX_INFO_CREATE(info, ninfo);
        cnt = ninfo;
        rc = PMIx_Data_unpack(NULL, buffer, info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_INFO_FREE(info, ninfo);
            ret = rc;
            ninfo = 0;
            goto complete;
        }
        /* DPP: the master answered each deferred key as a query of its
         * own, one PMIX_QUERY_RESULTS entry per key in the order we sent
         * them - put each back into the query it came from */
        qr = (prte_query_results_t *) req->qresults;
        for (n = 0; n < ninfo && NULL != qr; n++) {
            size_t origin = (NULL != qr->dq_origin) ? qr->dq_origin[n] : 0;
            pmix_info_t *res;
            size_t r, nres;
            if (origin >= qr->nq) {
                continue;
            }
            if (!PMIX_CHECK_KEY(&info[n], PMIX_QUERY_RESULTS) ||
                PMIX_DATA_ARRAY != info[n].value.type ||
                NULL == info[n].value.data.darray) {
                PMIX_INFO_LIST_XFER(rc, qr->lists[origin], &info[n]);
                continue;
            }
            res = (pmix_info_t *) info[n].value.data.darray->array;
            nres = info[n].value.data.darray->size;
            for (r = 0; r < nres; r++) {
                if (PMIX_CHECK_KEY(&res[r], PMIX_QUERY_QUALIFIERS)) {
                    continue;
                }
                PMIX_INFO_LIST_XFER(rc, qr->lists[origin], &res[r]);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    ret = rc;
                    break;
                }
            }
        }
        PMIX_INFO_FREE(info, ninfo);
    }

complete:
    /* query_complete() owns the list and the caddy from here.  "Nothing to
     * report" from the master is not the answer to the client's whole
     * request - keys this daemon answered are in the list - so hand those
     * two statuses back to the accounting there, which weighs the merged
     * result against every key that was asked for and lands on partial
     * success or, if the list really is empty, not-found.  Any other error
     * says something specific went wrong and is reported as it stands. */
    if (PMIX_QUERY_PARTIAL_SUCCESS == ret || PMIX_ERR_NOT_FOUND == ret) {
        ret = PMIX_SUCCESS;
    }
    query_complete(cd, req->qresults, req->nkeys, ret);
    req->qcaddy = NULL;
    req->qresults = NULL;
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                req->local_index, NULL);
    PMIX_RELEASE(req);
}
