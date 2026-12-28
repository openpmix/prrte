/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for src/runtime.
 *
 * This directory is the runtime's foundation: the three central data
 * structures (prte_job_t, prte_node_t, prte_proc_t) with their constructors
 * and destructors, the global registries every other framework looks things
 * up in, the wire encoding used to ship a job to a daemon, the session
 * (reservation) bookkeeping, and the publish/lookup data server.  Nothing
 * here needs a live DVM, which is exactly why it is worth pinning down: a
 * defect at this layer shows up somewhere else entirely.
 *
 * The cases below are built around the defects the review turned up:
 *
 *  - prte_get_session_object_from_refid() compared against
 *    session->user_refid without checking it for NULL, so a single
 *    reservation created without a user reference id (they are optional -
 *    the sibling lookup on alloc_refid does check) made every subsequent
 *    lookup by refid dereference a NULL;
 *  - prte_node_match() dereferenced prte_node_pool unconditionally when
 *    asked to search the global pool, which is a NULL pointer until
 *    prte_init has laid the global arrays out;
 *  - prte_map_copy() blitted the source pointer-array's size/max_size over
 *    the destination's and then copied addr[] element by element into an
 *    allocation the destination constructor had sized at
 *    PRTE_GLOBAL_ARRAY_BLOCK_SIZE.  A map spanning more nodes than that
 *    wrote off the end of the heap block.  It also took no reference on the
 *    nodes it copied, while prte_job_map_destruct releases every node it
 *    holds - so the two maps between them dropped one refcount too many;
 *  - prte_app_copy() walked app->attributes, a list of prte_attribute_t, as
 *    a list of prte_value_t: it read the value from the wrong offset and
 *    dropped the attribute key entirely, leaving every copied attribute
 *    unfindable;
 *  - prte_node_copy() carried neither the node's aliases nor its attributes
 *    nor its session, so a duplicated node answered to only one of its
 *    names and silently joined the default pool;
 *  - the data server's object constructors left prte_data_object_t::proxy
 *    and prte_data_req_t::proxy uninitialized (PMIX_NEW does not zero its
 *    allocation), and those are precisely what the PMIX_RANGE_LOCAL access
 *    check compares;
 *  - the progress thread's cpu-range parser tested the strtoul end pointer
 *    for NULL - which it never is - so a bare "3" took the range branch and
 *    stepped past the terminating NUL, and ranges excluded their upper
 *    bound.
 *
 *  - a message about a request went to every tool connected to the DVM.
 *    test_show_help_target checks whom the requester info array names as
 *    its PMIX_LOG_TARGET: a job's launch proxy, followed up to the tool at
 *    the top of the tree; the requester itself, when the DVM has no job
 *    for it; nobody for the DVM's own job.
 *
 * Everything is driven through the exported entry points, so the tests keep
 * working if the internals are rearranged.
 */

#include "prte_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "constants.h"
#include "types.h"

#include "src/class/pmix_pointer_array.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/ras/base/base.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/pmix/pmix-internal.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/rml/oob/oob.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_node_index.h"
#include "src/runtime/prte_progress_threads.h"
#include "src/runtime/prte_worker_pool.h"
#include "src/runtime/runtime.h"
#include "src/util/attr.h"
#include "src/util/nidmap.h"
#include "src/util/proc_info.h"
#include "src/util/prte_show_help.h"

#include "src/runtime/data_server/ds.h"
#include "src/runtime/data_server/prte_data_server.h"

/* pmix_nspace_t is a char[256]; passing a string literal where one is
 * expected trips -Wstringop-overread, so route literals through a buffer */
static pmix_nspace_t ns_scratch;
static const char *NS(const char *s)
{
    PMIX_LOAD_NSPACE(ns_scratch, s);
    return (const char *) ns_scratch;
}

#define CHECK(label, cond)                                    \
    do {                                                      \
        if (!(cond)) {                                        \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond); \
            failures++;                                       \
        }                                                     \
    } while (0)

/* ------------------------------------------------------------------ */
/* harness                                                            */
/* ------------------------------------------------------------------ */

/* prte_init_util() stops short of building the global job/node/session
 * arrays - prte_init() does that, and it needs a selected ess module and a
 * live event base.  Build them by hand so the lookup tests have registries
 * to work against. */
static void setup_globals(void)
{
    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_pool, 8, INT_MAX, 8);
    prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_topologies, 8, INT_MAX, 8);
    prte_sessions = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_sessions, 8, INT_MAX, 8);
}

static void empty_array(pmix_pointer_array_t *array)
{
    int i;
    void *item;

    if (NULL == array) {
        return;
    }
    for (i = 0; i < array->size; i++) {
        item = pmix_pointer_array_get_item(array, i);
        if (NULL != item) {
            pmix_pointer_array_set_item(array, i, NULL);
            PMIX_RELEASE(item);
        }
    }
}

/* leave the registries empty between tests so one test's leftovers cannot
 * satisfy another's lookup */
static void reset_globals(void)
{
    empty_array(prte_job_data);
    empty_array(prte_node_pool);
    /* sessions null their own slot on destruct, so just walk and release */
    empty_array(prte_sessions);
}

static prte_job_t *make_job(const char *nspace)
{
    prte_job_t *jdata = PMIX_NEW(prte_job_t);

    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    return jdata;
}

static prte_node_t *make_node(const char *name)
{
    prte_node_t *node = PMIX_NEW(prte_node_t);

    node->name = strdup(name);
    node->slots = 4;
    node->slots_available = 4;
    node->state = PRTE_NODE_STATE_UP;
    return node;
}

/* ------------------------------------------------------------------ */
/* the global job registry                                            */
/* ------------------------------------------------------------------ */

static int test_job_registry(void)
{
    int failures = 0;
    prte_job_t *j1, *j2, *dup;
    int rc, saved_index;
    pmix_nspace_t bogus;

    reset_globals();

    /* an unknown nspace is a miss, not a crash */
    CHECK("job: unknown nspace misses", NULL == prte_get_job_data_object(NS("nosuchjob")));

    j1 = make_job("job.one");
    rc = prte_set_job_data_object(j1);
    CHECK("job: first insert succeeds", PRTE_SUCCESS == rc);
    CHECK("job: insert records an index", 0 <= j1->index);
    CHECK("job: lookup finds it", j1 == prte_get_job_data_object(NS("job.one")));

    j2 = make_job("job.two");
    CHECK("job: second insert succeeds", PRTE_SUCCESS == prte_set_job_data_object(j2));
    CHECK("job: both are findable",
          j1 == prte_get_job_data_object(NS("job.one"))
              && j2 == prte_get_job_data_object(NS("job.two")));

    /* the registry is keyed on nspace, so re-registering one has to be
     * refused rather than silently shadowing the live object */
    dup = make_job("job.one");
    CHECK("job: duplicate nspace is refused", PRTE_EXISTS == prte_set_job_data_object(dup));
    CHECK("job: the original is still the one on file",
          j1 == prte_get_job_data_object(NS("job.one")));
    PMIX_RELEASE(dup);

    /* an invalid nspace is rejected on both sides */
    PMIX_LOAD_NSPACE(bogus, NULL);
    CHECK("job: invalid nspace does not resolve", NULL == prte_get_job_data_object(bogus));
    dup = PMIX_NEW(prte_job_t);
    CHECK("job: invalid nspace cannot be registered", PRTE_ERROR == prte_set_job_data_object(dup));
    PMIX_RELEASE(dup);

    /* a freed job vacates its slot, and the next insert reuses it - the
     * array is a slot map, not an append-only log */
    saved_index = j1->index;
    PMIX_RELEASE(j1);
    CHECK("job: destruct vacates the global slot",
          NULL == pmix_pointer_array_get_item(prte_job_data, saved_index));
    CHECK("job: and the nspace no longer resolves", NULL == prte_get_job_data_object(NS("job.one")));

    j1 = make_job("job.three");
    CHECK("job: the vacated slot is reused", PRTE_SUCCESS == prte_set_job_data_object(j1));
    CHECK("job: reuse lands in the freed slot", saved_index == j1->index);

    reset_globals();
    return failures;
}

/* ------------------------------------------------------------------ */
/* the grow catch-up                                                  */
/* ------------------------------------------------------------------ */

/* A job registered to launch, whose launch message has not gone out yet, is
 * not caught up to the daemons with a grow's VM_READY message.  It will be
 * sent to every daemon in its own launch message, and a daemon that already
 * holds the namespace cannot take that message - so a catch-up copy made
 * the job launch nowhere but on the master.  The launch fence holds exactly
 * such jobs across a grow and admits them after the grow's catch-up. */
static int test_job_catchup_skips_pending_launch(void)
{
    int failures = 0;
    prte_job_t *dvm, *pending, *tool;
    pmix_data_buffer_t buf;
    int32_t njobs, cnt;
    int rc;

    reset_globals();
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);

    /* slot 0 is the DVM's own job, which the catch-up never packs */
    dvm = make_job("catchup.dvm");
    CHECK("catchup: register the DVM job", PRTE_SUCCESS == prte_set_job_data_object(dvm));
    CHECK("catchup: the DVM job holds slot 0", 0 == dvm->index);

    pending = make_job("catchup.pending");
    PRTE_FLAG_SET(pending, PRTE_JOB_FLAG_LAUNCH_PENDING);
    CHECK("catchup: register the held job", PRTE_SUCCESS == prte_set_job_data_object(pending));

    tool = make_job("catchup.tool");
    PRTE_FLAG_SET(tool, PRTE_JOB_FLAG_TOOL);
    CHECK("catchup: register a tool", PRTE_SUCCESS == prte_set_job_data_object(tool));

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = prte_util_pack_job_catchup(&buf, NULL);
    CHECK("catchup: packing succeeds", PRTE_SUCCESS == rc);
    cnt = 1;
    njobs = -1;
    rc = PMIx_Data_unpack(NULL, &buf, &njobs, &cnt, PMIX_INT32);
    CHECK("catchup: the count unpacks", PMIX_SUCCESS == rc);
    CHECK("catchup: a job still to be launched is not caught up", 0 == njobs);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* once its launch message is out, a daemon joining later does need it -
     * the count is packed ahead of the jobs themselves, so read only that */
    PRTE_FLAG_UNSET(pending, PRTE_JOB_FLAG_LAUNCH_PENDING);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    (void) prte_util_pack_job_catchup(&buf, tool);
    cnt = 1;
    njobs = -1;
    rc = PMIx_Data_unpack(NULL, &buf, &njobs, &cnt, PMIX_INT32);
    CHECK("catchup: the count unpacks again", PMIX_SUCCESS == rc);
    CHECK("catchup: a launched job is caught up", 1 == njobs);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);

    reset_globals();
    return failures;
}

/* A daemon joining the DVM is told of the process sets defined while it ran.
 * One named at launch comes with its job. */
static int test_catchup_psets(void)
{
    int failures = 0, rc;
    prte_job_t *dvm, *app;
    prte_pmix_server_pset_t *set;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    pmix_data_buffer_t buf, again;
    pmix_proc_t members[2];
    pmix_nspace_t save_ns;

    reset_globals();
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);
    PMIX_LOAD_NSPACE(save_ns, PRTE_PROC_MY_NAME->nspace);

    dvm = make_job("catchup.dvm");
    prte_set_job_data_object(dvm);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "catchup.dvm");
    /* the job itself is not at issue, so leave it to its own launch message */
    app = make_job("catchup.app");
    PRTE_FLAG_SET(app, PRTE_JOB_FLAG_LAUNCH_PENDING);
    prte_set_job_data_object(app);

    PMIX_LOAD_PROCID(&members[0], "catchup.app", 0);
    PMIX_LOAD_PROCID(&members[1], "catchup.app", 1);
    prte_pmix_server_pset_define("defined", members, 2);
    set = PMIX_NEW(prte_pmix_server_pset_t);
    set->name = strdup("launched");
    PMIX_RETAIN(app);
    set->jdata = app;
    pmix_list_append(&prte_pmix_server_globals.psets, &set->super);
    PMIX_LOAD_PROCID(&members[0], "catchup.gone", 0);
    prte_pmix_server_pset_define("ended", members, 1);

    prte_process_info.proc_type = PRTE_PROC_MASTER;
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_DATA_BUFFER_CONSTRUCT(&again);
    CHECK("catchup sets: packing succeeds",
          PRTE_SUCCESS == prte_util_pack_job_catchup(&buf, NULL) &&
          PRTE_SUCCESS == prte_util_pack_job_catchup(&again, NULL));

    /* the daemon that joined knows none of them */
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    rc = prte_util_decode_job_catchup(&buf);
    set = prte_pmix_server_pset_find("defined");
    CHECK("catchup sets: a joining daemon learns of a set defined at run time",
          PRTE_SUCCESS == rc && NULL != set && NULL == set->jdata && 2 == set->num_members &&
          1 == set->members[1].rank);
    CHECK("catchup sets: ...and of no other",
          1 == pmix_list_get_size(&prte_pmix_server_globals.psets));
    CHECK("catchup sets: ...and one that was here keeps what it has",
          PRTE_SUCCESS == prte_util_decode_job_catchup(&again) &&
          set == prte_pmix_server_pset_find("defined") &&
          1 == pmix_list_get_size(&prte_pmix_server_globals.psets));

    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_BUFFER_DESTRUCT(&again);
    prte_process_info.proc_type = save_type;
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, save_ns);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);
    reset_globals();
    return failures;
}

/* ------------------------------------------------------------------ */
/* sessions (reservations)                                            */
/* ------------------------------------------------------------------ */

static int test_session_registry(void)
{
    int failures = 0;
    prte_session_t *s1, *s2, *dup, *found;

    reset_globals();

    s1 = PMIX_NEW(prte_session_t);
    s1->session_id = 100;
    s1->alloc_refid = strdup("alloc-100");
    s1->user_refid = strdup("user-100");
    /* a user refid names a session only to the job that requested it */
    PMIX_LOAD_PROCID(&s1->requested_by, "ns-100", 0);
    CHECK("session: insert succeeds", PRTE_SUCCESS == prte_set_session_object(s1));
    CHECK("session: lookup by id", s1 == prte_get_session_object(100));
    CHECK("session: lookup by alloc refid", s1 == prte_get_session_object_from_id("alloc-100"));
    CHECK("session: lookup by user refid",
          PRTE_SUCCESS == prte_get_session_object_from_refid("ns-100", "user-100", &found) &&
              s1 == found);
    CHECK("session: ...only for the job that requested it",
          PRTE_ERR_NOT_FOUND == prte_get_session_object_from_refid("ns-200", "user-100", &found) &&
              NULL == found);

    /* A reservation may carry an alloc id without a user reference id -
     * PMIX_ALLOC_REQ_ID is the requester's own optional label.  The refid
     * lookup used to strcasecmp against that NULL, so one such session made
     * every later lookup-by-refid a segfault.  The alloc-id lookup has
     * always guarded; both must. */
    s2 = PMIX_NEW(prte_session_t);
    s2->session_id = 200;
    s2->alloc_refid = strdup("alloc-200");
    /* user_refid deliberately left NULL */
    CHECK("session: second insert succeeds", PRTE_SUCCESS == prte_set_session_object(s2));
    PMIX_LOAD_PROCID(&s2->requested_by, "ns-100", 0);
    CHECK("session: refid lookup survives a session with no user refid",
          PRTE_SUCCESS == prte_get_session_object_from_refid("ns-100", "user-100", &found) &&
              s1 == found);
    CHECK("session: refid lookup misses cleanly",
          PRTE_ERR_NOT_FOUND == prte_get_session_object_from_refid("ns-100", "user-999", &found) &&
              NULL == found);
    CHECK("session: alloc-id lookup still works alongside it",
          s2 == prte_get_session_object_from_id("alloc-200"));
    /* symmetrically, a session with no alloc_refid must not break that one */
    CHECK("session: id lookup misses cleanly", NULL == prte_get_session_object_from_id("nope"));

    /* NULL keys are a miss, not a crash */
    CHECK("session: NULL alloc id misses", NULL == prte_get_session_object_from_id(NULL));
    CHECK("session: NULL user refid misses",
          PRTE_ERR_NOT_FOUND == prte_get_session_object_from_refid("ns-100", NULL, &found) &&
              NULL == found);
    CHECK("session: NULL namespace misses",
          PRTE_ERR_NOT_FOUND == prte_get_session_object_from_refid(NULL, "user-100", &found) &&
              NULL == found);
    CHECK("session: unknown id misses", NULL == prte_get_session_object(4242));

    /* session ids are unique */
    dup = PMIX_NEW(prte_session_t);
    dup->session_id = 100;
    CHECK("session: duplicate id refused", PRTE_EXISTS == prte_set_session_object(dup));
    PMIX_RELEASE(dup);

    reset_globals();
    return failures;
}

/* A session's grant time is served whenever it is not zero, so a new
 * session must have none. Released and allocated again so the second may
 * reuse the first's memory. */
static int test_session_granted_unset(void)
{
    int failures = 0;
    prte_session_t *s;

    s = PMIX_NEW(prte_session_t);
    s->granted.tv_sec = 12345;
    s->granted.tv_usec = 678;
    PMIX_RELEASE(s);
    s = PMIX_NEW(prte_session_t);
    CHECK("session: a new session has no grant time",
          0 == s->granted.tv_sec && 0 == s->granted.tv_usec);
    PMIX_RELEASE(s);
    return failures;
}

/* Likewise the submit time, served beside it. */
static int test_session_submitted_unset(void)
{
    int failures = 0;
    prte_session_t *s;

    s = PMIX_NEW(prte_session_t);
    s->submitted.tv_sec = 12345;
    s->submitted.tv_usec = 678;
    PMIX_RELEASE(s);
    s = PMIX_NEW(prte_session_t);
    CHECK("session: a new session has no submit time",
          0 == s->submitted.tv_sec && 0 == s->submitted.tv_usec);
    PMIX_RELEASE(s);
    return failures;
}

/* A pending session - an allocation the scheduler has queued and not granted
 * (PRTE_SESSION_FLAG_PENDING) - holds no nodes, so the ordinary lookups must
 * not hand it to anyone who would spawn onto it, extend, release or control
 * it: naming it is "not found", as it was before the scheduler answered.
 * Only the lookups that say so find it, and the id checks count it as taken,
 * or a second session could be registered under an id that is about to be
 * granted. Once granted it is found like any other. */
static int test_session_pending(void)
{
    int failures = 0;
    prte_session_t *s, *found;
    prte_proc_type_t saved;
    int rc;

    reset_globals();

    s = PMIX_NEW(prte_session_t);
    s->session_id = 300;
    s->alloc_refid = strdup("300");
    s->user_refid = strdup("req-300");
    PMIX_LOAD_PROCID(&s->requested_by, "ns-300", 0);
    PRTE_FLAG_SET(s, PRTE_SESSION_FLAG_PENDING);
    CHECK("pending: insert succeeds", PRTE_SUCCESS == prte_set_session_object(s));

    CHECK("pending: hidden from the session-id lookup", NULL == prte_get_session_object(300));
    CHECK("pending: hidden from the alloc-id lookup", NULL == prte_get_session_object_from_id("300"));
    CHECK("pending: hidden from the req-id lookup",
          PRTE_ERR_NOT_FOUND == prte_get_session_object_from_refid("ns-300", "req-300", &found) &&
              NULL == found);
    CHECK("pending: found by the pending lookup", s == prte_get_pending_session("300"));
    CHECK("pending: the pending lookup misses an unknown id", NULL == prte_get_pending_session("301"));
    CHECK("pending: the pending lookup misses NULL", NULL == prte_get_pending_session(NULL));
    CHECK("pending: its session id is in use", prte_session_id_in_use(300));
    CHECK("pending: its alloc id is in use", prte_session_alloc_id_in_use("300"));
    CHECK("pending: an unknown session id is not", !prte_session_id_in_use(301));
    CHECK("pending: an unknown alloc id is not", !prte_session_alloc_id_in_use("301"));

    /* the allocation queries report it; listing its nodes does not, since
     * it has none */
    saved = prte_process_info.proc_type;
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    found = NULL;
    rc = prte_get_allocation_session("300", &found);
    CHECK("pending: the allocation-session accessor finds it",
          PRTE_SUCCESS == rc && s == found);
    {
        pmix_pointer_array_t *nodes = NULL;
        CHECK("pending: the allocated-nodes accessor does not",
              PRTE_ERR_NOT_FOUND == prte_get_allocated_nodes("300", &nodes) && NULL == nodes);
    }
    prte_process_info.proc_type = saved;

    /* granted: found as any other session */
    PRTE_FLAG_UNSET(s, PRTE_SESSION_FLAG_PENDING);
    CHECK("granted: found by session id", s == prte_get_session_object(300));
    CHECK("granted: found by alloc id", s == prte_get_session_object_from_id("300"));
    CHECK("granted: found by req id from its requester",
          PRTE_SUCCESS == prte_get_session_object_from_refid("ns-300", "req-300", &found) &&
              s == found);
    CHECK("granted: no longer found by the pending lookup", NULL == prte_get_pending_session("300"));

    reset_globals();
    return failures;
}

/* A session's job array holds BORROWED pointers, so the one thing that must
 * never happen is a job being freed while the session still lists it: every
 * later walk of that array then reads freed memory.  ASAN caught exactly that
 * as a heap-use-after-free in check_complete_resume()'s walk, reported against
 * PMIx because the freed byte is read by PMIx_Check_nspace.
 *
 * The job pool has always kept itself honest this way - a job clears its own
 * slot as it goes - and the session array now does too, rather than depending
 * on which state-machine path ran first. */
static int test_session_job_backref(void)
{
    int failures = 0;
    prte_session_t *s;
    prte_job_t *j1, *j2;
    int i1, i2;

    reset_globals();

    s = PMIX_NEW(prte_session_t);
    s->session_id = 55;
    CHECK("backref: session insert", PRTE_SUCCESS == prte_set_session_object(s));

    /* one named job and one that has not been named yet - the state a spawn
     * request is in between plm_base_receive putting it on the session and
     * prte_plm_base_setup_job minting its namespace */
    j1 = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(j1->nspace, "backref-named");
    prte_set_job_session(j1, s);
    i1 = pmix_pointer_array_add(s->jobs, j1);

    j2 = PMIX_NEW(prte_job_t);   /* nspace deliberately left empty */
    prte_set_job_session(j2, s);
    i2 = pmix_pointer_array_add(s->jobs, j2);

    CHECK("backref: both jobs listed", 0 <= i1 && 0 <= i2);
    CHECK("backref: named job is where we put it",
          j1 == (prte_job_t *) pmix_pointer_array_get_item(s->jobs, i1));
    CHECK("backref: unnamed job is where we put it",
          j2 == (prte_job_t *) pmix_pointer_array_get_item(s->jobs, i2));

    /* Release the named job.  Its slot must be cleared, and - the part that
     * matters - the UNNAMED job's slot must be left alone.  A namespace
     * compare would have matched it, because PMIX_CHECK_NSPACE treats an
     * empty namespace as a wildcard. */
    PMIX_RELEASE(j1);
    CHECK("backref: a freed job leaves no dangling entry",
          NULL == pmix_pointer_array_get_item(s->jobs, i1));
    CHECK("backref: the unnamed job was not swept up with it",
          j2 == (prte_job_t *) pmix_pointer_array_get_item(s->jobs, i2));

    /* and the unnamed one clears its own slot too */
    PMIX_RELEASE(j2);
    CHECK("backref: an unnamed job also clears its own entry",
          NULL == pmix_pointer_array_get_item(s->jobs, i2));

    reset_globals();
    return failures;
}

static int test_session_ownership(void)
{
    int failures = 0;
    prte_session_t *s;
    uid_t owner = 4711, other = 4712;

    reset_globals();
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);

    s = PMIX_NEW(prte_session_t);
    s->session_id = 7;
    CHECK("owner: insert succeeds", PRTE_SUCCESS == prte_set_session_object(s));

    /* A reservation is its user's: whether a job may be placed on it, or
     * the reservation changed, is a question about who asked, never about
     * which namespace did. One whose requester presented no identity is
     * root's and our own user's alone. */
    CHECK("owner: an unowned reservation admits root", prte_pmix_server_session_permitted_uid(s, 0));
    CHECK("owner: ...and our own user",
          prte_pmix_server_session_permitted_uid(s, prte_process_info.euid));
    CHECK("owner: ...and nobody else", !prte_pmix_server_session_permitted_uid(s, other));
    s->owner_uid = owner;
    CHECK("owner: its owner is admitted", prte_pmix_server_session_permitted_uid(s, owner));
    CHECK("owner: another user is not", !prte_pmix_server_session_permitted_uid(s, other));
    CHECK("owner: root still is", prte_pmix_server_session_permitted_uid(s, 0));
    CHECK("owner: no session admits nobody", !prte_pmix_server_session_permitted_uid(NULL, 0));

    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);
    reset_globals();
    return failures;
}

/* ------------------------------------------------------------------ */
/* proc lookups                                                       */
/* ------------------------------------------------------------------ */

static int test_proc_lookups(void)
{
    int failures = 0;
    prte_job_t *jdata, *djob;
    prte_proc_t *proc, *daemon;
    prte_node_t *node;
    pmix_proc_t name, unknown;

    reset_globals();

    /* build a daemon on a node, and an application proc mapped to it */
    djob = make_job("prte-daemons");
    prte_set_job_data_object(djob);
    node = make_node("nodeA");
    node->index = pmix_pointer_array_add(prte_node_pool, node);

    daemon = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&daemon->name, "prte-daemons", 3);
    daemon->node = node; /* borrowed backpointer */
    PMIX_RETAIN(daemon); /* the node holds a real reference; the job holds one too */
    node->daemon = daemon;
    pmix_pointer_array_set_item(djob->procs, 3, daemon);

    jdata = make_job("app.job");
    prte_set_job_data_object(jdata);
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, "app.job", 1);
    proc->node = node;
    proc->node_rank = 2;
    pmix_pointer_array_set_item(jdata->procs, 1, proc);

    PMIX_LOAD_PROCID(&name, "app.job", 1);
    CHECK("proc: lookup finds the proc", proc == prte_get_proc_object(&name));
    CHECK("proc: hostname resolves through the node",
          NULL != prte_get_proc_hostname(&name)
              && 0 == strcmp("nodeA", prte_get_proc_hostname(&name)));
    CHECK("proc: node rank is reported", 2 == prte_get_proc_node_rank(&name));
    CHECK("proc: the hosting daemon's vpid is reported",
          3 == prte_get_proc_daemon_vpid(&name));

    /* a rank the job does not have */
    PMIX_LOAD_PROCID(&unknown, "app.job", 99);
    CHECK("proc: unknown rank misses", NULL == prte_get_proc_object(&unknown));
    CHECK("proc: unknown rank has no hostname", NULL == prte_get_proc_hostname(&unknown));
    CHECK("proc: unknown rank has no daemon",
          PMIX_RANK_INVALID == prte_get_proc_daemon_vpid(&unknown));

    /* a job that does not exist */
    PMIX_LOAD_PROCID(&unknown, "no.such.job", 0);
    CHECK("proc: unknown job misses", NULL == prte_get_proc_object(&unknown));
    CHECK("proc: unknown job has no daemon",
          PMIX_RANK_INVALID == prte_get_proc_daemon_vpid(&unknown));

    /* an unmapped proc has no node, so neither hostname nor daemon resolve */
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, "app.job", 2);
    pmix_pointer_array_set_item(jdata->procs, 2, proc);
    PMIX_LOAD_PROCID(&name, "app.job", 2);
    CHECK("proc: an unmapped proc has no hostname", NULL == prte_get_proc_hostname(&name));
    CHECK("proc: an unmapped proc has no daemon",
          PMIX_RANK_INVALID == prte_get_proc_daemon_vpid(&name));

    reset_globals();
    return failures;
}

/* ------------------------------------------------------------------ */
/* proc runtime-state authority                                       */
/* ------------------------------------------------------------------ */

/* A daemon's copy of a job carries a prte_proc_t for every proc, but it
 * only ever advances pid, state and exit_code for the procs it hosts:
 * nothing sends a peer daemon's updates back down the tree, because no
 * daemon needs them.  So the entry for a proc on another node keeps the
 * launch message's snapshot for the life of the DVM, and reading it
 * yields a plausible-looking lie - PMIX_QUERY_PROC_TABLE reported a rank
 * that had exited long ago as one that had not started yet.
 *
 * prte_get_proc_runtime_state() is the gate: the master hears about every
 * proc, a daemon only about its own. */
static int test_proc_runtime_authority(void)
{
    int failures = 0;
    prte_proc_t *local, *remote;
    prte_proc_state_t state;
    prte_exit_code_t code;
    pid_t pid;
    prte_proc_type_t saved;

    reset_globals();

    local = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&local->name, "app.job", 0);
    local->state = PRTE_PROC_STATE_TERMINATED;
    local->pid = 4242;
    local->exit_code = 7;
    PRTE_FLAG_SET(local, PRTE_PROC_FLAG_LOCAL);

    remote = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&remote->name, "app.job", 1);
    remote->state = PRTE_PROC_STATE_INIT;
    remote->pid = 0;
    remote->exit_code = 0;

    /* main() initialized this process as the master */
    saved = prte_process_info.proc_type;
    CHECK("runtime: the harness starts out as the master", PRTE_PROC_IS_MASTER);

    state = PRTE_PROC_STATE_UNDEF;
    pid = -1;
    code = -1;
    CHECK("runtime: the master answers for a proc it hosts",
          PRTE_SUCCESS == prte_get_proc_runtime_state(local, &state, &pid, &code));
    CHECK("runtime: ...with that proc's state", PRTE_PROC_STATE_TERMINATED == state);
    CHECK("runtime: ...its pid", 4242 == pid);
    CHECK("runtime: ...and its exit code", 7 == code);

    CHECK("runtime: the master answers for a proc it does not host",
          PRTE_SUCCESS == prte_get_proc_runtime_state(remote, &state, &pid, &code));

    /* now stand where a prted stands */
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    CHECK("runtime: a daemon answers for its own child",
          PRTE_SUCCESS == prte_get_proc_runtime_state(local, &state, &pid, &code));
    CHECK("runtime: ...with the state it recorded", PRTE_PROC_STATE_TERMINATED == state);

    state = PRTE_PROC_STATE_UNDEF;
    pid = -1;
    code = -1;
    CHECK("runtime: a daemon refuses a proc it does not host",
          PRTE_ERR_NOT_AUTHORITATIVE
              == prte_get_proc_runtime_state(remote, &state, &pid, &code));
    /* a refusal that had written the stale values first would leave the
     * caller with exactly the plausible lie the gate exists to stop */
    CHECK("runtime: ...having touched nothing",
          PRTE_PROC_STATE_UNDEF == state && -1 == pid && -1 == code);

    CHECK("runtime: every out parameter is optional",
          PRTE_SUCCESS == prte_get_proc_runtime_state(local, NULL, NULL, NULL));
    CHECK("runtime: a NULL proc is rejected",
          PRTE_ERR_BAD_PARAM == prte_get_proc_runtime_state(NULL, &state, &pid, &code));

    prte_process_info.proc_type = saved;
    PMIX_RELEASE(local);
    PMIX_RELEASE(remote);
    reset_globals();
    return failures;
}

/* ------------------------------------------------------------------ */
/* node matching                                                      */
/* ------------------------------------------------------------------ */

static int test_node_matching(void)
{
    int failures = 0;
    prte_node_t *n1, *n2, *found;
    pmix_list_t nodes;
    pmix_pointer_array_t *saved_pool;

    reset_globals();

    n1 = make_node("compute-01");
    PMIx_Argv_append_nosize(&n1->aliases, "c01");
    PMIx_Argv_append_nosize(&n1->aliases, "compute-01.cluster.example");
    n2 = make_node("compute-02");

    /* search a caller-supplied list */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    pmix_list_append(&nodes, &n1->super);
    pmix_list_append(&nodes, &n2->super);

    CHECK("match: by primary name", n1 == prte_node_match(&nodes, "compute-01"));
    CHECK("match: by short alias", n1 == prte_node_match(&nodes, "c01"));
    CHECK("match: by fqdn alias",
          n1 == prte_node_match(&nodes, "compute-01.cluster.example"));
    CHECK("match: the other node still resolves", n2 == prte_node_match(&nodes, "compute-02"));
    CHECK("match: an unknown name misses", NULL == prte_node_match(&nodes, "compute-99"));
    CHECK("match: a NULL name misses", NULL == prte_node_match(&nodes, NULL));

    /* the same node object answers to all of its names */
    CHECK("match: nptr_match on identical names", prte_nptr_match(n1, n1));
    CHECK("match: nptr_match rejects different nodes", !prte_nptr_match(n1, n2));
    CHECK("match: quickmatch on the primary name", prte_quickmatch(n1, "compute-01"));
    CHECK("match: quickmatch on an alias", prte_quickmatch(n1, "c01"));
    CHECK("match: quickmatch rejects a stranger", !prte_quickmatch(n1, "compute-42"));

    /* an alias on one side matches the other's primary name */
    {
        prte_node_t *n3 = make_node("c01");
        CHECK("match: nptr_match through an alias", prte_nptr_match(n1, n3));
        /* the hostfile and dash-host parsers always pass the node they
         * parsed first, and that node never carries aliases of its own,
         * so the aliased side has to be recognized from either position */
        CHECK("match: nptr_match through an alias, reversed", prte_nptr_match(n3, n1));
        PMIX_RELEASE(n3);
    }

    pmix_list_remove_first(&nodes);
    pmix_list_remove_first(&nodes);
    PMIX_DESTRUCT(&nodes);

    /* now search the global pool */
    n1->index = pmix_pointer_array_add(prte_node_pool, n1);
    n2->index = pmix_pointer_array_add(prte_node_pool, n2);
    found = prte_node_match(NULL, "compute-02");
    CHECK("match: global pool by name", n2 == found);
    CHECK("match: global pool by alias", n1 == prte_node_match(NULL, "c01"));
    CHECK("match: global pool miss", NULL == prte_node_match(NULL, "compute-99"));

    /* prte_node_match(NULL, ...) is reachable from parsing paths that run
     * before prte_init has built the global arrays.  It used to walk
     * prte_node_pool->size on a NULL pool. */
    saved_pool = prte_node_pool;
    prte_node_pool = NULL;
    CHECK("match: an unbuilt node pool misses instead of crashing",
          NULL == prte_node_match(NULL, "compute-01"));
    prte_node_pool = saved_pool;

    reset_globals();
    return failures;
}

/* ------------------------------------------------------------------ */
/* the node index                                                     */
/* ------------------------------------------------------------------ */

/* prte_node_index_t answers what the walks over a list or the pool answer,
 * so it is checked against them: nodes are drawn from a handful of names,
 * so that names and aliases collide and more than one node can match,
 * including our own nodename and "localhost" (which prte_node_match()
 * resolves to our nodename for node names but not for aliases). Every
 * index answer must be the node the walk would have reached first, before
 * and after nodes are taken out. */
static const char *ni_names[] = {"n0", "n1", "n2", "n3", "n4", "n5", "localhost", NULL, NULL};

static prte_node_t *ni_walk_node(pmix_list_t *list, prte_node_t *q)
{
    prte_node_t *nd;
    int i;

    if (NULL != list) {
        PMIX_LIST_FOREACH(nd, list, prte_node_t) {
            if (prte_nptr_match(q, nd)) {
                return nd;
            }
        }
        return NULL;
    }
    for (i = 0; i < prte_node_pool->size; i++) {
        nd = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i);
        if (NULL != nd && NULL != nd->name && prte_nptr_match(q, nd)) {
            return nd;
        }
    }
    return NULL;
}

static prte_node_t *ni_make(unsigned *seed)
{
    prte_node_t *nd;
    int k, nal;

    nd = make_node(ni_names[rand_r(seed) % 8]);
    nal = rand_r(seed) % 3;
    for (k = 0; k < nal; k++) {
        PMIx_Argv_append_unique_nosize(&nd->aliases, ni_names[rand_r(seed) % 8]);
    }
    return nd;
}

static int ni_compare(prte_node_index_t *idx, pmix_list_t *list, unsigned *seed, const char *what)
{
    int failures = 0, q;
    prte_node_t *probe;
    char label[128];

    for (q = 0; q < 8; q++) {
        if (NULL == ni_names[q]) {
            continue;
        }
        snprintf(label, sizeof(label), "node_index %s: name %s as prte_node_match", what,
                 ni_names[q]);
        CHECK(label, prte_node_index_match_name(idx, ni_names[q]) ==
                         prte_node_match(list, ni_names[q]));
    }
    for (q = 0; q < 40; q++) {
        probe = ni_make(seed);
        snprintf(label, sizeof(label), "node_index %s: node %s as prte_nptr_match", what,
                 probe->name);
        CHECK(label, prte_node_index_match_node(idx, probe) == ni_walk_node(list, probe));
        PMIX_RELEASE(probe);
    }
    return failures;
}

static int test_node_index(void)
{
    int failures = 0, round, i, n;
    unsigned seed = 42;
    prte_node_index_t idx;
    pmix_list_t list;
    prte_node_t *nd, *nodes[24];
    pmix_list_item_t *item;

    reset_globals();
    ni_names[7] = prte_process_info.nodename;

    for (round = 0; round < 20; round++) {
        /* a list, in list order */
        PMIX_CONSTRUCT(&list, pmix_list_t);
        prte_node_index_construct(&idx);
        n = 1 + rand_r(&seed) % 12;
        for (i = 0; i < n; i++) {
            nd = ni_make(&seed);
            pmix_list_append(&list, &nd->super);
        }
        CHECK("node_index: index a list", PRTE_SUCCESS == prte_node_index_add_list(&idx, &list));
        failures += ni_compare(&idx, &list, &seed, "list");
        /* take some out - from the list and from the index */
        for (i = 0; i < n / 2; i++) {
            item = pmix_list_get_first(&list);
            for (int k = rand_r(&seed) % (int) pmix_list_get_size(&list); 0 < k; k--) {
                item = pmix_list_get_next(item);
            }
            prte_node_index_remove(&idx, (prte_node_t *) item);
            pmix_list_remove_item(&list, item);
            PMIX_RELEASE(item);
        }
        failures += ni_compare(&idx, &list, &seed, "list after removal");
        /* a node appended, and another name given to one already there */
        nd = ni_make(&seed);
        pmix_list_append(&list, &nd->super);
        prte_node_index_append(&idx, nd);
        nd = (prte_node_t *) pmix_list_get_first(&list);
        PMIx_Argv_append_unique_nosize(&nd->aliases, "n9");
        prte_node_index_add_alias(&idx, nd, "n9");
        CHECK("node_index list: an added alias is found",
              prte_node_index_match_name(&idx, "n9") == prte_node_match(&list, "n9"));
        failures += ni_compare(&idx, &list, &seed, "list after additions");
        prte_node_index_destruct(&idx);
        PMIX_LIST_DESTRUCT(&list);

        /* the pool, in index order, with gaps */
        n = 1 + rand_r(&seed) % 20;
        for (i = 0; i < n; i++) {
            nodes[i] = ni_make(&seed);
            nodes[i]->index = pmix_pointer_array_add(prte_node_pool, nodes[i]);
        }
        for (i = 0; i < n; i += 3) {
            pmix_pointer_array_set_item(prte_node_pool, nodes[i]->index, NULL);
            PMIX_RELEASE(nodes[i]);
        }
        prte_node_index_construct(&idx);
        CHECK("node_index: index the pool", PRTE_SUCCESS == prte_node_index_add_pool(&idx));
        failures += ni_compare(&idx, NULL, &seed, "pool");
        prte_node_index_destruct(&idx);
        reset_globals();
    }

    /* a node with no name answers to nothing, aliases or not */
    prte_node_index_construct(&idx);
    nd = PMIX_NEW(prte_node_t);
    PMIx_Argv_append_nosize(&nd->aliases, "n1");
    prte_node_index_add(&idx, nd, 0);
    CHECK("node_index: a nameless node is not found by its alias",
          NULL == prte_node_index_match_name(&idx, "n1"));
    CHECK("node_index: a NULL name misses", NULL == prte_node_index_match_name(&idx, NULL));
    PMIX_RELEASE(nd);
    prte_node_index_destruct(&idx);

    ni_names[7] = NULL;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_node_index\n");
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/* copy functions                                                     */
/* ------------------------------------------------------------------ */

static int test_node_copy(void)
{
    int failures = 0;
    prte_node_t *src, *cpy = NULL;
    prte_session_t *sess;
    char *user = NULL;

    reset_globals();

    sess = PMIX_NEW(prte_session_t);
    sess->session_id = 55;

    src = make_node("bigmem-07");
    PMIx_Argv_append_nosize(&src->aliases, "bm07");
    src->rawname = strdup("bigmem-07.raw");
    src->slots = 64;
    src->slots_max = 128;
    src->slots_available = 60;
    src->session = sess;
    prte_set_attribute(&src->attributes, PRTE_NODE_SERIAL_NUMBER, PRTE_ATTR_LOCAL,
                       "operator", PMIX_STRING);

    CHECK("nodecopy: copy succeeds", PRTE_SUCCESS == prte_node_copy(&cpy, src));
    if (NULL == cpy) {
        PMIX_RELEASE(src);
        PMIX_RELEASE(sess);
        return failures + 1;
    }
    CHECK("nodecopy: name carried", NULL != cpy->name && 0 == strcmp("bigmem-07", cpy->name));
    CHECK("nodecopy: slots carried", 64 == cpy->slots && 128 == cpy->slots_max);
    CHECK("nodecopy: slots_available carried", 60 == cpy->slots_available);
    /* the three that were being dropped */
    CHECK("nodecopy: rawname carried",
          NULL != cpy->rawname && 0 == strcmp("bigmem-07.raw", cpy->rawname));
    CHECK("nodecopy: aliases carried",
          NULL != cpy->aliases && 1 == PMIx_Argv_count(cpy->aliases)
              && 0 == strcmp("bm07", cpy->aliases[0]));
    CHECK("nodecopy: the copy answers to the alias too", prte_quickmatch(cpy, "bm07"));
    CHECK("nodecopy: session carried", sess == cpy->session);
    CHECK("nodecopy: attributes carried",
          prte_get_attribute(&cpy->attributes, PRTE_NODE_SERIAL_NUMBER, (void **) &user,
                             PMIX_STRING)
              && NULL != user && 0 == strcmp("operator", user));
    free(user);

    /* the copy owns its own strings */
    CHECK("nodecopy: name is not shared", cpy->name != src->name);
    CHECK("nodecopy: the copy has no daemon of its own", NULL == cpy->daemon);

    PMIX_RELEASE(cpy);
    PMIX_RELEASE(src);
    PMIX_RELEASE(sess);
    reset_globals();
    return failures;
}

static int test_app_copy(void)
{
    int failures = 0;
    prte_app_context_t *src, *cpy = NULL;
    char *ppr = NULL;
    bool bval;

    src = PMIX_NEW(prte_app_context_t);
    src->idx = 2;
    src->app = strdup("/bin/true");
    src->num_procs = 8;
    src->first_rank = 4;
    src->cwd = strdup("/tmp/work");
    PMIx_Argv_append_nosize(&src->argv, "true");
    PMIx_Argv_append_nosize(&src->argv, "--flag");
    PMIx_Argv_append_nosize(&src->env, "FOO=bar");
    PRTE_FLAG_SET(src, PRTE_APP_FLAG_USED_ON_NODE);
    prte_set_attribute(&src->attributes, PRTE_APP_PMIX_PREFIX, PRTE_ATTR_GLOBAL,
                       "/opt/prte", PMIX_STRING);
    prte_set_bool_attribute(&src->attributes, PRTE_APP_PRELOAD_BIN, PRTE_ATTR_GLOBAL, true);

    CHECK("appcopy: copy succeeds", PRTE_SUCCESS == prte_app_copy(&cpy, src));
    if (NULL == cpy) {
        PMIX_RELEASE(src);
        return failures + 1;
    }
    CHECK("appcopy: idx carried", 2 == cpy->idx);
    CHECK("appcopy: app carried", NULL != cpy->app && 0 == strcmp("/bin/true", cpy->app));
    CHECK("appcopy: num_procs carried", 8 == cpy->num_procs);
    CHECK("appcopy: first_rank carried", 4 == cpy->first_rank);
    CHECK("appcopy: flags carried", PRTE_FLAG_TEST(cpy, PRTE_APP_FLAG_USED_ON_NODE));
    CHECK("appcopy: argv carried",
          2 == PMIx_Argv_count(cpy->argv) && 0 == strcmp("--flag", cpy->argv[1]));
    CHECK("appcopy: env carried", 1 == PMIx_Argv_count(cpy->env));
    CHECK("appcopy: cwd carried", NULL != cpy->cwd && 0 == strcmp("/tmp/work", cpy->cwd));

    /* Attributes were being copied through the wrong struct type, which
     * dropped the key: the copied list had the right length but nothing in
     * it could be looked up. */
    CHECK("appcopy: attribute count matches",
          pmix_list_get_size(&src->attributes) == pmix_list_get_size(&cpy->attributes));
    CHECK("appcopy: a string attribute is findable BY KEY",
          prte_get_attribute(&cpy->attributes, PRTE_APP_PMIX_PREFIX, (void **) &ppr, PMIX_STRING));
    CHECK("appcopy: ...with its value intact", NULL != ppr && 0 == strcmp("/opt/prte", ppr));
    free(ppr);
    bval = PRTE_ATTR_IS_TRUE(&cpy->attributes, PRTE_APP_PRELOAD_BIN);
    CHECK("appcopy: a bool attribute is findable by key", bval);
    /* and nothing invented itself */
    CHECK("appcopy: an unset attribute is still unset",
          !PRTE_ATTR_IS_TRUE(&cpy->attributes, PRTE_APP_NO_CACHEDIR));

    PMIX_RELEASE(cpy);
    PMIX_RELEASE(src);
    return failures;
}

static int test_map_copy(void)
{
    int failures = 0;
    prte_job_map_t *src, *cpy = NULL;
    prte_node_t *nodes[PRTE_GLOBAL_ARRAY_BLOCK_SIZE * 2];
    const int nnodes = PRTE_GLOBAL_ARRAY_BLOCK_SIZE * 2;
    int i, live;
    char name[64];

    src = PMIX_NEW(prte_job_map_t);
    src->mapping = 3;
    src->ranking = 5;
    src->binding = 7;
    src->num_new_daemons = 11;
    src->daemon_vpid_start = 13;
    src->num_nodes = nnodes;

    /* Deliberately more nodes than PRTE_GLOBAL_ARRAY_BLOCK_SIZE, which is
     * what the destination map's array is constructed with.  The old copy
     * wrote src->nodes->size entries into that fixed allocation. */
    for (i = 0; i < nnodes; i++) {
        snprintf(name, sizeof(name), "n%03d", i);
        nodes[i] = make_node(name);
        pmix_pointer_array_set_item(src->nodes, i, nodes[i]);
        /* the map holds a reference of its own; keep ours as well so we can
         * check the refcount arithmetic below */
        PMIX_RETAIN(nodes[i]);
    }

    CHECK("mapcopy: copy succeeds", PRTE_SUCCESS == prte_map_copy((struct prte_job_map_t **) &cpy,
                                                                  (struct prte_job_map_t *) src));
    if (NULL == cpy) {
        for (i = 0; i < nnodes; i++) {
            PMIX_RELEASE(nodes[i]);
        }
        PMIX_RELEASE(src);
        return failures + 1;
    }

    CHECK("mapcopy: policies carried",
          3 == cpy->mapping && 5 == cpy->ranking && 7 == cpy->binding);
    CHECK("mapcopy: daemon counts carried",
          11 == cpy->num_new_daemons && 13 == cpy->daemon_vpid_start);
    CHECK("mapcopy: num_nodes carried", nnodes == (int) cpy->num_nodes);
    /* the mapper names were not being copied at all */

    /* every node came across, including the ones past the initial block */
    live = 0;
    for (i = 0; i < nnodes; i++) {
        if (nodes[i] == (prte_node_t *) pmix_pointer_array_get_item(cpy->nodes, i)) {
            live++;
        }
    }
    CHECK("mapcopy: every node crossed, including past the first block",
          nnodes == live);
    CHECK("mapcopy: the destination array grew to fit", cpy->nodes->size >= nnodes);
    CHECK("mapcopy: the source array was not disturbed",
          nodes[nnodes - 1]
              == (prte_node_t *) pmix_pointer_array_get_item(src->nodes, nnodes - 1));

    /* Releasing both maps must leave our own references intact.  With no
     * retain in the copy, the second map's destructor dropped a reference it
     * never took and the nodes went away underneath us. */
    PMIX_RELEASE(cpy);
    PMIX_RELEASE(src);
    live = 0;
    for (i = 0; i < nnodes; i++) {
        /* if the refcounts were balanced these are all still ours */
        if (NULL != nodes[i]->name && 'n' == nodes[i]->name[0]) {
            live++;
        }
        PMIX_RELEASE(nodes[i]);
    }
    CHECK("mapcopy: both maps released without dropping the caller's refs",
          nnodes == live);

    /* a NULL map copies to NULL rather than allocating */
    cpy = (prte_job_map_t *) 0x1;
    CHECK("mapcopy: NULL source yields NULL",
          PRTE_SUCCESS == prte_map_copy((struct prte_job_map_t **) &cpy, NULL) && NULL == cpy);

    return failures;
}

/* ------------------------------------------------------------------ */
/* pack / unpack round trips                                          */
/* ------------------------------------------------------------------ */

static int test_pack_roundtrip(void)
{
    int failures = 0;
    pmix_data_buffer_t buf;
    prte_node_t *wnode;
    prte_proc_t *wdmn;
    prte_job_t *src, *dst = NULL;
    prte_app_context_t *app, *app2;
    prte_proc_t *proc;
    prte_job_map_t *saved_map;
    prte_job_pack_mode_t mode = PRTE_JOB_PACK_NO_CPUSETS;
    char *sval = NULL;
    int rc;

    reset_globals();

    src = make_job("wire.job");
    PMIX_LOAD_NSPACE(src->launcher, "the.launcher");
    src->num_procs = 2;
    src->offset = 16;
    src->stdin_target = 1;
    src->total_slots_alloc = 48;
    src->state = PRTE_JOB_STATE_RUNNING;
    PMIx_Argv_append_nosize(&src->personality, "prte");
    PMIx_Argv_append_nosize(&src->personality, "ompi");
    /* only PRTE_ATTR_GLOBAL attributes go on the wire - that asymmetry is
     * load-bearing (the mapper reads an unpacked copy of the job), so test
     * both dispositions */
    prte_set_attribute(&src->attributes, PRTE_JOB_PPR, PRTE_ATTR_GLOBAL, "2:node", PMIX_STRING);
    prte_set_bool_attribute(&src->attributes, PRTE_JOB_DO_NOT_LAUNCH, PRTE_ATTR_LOCAL, true);

    app = PMIX_NEW(prte_app_context_t);
    app->idx = 0;
    app->app = strdup("/bin/hostname");
    app->num_procs = 2;
    app->first_rank = 0;
    app->cwd = strdup("/home/user");
    PMIx_Argv_append_nosize(&app->argv, "hostname");
    PMIx_Argv_append_nosize(&app->argv, "-f");
    PMIx_Argv_append_nosize(&app->env, "PATH=/bin");
    prte_set_attribute(&app->attributes, PRTE_APP_PMIX_PREFIX, PRTE_ATTR_GLOBAL,
                       "/opt/prte", PMIX_STRING);
    pmix_pointer_array_set_item(src->apps, 0, app);
    src->num_apps = 1;

    /* The placement no longer travels as a per-proc array: it travels as a
     * node map plus a proc map per app, and the receiver rebuilds each
     * proc's rank, hosting daemon, app, app rank and local rank from those.
     * So this needs a real map - nodes that are in the global pool (that is
     * what the far end resolves names against) and that carry a daemon (that
     * is where "parent" comes from) - rather than a bare num_nodes. */
    wnode = make_node("wire.node1");
    wnode->index = pmix_pointer_array_add(prte_node_pool, wnode);
    wdmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&wdmn->name, "wire.dvm", 1);
    wnode->daemon = wdmn;   /* the node holds a counted reference */

    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, "wire.job", 0);
    proc->parent = 1;
    proc->local_rank = 0;
    proc->node_rank = 0;
    proc->app_rank = 0;
    proc->app_idx = 0;
    proc->state = PRTE_PROC_STATE_RUNNING;
    proc->cpuset = strdup("0-3");
    pmix_pointer_array_set_item(src->procs, 0, proc);
    PMIX_RETAIN(proc);
    pmix_pointer_array_add(wnode->procs, proc);

    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, "wire.job", 1);
    proc->parent = 1;
    proc->local_rank = 1;
    proc->node_rank = 1;
    proc->app_rank = 1;
    proc->app_idx = 0;
    proc->state = PRTE_PROC_STATE_RUNNING;
    pmix_pointer_array_set_item(src->procs, 1, proc);
    PMIX_RETAIN(proc);
    pmix_pointer_array_add(wnode->procs, proc);

    src->map = PMIX_NEW(prte_job_map_t);
    src->map->mapping = 9;
    src->map->ranking = 4;
    src->map->binding = 6;
    PMIX_RETAIN(wnode);
    pmix_pointer_array_add(src->map->nodes, wnode);
    src->map->num_nodes = 1;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = prte_job_pack(&buf, src, PRTE_JOB_PACK_ALL);
    CHECK("wire: job packs", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc) {
        rc = prte_job_unpack(&buf, &dst, &mode);
        CHECK("wire: job unpacks", PRTE_SUCCESS == rc && NULL != dst);
        CHECK("wire: the pack mode round-trips", PRTE_JOB_PACK_ALL == mode);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    if (NULL != dst) {
        CHECK("wire: nspace round-trips", PMIX_CHECK_NSPACE(dst->nspace, "wire.job"));
        CHECK("wire: launcher round-trips", PMIX_CHECK_NSPACE(dst->launcher, "the.launcher"));
        CHECK("wire: num_procs round-trips", 2 == dst->num_procs);
        CHECK("wire: offset round-trips", 16 == dst->offset);
        CHECK("wire: stdin_target round-trips", 1 == dst->stdin_target);
        CHECK("wire: total_slots round-trips", 48 == dst->total_slots_alloc);
        CHECK("wire: state round-trips", PRTE_JOB_STATE_RUNNING == dst->state);
        CHECK("wire: personality round-trips",
              2 == PMIx_Argv_count(dst->personality)
                  && 0 == strcmp("ompi", dst->personality[1]));
        CHECK("wire: a GLOBAL attribute crosses",
              prte_get_attribute(&dst->attributes, PRTE_JOB_PPR, (void **) &sval, PMIX_STRING)
                  && NULL != sval && 0 == strcmp("2:node", sval));
        free(sval);
        sval = NULL;
        /* a LOCAL attribute deliberately does not */
        CHECK("wire: a LOCAL attribute does not cross",
              !PRTE_ATTR_IS_TRUE(&dst->attributes, PRTE_JOB_DO_NOT_LAUNCH));

        CHECK("wire: num_apps round-trips", 1 == dst->num_apps);
        app2 = (prte_app_context_t *) pmix_pointer_array_get_item(dst->apps, 0);
        CHECK("wire: the app crossed", NULL != app2);
        if (NULL != app2) {
            CHECK("wire: app name round-trips",
                  NULL != app2->app && 0 == strcmp("/bin/hostname", app2->app));
            CHECK("wire: app num_procs round-trips", 2 == app2->num_procs);
            CHECK("wire: app argv round-trips",
                  2 == PMIx_Argv_count(app2->argv) && 0 == strcmp("-f", app2->argv[1]));
            CHECK("wire: app env round-trips", 1 == PMIx_Argv_count(app2->env));
            CHECK("wire: app cwd round-trips",
                  NULL != app2->cwd && 0 == strcmp("/home/user", app2->cwd));
            CHECK("wire: app attribute round-trips",
                  prte_get_attribute(&app2->attributes, PRTE_APP_PMIX_PREFIX,
                                     (void **) &sval, PMIX_STRING)
                      && NULL != sval && 0 == strcmp("/opt/prte", sval));
            free(sval);
            sval = NULL;
        }

        proc = (prte_proc_t *) pmix_pointer_array_get_item(dst->procs, 0);
        CHECK("wire: proc 0 crossed", NULL != proc);
        if (NULL != proc) {
            CHECK("wire: proc name round-trips",
                  PMIX_CHECK_NSPACE(proc->name.nspace, "wire.job") && 0 == proc->name.rank);
            CHECK("wire: proc parent round-trips", 1 == proc->parent);
            CHECK("wire: proc cpuset round-trips",
                  NULL != proc->cpuset && 0 == strcmp("0-3", proc->cpuset));
            CHECK("wire: proc state round-trips", PRTE_PROC_STATE_RUNNING == proc->state);
        }
        proc = (prte_proc_t *) pmix_pointer_array_get_item(dst->procs, 1);
        CHECK("wire: proc 1 crossed and has no cpuset",
              NULL != proc && NULL == proc->cpuset && 1 == proc->local_rank);
        /* Nothing of proc 1's identity or placement was on the wire - all of
         * it is rebuilt from the node map and the app's proc map. */
        CHECK("wire: proc 1 takes the job's nspace",
              NULL != proc && PMIX_CHECK_NSPACE(proc->name.nspace, "wire.job")
                  && 1 == proc->name.rank);
        CHECK("wire: proc 1's daemon is derived from the node map",
              NULL != proc && 1 == proc->parent);
        CHECK("wire: proc 1's app and app rank are derived",
              NULL != proc && 0 == proc->app_idx && 1 == proc->app_rank);
        CHECK("wire: proc 1's node rank still travels",
              NULL != proc && 1 == proc->node_rank);

        CHECK("wire: the map crossed", NULL != dst->map);
        if (NULL != dst->map) {
            CHECK("wire: map policies round-trip",
                  9 == dst->map->mapping && 4 == dst->map->ranking && 6 == dst->map->binding);
            CHECK("wire: map num_nodes round-trips", 1 == dst->map->num_nodes);
        }
        PMIX_RELEASE(dst);
    }

    /* a job with no map packs a flag instead, and unpacks with map == NULL */
    saved_map = src->map;
    PMIX_RETAIN(saved_map);
    PMIX_RELEASE(src->map);
    src->map = NULL;
    dst = NULL;
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    if (PRTE_SUCCESS == prte_job_pack(&buf, src, PRTE_JOB_PACK_ALL)) {
        rc = prte_job_unpack(&buf, &dst, NULL);
        CHECK("wire: a mapless job round-trips", PRTE_SUCCESS == rc && NULL != dst);
        if (NULL != dst) {
            CHECK("wire: ...and still has no map", NULL == dst->map);
            PMIX_RELEASE(dst);
        }
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* The launch path's shape: the same job with the cpusets left out for
     * the scatter.  Everything else has to arrive exactly as before, and
     * the mode has to say so - a decoder that guessed wrong here would
     * read the next proc's node rank as this one's cpuset. */
    PMIX_RETAIN(saved_map);
    src->map = saved_map;
    dst = NULL;
    mode = PRTE_JOB_PACK_ALL;
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    if (PRTE_SUCCESS == prte_job_pack(&buf, src, PRTE_JOB_PACK_NO_CPUSETS)) {
        rc = prte_job_unpack(&buf, &dst, &mode);
        CHECK("wire: a cpuset-less job round-trips", PRTE_SUCCESS == rc && NULL != dst);
        CHECK("wire: ...and says so", PRTE_JOB_PACK_NO_CPUSETS == mode);
        if (NULL != dst) {
            proc = (prte_proc_t *) pmix_pointer_array_get_item(dst->procs, 0);
            CHECK("wire: ...the bound proc arrives with no cpuset",
                  NULL != proc && NULL == proc->cpuset);
            CHECK("wire: ...and the fields after it are still intact",
                  NULL != proc && PRTE_PROC_STATE_RUNNING == proc->state
                      && 2 == dst->num_procs && 1 == dst->stdin_target
                      && PRTE_JOB_STATE_RUNNING == dst->state
                      && PMIX_CHECK_NSPACE(dst->launcher, "the.launcher"));
            PMIX_RELEASE(dst);
        }
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_RELEASE(saved_map);

    /* A proc the mapper left unranked sits on the node but not in the job's
     * rank-indexed procs array, so it has no proc record - yet the proc map
     * is built by walking the NODE.  Rendering its rank with a display
     * helper made it the word "INVALID", which the decoder's strtoul reads
     * as zero: rank 0 silently inherited its node, app and local rank.  The
     * rank travels numerically now, so the sentinel arrives above num_procs
     * and the decode refuses it. */
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, "wire.job", PMIX_RANK_INVALID);
    proc->app_idx = 0;
    proc->state = PRTE_PROC_STATE_RUNNING;
    pmix_pointer_array_add(wnode->procs, proc); // deliberately NOT in src->procs
    dst = NULL;
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    if (PRTE_SUCCESS == prte_job_pack(&buf, src, PRTE_JOB_PACK_ALL)) {
        rc = prte_job_unpack(&buf, &dst, NULL);
        CHECK("wire: an unranked proc in the map is refused, not read as rank 0",
              PRTE_SUCCESS != rc && NULL == dst);
        if (NULL != dst) {
            PMIX_RELEASE(dst);
        }
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    PMIX_RELEASE(src);
    reset_globals();
    return failures;
}

/* A job one of whose ranks has been recovered - taken off its node by
 * prte_state_base_recover_resources(), as a recoverable job's failed proc
 * is and as every proc of a node the DVM releases is - is still a job of
 * num_procs ranks, but its maps place one fewer.  The packer used to write a
 * per-proc record for every rank and the decoder to read one for every rank
 * of the job, failing NOT_FOUND on the rank the maps had not created: every
 * daemon that joined after such a loss failed its catch-up and exited.
 *
 * Layout: app 0 is ranks 0,1,2 and app 1 is ranks 3,4; node a holds 0,1,3
 * and node b holds 2,4.  Rank 1 is then recovered off node a.  The app and
 * local ranks that remain are positions counted over a set with a hole in
 * it, so the decoder cannot derive them: rank 2 is app rank 2 (not 1), and
 * rank 3 is local rank 2 on node a (not 1). */
static int test_pack_recovered_rank(void)
{
    int failures = 0;
    pmix_data_buffer_t buf;
    prte_node_t *na, *nb;
    prte_proc_t *dmn, *proc;
    prte_job_t *src, *dst = NULL;
    prte_app_context_t *app;
    prte_job_pack_mode_t mode;
    int rc, n, a;
    /* rank -> node (0 = a, 1 = b), app, app rank, local rank, node rank */
    const int where[5] = {0, 0, 1, 0, 1};
    const int appof[5] = {0, 0, 0, 1, 1};
    const int arank[5] = {0, 1, 2, 0, 1};
    const int lrank[5] = {0, 1, 0, 2, 1};
    const int nrank[5] = {3, 4, 0, 5, 1};

    reset_globals();

    src = make_job("gap.job");
    src->num_procs = 5;
    for (a = 0; a < 2; a++) {
        app = PMIX_NEW(prte_app_context_t);
        app->idx = a;
        app->app = strdup("/bin/true");
        app->num_procs = (0 == a) ? 3 : 2;
        app->first_rank = (0 == a) ? 0 : 3;
        PMIx_Argv_append_nosize(&app->argv, "true");
        pmix_pointer_array_set_item(src->apps, a, app);
    }
    src->num_apps = 2;

    na = make_node("gap.nodea");
    na->index = pmix_pointer_array_add(prte_node_pool, na);
    dmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dmn->name, "gap.dvm", 1);
    na->daemon = dmn;
    nb = make_node("gap.nodeb");
    nb->index = pmix_pointer_array_add(prte_node_pool, nb);
    dmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dmn->name, "gap.dvm", 2);
    nb->daemon = dmn;

    for (n = 0; n < 5; n++) {
        proc = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&proc->name, "gap.job", n);
        proc->parent = (0 == where[n]) ? 1 : 2;
        proc->app_idx = appof[n];
        proc->app_rank = arank[n];
        proc->local_rank = lrank[n];
        proc->node_rank = nrank[n];
        proc->state = PRTE_PROC_STATE_RUNNING;
        pmix_pointer_array_set_item(src->procs, n, proc);
        PMIX_RETAIN(proc);
        pmix_pointer_array_add((0 == where[n]) ? na->procs : nb->procs, proc);
    }
    src->map = PMIX_NEW(prte_job_map_t);
    PMIX_RETAIN(na);
    pmix_pointer_array_add(src->map->nodes, na);
    PMIX_RETAIN(nb);
    pmix_pointer_array_add(src->map->nodes, nb);
    src->map->num_nodes = 2;

    /* recover rank 1: off node a, but still a rank of the job */
    for (n = 0; n < na->procs->size; n++) {
        proc = (prte_proc_t *) pmix_pointer_array_get_item(na->procs, n);
        if (NULL != proc && 1 == proc->name.rank) {
            pmix_pointer_array_set_item(na->procs, n, NULL);
            PMIX_RELEASE(proc);
            break;
        }
    }

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = prte_job_pack(&buf, src, PRTE_JOB_PACK_NO_CPUSETS);
    CHECK("gap: a job with a recovered rank packs", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc) {
        rc = prte_job_unpack(&buf, &dst, &mode);
        CHECK("gap: ...and unpacks", PRTE_SUCCESS == rc && NULL != dst);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    if (NULL != dst) {
        CHECK("gap: the job keeps all of its ranks", 5 == dst->num_procs);
        CHECK("gap: the recovered rank has no proc",
              NULL == pmix_pointer_array_get_item(dst->procs, 1));
        for (n = 0; n < 5; n++) {
            if (1 == n) {
                continue;
            }
            proc = (prte_proc_t *) pmix_pointer_array_get_item(dst->procs, n);
            CHECK("gap: a placed rank crossed", NULL != proc);
            if (NULL == proc) {
                continue;
            }
            CHECK("gap: its daemon is the node's",
                  proc->parent == (pmix_rank_t) ((0 == where[n]) ? 1 : 2));
            CHECK("gap: its app is the one it was in", proc->app_idx == (prte_app_idx_t) appof[n]);
            CHECK("gap: its app rank is its own, not a position after the hole",
                  proc->app_rank == arank[n]);
            CHECK("gap: its local rank is its own, not a position after the hole",
                  proc->local_rank == (prte_local_rank_t) lrank[n]);
            CHECK("gap: its record is its own",
                  proc->node_rank == (prte_node_rank_t) nrank[n]
                      && PRTE_PROC_STATE_RUNNING == proc->state);
        }
        PMIX_RELEASE(dst);
    }

    PMIX_RELEASE(src);
    reset_globals();
    return failures;
}

static int test_node_pack_roundtrip(void)
{
    int failures = 0;
    pmix_data_buffer_t buf;
    prte_node_t *src, *dst = NULL;
    char *sval = NULL;
    int rc;

    src = make_node("wire-node");
    /* a value that needs BOTH bytes of the prte_node_rank_t: the field used
     * to be packed as a PMIX_PROC_RANK, which is four bytes wide */
    src->num_procs = 0xbeef;
    src->state = PRTE_NODE_STATE_UP;
    PRTE_FLAG_SET(src, PRTE_NODE_FLAG_OVERSUBSCRIBED);
    prte_set_attribute(&src->attributes, PRTE_NODE_SERIAL_NUMBER, PRTE_ATTR_GLOBAL,
                       "svc", PMIX_STRING);
    {
        int port = 4242;
        prte_set_attribute(&src->attributes, PRTE_NODE_PORT, PRTE_ATTR_LOCAL, &port, PMIX_INT);
    }

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = prte_node_pack(&buf, src);
    CHECK("wire: node packs", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc) {
        rc = prte_node_unpack(&buf, &dst);
        CHECK("wire: node unpacks", PRTE_SUCCESS == rc && NULL != dst);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    if (NULL != dst) {
        CHECK("wire: node name round-trips",
              NULL != dst->name && 0 == strcmp("wire-node", dst->name));
        CHECK("wire: node num_procs round-trips", 0xbeef == dst->num_procs);
        CHECK("wire: the node's proc array survived the unpack", NULL != dst->procs);
        CHECK("wire: node state round-trips", PRTE_NODE_STATE_UP == dst->state);
        CHECK("wire: the oversubscribed flag round-trips",
              PRTE_FLAG_TEST(dst, PRTE_NODE_FLAG_OVERSUBSCRIBED));
        CHECK("wire: a GLOBAL node attribute crosses",
              prte_get_attribute(&dst->attributes, PRTE_NODE_SERIAL_NUMBER, (void **) &sval,
                                 PMIX_STRING)
                  && NULL != sval && 0 == strcmp("svc", sval));
        free(sval);
        CHECK("wire: a LOCAL node attribute does not cross",
              !prte_get_attribute(&dst->attributes, PRTE_NODE_PORT, NULL, PMIX_INT));
        PMIX_RELEASE(dst);
    }

    PMIX_RELEASE(src);
    return failures;
}

/* ------------------------------------------------------------------ */
/* object lifetimes                                                   */
/* ------------------------------------------------------------------ */

static int test_object_lifetimes(void)
{
    int failures = 0;
    prte_node_t *node;
    prte_proc_t *proc, *daemon;

    reset_globals();

    /* A proc's node backpointer is BORROWED - retaining it would close a
     * cycle with node->procs / node->daemon and nothing would ever be freed.
     * The node clears the backpointer on the procs it knows about before it
     * goes away, so a proc that outlives its node is left pointing at NULL
     * rather than at freed memory. */
    node = make_node("lifetime-node");
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, "life.job", 0);
    proc->node = node;
    pmix_pointer_array_set_item(node->procs, 0, proc);
    PMIX_RETAIN(proc); /* our own reference, so the proc outlives the node */

    daemon = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&daemon->name, "prte-daemons", 1);
    daemon->node = node;
    node->daemon = daemon;

    PMIX_RELEASE(node);
    CHECK("lifetime: a surviving proc's node backpointer was cleared", NULL == proc->node);
    PMIX_RELEASE(proc);

    /* the launch-fence campaign objects zero their own pointer fields:
     * PMIX_NEW does not, and the destructor free()s them */
    {
        prte_shrink_campaign_t *sc = PMIX_NEW(prte_shrink_campaign_t);
        prte_grow_campaign_t *gc = PMIX_NEW(prte_grow_campaign_t);

        CHECK("lifetime: shrink campaign starts empty",
              NULL == sc->targets && NULL == sc->alloc_id && NULL == sc->req_id
                  && 0 == sc->ntargets && !sc->have_requester);
        CHECK("lifetime: grow campaign starts empty",
              NULL == gc->targets && NULL == gc->requesters
                  && 0 == gc->ntargets && 0 == gc->nrequesters);
        /* destructing an untouched campaign must not free garbage */
        PMIX_RELEASE(sc);
        PMIX_RELEASE(gc);
    }

    /* a fresh session starts with an invalid id and no owners */
    {
        prte_session_t *s = PMIX_NEW(prte_session_t);

        CHECK("lifetime: a fresh session has no index", -1 == s->index);
        CHECK("lifetime: a fresh session has the default inheritance",
              PRTE_INHERIT_DEFAULT_VALUE == s->inheritance);
        PMIX_RELEASE(s);
    }

    reset_globals();
    return failures;
}

/* The teardown ordering prte_finalize depends on.  A reservation holds a
 * COUNTED reference on each of its nodes while the global pool holds its own,
 * so releasing the reservation must hand back exactly one reference and leave
 * the node standing.  Getting this wrong is a double free at every DVM exit,
 * which is why it is pinned here rather than left to the swarm. */
static int test_session_teardown(void)
{
    int failures = 0;
    prte_session_t *sess;
    prte_node_t *n1, *n2;
    int i, live;

    reset_globals();

    n1 = make_node("res-01");
    n2 = make_node("res-02");
    n1->index = pmix_pointer_array_add(prte_node_pool, n1);
    n2->index = pmix_pointer_array_add(prte_node_pool, n2);

    sess = PMIX_NEW(prte_session_t);
    sess->session_id = 900;
    CHECK("teardown: session registered", PRTE_SUCCESS == prte_set_session_object(sess));

    /* this is what create_reservation does: retain, then hand to the session */
    PMIX_RETAIN(n1);
    pmix_pointer_array_add(sess->nodes, n1);
    n1->session = sess;
    PMIX_RETAIN(n2);
    pmix_pointer_array_add(sess->nodes, n2);
    n2->session = sess;
    CHECK("teardown: the nodes point back at their reservation",
          sess == n1->session && sess == n2->session);

    /* release the reservation - the pool still holds both nodes */
    pmix_pointer_array_set_item(prte_sessions, sess->index, NULL);
    PMIX_RELEASE(sess);

    live = 0;
    for (i = 0; i < prte_node_pool->size; i++) {
        if (NULL != pmix_pointer_array_get_item(prte_node_pool, i)) {
            live++;
        }
    }
    CHECK("teardown: releasing a reservation leaves its nodes in the pool", 2 == live);
    /* ...and the borrowed backpointer was cleared rather than left dangling */
    CHECK("teardown: the nodes' session backpointer was cleared",
          NULL == n1->session && NULL == n2->session);
    /* the nodes are still usable, which they would not be after a double free */
    CHECK("teardown: the surviving nodes are intact",
          NULL != n1->name && 0 == strcmp("res-01", n1->name)
              && NULL != n2->name && 0 == strcmp("res-02", n2->name));

    reset_globals();

    /* The default session is the other half of the ordering: its node array
     * IS prte_node_pool, so releasing it performs the pool teardown.  Model
     * that exactly as prte_init builds it. */
    {
        pmix_pointer_array_t *pool;
        prte_session_t *dflt;
        prte_node_t *nd;

        pool = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(pool, 8, INT_MAX, 8);
        nd = make_node("pool-01");
        nd->index = pmix_pointer_array_add(pool, nd);

        dflt = PMIX_NEW(prte_session_t);
        dflt->session_id = 0;   /* as prte_init() makes it */
        PMIX_RELEASE(dflt->nodes);
        dflt->nodes = pool;
        CHECK("teardown: the default session registered",
              PRTE_SUCCESS == prte_set_session_object(dflt));
        CHECK("teardown: the default session carries the pool", pool == dflt->nodes);

        /* Releasing it must take the pool and its nodes with it, and must not
         * trip over the substituted array.  There is nothing to inspect
         * afterwards - both the array and the node are gone - so the
         * assertion is that we reach the next statement at all: a double
         * free or a destructor run against the wrong parent class aborts
         * here instead. */
        pmix_pointer_array_set_item(prte_sessions, dflt->index, NULL);
        PMIX_RELEASE(dflt);
        CHECK("teardown: the default session took the node pool with it, intact",
              NULL == pmix_pointer_array_get_item(prte_sessions, 0));
    }

    reset_globals();
    return failures;
}

static int test_exit_status(void)
{
    int failures = 0;
    int saved = prte_exit_status;

    PRTE_RESET_EXIT_STATUS();
    CHECK("exit: reset clears the status", 0 == prte_exit_status);

    /* the first non-zero status wins: subsequent processes are killed as a
     * consequence of the first failure, and reporting their status instead
     * would hide the cause */
    PRTE_UPDATE_EXIT_STATUS(17);
    CHECK("exit: the first failure is recorded", 17 == prte_exit_status);
    PRTE_UPDATE_EXIT_STATUS(9);
    CHECK("exit: a later failure does not overwrite it", 17 == prte_exit_status);
    PRTE_UPDATE_EXIT_STATUS(0);
    CHECK("exit: a success does not clear it", 17 == prte_exit_status);
    PRTE_RESET_EXIT_STATUS();
    CHECK("exit: reset clears it again", 0 == prte_exit_status);
    /* ...and a zero into a zero stays zero */
    PRTE_UPDATE_EXIT_STATUS(0);
    CHECK("exit: zero over zero is zero", 0 == prte_exit_status);

    prte_exit_status = saved;
    return failures;
}

/* ------------------------------------------------------------------ */
/* data server                                                        */
/* ------------------------------------------------------------------ */

static int test_data_server_objects(void)
{
    int failures = 0;
    prte_data_object_t *obj;
    prte_data_req_t *req;

    /* PMIX_NEW does not zero what it allocates, so anything the access
     * checks read has to be set by the constructor.  proxy on both objects
     * is exactly that: it is what PMIX_RANGE_LOCAL compares. */
    obj = PMIX_NEW(prte_data_object_t);
    CHECK("ds: a new data object has an initialized proxy",
          PMIX_RANK_UNDEF == obj->proxy.rank && 0 == strlen(obj->proxy.nspace));
    CHECK("ds: a new data object has an initialized owner",
          PMIX_RANK_UNDEF == obj->owner.rank && 0 == strlen(obj->owner.nspace));
    CHECK("ds: a new data object defaults to session range",
          PMIX_RANGE_SESSION == obj->range);
    /* PMIx adds no persistence of its own before handing a publish to the
     * host, so the constructor's value is the one that governs.  It is
     * deliberately NOT the Standard's default of PMIX_PERSIST_APP: APP
     * means the publishing process's APPLICATION, and an MPMD job's
     * applications need not end together, so applying that literally would
     * shorten the retention every unmarked publish has been getting.
     * NSPACE is that same lifetime, said out loud. */
    CHECK("ds: a new data object defaults to nspace persistence",
          PMIX_PERSIST_NSPACE == obj->persistence);
    CHECK("ds: a new data object has no uid", UINT32_MAX == obj->uid);
    /* neither of the two lifetimes a proc name cannot express is known
     * until a publisher is resolved against its own job */
    CHECK("ds: a new data object has no application", UINT32_MAX == obj->app_idx);
    CHECK("ds: a new data object has no session", UINT32_MAX == obj->session_id);
    /* the retention timeout reads this, and PMIX_NEW does not zero what it
     * hands back - an unstamped item would be arbitrarily old or arbitrarily
     * young depending on the heap */
    CHECK("ds: a new data object has a stamped access time", 0 != obj->last_access);
    PMIX_RELEASE(obj);

    req = PMIX_NEW(prte_data_req_t);
    CHECK("ds: a new request has an initialized proxy",
          PMIX_RANK_UNDEF == req->proxy.rank && 0 == strlen(req->proxy.nspace));
    CHECK("ds: a new request has an initialized requestor",
          PMIX_RANK_UNDEF == req->requestor.rank && 0 == strlen(req->requestor.nspace));
    CHECK("ds: a new request has no keys", NULL == req->keys);
    /* the destructor free()s keys - it must not free garbage */
    PMIX_RELEASE(req);

    return failures;
}

/* prte_ds_collect() is what decides whether a PMIX_WAIT lookup can be
 * answered, and it has to be able to ask without taking anything.  A parked
 * request gets one reply - the daemon frees its room on the first - so a
 * FIRST_READ value consumed by a request that goes on waiting is a value
 * nobody ever receives.  That is exactly what the lookup path used to do:
 * take what it could find, drop it, and park for the rest. */
/* the store is normally built by prte_data_server_init(), which also
 * registers RML receives these tests have no RML for */
static void ds_store_open(void)
{
    PMIX_CONSTRUCT(&prte_data_store.store, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_data_store.store, 1, INT_MAX, 1);
    PMIX_CONSTRUCT(&prte_data_store.pending, pmix_list_t);
    PMIX_CONSTRUCT(&prte_data_store.usage, pmix_list_t);
    PMIX_CONSTRUCT(&prte_data_store.waiting, pmix_hash_table_t);
    pmix_hash_table_init(&prte_data_store.waiting, 128);
}

static void ds_store_close(void)
{
    PMIX_DESTRUCT(&prte_data_store.store);
    PMIX_LIST_DESTRUCT(&prte_data_store.pending);
    PMIX_LIST_DESTRUCT(&prte_data_store.usage);
    /* every test takes what it parked back off, so nothing is counted */
    PMIX_DESTRUCT(&prte_data_store.waiting);
}

static prte_data_object_t *ds_store_item(const char *key, const char *val,
                                         uint32_t uid, pmix_persistence_t persist)
{
    prte_data_object_t *data = PMIX_NEW(prte_data_object_t);
    prte_info_item_t *item = PMIX_NEW(prte_info_item_t);

    PMIX_LOAD_PROCID(&data->owner, "publisher.job", 0);
    data->uid = uid;
    data->gid = 20;
    data->persistence = persist;
    PMIX_INFO_LOAD(&item->info, key, val, PMIX_STRING);
    pmix_list_append(&data->info, &item->super);
    prte_ds_charge(data);
    data->index = pmix_pointer_array_add(&prte_data_store.store, data);
    return data;
}

static int test_data_server_collect(void)
{
    int failures = 0;
    prte_data_object_t *once, *kept, *theirs;
    prte_data_req_t rq;
    pmix_list_t answers;
    prte_ds_info_t *rinfo;
    bool denied;
    int k;
    char *ac[] = {"prte.test.once", "prte.test.absent", NULL};
    char *ab[] = {"prte.test.once", "prte.test.kept", NULL};
    char *a[] = {"prte.test.once", NULL};
    char *theirkey[] = {"prte.test.theirs", NULL};

    ds_store_open();

    once = ds_store_item("prte.test.once", "first-read", 500, PMIX_PERSIST_FIRST_READ);
    kept = ds_store_item("prte.test.kept", "indefinite", 500, PMIX_PERSIST_INDEF);
    theirs = ds_store_item("prte.test.theirs", "private", 600, PMIX_PERSIST_INDEF);

    PMIX_CONSTRUCT(&rq, prte_data_req_t);
    PMIX_LOAD_PROCID(&rq.requestor, "reader.job", 0);
    rq.uid = 500;
    rq.gid = 20;

    /* counting: one of two found, and nothing taken */
    CHECK("collect: counting finds what is there",
          1 == prte_ds_collect(&rq, ac, NULL, NULL));
    CHECK("collect: counting leaves a FIRST_READ item in the store",
          once == pmix_pointer_array_get_item(&prte_data_store.store, once->index));
    CHECK("collect: counting leaves a FIRST_READ value in its item",
          1 == pmix_list_get_size(&once->info));
    CHECK("collect: counting again gives the same answer",
          2 == prte_ds_collect(&rq, ab, NULL, NULL));

    /* collecting: both values come back, and the FIRST_READ one is gone */
    PMIX_CONSTRUCT(&answers, pmix_list_t);
    k = once->index;
    CHECK("collect: collecting returns every key found",
          2 == prte_ds_collect(&rq, ab, &answers, NULL));
    CHECK("collect: one answer per key", 2 == pmix_list_get_size(&answers));
    rinfo = (prte_ds_info_t *) pmix_list_get_first(&answers);
    CHECK("collect: the answer carries the value",
          PMIX_STRING == rinfo->info.value.type &&
          0 == strcmp("first-read", rinfo->info.value.data.string));
    CHECK("collect: the answer names the publisher",
          PMIX_CHECK_NSPACE("publisher.job", rinfo->source.nspace));
    CHECK("collect: an emptied FIRST_READ item leaves the store",
          NULL == pmix_pointer_array_get_item(&prte_data_store.store, k));
    CHECK("collect: an INDEF item stays",
          kept == pmix_pointer_array_get_item(&prte_data_store.store, kept->index));
    PMIX_LIST_DESTRUCT(&answers);

    PMIX_CONSTRUCT(&answers, pmix_list_t);
    CHECK("collect: a consumed FIRST_READ value is not found again",
          0 == prte_ds_collect(&rq, a, &answers, NULL));
    PMIX_LIST_DESTRUCT(&answers);

    /* another user's item holding the key is a refusal, not an absence */
    denied = false;
    CHECK("collect: another user's private item is not returned",
          0 == prte_ds_collect(&rq, theirkey, NULL, &denied));
    CHECK("collect: ...and is reported as denied", denied);

    PMIX_DESTRUCT(&rq);
    prte_ds_drop(kept);
    prte_ds_drop(theirs);
    CHECK("collect: dropping every item uncharges every uid",
          0 == pmix_list_get_size(&prte_data_store.usage));
    ds_store_close();

    return failures;
}

/* A range or a persistence arrives in the client's own directive array,
 * typed however the client typed it.  Reading the union member regardless
 * turned an int-typed PMIX_RANGE_NAMESPACE into PMIX_RANGE_UNDEF on a
 * big-endian host - data meant for one namespace, open to everyone - and a
 * test on a little-endian one can only show that the conversions are made
 * and the unreadable ones refused. */
static int test_data_server_named_uint8(void)
{
    int failures = 0;
    pmix_value_t val;
    uint8_t u8;
    pmix_data_range_t range = PMIX_RANGE_NAMESPACE;
    int ival;

    u8 = 0xff;
    PMIX_VALUE_LOAD(&val, &range, PMIX_DATA_RANGE);
    CHECK("named uint8: the named type is read",
          PMIX_SUCCESS == prte_ds_get_named_uint8(&val, PMIX_DATA_RANGE, &u8) &&
          PMIX_RANGE_NAMESPACE == u8);

    u8 = 0xff;
    ival = PMIX_RANGE_LOCAL;
    PMIX_VALUE_LOAD(&val, &ival, PMIX_INT);
    CHECK("named uint8: a plain int is converted",
          PMIX_SUCCESS == prte_ds_get_named_uint8(&val, PMIX_DATA_RANGE, &u8) &&
          PMIX_RANGE_LOCAL == u8);

    ival = 300;
    PMIX_VALUE_LOAD(&val, &ival, PMIX_INT);
    CHECK("named uint8: an int too wide for the type is refused",
          PMIX_SUCCESS != prte_ds_get_named_uint8(&val, PMIX_DATA_RANGE, &u8));

    PMIX_VALUE_LOAD(&val, "namespace", PMIX_STRING);
    CHECK("named uint8: a string is refused",
          PMIX_SUCCESS != prte_ds_get_named_uint8(&val, PMIX_DATA_RANGE, &u8));
    PMIX_VALUE_DESTRUCT(&val);

    return failures;
}

/* What counts as a duplicate.  The access check keeps two users'
 * identically-keyed items apart, but it is the wrong test for a publisher's
 * own item: a publisher may leave itself off its own accessor list, and
 * the collision test used to ask whether it could READ its item - so a
 * second publish of the key was stored beside the first. */
static int test_data_server_same_range(void)
{
    int failures = 0;
    prte_data_object_t *data;
    prte_data_req_t *rq;

    data = PMIX_NEW(prte_data_object_t);
    PMIX_LOAD_PROCID(&data->owner, "publisher.job", 0);
    data->uid = 500;
    data->gid = 20;
    data->range = PMIX_RANGE_SESSION;

    rq = PMIX_NEW(prte_data_req_t);
    PMIX_LOAD_PROCID(&rq->requestor, "publisher.job", 0);
    rq->uid = 500;
    rq->gid = 20;
    rq->range = PMIX_RANGE_SESSION;

    CHECK("same range: the publisher's own item collides",
          prte_data_server_same_range(rq, data, PMIX_RANGE_SESSION));
    CHECK("same range: a different range word does not",
          !prte_data_server_same_range(rq, data, PMIX_RANGE_GLOBAL));

    /* the publisher named only somebody else as a reader */
    data->auids = (uint32_t *) malloc(sizeof(uint32_t));
    data->auids[0] = 501;
    data->nauids = 1;
    CHECK("same range: an owned item the owner may not read still collides",
          prte_data_server_same_range(rq, data, PMIX_RANGE_SESSION));

    /* another user's item: the access check decides */
    rq->uid = 502;
    CHECK("same range: another user's item this publisher cannot read does not collide",
          !prte_data_server_same_range(rq, data, PMIX_RANGE_SESSION));
    rq->uid = 501;
    CHECK("same range: another user's item this publisher can read collides",
          prte_data_server_same_range(rq, data, PMIX_RANGE_SESSION));

    /* a namespace range is a set of processes, not a word */
    rq->uid = 500;
    data->range = PMIX_RANGE_NAMESPACE;
    rq->range = PMIX_RANGE_NAMESPACE;
    PMIX_LOAD_PROCID(&rq->requestor, "later.job", 0);
    CHECK("same range: NAMESPACE from another namespace is a different set",
          !prte_data_server_same_range(rq, data, PMIX_RANGE_NAMESPACE));

    PMIX_RELEASE(rq);
    PMIX_RELEASE(data);
    return failures;
}

/* The per-uid cap.  Two things it has got wrong: evicting the one item a
 * user holds releases that user's usage record, and prte_ds_make_room() went
 * on reading the record it had in hand; and every value that was not a
 * string or a byte object was charged the size of the union, so a
 * PMIX_DATA_ARRAY of any length cost the price of an integer. */
static int test_data_server_cap(void)
{
    int failures = 0;
    prte_data_object_t *old, *fresh, *arr;
    prte_info_item_t *item;
    pmix_data_array_t *darray;
    size_t saved = prte_data_store.max_size;

    ds_store_open();

    old = ds_store_item("prte.test.cap.old", "the first of this user's items", 700,
                        PMIX_PERSIST_INDEF);
    old->last_access -= 10;

    /* a cap that holds either item but not both */
    fresh = PMIX_NEW(prte_data_object_t);
    PMIX_LOAD_PROCID(&fresh->owner, "publisher.job", 0);
    fresh->uid = 700;
    fresh->gid = 20;
    item = PMIX_NEW(prte_info_item_t);
    PMIX_INFO_LOAD(&item->info, "prte.test.cap.new", "the item that needs the room", PMIX_STRING);
    pmix_list_append(&fresh->info, &item->super);
    /* charging is the only way to measure it; then take the charge back
     * off, since a publish is charged only once there is room for it */
    prte_ds_charge(fresh);
    prte_data_store.max_size = old->nbytes + fresh->nbytes - 1;
    ((prte_ds_usage_t *) pmix_list_get_first(&prte_data_store.usage))->bytes -= fresh->nbytes;
    fresh->nbytes = 0;

    /* one that could never be stored is to displace nothing */
    prte_data_store.max_size = 8;
    CHECK("cap: an item over the whole limit cannot fit", !prte_ds_could_fit(fresh));
    CHECK("cap: ...so no room is made for it", !prte_ds_make_room(fresh));
    CHECK("cap: ...and what was stored still is",
          old == pmix_pointer_array_get_item(&prte_data_store.store, 0));
    prte_data_store.max_size = 0;
    CHECK("cap: with no limit anything fits", prte_ds_could_fit(fresh));
    prte_data_store.max_size = old->nbytes + 1024;
    CHECK("cap: an item within the limit fits", prte_ds_could_fit(fresh));
    prte_data_store.max_size = saved;
    prte_ds_charge(fresh);
    prte_data_store.max_size = old->nbytes + fresh->nbytes - 1;
    ((prte_ds_usage_t *) pmix_list_get_first(&prte_data_store.usage))->bytes -= fresh->nbytes;
    fresh->nbytes = 0;

    CHECK("cap: room is made by evicting the user's only item",
          prte_ds_make_room(fresh));
    CHECK("cap: ...which has left the store",
          NULL == pmix_pointer_array_get_item(&prte_data_store.store, 0));
    CHECK("cap: ...and taken the user's usage record with it",
          0 == pmix_list_get_size(&prte_data_store.usage));
    prte_ds_charge(fresh);
    fresh->index = pmix_pointer_array_add(&prte_data_store.store, fresh);
    CHECK("cap: the new item is charged afresh",
          1 == pmix_list_get_size(&prte_data_store.usage) &&
          fresh->nbytes == ((prte_ds_usage_t *) pmix_list_get_first(&prte_data_store.usage))->bytes);
    prte_ds_drop(fresh);
    prte_data_store.max_size = saved;

    /* a data array is charged for what it holds */
    arr = PMIX_NEW(prte_data_object_t);
    arr->uid = 701;
    item = PMIX_NEW(prte_info_item_t);
    PMIX_DATA_ARRAY_CREATE(darray, 65536, PMIX_UINT8);
    memset(darray->array, 0xa5, 65536);
    PMIX_INFO_LOAD(&item->info, "prte.test.cap.array", darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(darray);
    pmix_list_append(&arr->info, &item->super);
    prte_ds_charge(arr);
    CHECK("cap: a data array is charged for its contents", 65536 < arr->nbytes);
    prte_ds_drop(arr);

    ds_store_close();
    return failures;
}

/* A lookup parked by a process that has ended must go when the process
 * does - or a later publish hands a FIRST_READ value to nobody.  The state
 * machine purges by direct call, and only the message form used to drop
 * parked requests; and the message form accepted a target naming "anybody",
 * which is what a relayed SESSION purge carried. */
static prte_data_req_t *ds_park(const char *nspace, pmix_rank_t rank)
{
    prte_data_req_t *req = PMIX_NEW(prte_data_req_t);

    PMIX_LOAD_PROCID(&req->requestor, nspace, rank);
    /* a daemon these tests have no RML for, so the reply is refused */
    PMIX_LOAD_PROCID(&req->proxy, "prte-daemons", 1);
    req->room_number = 7;
    PMIx_Argv_append_nosize(&req->keys, "prte.test.purge.key");
    pmix_list_append(&prte_data_store.pending, &req->super);
    return req;
}

static bool ds_parked(prte_data_req_t *req)
{
    prte_data_req_t *r;

    PMIX_LIST_FOREACH(r, &prte_data_store.pending, prte_data_req_t) {
        if (r == req) {
            return true;
        }
    }
    return false;
}

static void ds_purge_msg(const char *nspace, pmix_rank_t rank,
                         pmix_info_t *info, size_t ninfo)
{
    pmix_data_buffer_t buf, *answer;
    pmix_proc_t target, sender;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_LOAD_PROCID(&target, nspace, rank);
    PMIx_Data_pack(NULL, &buf, &target, 1, PMIX_PROC);
    PMIx_Data_pack(NULL, &buf, &ninfo, 1, PMIX_SIZE);
    if (0 < ninfo) {
        PMIx_Data_pack(NULL, &buf, info, (int32_t) ninfo, PMIX_INFO);
    }
    PMIX_DATA_BUFFER_CREATE(answer);
    PMIX_LOAD_PROCID(&sender, "prte-daemons", 1);
    /* disposes of "answer" whatever happens */
    prte_ds_purge(&sender, &buf, answer);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

static bool ds_stored(prte_data_object_t *data, int index);

static int test_data_server_purge_parked(void)
{
    int failures = 0;
    prte_data_req_t *a, *b, *c;
    prte_data_object_t *data;
    pmix_proc_t t;
    pmix_info_t info[2];
    pmix_persistence_t persist;
    uint32_t sid = 1;
    int ival;

    ds_store_open();
    a = ds_park("purge.job1", 3);
    b = ds_park("purge.job1", 4);
    c = ds_park("purge.job2", 0);

    prte_data_server_purge_local(&a->requestor, PMIX_PERSIST_PROC, UINT32_MAX);
    CHECK("purge: PROC drops the ended process's parked lookup", !ds_parked(a));
    CHECK("purge: PROC leaves its namespace-mate's", ds_parked(b));
    CHECK("purge: PROC leaves another job's", ds_parked(c));

    /* an application's target is its whole namespace, and a request does
     * not say which application parked it */
    PMIX_LOAD_PROCID(&t, "purge.job1", PMIX_RANK_WILDCARD);
    prte_data_server_purge_local(&t, PMIX_PERSIST_APP, 0);
    CHECK("purge: APP cancels no lookup", ds_parked(b));
    PMIX_LOAD_PROCID(&t, NULL, PMIX_RANK_WILDCARD);
    prte_data_server_purge_local(&t, PMIX_PERSIST_SESSION, 1);
    CHECK("purge: SESSION cancels no lookup", ds_parked(b) && ds_parked(c));
    PMIX_LOAD_PROCID(&t, "purge.job1", PMIX_RANK_WILDCARD);
    prte_data_server_purge_local(&t, PMIX_PERSIST_NSPACE, UINT32_MAX);
    CHECK("purge: NSPACE drops the namespace's parked lookups", !ds_parked(b));
    CHECK("purge: NSPACE leaves another job's", ds_parked(c));

    /* the message form: a session purge naming "anybody" is refused, and
     * takes neither this DVM's session data nor anybody's parked lookup */
    data = ds_store_item("prte.test.purge.session", "v", 501, PMIX_PERSIST_SESSION);
    data->session_id = 1;
    persist = PMIX_PERSIST_SESSION;
    PMIX_INFO_LOAD(&info[0], PMIX_PERSISTENCE, &persist, PMIX_PERSIST);
    PMIX_INFO_LOAD(&info[1], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    ds_purge_msg("", PMIX_RANK_WILDCARD, info, 2);
    CHECK("purge: a message naming anybody takes no data",
          data == pmix_pointer_array_get_item(&prte_data_store.store, data->index));
    CHECK("purge: a message naming anybody cancels no lookup", ds_parked(c));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    prte_ds_drop(data);

    /* a horizon that cannot be read is refused rather than guessed at */
    PMIX_INFO_LOAD(&info[0], PMIX_PERSISTENCE, "proc", PMIX_STRING);
    ds_purge_msg("purge.job2", 0, info, 1);
    PMIX_INFO_DESTRUCT(&info[0]);
    CHECK("purge: an unreadable horizon is refused", ds_parked(c));

    /* ...and one given as a plain integer is read as the lifetime it holds */
    ival = PMIX_PERSIST_PROC;
    PMIX_INFO_LOAD(&info[0], PMIX_PERSISTENCE, &ival, PMIX_INT);
    ds_purge_msg("purge.job2", 0, info, 1);
    PMIX_INFO_DESTRUCT(&info[0]);
    CHECK("purge: an int-typed PROC horizon drops the parked lookup", !ds_parked(c));

    /* A purge a user asks for - PMIx_Unpublish naming no keys - takes only
     * what that user owns, however the process it names is spelled: the
     * PMIx server names the requester's user on every request, and that is
     * the user the purge is held to.  Its own parked lookups go with it,
     * nobody else's. */
    {
        prte_data_object_t *mine, *theirs;
        prte_data_req_t *pm, *pt;
        int imine, itheirs;
        uint32_t me = 501, them = 502, grp = 20;

        mine = ds_store_item("prte.test.purge.mine", "v", me, PMIX_PERSIST_NSPACE);
        PMIX_LOAD_PROCID(&mine->owner, "purge.shared", 0);
        theirs = ds_store_item("prte.test.purge.theirs", "v", them, PMIX_PERSIST_NSPACE);
        PMIX_LOAD_PROCID(&theirs->owner, "purge.shared", 0);
        imine = mine->index;
        itheirs = theirs->index;
        pm = ds_park("purge.shared", 0);
        pm->uid = me;
        pt = ds_park("purge.shared", 0);
        pt->uid = them;

        persist = PMIX_PERSIST_NSPACE;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &me, PMIX_UINT32);
        PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &grp, PMIX_UINT32);
        {
            pmix_info_t uinfo[3];

            PMIX_INFO_XFER(&uinfo[0], &info[0]);
            PMIX_INFO_XFER(&uinfo[1], &info[1]);
            PMIX_INFO_LOAD(&uinfo[2], PMIX_PERSISTENCE, &persist, PMIX_PERSIST);
            ds_purge_msg("purge.shared", PMIX_RANK_WILDCARD, uinfo, 3);
            PMIX_INFO_DESTRUCT(&uinfo[0]);
            PMIX_INFO_DESTRUCT(&uinfo[1]);
            PMIX_INFO_DESTRUCT(&uinfo[2]);
        }
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_DESTRUCT(&info[1]);
        CHECK("purge: a user's purge takes its own item", !ds_stored(mine, imine));
        CHECK("purge: ...and leaves another user's", ds_stored(theirs, itheirs));
        CHECK("purge: a user's purge drops its own parked lookup", !ds_parked(pm));
        CHECK("purge: ...and leaves another user's", ds_parked(pt));

        /* the DVM's own user may take what any user published */
        me = (uint32_t) prte_process_info.euid;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &me, PMIX_UINT32);
        PMIX_INFO_LOAD(&info[1], PMIX_PERSISTENCE, &persist, PMIX_PERSIST);
        ds_purge_msg("purge.shared", PMIX_RANK_WILDCARD, info, 2);
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_DESTRUCT(&info[1]);
        CHECK("purge: the DVM's own user takes another user's item", !ds_stored(theirs, itheirs));
        CHECK("purge: ...and its parked lookup", !ds_parked(pt));
    }

    /* A relay's lookup is for the process it names, which need be no
     * process that ever ends here - so it goes with the relay too */
    {
        prte_data_req_t *rl;

        rl = ds_park("claimed.job", 0);
        PMIX_LOAD_PROCID(&rl->caller, "relay.tool", 0);
        PMIX_LOAD_PROCID(&t, "relay.tool", 0);
        prte_data_server_purge_local(&t, PMIX_PERSIST_PROC, UINT32_MAX);
        CHECK("purge: a relay's parked lookup goes with the relay", !ds_parked(rl));
    }

    ds_store_close();
    return failures;
}

/* A waiting lookup sent by tool "caller" as user "uid", for process
 * "behalf" - a relay reissuing its own client's lookup */
static pmix_status_t ds_relay_wait_lookup(const char *caller, const char *behalf, uint32_t uid)
{
    pmix_data_buffer_t buf, *answer;
    pmix_proc_t requestor, sender, who;
    size_t n = 1;
    char *key = "prte.test.never.published";
    pmix_info_t info[3];
    bool wait = true;
    pmix_status_t rc;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_LOAD_PROCID(&requestor, caller, 0);
    PMIX_LOAD_PROCID(&who, behalf, 0);
    PMIx_Data_pack(NULL, &buf, &requestor, 1, PMIX_PROC);
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, &buf, &key, 1, PMIX_STRING);
    PMIX_INFO_LOAD(&info[0], PMIX_WAIT, &wait, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_REQUESTOR, &who, PMIX_PROC);
    PMIX_INFO_LOAD(&info[2], PMIX_USERID, &uid, PMIX_UINT32);
    n = 3;
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, &buf, info, 3, PMIX_INFO);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    PMIX_LOAD_PROCID(&sender, "prte-daemons", 1);
    PMIX_DATA_BUFFER_CREATE(answer);
    rc = prte_ds_lookup(&sender, 0, &buf, answer);
    if (PMIX_SUCCESS != rc) {
        PMIX_DATA_BUFFER_RELEASE(answer);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    return rc;
}

/* The cap on parked lookups counts the process that sent them, not the
 * requestor each names: a relay names whom it likes. The exception is a
 * relay that may act for any user - root or the DVM's own - which reissues
 * a whole DVM's lookups, and whose are counted as the processes they are
 * for. */
static int test_data_server_park_cap(void)
{
    int failures = 0;
    int saved = prte_data_store.max_waiting;
    uint32_t mine = (uint32_t) prte_process_info.euid;
    uint32_t other = (0 == mine) ? 4242 : mine + 1;
    prte_job_t *toolj;
    prte_data_req_t *req;
    bool ok;
    int i;
    char ns[32];

    reset_globals();
    toolj = make_job("relay.tool");
    PRTE_FLAG_SET(toolj, PRTE_JOB_FLAG_TOOL);
    CHECK("park-cap: tool job registered", PRTE_SUCCESS == prte_set_job_data_object(toolj));
    ds_store_open();
    prte_data_store.max_waiting = 2;

    ok = true;
    for (i = 0; i < 2; i++) {
        snprintf(ns, sizeof(ns), "claimed.job%d", i);
        ok = ok && (PMIX_SUCCESS == ds_relay_wait_lookup("relay.tool", ns, other));
    }
    CHECK("park-cap: a caller's lookups are parked up to the cap", ok);
    fprintf(stdout, "-- the next case refuses a lookup; the message it prints is expected --\n");
    CHECK("park-cap: ...whatever requestors they name",
          PMIX_ERR_OUT_OF_RESOURCE == ds_relay_wait_lookup("relay.tool", "claimed.job2", other));
    while (NULL != (req = (prte_data_req_t *) pmix_list_get_first(&prte_data_store.pending)) &&
           (pmix_list_item_t *) req != pmix_list_get_end(&prte_data_store.pending)) {
        prte_ds_unpark(req);
        PMIX_RELEASE(req);
    }

    ok = true;
    for (i = 0; i < 4; i++) {
        snprintf(ns, sizeof(ns), "far.job%d", i);
        ok = ok && (PMIX_SUCCESS == ds_relay_wait_lookup("relay.tool", ns, mine));
    }
    CHECK("park-cap: the DVM's own relay is counted per process it relays for", ok);
    CHECK("park-cap: ...and each of those still has the cap",
          PMIX_SUCCESS == ds_relay_wait_lookup("relay.tool", "far.job0", mine) &&
              PMIX_ERR_OUT_OF_RESOURCE == ds_relay_wait_lookup("relay.tool", "far.job0", mine));
    while (NULL != (req = (prte_data_req_t *) pmix_list_get_first(&prte_data_store.pending)) &&
           (pmix_list_item_t *) req != pmix_list_get_end(&prte_data_store.pending)) {
        prte_ds_unpark(req);
        PMIX_RELEASE(req);
    }

    prte_data_store.max_waiting = saved;
    ds_store_close();
    reset_globals();
    if (0 == failures) {
        fprintf(stderr, "test_data_server_park_cap: PASS\n");
    }
    return failures;
}

/* An unpublish reaches its owner's items - but on a range narrower than a
 * user, only the owner's items in the requestor's own set.  Two jobs of one
 * user may each publish a NAMESPACE-range key of the same name, and one of
 * them unpublishing it used to take both. */
static prte_data_object_t *ds_unpub_item(const char *nspace, pmix_data_range_t range)
{
    prte_data_object_t *data = ds_store_item("prte.test.unpub", "v", 601,
                                             PMIX_PERSIST_INDEF);

    PMIX_LOAD_PROCID(&data->owner, nspace, 0);
    PMIX_LOAD_PROCID(&data->proxy, "prte-daemons", 1);
    data->gid = 20;
    data->range = range;
    return data;
}

static bool ds_stored(prte_data_object_t *data, int index)
{
    return (data == pmix_pointer_array_get_item(&prte_data_store.store, index));
}

static void ds_unpub_msg(const char *nspace, pmix_rank_t rank)
{
    pmix_data_buffer_t buf, *answer;
    pmix_proc_t requestor, sender;
    pmix_info_t info[2];
    size_t n = 1;
    uint32_t uid = 601, gid = 20;
    char *key = "prte.test.unpub";

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_LOAD_PROCID(&requestor, nspace, rank);
    PMIx_Data_pack(NULL, &buf, &requestor, 1, PMIX_PROC);
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, &buf, &key, 1, PMIX_STRING);
    n = 2;
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &gid, PMIX_UINT32);
    PMIx_Data_pack(NULL, &buf, info, 2, PMIX_INFO);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_DATA_BUFFER_CREATE(answer);
    PMIX_LOAD_PROCID(&sender, "prte-daemons", 1);
    /* returns having disposed of "answer": the reply is refused, since
     * these tests have no RML */
    (void) prte_ds_unpublish(&sender, &buf, answer);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

/* A v5.0 DVM is single-user, so it keeps no access lists: a publish asking
 * for one - in PMIX_ACCESS_PERMISSIONS, or as a bare PMIX_ACCESS_USERIDS or
 * PMIX_ACCESS_GRPIDS - is refused whole, and nothing of it is stored */
static int ds_publish_with(const char *key, const pmix_info_t *access)
{
    pmix_data_buffer_t buf, *answer;
    pmix_proc_t publisher, sender;
    pmix_info_t info[4];
    size_t n = 4;
    uint32_t uid = (uint32_t) prte_process_info.euid, gid = (uint32_t) prte_process_info.egid;
    int rc;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_LOAD_PROCID(&publisher, "publisher.job", 0);
    PMIx_Data_pack(NULL, &buf, &publisher, 1, PMIX_PROC);
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIX_INFO_LOAD(&info[0], key, "v", PMIX_STRING);
    PMIX_INFO_XFER(&info[1], (pmix_info_t *) access);
    PMIX_INFO_LOAD(&info[2], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_GRPID, &gid, PMIX_UINT32);
    PMIx_Data_pack(NULL, &buf, info, 4, PMIX_INFO);
    for (n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    PMIX_DATA_BUFFER_CREATE(answer);
    PMIX_LOAD_PROCID(&sender, "prte-daemons", 1);
    /* a publish that succeeds disposes of "answer" - these tests have no
     * RML to send it with - and one that fails hands it back */
    rc = prte_ds_publish(&sender, &buf, answer);
    if (PMIX_SUCCESS != rc) {
        PMIX_DATA_BUFFER_RELEASE(answer);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    return rc;
}

static bool ds_store_empty(void)
{
    int i;

    for (i = 0; i < prte_data_store.store.size; i++) {
        if (NULL != pmix_pointer_array_get_item(&prte_data_store.store, i)) {
            return false;
        }
    }
    return true;
}

static int test_data_server_access_refused(void)
{
    int failures = 0;
    pmix_info_t access, perms[1];
    pmix_data_array_t *ids, da;
    uint32_t other = (uint32_t) prte_process_info.euid + 1;
    pmix_data_range_t range = PMIX_RANGE_SESSION;

    reset_globals();
    ds_store_open();
    PMIX_DATA_ARRAY_CREATE(ids, 1, PMIX_UINT32);
    ((uint32_t *) ids->array)[0] = other;

    /* the same publish naming only a range is stored - so a refusal below
     * is the access list's, not the harness's */
    PMIX_INFO_LOAD(&access, PMIX_RANGE, &range, PMIX_DATA_RANGE);
    CHECK("access: a publish naming no access list is stored",
          PMIX_SUCCESS == ds_publish_with("prte.test.acc.none", &access) && !ds_store_empty());
    PMIX_INFO_DESTRUCT(&access);
    ds_store_close();
    ds_store_open();

    PMIX_INFO_LOAD(&access, PMIX_ACCESS_USERIDS, ids, PMIX_DATA_ARRAY);
    CHECK("access: a publish naming readers is refused",
          PMIX_ERR_NOT_SUPPORTED == ds_publish_with("prte.test.acc.u", &access));
    CHECK("access: ...and nothing is stored", ds_store_empty());
    PMIX_INFO_DESTRUCT(&access);

    PMIX_INFO_LOAD(&access, PMIX_ACCESS_GRPIDS, ids, PMIX_DATA_ARRAY);
    CHECK("access: a publish naming reader groups is refused",
          PMIX_ERR_NOT_SUPPORTED == ds_publish_with("prte.test.acc.g", &access));
    CHECK("access: ...and nothing is stored", ds_store_empty());
    PMIX_INFO_DESTRUCT(&access);

    PMIX_INFO_LOAD(&perms[0], PMIX_ACCESS_USERIDS, ids, PMIX_DATA_ARRAY);
    da.type = PMIX_INFO;
    da.size = 1;
    da.array = perms;
    PMIX_INFO_LOAD(&access, PMIX_ACCESS_PERMISSIONS, &da, PMIX_DATA_ARRAY);
    CHECK("access: a publish carrying access permissions is refused",
          PMIX_ERR_NOT_SUPPORTED == ds_publish_with("prte.test.acc.p", &access));
    CHECK("access: ...and nothing is stored", ds_store_empty());
    PMIX_INFO_DESTRUCT(&access);
    PMIX_INFO_DESTRUCT(&perms[0]);

    PMIX_DATA_ARRAY_FREE(ids);
    ds_store_close();
    reset_globals();
    return failures;
}

/* A count of directives comes off the wire and sizes PMIX_INFO_CREATE before
 * anything has checked it.  One chosen so that count * sizeof(pmix_info_t)
 * wraps must not become a short array that the constructor loop runs off the
 * end of: PMIx's calloc refuses the product, and the lookup has to come back
 * with an error rather than go on with no array at all. */
static int test_data_server_wire_count(void)
{
    int failures = 0;
    pmix_data_buffer_t buf, answer;
    pmix_proc_t requestor, sender;
    size_t n = 1;
    char *key = "prte.test.count";
    pmix_status_t rc;

    ds_store_open();
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_DATA_BUFFER_CONSTRUCT(&answer);
    PMIX_LOAD_PROCID(&requestor, "count.job1", 0);
    PMIx_Data_pack(NULL, &buf, &requestor, 1, PMIX_PROC);
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, &buf, &key, 1, PMIX_STRING);
    /* n * sizeof(pmix_info_t) wraps to a few bytes */
    n = SIZE_MAX / sizeof(pmix_info_t) + 2;
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIX_LOAD_PROCID(&sender, "prte-daemons", 1);
    rc = prte_ds_lookup(&sender, 0, &buf, &answer);
    CHECK("lookup: a directive count that wraps the allocation is refused",
          PMIX_SUCCESS != rc);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_BUFFER_DESTRUCT(&answer);
    ds_store_close();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_data_server_wire_count\n");
    }
    return failures;
}

/* A lookup that waits for data (PMIX_WAIT) is parked until a publish
 * answers it, its own timeout runs out or its process ends, and a process
 * using PMIx_Lookup_nb could park any number. Each process may have
 * prte_data_store.max_waiting parked at once; one beyond that is refused
 * PMIX_ERR_OUT_OF_RESOURCE at once, and the count comes down as they
 * leave. */
static pmix_status_t ds_wait_lookup(const char *nspace, pmix_rank_t rank)
{
    pmix_data_buffer_t buf, *answer;
    pmix_proc_t requestor, sender;
    size_t n = 1;
    char *key = "prte.test.never.published";
    pmix_info_t info;
    bool wait = true;
    pmix_status_t rc;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_LOAD_PROCID(&requestor, nspace, rank);
    PMIx_Data_pack(NULL, &buf, &requestor, 1, PMIX_PROC);
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, &buf, &key, 1, PMIX_STRING);
    PMIX_INFO_LOAD(&info, PMIX_WAIT, &wait, PMIX_BOOL);
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, &buf, &info, 1, PMIX_INFO);
    PMIX_INFO_DESTRUCT(&info);
    PMIX_LOAD_PROCID(&sender, "prte-daemons", 1);
    /* a parked lookup disposes of the answer buffer itself */
    PMIX_DATA_BUFFER_CREATE(answer);
    rc = prte_ds_lookup(&sender, 0, &buf, answer);
    if (PMIX_SUCCESS != rc) {
        PMIX_DATA_BUFFER_RELEASE(answer);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    return rc;
}

static size_t ds_parked_by(const char *nspace, pmix_rank_t rank)
{
    prte_data_req_t *req;
    size_t count = 0;

    PMIX_LIST_FOREACH(req, &prte_data_store.pending, prte_data_req_t) {
        if (PMIX_CHECK_NSPACE(req->requestor.nspace, nspace) && rank == req->requestor.rank) {
            ++count;
        }
    }
    return count;
}

static int test_data_server_max_waiting(void)
{
    int failures = 0, i;
    int saved = prte_data_store.max_waiting;
    prte_data_req_t *req;
    pmix_proc_t a;
    bool ok;

    ds_store_open();
    prte_data_store.max_waiting = 3;
    PMIX_LOAD_PROCID(&a, "waiting.job1", 0);

    ok = true;
    for (i = 0; i < 3; i++) {
        ok = ok && (PMIX_SUCCESS == ds_wait_lookup("waiting.job1", 0));
    }
    CHECK("max_waiting: a process parks up to the limit", ok && 3 == ds_parked_by("waiting.job1", 0));
    fprintf(stdout, "-- the next case refuses a lookup; the message it prints is expected --\n");
    CHECK("max_waiting: one beyond it is refused",
          PMIX_ERR_OUT_OF_RESOURCE == ds_wait_lookup("waiting.job1", 0) &&
              3 == ds_parked_by("waiting.job1", 0));
    CHECK("max_waiting: another process of the same job is not",
          PMIX_SUCCESS == ds_wait_lookup("waiting.job1", 1));

    /* one answered: the process may wait on another */
    PMIX_LIST_FOREACH(req, &prte_data_store.pending, prte_data_req_t) {
        if (PMIX_CHECK_PROCID(&req->requestor, &a)) {
            break;
        }
    }
    prte_ds_unpark(req);
    PMIX_RELEASE(req);
    CHECK("max_waiting: one leaving lets the process wait again",
          PMIX_SUCCESS == ds_wait_lookup("waiting.job1", 0) &&
              3 == ds_parked_by("waiting.job1", 0));

    /* the process's lookups purged: its count starts again from nothing */
    prte_data_server_purge_local(&a, PMIX_PERSIST_PROC, UINT32_MAX);
    CHECK("max_waiting: a purge takes the process's lookups",
          0 == ds_parked_by("waiting.job1", 0) && 1 == ds_parked_by("waiting.job1", 1));
    ok = true;
    for (i = 0; i < 3; i++) {
        ok = ok && (PMIX_SUCCESS == ds_wait_lookup("waiting.job1", 0));
    }
    CHECK("max_waiting: ...and its count with them", ok);

    /* 0 removes the cap */
    prte_data_store.max_waiting = 0;
    CHECK("max_waiting: 0 removes the limit", PMIX_SUCCESS == ds_wait_lookup("waiting.job1", 0) &&
                                                  4 == ds_parked_by("waiting.job1", 0));

    while (NULL != (req = (prte_data_req_t *) pmix_list_get_first(&prte_data_store.pending)) &&
           (pmix_list_item_t *) req != pmix_list_get_end(&prte_data_store.pending)) {
        prte_ds_unpark(req);
        PMIX_RELEASE(req);
    }
    CHECK("max_waiting: nothing is counted once nothing waits",
          0 == pmix_hash_table_get_size(&prte_data_store.waiting));
    prte_data_store.max_waiting = saved;
    ds_store_close();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_data_server_max_waiting\n");
    }
    return failures;
}

/* The fewest bytes one element of `type` packs into in this buffer mode:
 * two elements less one, so the buffer's own framing is not counted. */
static size_t packed_each(void *two, pmix_data_type_t type)
{
    pmix_data_buffer_t b1, b2;
    size_t n = 0;

    PMIX_DATA_BUFFER_CONSTRUCT(&b1);
    PMIX_DATA_BUFFER_CONSTRUCT(&b2);
    if (PMIX_SUCCESS == PMIx_Data_pack(NULL, &b1, two, 1, type) &&
        PMIX_SUCCESS == PMIx_Data_pack(NULL, &b2, two, 2, type)) {
        n = b2.bytes_used - b1.bytes_used;
    }
    PMIX_DATA_BUFFER_DESTRUCT(&b1);
    PMIX_DATA_BUFFER_DESTRUCT(&b2);
    return n;
}

/* A count of procs, infos or pdata is held to the fewest bytes each packs
 * into, not to one: their unpacked forms are hundreds of bytes, and PMIx
 * constructs every one it allocates.  The minimum is checked against PMIx
 * itself, with the emptiest element each type has - one smaller than the
 * constant would be refused by the check on the wire. */
static int test_count_fits_type(void)
{
    int failures = 0;
    pmix_proc_t procs[2];
    pmix_info_t infos[2];
    pmix_pdata_t pdata[2];
    pmix_data_buffer_t buf;
    size_t n = 10, got, left;
    int32_t cnt = 1;

    memset(procs, 0, sizeof(procs));
    memset(infos, 0, sizeof(infos));
    infos[0].value.type = infos[1].value.type = PMIX_UNDEF;
    memset(pdata, 0, sizeof(pdata));
    pdata[0].value.type = pdata[1].value.type = PMIX_UNDEF;
    CHECK("an empty proc packs into no fewer bytes than the minimum",
          PRTE_PMIX_MIN_PACKED_PROC <= packed_each(procs, PMIX_PROC));
    CHECK("an empty info packs into no fewer bytes than the minimum",
          PRTE_PMIX_MIN_PACKED_INFO <= packed_each(infos, PMIX_INFO));
    CHECK("an empty pdata packs into no fewer bytes than the minimum",
          PRTE_PMIX_MIN_PACKED_PDATA <= packed_each(pdata, PMIX_PDATA));

    /* a count of procs followed by that many bytes: enough for bytes, not
     * for procs */
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    {
        uint8_t bytes[10] = {0};
        PMIx_Data_pack(NULL, &buf, bytes, 10, PMIX_BYTE);
    }
    CHECK("unpack the count", PMIX_SUCCESS == PMIx_Data_unpack(NULL, &buf, &got, &cnt, PMIX_SIZE));
    left = buf.bytes_used - (size_t) (buf.unpack_ptr - buf.base_ptr);
    CHECK("the count fits a byte apiece", prte_pmix_count_fits(&buf, left));
    CHECK("and a byte apiece is the minimum for other types",
          prte_pmix_count_fits_type(&buf, left, PMIX_BYTE));
    CHECK("but not three bytes a proc",
          !prte_pmix_count_fits_type(&buf, left, PMIX_PROC));
    CHECK("as many procs as fit three bytes apiece do",
          prte_pmix_count_fits_type(&buf, left / PRTE_PMIX_MIN_PACKED_PROC, PMIX_PROC));
    CHECK("one more does not",
          !prte_pmix_count_fits_type(&buf, left / PRTE_PMIX_MIN_PACKED_PROC + 1, PMIX_PROC));
    CHECK("an info takes four",
          !prte_pmix_count_fits_type(&buf, left / PRTE_PMIX_MIN_PACKED_INFO + 1, PMIX_INFO));
    CHECK("a pdata six",
          !prte_pmix_count_fits_type(&buf, left / PRTE_PMIX_MIN_PACKED_PDATA + 1, PMIX_PDATA));
    CHECK("zero always fits", prte_pmix_count_fits_type(NULL, 0, PMIX_INFO));
    CHECK("SIZE_MAX never does", !prte_pmix_count_fits_type(&buf, SIZE_MAX, PMIX_INFO));
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_count_fits_type\n");
    }
    return failures;
}

/* A count unpacked from a buffer is accepted only if the buffer still has at
 * least that many bytes to unpack, and only if the int32_t count the unpack
 * takes can hold it. */
static int test_count_fits(void)
{
    int failures = 0;
    pmix_data_buffer_t buf, empty;
    pmix_info_t info[3];
    size_t n = 3, got;
    int32_t cnt = 1;
    uint32_t u = 7;
    int k;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIX_DATA_BUFFER_CONSTRUCT(&empty);
    for (k = 0; k < 3; k++) {
        PMIX_INFO_LOAD(&info[k], "prte.test.key", &u, PMIX_UINT32);
    }
    PMIx_Data_pack(NULL, &buf, &n, 1, PMIX_SIZE);
    PMIx_Data_pack(NULL, &buf, info, 3, PMIX_INFO);
    for (k = 0; k < 3; k++) {
        PMIX_INFO_DESTRUCT(&info[k]);
    }

    CHECK("zero always fits, even in no buffer", prte_pmix_count_fits(NULL, 0));
    CHECK("zero fits an empty buffer", prte_pmix_count_fits(&empty, 0));
    CHECK("one does not fit an empty buffer", !prte_pmix_count_fits(&empty, 1));
    CHECK("no buffer holds anything", !prte_pmix_count_fits(NULL, 1));

    CHECK("unpack the count", PMIX_SUCCESS == PMIx_Data_unpack(NULL, &buf, &got, &cnt, PMIX_SIZE));
    CHECK("the packed count fits", prte_pmix_count_fits(&buf, got));
    {
        size_t left = buf.bytes_used - (size_t) (buf.unpack_ptr - buf.base_ptr);
        CHECK("as many as the bytes left fits", prte_pmix_count_fits(&buf, left));
        CHECK("one more than the bytes left does not", !prte_pmix_count_fits(&buf, left + 1));
    }
    CHECK("just under INT32_MAX does not fit a small message",
          !prte_pmix_count_fits(&buf, (size_t) INT32_MAX - 1));
    CHECK("SIZE_MAX does not fit", !prte_pmix_count_fits(&buf, SIZE_MAX));
    CHECK("a negative int32_t count does not fit",
          !prte_pmix_count_fits(&buf, (size_t) (int32_t) -1));

    /* once the elements are unpacked, nothing is left */
    {
        pmix_info_t out[3];
        cnt = 3;
        CHECK("unpack the elements",
              PMIX_SUCCESS == PMIx_Data_unpack(NULL, &buf, out, &cnt, PMIX_INFO));
        for (k = 0; k < 3; k++) {
            PMIX_INFO_DESTRUCT(&out[k]);
        }
    }
    CHECK("nothing fits a drained buffer", !prte_pmix_count_fits(&buf, 1));

    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_BUFFER_DESTRUCT(&empty);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_count_fits\n");
    }
    return failures;
}

static int test_data_server_unpublish_reach(void)
{
    int failures = 0;
    prte_data_object_t *mine, *theirs, *wide, *rm;
    int imine, itheirs, iwide, irm;

    ds_store_open();
    mine = ds_unpub_item("unpub.job2", PMIX_RANGE_NAMESPACE);
    imine = mine->index;
    theirs = ds_unpub_item("unpub.job1", PMIX_RANGE_NAMESPACE);
    itheirs = theirs->index;

    ds_unpub_msg("unpub.job2", 3);
    CHECK("unpublish: a job takes back its own NAMESPACE-range key", !ds_stored(mine, imine));
    CHECK("unpublish: ...and not the same key another job of its user holds",
          ds_stored(theirs, itheirs));
    if (ds_stored(theirs, itheirs)) {
        prte_ds_drop(theirs);
    }

    /* on a range the whole user shares, the owner reaches it from anywhere:
     * a later job taking back what its predecessor left */
    wide = ds_unpub_item("unpub.job1", PMIX_RANGE_SESSION);
    iwide = wide->index;
    ds_unpub_msg("unpub.job2", 0);
    CHECK("unpublish: a SESSION-range key is its user's from any job", !ds_stored(wide, iwide));

    /* ...and an RM item, which does not admit its own owner to read it */
    rm = ds_unpub_item("unpub.job1", PMIX_RANGE_RM);
    irm = rm->index;
    ds_unpub_msg("unpub.job2", 0);
    CHECK("unpublish: an RM-range key is still its owner's to remove", !ds_stored(rm, irm));

    ds_store_close();
    return failures;
}

/* The persistence ordering ds_purge applies when a lifetime ends.  Worth
 * pinning down because the values are NOT a usable numeric ladder:
 * PMIX_PERSIST_INDEF is 0 and outlives every other value, so any attempt to
 * decide this with a comparison gets it exactly backwards. */
static int test_data_server_persistence(void)
{
    int failures = 0;

    /* no horizon: an explicit PMIx_Unpublish(NULL, ...) takes everything
     * the caller published, however long it asked for it to be kept */
    CHECK("persist: no horizon takes INDEF",
          prte_data_server_expires_by(PMIX_PERSIST_INDEF, PMIX_PERSIST_INVALID));
    CHECK("persist: no horizon takes SESSION",
          prte_data_server_expires_by(PMIX_PERSIST_SESSION, PMIX_PERSIST_INVALID));

    CHECK("persist: no horizon takes FIRST_READ",
          prte_data_server_expires_by(PMIX_PERSIST_FIRST_READ, PMIX_PERSIST_INVALID));

    /* a process ended */
    CHECK("persist: PROC goes at the PROC horizon",
          prte_data_server_expires_by(PMIX_PERSIST_PROC, PMIX_PERSIST_PROC));
    CHECK("persist: APP stays at the PROC horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_APP, PMIX_PERSIST_PROC));
    CHECK("persist: SESSION stays at the PROC horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_SESSION, PMIX_PERSIST_PROC));

    /* an application ended - what a terminating job reports */
    CHECK("persist: PROC goes at the APP horizon",
          prte_data_server_expires_by(PMIX_PERSIST_PROC, PMIX_PERSIST_APP));
    CHECK("persist: APP goes at the APP horizon",
          prte_data_server_expires_by(PMIX_PERSIST_APP, PMIX_PERSIST_APP));
    CHECK("persist: SESSION stays at the APP horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_SESSION, PMIX_PERSIST_APP));
    CHECK("persist: INDEF stays at the APP horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_INDEF, PMIX_PERSIST_APP));

    /* a namespace ended - every application of one job */
    CHECK("persist: PROC goes at the NSPACE horizon",
          prte_data_server_expires_by(PMIX_PERSIST_PROC, PMIX_PERSIST_NSPACE));
    CHECK("persist: APP goes at the NSPACE horizon",
          prte_data_server_expires_by(PMIX_PERSIST_APP, PMIX_PERSIST_NSPACE));
    CHECK("persist: NSPACE goes at the NSPACE horizon",
          prte_data_server_expires_by(PMIX_PERSIST_NSPACE, PMIX_PERSIST_NSPACE));
    CHECK("persist: SESSION stays at the NSPACE horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_SESSION, PMIX_PERSIST_NSPACE));
    CHECK("persist: INDEF stays at the NSPACE horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_INDEF, PMIX_PERSIST_NSPACE));

    /* ...and one application of it ending does NOT take the job's own data.
     * This is the distinction the NSPACE policy exists for: an MPMD job's
     * apps share a namespace and need not end together. */
    CHECK("persist: NSPACE stays at the APP horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_NSPACE, PMIX_PERSIST_APP));
    CHECK("persist: NSPACE stays at the PROC horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_NSPACE, PMIX_PERSIST_PROC));
    CHECK("persist: no horizon takes NSPACE",
          prte_data_server_expires_by(PMIX_PERSIST_NSPACE, PMIX_PERSIST_INVALID));

    /* the session ended */
    CHECK("persist: NSPACE goes at the SESSION horizon",
          prte_data_server_expires_by(PMIX_PERSIST_NSPACE, PMIX_PERSIST_SESSION));
    CHECK("persist: SESSION goes at the SESSION horizon",
          prte_data_server_expires_by(PMIX_PERSIST_SESSION, PMIX_PERSIST_SESSION));
    CHECK("persist: APP goes at the SESSION horizon",
          prte_data_server_expires_by(PMIX_PERSIST_APP, PMIX_PERSIST_SESSION));
    /* the one value no lifetime reclaims */
    CHECK("persist: INDEF stays at the SESSION horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_INDEF, PMIX_PERSIST_SESSION));

    /* ...and the other one.  FIRST_READ's criterion is the first access,
     * which no lifetime ending satisfies: an item published for a reader
     * that has not started yet must survive its publisher, or a handover
     * from one generation of a job to the next cannot work at all.  A
     * publisher wanting its data gone when it goes away says PROC or APP.
     * This is issue #2733, and every horizon used to take it. */
    CHECK("persist: FIRST_READ stays at the PROC horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_FIRST_READ, PMIX_PERSIST_PROC));
    CHECK("persist: FIRST_READ stays at the APP horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_FIRST_READ, PMIX_PERSIST_APP));
    CHECK("persist: FIRST_READ stays at the SESSION horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_FIRST_READ, PMIX_PERSIST_SESSION));
    CHECK("persist: FIRST_READ stays at the NSPACE horizon",
          !prte_data_server_expires_by(PMIX_PERSIST_FIRST_READ, PMIX_PERSIST_NSPACE));

    return failures;
}

static int test_data_server_range(void)
{
    int failures = 0;
    prte_data_object_t *data;
    prte_data_req_t *req;

    data = PMIX_NEW(prte_data_object_t);
    PMIX_LOAD_PROCID(&data->owner, "publisher.ns", 2);
    PMIX_LOAD_PROCID(&data->proxy, "prte-daemons", 5);

    req = PMIX_NEW(prte_data_req_t);
    PMIX_LOAD_PROCID(&req->requestor, "other.ns", 0);
    PMIX_LOAD_PROCID(&req->proxy, "prte-daemons", 9);

    /* session/global/undef are open to everyone */
    data->range = PMIX_RANGE_SESSION;
    CHECK("range: SESSION admits a stranger", PMIX_SUCCESS == prte_data_server_check_range(req, data));
    data->range = PMIX_RANGE_GLOBAL;
    CHECK("range: GLOBAL admits a stranger", PMIX_SUCCESS == prte_data_server_check_range(req, data));
    data->range = PMIX_RANGE_UNDEF;
    CHECK("range: UNDEF admits a stranger", PMIX_SUCCESS == prte_data_server_check_range(req, data));

    /* NAMESPACE admits only the publisher's own namespace */
    data->range = PMIX_RANGE_NAMESPACE;
    CHECK("range: NAMESPACE refuses another namespace",
          PMIX_SUCCESS != prte_data_server_check_range(req, data));
    PMIX_LOAD_PROCID(&req->requestor, "publisher.ns", 7);
    CHECK("range: NAMESPACE admits any rank of the publisher's namespace",
          PMIX_SUCCESS == prte_data_server_check_range(req, data));

    /* LOCAL admits only requestors behind the same daemon.  This is the
     * check that was reading an uninitialized data->proxy. */
    data->range = PMIX_RANGE_LOCAL;
    CHECK("range: LOCAL refuses a different daemon",
          PMIX_SUCCESS != prte_data_server_check_range(req, data));
    PMIX_LOAD_PROCID(&req->proxy, "prte-daemons", 5);
    CHECK("range: LOCAL admits the same daemon",
          PMIX_SUCCESS == prte_data_server_check_range(req, data));

    /* PROC_LOCAL admits only the publisher itself */
    data->range = PMIX_RANGE_PROC_LOCAL;
    CHECK("range: PROC_LOCAL refuses a peer in the same namespace",
          PMIX_SUCCESS != prte_data_server_check_range(req, data));
    PMIX_LOAD_PROCID(&req->requestor, "publisher.ns", 2);
    CHECK("range: PROC_LOCAL admits the publisher",
          PMIX_SUCCESS == prte_data_server_check_range(req, data));

    /* RM admits only our own (the host server's) namespace */
    data->range = PMIX_RANGE_RM;
    CHECK("range: RM refuses an application namespace",
          PMIX_SUCCESS != prte_data_server_check_range(req, data));
    PMIX_LOAD_NSPACE(req->requestor.nspace, PRTE_PROC_MY_NAME->nspace);
    CHECK("range: RM admits the host's own namespace",
          PMIX_SUCCESS == prte_data_server_check_range(req, data));

    /* For CUSTOM the accessor list IS the range, so a publisher that named
     * nobody admits nobody - including itself */
    data->range = PMIX_RANGE_CUSTOM;
    PMIX_LOAD_PROCID(&req->requestor, "publisher.ns", 2);
    CHECK("range: CUSTOM denies when the publisher named no accessors",
          PMIX_SUCCESS != prte_data_server_check_range(req, data));
    /* ...and defers to the list when there is one, which the access check
     * is what evaluates */
    data->nauids = 1;
    data->auids = (uint32_t *) malloc(sizeof(uint32_t));
    data->auids[0] = 4242;
    CHECK("range: CUSTOM admits when an accessor list was given",
          PMIX_SUCCESS == prte_data_server_check_range(req, data));

    PMIX_RELEASE(req);
    PMIX_RELEASE(data);
    return failures;
}

/* Access permissions are the FIRST gate on retrieval - a requestor must
 * satisfy them before the range constraint is even asked.  Absent a list,
 * published data belongs to its publisher: only the publisher's own uid and
 * gid may read it.  Each list the publisher does give is a requirement. */
static int test_data_server_access(void)
{
    int failures = 0;
    prte_data_object_t *data;
    prte_data_req_t *req;

    data = PMIX_NEW(prte_data_object_t);
    CHECK("access: a new object has no owner uid/gid",
          UINT32_MAX == data->uid && UINT32_MAX == data->gid);
    CHECK("access: a new object names no accessors",
          NULL == data->auids && 0 == data->nauids &&
          NULL == data->agids && 0 == data->nagids);
    data->uid = 1000;
    data->gid = 100;

    req = PMIX_NEW(prte_data_req_t);
    CHECK("access: a new request has no uid/gid",
          UINT32_MAX == req->uid && UINT32_MAX == req->gid);

    /* no list: the publisher's own identity is the rule */
    req->uid = 1000;
    req->gid = 100;
    CHECK("access: the publisher's own uid and gid are admitted",
          PMIX_SUCCESS == prte_data_server_check_access(req, data));
    req->uid = 1001;
    CHECK("access: another uid is refused",
          PMIX_ERR_NO_PERMISSIONS == prte_data_server_check_access(req, data));
    req->uid = 1000;
    req->gid = 101;
    CHECK("access: another gid is refused",
          PMIX_ERR_NO_PERMISSIONS == prte_data_server_check_access(req, data));

    /* a uid list is a requirement, and it is the ONLY one when no gid list
     * was given - the whole point being to admit somebody else */
    data->nauids = 2;
    data->auids = (uint32_t *) malloc(2 * sizeof(uint32_t));
    data->auids[0] = 1001;
    data->auids[1] = 1002;
    req->uid = 1001;
    req->gid = 999;
    CHECK("access: a uid on the list is admitted whatever its gid",
          PMIX_SUCCESS == prte_data_server_check_access(req, data));
    req->uid = 1003;
    CHECK("access: a uid not on the list is refused",
          PMIX_ERR_NO_PERMISSIONS == prte_data_server_check_access(req, data));
    req->uid = 1000;
    CHECK("access: the publisher's own uid is refused by a list that omits it",
          PMIX_ERR_NO_PERMISSIONS == prte_data_server_check_access(req, data));

    /* both lists given: both are requirements */
    data->nagids = 1;
    data->agids = (uint32_t *) malloc(sizeof(uint32_t));
    data->agids[0] = 50;
    req->uid = 1001;
    req->gid = 50;
    CHECK("access: a requestor meeting both lists is admitted",
          PMIX_SUCCESS == prte_data_server_check_access(req, data));
    req->gid = 51;
    CHECK("access: meeting the uid list but not the gid list is refused",
          PMIX_ERR_NO_PERMISSIONS == prte_data_server_check_access(req, data));
    req->uid = 1003;
    req->gid = 50;
    CHECK("access: meeting the gid list but not the uid list is refused",
          PMIX_ERR_NO_PERMISSIONS == prte_data_server_check_access(req, data));

    /* a gid list on its own */
    free(data->auids);
    data->auids = NULL;
    data->nauids = 0;
    req->uid = 1003;
    req->gid = 50;
    CHECK("access: a gid on the list is admitted whatever its uid",
          PMIX_SUCCESS == prte_data_server_check_access(req, data));

    PMIX_RELEASE(req);
    PMIX_RELEASE(data);
    return failures;
}

/* The requester's own range is the OTHER half of the rule: the PMIx
 * retrieval rules constrain a lookup to data whose publisher falls within
 * the range the requester asked for, which is what keeps duplicate keys
 * published on different ranges apart.  It is the same predicate as
 * above with the two processes swapped, and it used to be unpacked and
 * then never applied to anything. */
static int test_data_server_search_range(void)
{
    int failures = 0;
    prte_data_object_t *data;
    prte_data_req_t *req;

    data = PMIX_NEW(prte_data_object_t);
    PMIX_LOAD_PROCID(&data->owner, "publisher.ns", 2);
    PMIX_LOAD_PROCID(&data->proxy, "prte-daemons", 5);
    /* the publisher's own range admits everyone throughout, so what is
     * under test is only the requester's */
    data->range = PMIX_RANGE_GLOBAL;

    req = PMIX_NEW(prte_data_req_t);
    PMIX_LOAD_PROCID(&req->requestor, "other.ns", 0);
    PMIX_LOAD_PROCID(&req->proxy, "prte-daemons", 9);

    CHECK("search: a new request defaults to the SESSION range",
          PMIX_RANGE_SESSION == req->range);

    /* session/global/undef search everything */
    CHECK("search: SESSION admits any publisher",
          PMIX_SUCCESS == prte_data_server_check_search_range(req, data));
    req->range = PMIX_RANGE_GLOBAL;
    CHECK("search: GLOBAL admits any publisher",
          PMIX_SUCCESS == prte_data_server_check_search_range(req, data));
    req->range = PMIX_RANGE_UNDEF;
    CHECK("search: UNDEF admits any publisher",
          PMIX_SUCCESS == prte_data_server_check_search_range(req, data));

    /* NAMESPACE searches only publishers in the requester's namespace */
    req->range = PMIX_RANGE_NAMESPACE;
    CHECK("search: NAMESPACE refuses a publisher in another namespace",
          PMIX_SUCCESS != prte_data_server_check_search_range(req, data));
    PMIX_LOAD_PROCID(&req->requestor, "publisher.ns", 7);
    CHECK("search: NAMESPACE admits a publisher in the requester's namespace",
          PMIX_SUCCESS == prte_data_server_check_search_range(req, data));

    /* LOCAL searches only publishers behind the requester's own daemon */
    req->range = PMIX_RANGE_LOCAL;
    CHECK("search: LOCAL refuses a publisher behind another daemon",
          PMIX_SUCCESS != prte_data_server_check_search_range(req, data));
    PMIX_LOAD_PROCID(&req->proxy, "prte-daemons", 5);
    CHECK("search: LOCAL admits a publisher behind the same daemon",
          PMIX_SUCCESS == prte_data_server_check_search_range(req, data));

    /* PROC_LOCAL searches only what the requester published itself */
    req->range = PMIX_RANGE_PROC_LOCAL;
    CHECK("search: PROC_LOCAL refuses a peer's data",
          PMIX_SUCCESS != prte_data_server_check_search_range(req, data));
    PMIX_LOAD_PROCID(&req->requestor, "publisher.ns", 2);
    CHECK("search: PROC_LOCAL admits the requester's own data",
          PMIX_SUCCESS == prte_data_server_check_search_range(req, data));

    /* RM searches only data published by the host environment */
    req->range = PMIX_RANGE_RM;
    CHECK("search: RM refuses data published by an application",
          PMIX_SUCCESS != prte_data_server_check_search_range(req, data));
    PMIX_LOAD_NSPACE(data->owner.nspace, PRTE_PROC_MY_NAME->nspace);
    CHECK("search: RM admits data published by the host",
          PMIX_SUCCESS == prte_data_server_check_search_range(req, data));

    /* and CUSTOM denies here too - a requester has no accessor list to be
     * on any more than a publisher has one to name */
    req->range = PMIX_RANGE_CUSTOM;
    CHECK("search: CUSTOM denies (no accessor list is implemented)",
          PMIX_SUCCESS != prte_data_server_check_search_range(req, data));

    PMIX_RELEASE(req);
    PMIX_RELEASE(data);
    return failures;
}

/* A relayed request names the process it is acting for in PMIX_REQUESTOR,
 * and only a TOOL is allowed to make that claim.  The relay is a daemon of
 * another DVM attached to us as a tool (see ds_relay.c); an application
 * process making the same claim is trying to publish - or unpublish - under
 * a peer's identity, so the claim has to be dropped rather than honored. */
/* Who may REMOVE an item.  Ownership is the publishing user, which is a
 * different question from access - see the two directions asserted below. */
static int test_data_server_ownership(void)
{
    int failures = 0;
    prte_data_object_t *data;

    data = PMIX_NEW(prte_data_object_t);
    PMIX_LOAD_PROCID(&data->owner, "publisher.job", 2);
    data->uid = 500;
    data->gid = 20;

    CHECK("owns: the publishing uid and gid may remove",
          prte_data_server_owns(500, 20, data));

    /* The point of keying on the user rather than the process: the
     * publisher itself is gone, and a later job of the same user - a
     * different namespace entirely - has to be able to take the name back.
     * There is no process identity in this call at all. */
    CHECK("owns: another process of the same user may remove",
          prte_data_server_owns(500, 20, data));

    CHECK("owns: a different uid may not remove",
          !prte_data_server_owns(501, 20, data));
    CHECK("owns: a different gid may not remove",
          !prte_data_server_owns(500, 21, data));

    /* The gid took an openpmix change to be handed over at all, and where
     * it is missing both sides read UINT32_MAX.  Degrade to uid alone
     * rather than locking the owner out of its own data. */
    CHECK("owns: an unknown requestor gid degrades to uid alone",
          prte_data_server_owns(500, UINT32_MAX, data));
    data->gid = UINT32_MAX;
    CHECK("owns: an unknown stored gid degrades to uid alone",
          prte_data_server_owns(500, 20, data));
    CHECK("owns: ...and the uid still has to match",
          !prte_data_server_owns(501, 20, data));

    /* An identity we do not have is not an identity that matches: two
     * unknowns comparing equal would let anybody remove anybody's data. */
    data->uid = UINT32_MAX;
    CHECK("owns: an unknown stored uid matches nobody",
          !prte_data_server_owns(UINT32_MAX, UINT32_MAX, data));
    CHECK("owns: ...not even a real uid",
          !prte_data_server_owns(500, 20, data));
    data->uid = 500;
    CHECK("owns: an unknown requestor uid owns nothing",
          !prte_data_server_owns(UINT32_MAX, 20, data));

    /* Ownership and access are different questions.  An accessor list
     * widens who may READ and confers no removal; and the sharper case,
     * an owner whose own list excludes it may still remove what it cannot
     * read.  Both are asserted here by the absence of any accessor list
     * from this predicate at all: it reads data->uid and data->gid, never
     * data->auids or data->agids. */
    data->auids = (uint32_t *) malloc(sizeof(uint32_t));
    data->auids[0] = 501;
    data->nauids = 1;
    CHECK("owns: a uid on the accessor list still may not remove",
          !prte_data_server_owns(501, 20, data));
    CHECK("owns: an owner its own accessor list excludes may still remove",
          prte_data_server_owns(500, 20, data));

    PMIX_RELEASE(data);
    return failures;
}

static int test_data_server_requestor(void)
{
    int failures = 0;
    prte_job_t *toolj, *appj;
    pmix_proc_t owner, behalf;
    pmix_info_t info[3];
    uint32_t uid, gid;

    reset_globals();

    toolj = make_job("relay.tool");
    PRTE_FLAG_SET(toolj, PRTE_JOB_FLAG_TOOL);
    CHECK("requestor: tool job registered", PRTE_SUCCESS == prte_set_job_data_object(toolj));
    appj = make_job("some.app");
    CHECK("requestor: app job registered", PRTE_SUCCESS == prte_set_job_data_object(appj));

    PMIX_LOAD_PROCID(&behalf, "far.away.job", 3);

    /* a tool may act for a process of its own user. The uid is the one
     * PMIx established for the tool, which naming no other user keeps */
    PMIX_LOAD_PROCID(&owner, "relay.tool", 0);
    uid = 7; gid = 9;
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, &behalf, PMIX_PROC);
    prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
    CHECK("requestor: a tool's claim is honored", PMIX_CHECK_PROCID(&owner, &behalf));
    CHECK("requestor: ...as its own user", 7 == uid && 9 == gid);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* a claim from a request that names no user at all is not one anybody
     * may make - the PMIx server names the user of every request a tool
     * sends, so there is nobody to hold it to */
    PMIX_LOAD_PROCID(&owner, "relay.tool", 0);
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, &behalf, PMIX_PROC);
    prte_ds_check_requestor(&owner, NULL, NULL, info, 1);
    CHECK("requestor: a claim naming no user is refused",
          PMIX_CHECK_NSPACE(owner.nspace, "relay.tool"));
    PMIX_INFO_DESTRUCT(&info[0]);

    /* an application process may not */
    PMIX_LOAD_PROCID(&owner, "some.app", 1);
    uid = 7; gid = 9;
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, &behalf, PMIX_PROC);
    prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
    CHECK("requestor: an application's claim is refused",
          PMIX_CHECK_NSPACE(owner.nspace, "some.app") && 1 == owner.rank);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* neither may a namespace we have never heard of - a job object is what
     * says what the caller is, and without one there is nothing to trust */
    PMIX_LOAD_PROCID(&owner, "unknown.job", 4);
    uid = 7; gid = 9;
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, &behalf, PMIX_PROC);
    prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
    CHECK("requestor: an unknown namespace's claim is refused",
          PMIX_CHECK_NSPACE(owner.nspace, "unknown.job"));
    PMIX_INFO_DESTRUCT(&info[0]);

    /* a directive of the wrong type is ignored rather than dereferenced */
    PMIX_LOAD_PROCID(&owner, "relay.tool", 0);
    uid = 7; gid = 9;
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, "not-a-procid", PMIX_STRING);
    prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
    CHECK("requestor: a mistyped directive is ignored",
          PMIX_CHECK_NSPACE(owner.nspace, "relay.tool"));
    PMIX_INFO_DESTRUCT(&info[0]);

    /* a process of a job we hold is the job's owner's to name: a tool of
     * one user naming a process of another's is refused, even naming no
     * other uid; one naming a process of its own user's job is not */
    {
        prte_job_t *heldj = make_job("held.job");
        pmix_proc_t held;
        uint32_t heldowner = 8;

        prte_set_attribute(&heldj->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL,
                           &heldowner, PMIX_UINT32);
        CHECK("requestor: held job registered", PRTE_SUCCESS == prte_set_job_data_object(heldj));
        PMIX_LOAD_PROCID(&held, "held.job", 2);
        PMIX_LOAD_PROCID(&owner, "relay.tool", 0);
        uid = 7; gid = 9;
        PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, &held, PMIX_PROC);
        prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
        CHECK("requestor: a process of a job a different user owns may not be named",
              PMIX_CHECK_NSPACE(owner.nspace, "relay.tool") && 7 == uid);
        PMIX_LOAD_PROCID(&owner, "relay.tool", 0);
        uid = 8; gid = 9;
        prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
        CHECK("requestor: a process of the tool's own user's job may be named",
              PMIX_CHECK_PROCID(&owner, &held) && 8 == uid);
        /* a v5.0 DVM is single-user: not even its own user speaks for a
         * job of another */
        PMIX_LOAD_PROCID(&owner, "relay.tool", 0);
        uid = (uint32_t) prte_process_info.euid; gid = 9;
        prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
        CHECK("requestor: not even the DVM's own user may name another user's job",
              PMIX_CHECK_NSPACE(owner.nspace, "relay.tool") &&
              (uint32_t) prte_process_info.euid == uid);
        PMIX_INFO_DESTRUCT(&info[0]);
        pmix_pointer_array_set_item(prte_job_data, heldj->index, NULL);
        PMIX_RELEASE(heldj);
    }

    /* the uid and gid are PMIx's to decide, and are never changed - by a
     * tool naming a process it acts for, or by an application that may name
     * none */
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, &behalf, PMIX_PROC);
    PMIX_LOAD_PROCID(&owner, "relay.tool", 0);
    uid = 7; gid = 9;
    prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
    CHECK("requestor: a tool may act for a process we hold no job for",
          PMIX_CHECK_PROCID(&owner, &behalf));
    CHECK("requestor: ...under the uid and gid PMIx gave", 7 == uid && 9 == gid);
    PMIX_LOAD_PROCID(&owner, "some.app", 1);
    prte_ds_check_requestor(&owner, &uid, &gid, info, 1);
    CHECK("requestor: an application may not",
          PMIX_CHECK_NSPACE(owner.nspace, "some.app") && 1 == owner.rank);
    CHECK("requestor: ...and keeps its own uid and gid", 7 == uid && 9 == gid);
    PMIX_INFO_DESTRUCT(&info[0]);

    reset_globals();
    return failures;
}

/* What a relay hands the external server.  Exactly one identity claim goes
 * out, and it names the process the far end must attribute the operation
 * to: the requester itself, or - when the requester is a relay too, a tool
 * of another DVM - the process IT was acting for.  That second case used to
 * relay the tool, so every item that DVM published through us was the
 * tool's: visible to all of its jobs on a NAMESPACE range, and taken by the
 * first of its job-end purges. */
static const pmix_info_t *relay_find(const pmix_info_t *info, size_t ninfo,
                                     const char *key, size_t *count)
{
    const pmix_info_t *found = NULL;
    size_t n;

    *count = 0;
    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, key)) {
            found = &info[n];
            (*count)++;
        }
    }
    return found;
}

static int test_data_server_relay_directives(void)
{
    int failures = 0;
    prte_job_t *toolj, *appj;
    pmix_proc_t requestor, behalf;
    pmix_info_t in[7], *out = NULL;
    const pmix_info_t *hit;
    size_t nout = 0, count;
    uint32_t relgid = 9, claim = 4242;
    pid_t relpid = 1234, nopid = 0;

    reset_globals();
    /* a tool, which may name the process it relays for */
    toolj = make_job("relay.tool");
    PRTE_FLAG_SET(toolj, PRTE_JOB_FLAG_TOOL);
    CHECK("relay: tool job registered", PRTE_SUCCESS == prte_set_job_data_object(toolj));
    appj = make_job("some.app");
    CHECK("relay: app job registered", PRTE_SUCCESS == prte_set_job_data_object(appj));
    PMIX_LOAD_PROCID(&behalf, "far.away.job", 3);

    /* a tool relaying for a process of its own DVM: PMIx gave us the
     * identity it relays, that process's */
    PMIX_INFO_LOAD(&in[0], "prte.test.relay.key", "v", PMIX_STRING);
    PMIX_INFO_LOAD(&in[1], PMIX_REQUESTOR, &behalf, PMIX_PROC);
    PMIX_INFO_LOAD(&in[2], PMIX_USERID, &claim, PMIX_UINT32);
    PMIX_INFO_LOAD(&in[3], PMIX_GRPID, &relgid, PMIX_UINT32);
    PMIX_INFO_LOAD(&in[4], PMIX_REQUESTOR_PID, &relpid, PMIX_PID);
    /* a type PMIx did not stamp - it does so on a spawn only */
    PMIX_INFO_LOAD(&in[5], PMIX_REQUESTOR_IS_TOOL, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&in[6], PMIX_REQUESTOR_IS_CLIENT, NULL, PMIX_BOOL);
    PMIX_LOAD_PROCID(&requestor, "relay.tool", 0);
    CHECK("relay: a tool's directives build",
          PMIX_SUCCESS == prte_ds_relay_directives(in, 7, &requestor, &out, &nout));
    CHECK("relay: the tool's claim is what is relayed", PMIX_CHECK_PROCID(&requestor, &behalf));
    hit = relay_find(out, nout, PMIX_REQUESTOR, &count);
    CHECK("relay: one PMIX_REQUESTOR goes out", 1 == count);
    CHECK("relay: ...naming the process the tool acted for",
          NULL != hit && PMIX_PROC == hit->value.type &&
          PMIX_CHECK_PROCID(hit->value.data.proc, &behalf));
    hit = relay_find(out, nout, PMIX_USERID, &count);
    CHECK("relay: one uid goes out, the one PMIx gave",
          1 == count && NULL != hit && claim == hit->value.data.uint32);
    hit = relay_find(out, nout, PMIX_GRPID, &count);
    CHECK("relay: one gid goes out, the one PMIx gave",
          1 == count && NULL != hit && relgid == hit->value.data.uint32);
    hit = relay_find(out, nout, "prte.test.relay.key", &count);
    CHECK("relay: the published data goes out", 1 == count);
    hit = relay_find(out, nout, PMIX_REQUESTOR_PID, &count);
    CHECK("relay: one pid goes out, the one PMIx gave",
          1 == count && NULL != hit && PMIX_PID == hit->value.type &&
          relpid == hit->value.data.pid);
    hit = relay_find(out, nout, PMIX_REQUESTOR_IS_TOOL, &count);
    CHECK("relay: a requester type PMIx did not stamp does not go out (tool)", 0 == count);
    hit = relay_find(out, nout, PMIX_REQUESTOR_IS_CLIENT, &count);
    CHECK("relay: a requester type PMIx did not stamp does not go out (client)", 0 == count);
    /* and every entry that goes out is one that was filled: the raiser's
     * data, the requestor, and its uid, gid and pid, nothing left blank */
    CHECK("relay: exactly the data and one identity go out", 5 == nout);
    for (size_t e = 0; e < nout; e++) {
        CHECK("relay: no entry goes out without a key", '\0' != out[e].key[0]);
    }
    PMIX_INFO_FREE(out, nout);

    /* an application process claiming to act for somebody is named as
     * itself, and its claim does not travel */
    PMIX_LOAD_PROCID(&requestor, "some.app", 1);
    CHECK("relay: an application's directives build",
          PMIX_SUCCESS == prte_ds_relay_directives(in, 5, &requestor, &out, &nout));
    hit = relay_find(out, nout, PMIX_REQUESTOR, &count);
    CHECK("relay: an application is relayed as itself",
          1 == count && NULL != hit && PMIX_PROC == hit->value.type &&
          PMIX_CHECK_NSPACE(hit->value.data.proc->nspace, "some.app") &&
          1 == hit->value.data.proc->rank);
    hit = relay_find(out, nout, PMIX_USERID, &count);
    CHECK("relay: ...under the uid PMIx gave",
          1 == count && NULL != hit && claim == hit->value.data.uint32);
    hit = relay_find(out, nout, PMIX_REQUESTOR_PID, &count);
    CHECK("relay: ...and the pid PMIx gave",
          1 == count && NULL != hit && relpid == hit->value.data.pid);
    PMIX_INFO_FREE(out, nout);

    /* a pid that is not a real one stays behind: the far end's PMIx
     * refuses a relayed pid of 0 or less, and the request with it */
    PMIX_INFO_DESTRUCT(&in[4]);
    PMIX_INFO_LOAD(&in[4], PMIX_REQUESTOR_PID, &nopid, PMIX_PID);
    CHECK("relay: directives with a pid of 0 build",
          PMIX_SUCCESS == prte_ds_relay_directives(in, 7, &requestor, &out, &nout));
    hit = relay_find(out, nout, PMIX_REQUESTOR_PID, &count);
    CHECK("relay: a pid of 0 does not go out", 0 == count);
    CHECK("relay: ...and nothing is left blank in its place", 4 == nout);
    PMIX_INFO_FREE(out, nout);

    /* a request naming nobody goes as ours, and a pid with no uid to go
     * with is not ours to pass on */
    PMIX_INFO_DESTRUCT(&in[4]);
    PMIX_INFO_LOAD(&in[4], PMIX_REQUESTOR_PID, &relpid, PMIX_PID);
    CHECK("relay: directives with a pid and no uid build",
          PMIX_SUCCESS == prte_ds_relay_directives(&in[3], 4, &requestor, &out, &nout));
    hit = relay_find(out, nout, PMIX_USERID, &count);
    CHECK("relay: no uid given goes as our own",
          1 == count && NULL != hit && (uint32_t) prte_process_info.euid == hit->value.data.uint32);
    hit = relay_find(out, nout, PMIX_REQUESTOR_PID, &count);
    CHECK("relay: ...without the pid that came alone", 0 == count);
    PMIX_INFO_FREE(out, nout);

    for (count = 0; count < 7; count++) {
        PMIX_INFO_DESTRUCT(&in[count]);
    }
    reset_globals();
    return failures;
}

/* ------------------------------------------------------------------ */
/* progress threads                                                   */
/* ------------------------------------------------------------------ */

static int test_progress_thread_cpus(void)
{
    int failures = 0;
    int cpus[16];
    int n;

    /* A bare cpu number.  strtoul always returns a non-NULL end pointer, so
     * the old "if (NULL == dash)" test never fired: "3" went down the range
     * branch, which stepped the pointer past the terminating NUL and read
     * whatever followed the string. */
    n = prte_progress_thread_parse_cpus("3", cpus, 16);
    CHECK("cpus: a bare number yields exactly one cpu", 1 == n);
    CHECK("cpus: ...and it is the number given", 1 == n && 3 == cpus[0]);

    n = prte_progress_thread_parse_cpus("0", cpus, 16);
    CHECK("cpus: cpu 0 parses", 1 == n && 0 == cpus[0]);

    /* A range is inclusive of its upper bound: "0-3" is four cpus.  The old
     * loop was "k < end", so the last cpu of every range was dropped. */
    n = prte_progress_thread_parse_cpus("0-3", cpus, 16);
    CHECK("cpus: a range names all of its cpus", 4 == n);
    CHECK("cpus: ...in order",
          4 == n && 0 == cpus[0] && 1 == cpus[1] && 2 == cpus[2] && 3 == cpus[3]);

    n = prte_progress_thread_parse_cpus("5-5", cpus, 16);
    CHECK("cpus: a degenerate range is one cpu", 1 == n && 5 == cpus[0]);

    /* mixed list */
    n = prte_progress_thread_parse_cpus("1,4-6,9", cpus, 16);
    CHECK("cpus: a mixed list expands fully", 5 == n);
    CHECK("cpus: ...with the right members",
          5 == n && 1 == cpus[0] && 4 == cpus[1] && 5 == cpus[2] && 6 == cpus[3]
              && 9 == cpus[4]);

    /* garbage is rejected instead of silently binding to cpu 0 */
    CHECK("cpus: non-numeric input is rejected",
          0 > prte_progress_thread_parse_cpus("abc", cpus, 16));
    CHECK("cpus: a trailing dash is rejected",
          0 > prte_progress_thread_parse_cpus("2-", cpus, 16));
    CHECK("cpus: an inverted range is rejected",
          0 > prte_progress_thread_parse_cpus("7-2", cpus, 16));
    CHECK("cpus: trailing junk is rejected",
          0 > prte_progress_thread_parse_cpus("3x", cpus, 16));
    CHECK("cpus: NULL input is rejected",
          0 > prte_progress_thread_parse_cpus(NULL, cpus, 16));
    /* ...and the bound is honored rather than overrun */
    CHECK("cpus: a list larger than the buffer is refused",
          0 > prte_progress_thread_parse_cpus("0-99", cpus, 16));

    return failures;
}

/* ------------------------------------------------------------------ */
/* MCA parameter files                                                */
/* ------------------------------------------------------------------ */

/* The parameter files are applied by publishing their contents into the
 * environment, and an MCA variable reads its environment exactly once, when
 * it is first registered.  So the registration of everything that is not
 * itself needed to *find* the files has to happen after they are read.  It
 * did not: prte_init_minimum() registered every prte_* parameter - plus all
 * of RML, OOB and grpcomm - before preloading the files, so a value set in
 * mca-params.conf was read, published, and then ignored by the variable it
 * named.  The same line in the same file was honored or not depending only
 * on whether the variable behind it happened to be registered here or later,
 * at framework open.
 *
 * setup_paramfile() below runs before prte_init_util(), so the whole
 * ordering is what is under test.
 */
static const char *paramfile = "test_runtime_mca_params.conf";
static bool paramfile_written = false;

static void setup_paramfile(void)
{
    FILE *fp;

    fp = fopen(paramfile, "w");
    if (NULL == fp) {
        /* nothing to test against, and not worth failing the suite over -
         * test_paramfile_ordering reports the skip */
        return;
    }
    /* one core prte_* parameter, and one from each of the two subsystems
     * prte_register_params() registers on its way out */
    fprintf(fp, "# written by test_runtime\n");
    fprintf(fp, "prte_max_msg_size = 55\n");
    fprintf(fp, "rml_base_radix = 3\n");
    fprintf(fp, "prte_uniform_nodes = 1\n");
    fclose(fp);
    paramfile_written = true;

    /* replace the default list (the developer's own ~/.prte/mca-params.conf
     * must not be able to influence this) */
    setenv("PRTE_MCA_prte_param_files", paramfile, 1);
}

static int test_paramfile_ordering(void)
{
    int failures = 0;

    if (!paramfile_written) {
        fprintf(stderr, "SKIP [paramfile]: could not write %s\n", paramfile);
        return 0;
    }

    /* registered in prte_register_params() itself */
    CHECK("paramfile: a core prte_* param takes the file's value",
          55 == prte_oob_base.max_msg_size);
    CHECK("paramfile: a bool param takes the file's value", prte_homo_nodes);
    /* registered by prte_rml_register(), on the way out of the same call */
    CHECK("paramfile: an rml param takes the file's value", 3 == prte_rml_base.radix);

    return failures;
}

static int test_progress_thread_lifecycle(void)
{
    int failures = 0;
    prte_event_base_t *b1, *b2;

    b1 = prte_progress_thread_init("unit-test-thread");
    CHECK("thread: init returns an event base", NULL != b1);

    /* asking for the same name again hands back the same base rather than
     * starting a second thread */
    b2 = prte_progress_thread_init("unit-test-thread");
    CHECK("thread: the same name reuses the same base", b1 == b2);

    /* a different name is a different thread */
    b2 = prte_progress_thread_init("unit-test-other");
    CHECK("thread: a different name gets its own base", NULL != b2 && b1 != b2);

    CHECK("thread: pause succeeds", PRTE_SUCCESS == prte_progress_thread_pause("unit-test-thread"));
    /* resuming a running thread is refused; resuming a paused one works */
    CHECK("thread: resume restarts it",
          PRTE_SUCCESS == prte_progress_thread_resume("unit-test-thread"));
    CHECK("thread: resuming a running thread is refused",
          PRTE_ERR_RESOURCE_BUSY == prte_progress_thread_resume("unit-test-thread"));

    /* unknown names are reported, not silently accepted */
    CHECK("thread: pausing an unknown name is reported",
          PRTE_ERR_NOT_FOUND == prte_progress_thread_pause("no-such-thread"));
    CHECK("thread: resuming an unknown name is reported",
          PRTE_ERR_NOT_FOUND == prte_progress_thread_resume("no-such-thread"));
    CHECK("thread: finalizing an unknown name is reported",
          PRTE_ERR_NOT_FOUND == prte_progress_thread_finalize("no-such-thread"));

    CHECK("thread: finalize succeeds",
          PRTE_SUCCESS == prte_progress_thread_finalize("unit-test-thread"));
    CHECK("thread: the finalized name is gone",
          PRTE_ERR_NOT_FOUND == prte_progress_thread_pause("unit-test-thread"));
    CHECK("thread: the other thread survived",
          PRTE_SUCCESS == prte_progress_thread_finalize("unit-test-other"));

    return failures;
}

/* The process-wide worker pool.
 *
 * Two things are worth pinning.  The rotation must actually rotate: the
 * bases sit on a ring and each assignment pops the oldest and pushes it
 * straight back, so N successive requests must visit all N bases and the
 * (N+1)th must come back around to the first.  A cursor kept alongside the
 * ring is exactly what this replaced, and the failure it invites - a cursor
 * that no longer matches the pool's size - is what "walk it twice around"
 * catches.
 *
 * And the empty pool must still answer.  Every caller uses the result
 * unconditionally, so "no workers configured" has to hand back
 * prte_event_base rather than NULL.  (In this bare test process
 * prte_event_base has never been created, so compare against it rather than
 * asserting non-NULL.)
 */
static int test_worker_pool(void)
{
    int failures = 0, i, save = prte_num_worker_threads;
    prte_event_base_t *first[3], *evb;

    /* no workers: every assignment is the main progress thread */
    prte_num_worker_threads = 0;
    CHECK("pool: an empty pool starts", PRTE_SUCCESS == prte_worker_pool_init());
    CHECK("pool: an empty pool has no threads", 0 == prte_worker_pool_size());
    for (i = 0; i < 3; i++) {
        CHECK("pool: no workers means the main base",
              prte_event_base == prte_worker_pool_assign());
    }
    prte_worker_pool_finalize();

    /* a negative request is a request for none, not a ring sized -1 */
    prte_num_worker_threads = -4;
    CHECK("pool: a negative request starts", PRTE_SUCCESS == prte_worker_pool_init());
    CHECK("pool: a negative request clamps to none", 0 == prte_worker_pool_size());
    CHECK("pool: a negative request still answers",
          prte_event_base == prte_worker_pool_assign());
    prte_worker_pool_finalize();

    /* three workers */
    prte_num_worker_threads = 3;
    CHECK("pool: three workers start", PRTE_SUCCESS == prte_worker_pool_init());
    CHECK("pool: three workers recorded", 3 == prte_worker_pool_size());

    for (i = 0; i < 3; i++) {
        first[i] = prte_worker_pool_assign();
        CHECK("pool: an assignment is a real base", NULL != first[i]);
        CHECK("pool: an assignment is not the main base", prte_event_base != first[i]);
    }
    CHECK("pool: the first lap visits three distinct bases",
          first[0] != first[1] && first[1] != first[2] && first[0] != first[2]);

    /* second lap: same order, which is what makes it a rotation rather than
     * an arbitrary shuffle */
    for (i = 0; i < 3; i++) {
        evb = prte_worker_pool_assign();
        CHECK("pool: the rotation wraps in order", first[i] == evb);
    }

    /* asking again while the pool is up must not build a second one */
    CHECK("pool: init is idempotent", PRTE_SUCCESS == prte_worker_pool_init());
    CHECK("pool: init did not add threads", 3 == prte_worker_pool_size());

    prte_worker_pool_finalize();
    CHECK("pool: finalize leaves no threads", 0 == prte_worker_pool_size());
    CHECK("pool: a harvested pool falls back to the main base",
          prte_event_base == prte_worker_pool_assign());
    /* and finalizing twice is not a fault */
    prte_worker_pool_finalize();

    prte_num_worker_threads = save;
    return failures;
}

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* whom a message about a request is for                              */
/* ------------------------------------------------------------------ */

/* the procs a requester info array's PMIX_LOG_TARGET names, or NULL */
static const pmix_data_array_t *info_target(const pmix_info_t *info, size_t ninfo)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_LOG_TARGET) && PMIX_DATA_ARRAY == info[n].value.type) {
            return info[n].value.data.darray;
        }
    }
    return NULL;
}

/* does the array target exactly the one proc nspace:rank? */
static bool targets_only(const pmix_info_t *info, size_t ninfo, const char *nspace,
                         pmix_rank_t rank)
{
    const pmix_data_array_t *d = info_target(info, ninfo);
    const pmix_proc_t *p;

    if (NULL == d || PMIX_PROC != d->type || 1 != d->size) {
        return false;
    }
    p = (const pmix_proc_t *) d->array;
    return PMIX_CHECK_NSPACE(p->nspace, nspace) && rank == p->rank;
}

static const pmix_info_t *info_find(const pmix_info_t *info, size_t ninfo, const char *key)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], key)) {
            return &info[n];
        }
    }
    return NULL;
}

static void set_proxy(prte_job_t *jdata, const char *nspace, pmix_rank_t rank)
{
    pmix_proc_t proxy;

    PMIX_LOAD_PROCID(&proxy, nspace, rank);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY, PRTE_ATTR_GLOBAL, &proxy,
                       PMIX_PROC);
}

static int test_show_help_target(void)
{
    int failures = 0;
    prte_job_t *tool, *parent, *child, *own, *orphan, *self, *loopa, *loopb;
    pmix_info_t *info;
    size_t ninfo;
    pmix_proc_t who;
    const pmix_info_t *e;
    pmix_info_t ids[2];
    uint32_t u32;
    uid_t uid;
    gid_t gid;

    reset_globals();

    tool = make_job("sh.tool");
    PRTE_FLAG_SET(tool, PRTE_JOB_FLAG_TOOL);
    prte_set_job_data_object(tool);
    parent = make_job("sh.parent");
    set_proxy(parent, "sh.tool", 0);
    prte_set_job_data_object(parent);
    /* spawned by rank 3 of the parent job, which the tool started */
    child = make_job("sh.child");
    set_proxy(child, "sh.parent", 3);
    prte_set_job_data_object(child);
    /* the DVM's own: nobody asked for it */
    own = make_job("sh.own");
    prte_set_job_data_object(own);
    /* asked for by a process this DVM has no job for */
    orphan = make_job("sh.orphan");
    set_proxy(orphan, "sh.elsewhere", 5);
    prte_set_job_data_object(orphan);
    /* prterun: the HNP is the tool */
    self = make_job("sh.self");
    set_proxy(self, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    prte_set_job_data_object(self);
    /* two jobs that name each other - nothing makes one, but nothing may
     * spin on one either */
    loopa = make_job("sh.loopa");
    set_proxy(loopa, "sh.loopb", 0);
    prte_set_job_data_object(loopa);
    loopb = make_job("sh.loopb");
    set_proxy(loopb, "sh.loopa", 0);
    prte_set_job_data_object(loopb);

    CHECK("target: a tool's job",
          PRTE_SUCCESS == prte_requester_info_job(parent, &info, &ninfo) &&
          targets_only(info, ninfo, "sh.tool", 0));
    e = info_find(info, ninfo, PMIX_NSPACE);
    CHECK("target: duplicates are scoped to the job",
          NULL != e && PMIX_STRING == e->value.type &&
          0 == strcmp(e->value.data.string, "sh.parent"));
    CHECK("target: whose permissions travel with it",
          NULL != info_find(info, ninfo, PMIX_USERID) &&
          NULL != info_find(info, ninfo, PMIX_GRPID));
    CHECK("target: no requestor for a tool of ours",
          NULL == info_find(info, ninfo, PMIX_REQUESTOR));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: a spawned job reaches the tool at the top",
          PRTE_SUCCESS == prte_requester_info_job(child, &info, &ninfo) &&
          targets_only(info, ninfo, "sh.tool", 0));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: the DVM's own job has none",
          PRTE_SUCCESS == prte_requester_info_job(own, &info, &ninfo) &&
          NULL == info_target(info, ninfo));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: nor does no job",
          PRTE_SUCCESS == prte_requester_info_job(NULL, &info, &ninfo) &&
          NULL == info_target(info, ninfo));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: a requester with no job is itself",
          PRTE_SUCCESS == prte_requester_info_job(orphan, &info, &ninfo) &&
          targets_only(info, ninfo, "sh.elsewhere", 5) &&
          NULL == info_find(info, ninfo, PMIX_REQUESTOR));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: prterun's job is the HNP's",
          PRTE_SUCCESS == prte_requester_info_job(self, &info, &ninfo) &&
          targets_only(info, ninfo, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: a loop of jobs ends",
          PRTE_SUCCESS == prte_requester_info_job(loopa, &info, &ninfo) &&
          NULL != info_target(info, ninfo));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: a tool's own job is the tool",
          PRTE_SUCCESS == prte_requester_info_job(tool, &info, &ninfo) &&
          targets_only(info, ninfo, "sh.tool", PMIX_RANK_WILDCARD));
    PMIX_INFO_FREE(info, ninfo);

    PMIX_LOAD_PROCID(&who, "sh.tool", 0);
    CHECK("target: a tool's own request",
          PRTE_SUCCESS == prte_requester_info_proc(&who, 11, 12, &info, &ninfo) &&
          targets_only(info, ninfo, "sh.tool", 0));
    prte_requester_ids(info, ninfo, &uid, &gid);
    CHECK("target: the user and group given", 11 == uid && 12 == gid);
    PMIX_INFO_FREE(info, ninfo);

    PMIX_LOAD_PROCID(&who, "sh.parent", 1);
    CHECK("target: an application's request reaches its tool",
          PRTE_SUCCESS == prte_requester_info_proc(&who, 11, 12, &info, &ninfo) &&
          targets_only(info, ninfo, "sh.tool", 0));
    PMIX_INFO_FREE(info, ninfo);

    CHECK("target: no requester is the DVM",
          PRTE_SUCCESS == prte_requester_info_proc(NULL, 11, 12, &info, &ninfo) &&
          NULL == info_target(info, ninfo));
    PMIX_INFO_FREE(info, ninfo);

    /* the ids of an array that names none, or names them wrongly, are ours */
    prte_requester_ids(NULL, 0, &uid, &gid);
    CHECK("ids: none named is our own",
          prte_process_info.euid == uid && prte_process_info.egid == gid);
    PMIX_INFO_LOAD(&ids[0], PMIX_USERID, "7", PMIX_STRING);
    u32 = 8;
    PMIX_INFO_LOAD(&ids[1], PMIX_GRPID, &u32, PMIX_UINT32);
    prte_requester_ids(ids, 2, &uid, &gid);
    CHECK("ids: a user of the wrong type is not taken",
          prte_process_info.euid == uid && 8 == gid);
    PMIX_INFO_DESTRUCT(&ids[0]);
    PMIX_INFO_DESTRUCT(&ids[1]);

    reset_globals();
    return failures;
}

int main(void)
{
    int rc, failures = 0;
    pmix_status_t prc;

    /* must precede prte_init_util: it is the parameter-file handling inside
     * prte_init_minimum() that is under test */
    setup_paramfile();

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }
    /* several of the objects under test reference the event base through
     * their destructors (timers on a job, for one) */
    rc = prte_event_base_open();
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_event_base_open failed: %d\n", rc);
        return 1;
    }
    /* PMIx_Data_pack refuses to run until PMIx itself is up, and the wire
     * tests below go straight through it.  A daemon reaches this state via
     * PMIx_server_init, so do the same. */
    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(prc));
        return 1;
    }

    /* prte_session_t's destructor asks the ras base to release the
     * underlying allocation, and that walks prte_ras_base.selected_modules -
     * a list that does not exist until the framework is open */
    rc = pmix_mca_base_framework_open(&prte_ras_base_framework, PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "ras framework open failed: %d\n", rc);
        return 1;
    }
    setup_globals();
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "prte-hnp", 0);

    failures += test_job_registry();
    failures += test_session_registry();
    failures += test_session_pending();
    failures += test_session_granted_unset();
    failures += test_session_submitted_unset();
    failures += test_session_ownership();
    failures += test_session_job_backref();
    failures += test_proc_lookups();
    failures += test_proc_runtime_authority();
    failures += test_node_matching();
    failures += test_node_index();
    failures += test_node_copy();
    failures += test_app_copy();
    failures += test_map_copy();
    failures += test_pack_roundtrip();
    failures += test_pack_recovered_rank();
    failures += test_node_pack_roundtrip();
    failures += test_object_lifetimes();
    failures += test_session_teardown();
    failures += test_exit_status();
    failures += test_data_server_objects();
    failures += test_data_server_persistence();
    failures += test_data_server_range();
    failures += test_data_server_search_range();
    failures += test_data_server_access();
    failures += test_data_server_ownership();
    failures += test_data_server_requestor();
    failures += test_data_server_relay_directives();
    failures += test_data_server_collect();
    failures += test_data_server_cap();
    failures += test_data_server_purge_parked();
    failures += test_data_server_park_cap();
    failures += test_data_server_max_waiting();
    failures += test_data_server_wire_count();
    failures += test_data_server_access_refused();
    failures += test_count_fits();
    failures += test_count_fits_type();
    failures += test_data_server_unpublish_reach();
    failures += test_data_server_same_range();
    failures += test_data_server_named_uint8();
    failures += test_progress_thread_cpus();
    failures += test_progress_thread_lifecycle();
    failures += test_job_catchup_skips_pending_launch();
    failures += test_catchup_psets();
    failures += test_worker_pool();
    failures += test_paramfile_ordering();
    failures += test_show_help_target();

    if (paramfile_written) {
        unlink(paramfile);
    }

    (void) pmix_mca_base_framework_close(&prte_ras_base_framework);
    prte_event_base_close();
    PMIx_server_finalize();
    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all runtime unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d runtime unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
