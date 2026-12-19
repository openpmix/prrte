/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* A job's allocated nodes: the walk down to
 * job_resources.nodes.allocation, and the two callers that consume it. */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include <sys/wait.h>

#if PRTE_TESTBUILD_LAUNCHERS
#    include "src/mca/ras/base/testbuild_jansson.h"
#else
#    include <jansson.h>
#endif

#include "src/mca/errmgr/errmgr.h"
#include "src/util/pmix_output.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/prte_json_window.h"

#include "ras_slurm.h"
#include "ras_slurm_jansson.h"
#include "src/mca/common/slurm/common_slurm.h"

/*
 * How a job's allocated nodes are reported.
 *
 * The nodes sit three levels below the job, and each level skips every member
 * it was not asked for:
 *
 *     jobs[0]
 *       job_resources
 *         nodes
 *           count         what Slurm says the array holds
 *           allocation[]  one element per node, each carrying a bit for
 *                         every socket and every core of that node
 *
 * That is one handler per level, and then one call per node:
 *
 *     job_nodes_member  keeps threads_per_core, descends into job_resources
 *     resources_member  descends into nodes
 *     nodes_member      takes count, walks allocation
 *     alloc_element     parses one node and hands it to node_cb
 *
 * count_cb runs once with the count, before the first node, and may refuse.
 * node_cb runs once per node with that node's record, which is released as
 * soon as it returns.
 */
typedef int (*prte_ras_slurm_alloc_count_fn_t)(size_t node_count, void *cbdata);
typedef int (*prte_ras_slurm_alloc_node_fn_t)(size_t index, json_t *node_obj, void *cbdata);

typedef struct {
    prte_ras_slurm_alloc_count_fn_t count_cb;
    prte_ras_slurm_alloc_node_fn_t node_cb;
    void *cbdata;
    prte_ras_slurm_json_keep_t keep;
    size_t stated;              /* nodes/count, when the record gave one  */
    size_t seen;                /* elements handed to node_cb             */
    bool have_count;
    bool seen_resources;
    bool seen_allocation;
} prte_ras_slurm_alloc_walk_t;

static int prte_ras_slurm_json_alloc_element(prte_json_window_t *win, size_t index, void *cbdata)
{
    prte_ras_slurm_alloc_walk_t *walk = (prte_ras_slurm_alloc_walk_t *) cbdata;
    json_t *node_obj = NULL;
    int err = prte_ras_slurm_json_load(win, "an allocated node", &node_obj);

    if (PRTE_SUCCESS != err) {
        return err;
    }

    walk->seen++;
    err = walk->node_cb(index, node_obj, walk->cbdata);
    json_decref(node_obj);
    return err;
}

/*
 * Take the count Slurm states for the array.
 *
 * This is the only thing that lets a caller size anything up front. It is
 * Slurm's claim about the array and not a fact about it, so the walk checks
 * it against the elements it actually reads.
 */
static int prte_ras_slurm_json_take_node_count(prte_json_window_t *win,
                                               prte_ras_slurm_alloc_walk_t *walk)
{
    json_t *value = NULL;
    int err;

    if (walk->have_count) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    /* Named as a literal: key points into the window, and loading the value
     * is what lets the window reuse the room the name sits in. */
    err = prte_ras_slurm_json_load(win, "the node count", &value);

    if (PRTE_SUCCESS != err) {
        return err;
    }

    if (!json_is_integer(value) || 0 > json_integer_value(value)) {
        json_decref(value);
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    walk->stated = (size_t) json_integer_value(value);
    walk->have_count = true;
    json_decref(value);

    if (NULL != walk->count_cb) {
        return walk->count_cb(walk->stated, walk->cbdata);
    }

    return PRTE_SUCCESS;
}

/* Walk the array of allocated nodes, one element at a time. */
static int prte_ras_slurm_json_walk_allocation(prte_json_window_t *win,
                                               prte_ras_slurm_alloc_walk_t *walk)
{
    if (walk->seen_allocation) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    /* A caller that sizes something from the count needs it before the first
     * element, and Slurm prints it first. */
    if (NULL != walk->count_cb && !walk->have_count) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    walk->seen_allocation = true;
    return prte_json_window_walk_array(win, prte_ras_slurm_json_alloc_element, walk);
}

static int prte_ras_slurm_json_nodes_member(prte_json_window_t *win, const char *key, void *cbdata)
{
    prte_ras_slurm_alloc_walk_t *walk = (prte_ras_slurm_alloc_walk_t *) cbdata;

    if (0 == strcmp(key, "count")) {
        return prte_ras_slurm_json_take_node_count(win, walk);
    }

    if (0 == strcmp(key, "allocation")) {
        return prte_ras_slurm_json_walk_allocation(win, walk);
    }

    return prte_json_window_skip(win);
}

static int prte_ras_slurm_json_resources_member(prte_json_window_t *win, const char *key,
                                                void *cbdata)
{
    if (0 == strcmp(key, "nodes")) {
        return prte_json_window_walk_object(win, prte_ras_slurm_json_nodes_member, cbdata);
    }

    return prte_json_window_skip(win);
}

static int prte_ras_slurm_json_job_nodes_member(prte_json_window_t *win, const char *key,
                                                void *cbdata)
{
    prte_ras_slurm_alloc_walk_t *walk = (prte_ras_slurm_alloc_walk_t *) cbdata;

    if (0 == strcmp(key, "job_resources")) {
        if (walk->seen_resources) {
            return PRTE_ERR_JSON_PARSE_FAILURE;
        }

        walk->seen_resources = true;
        return prte_json_window_walk_object(win, prte_ras_slurm_json_resources_member, cbdata);
    }

    return prte_ras_slurm_json_keep_member(win, key, &walk->keep);
}

/*
 * Report a job's allocated nodes without holding its record.
 *
 * Each node's record is handed to node_cb and released before the next is
 * read, so the cost is one node rather than the job. count_cb, where given,
 * runs first with the count Slurm states, and the array is then required to
 * hold exactly that many.
 *
 * threads_per_core is a member of the job rather than of a node, and Slurm
 * prints it after the array, so it is only settled once the walk is done:
 * done is handed it, reading 1 where the record leaves it unset or
 * infinite. done is called once, with the outcome, if this returns
 * PRTE_SUCCESS; the other two only before it.
 *
 * @param[in]  slurm_jobid       Slurm job ID to query.
 * @param[in]  count_cb          called once with nodes/count; may be NULL.
 * @param[in]  node_cb           called once per allocated node.
 * @param[in]  cbdata            passed to both callbacks.
 * @param[in]  done              called with the outcome.
 * @param[in]  done_cbdata       passed to done.
 */
typedef void (*prte_ras_slurm_walked_fn_t)(int err, int threads_per_core, void *cbdata);

typedef struct {
    prte_ras_slurm_alloc_walk_t walk;
    char *jobid;
    prte_ras_slurm_walked_fn_t done;
    void *cbdata;
} prte_ras_slurm_alloc_read_t;

static void prte_ras_slurm_alloc_read_free(prte_ras_slurm_alloc_read_t *r)
{
    if (NULL != r->walk.keep.kept) {
        json_decref(r->walk.keep.kept);
    }
    free(r->jobid);
    free(r);
}

static void prte_ras_slurm_alloc_walked(int err, void *cbdata)
{
    prte_ras_slurm_alloc_read_t *r = (prte_ras_slurm_alloc_read_t *) cbdata;
    prte_ras_slurm_alloc_walk_t *walk = &r->walk;
    int64_t threads = 0;
    int threads_per_core = 1;

    if (PRTE_SUCCESS == err && !walk->seen_allocation) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
    }

    if (PRTE_SUCCESS == err && walk->have_count && walk->seen != walk->stated) {
        pmix_output(0, "ras:slurm:walk_alloc_nodes: job %s says it holds %lu nodes"
                       " but listed %lu.",
                    r->jobid, (unsigned long) walk->stated, (unsigned long) walk->seen);
        err = PRTE_ERR_JSON_PARSE_FAILURE;
    }

    if (PRTE_SUCCESS == err) {
        err = prte_ras_slurm_get_json_numobj_value(walk->keep.kept, "threads_per_core", &threads);

        /* Unset, infinite and out of range all read back as one thread. */
        if (PRTE_SUCCESS == err) {
            threads_per_core = (0 < threads && PRTE_SLURM_MAX_THREADS_PER_CORE >= threads)
                                   ? (int) threads
                                   : 1;
        }
    }

    r->done(err, threads_per_core, r->cbdata);
    prte_ras_slurm_alloc_read_free(r);
}

static int prte_ras_slurm_walk_alloc_nodes(const char *slurm_jobid,
                                           prte_ras_slurm_alloc_count_fn_t count_cb,
                                           prte_ras_slurm_alloc_node_fn_t node_cb, void *cbdata,
                                           prte_ras_slurm_walked_fn_t done, void *done_cbdata)
{
    static const char *const keys[] = {"threads_per_core", NULL};

    prte_ras_slurm_alloc_read_t *r;
    int err;

    if (NULL == node_cb || NULL == done || NULL == slurm_jobid) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    r = (prte_ras_slurm_alloc_read_t *) calloc(1, sizeof(*r));
    if (NULL == r) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    r->walk.count_cb = count_cb;
    r->walk.node_cb = node_cb;
    r->walk.cbdata = cbdata;
    r->walk.keep.keys = keys;
    r->walk.keep.kept = json_object();
    r->jobid = strdup(slurm_jobid);
    r->done = done;
    r->cbdata = done_cbdata;

    if (NULL == r->walk.keep.kept || NULL == r->jobid) {
        prte_ras_slurm_alloc_read_free(r);
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    err = prte_ras_slurm_json_start(slurm_jobid, prte_ras_slurm_json_job_nodes_member, &r->walk,
                                    prte_ras_slurm_alloc_walked, r);
    if (PRTE_SUCCESS != err) {
        prte_ras_slurm_alloc_read_free(r);
    }
    return err;
}

/*
 * One node as the allocation array describes it.
 *
 * The list is built whole before any prte_node_t is, so a record that fails
 * partway adds nothing to the caller's list.
 */
typedef struct {
    char *name;
    int core_count;
    int cpu_count;
} prte_ras_slurm_alloc_node_t;

typedef struct {
    prte_ras_slurm_alloc_node_t *nodes;
    size_t count;
    size_t cap;
} prte_ras_slurm_alloc_list_t;

static void prte_ras_slurm_alloc_list_destruct(prte_ras_slurm_alloc_list_t *list)
{
    size_t i;

    for (i = 0; i < list->count; i++) {
        free(list->nodes[i].name);
    }

    free(list->nodes);
    list->nodes = NULL;
    list->count = 0;
    list->cap = 0;
}

static int prte_ras_slurm_alloc_list_add(prte_ras_slurm_alloc_list_t *list, const char *name,
                                         int core_count, int cpu_count)
{
    char *name_dup;

    if (list->count == list->cap) {
        size_t cap = (0 == list->cap) ? 16 : list->cap * 2;
        prte_ras_slurm_alloc_node_t *grown = realloc(list->nodes, cap * sizeof(*grown));

        if (NULL == grown) {
            return PRTE_ERR_OUT_OF_RESOURCE;
        }

        list->nodes = grown;
        list->cap = cap;
    }

    name_dup = strdup(name);

    if (NULL == name_dup) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    list->nodes[list->count].name = name_dup;
    list->nodes[list->count].core_count = core_count;
    list->nodes[list->count].cpu_count = cpu_count;
    list->count++;

    return PRTE_SUCCESS;
}

/*
 * Turn a collected allocation into nodes the DVM can be grown onto.
 *
 * "cpus" is the number of hardware threads the node offers. To respect what
 * the original job asked for, slots are (allocated cores * threads_per_core)
 * held to that ceiling.
 */
static int prte_ras_slurm_alloc_list_to_nodes(prte_ras_slurm_alloc_list_t *list,
                                              int threads_per_core, pmix_list_t *node_list)
{
    size_t i;

    for (i = 0; i < list->count; i++) {
        prte_ras_slurm_alloc_node_t *entry = &list->nodes[i];
        prte_node_t *node;
        int slots;

        if (entry->core_count > INT_MAX / threads_per_core) {
            PRTE_ERROR_LOG(PRTE_ERR_JSON_PARSE_FAILURE);
            return PRTE_ERR_JSON_PARSE_FAILURE;
        }

        slots = entry->core_count * threads_per_core;

        if (slots > entry->cpu_count) {
            slots = entry->cpu_count;
        }

        node = PMIX_NEW(prte_node_t);

        if (NULL == node) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }

        /* These nodes are being added to a DVM that is already running, so
         * they must carry the mark the DVM extension selects on: a grow
         * launches daemons on the nodes in PRTE_NODE_STATE_ADDED and only
         * those (prte_plm_base_setup_virtual_machine). Handing them over as
         * plain UP - the state an initial discovery uses - left every node
         * Slurm granted us sitting in the pool with no daemon on it, so the
         * extend added resources the DVM could never use. The other producers
         * of a grow (ras/hosts, the no-scheduler insert path, and the
         * reused-node branch of this component) all mark ADDED for exactly
         * this reason. */
        node->state = PRTE_NODE_STATE_ADDED;
        node->name = entry->name;
        entry->name = NULL;
        node->slots_inuse = 0;
        node->slots_max = 0;
        node->slots = slots;
        /* derived from the allocation Slurm just granted - authoritative */
        PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);

        pmix_list_append(node_list, &node->super);

        PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
            "%s ras:slurm:add_modified_resources: discovered node %s with %d slots",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, node->slots));
    }

    return PRTE_SUCCESS;
}

/*
 * Fetch and parse Slurm job resource JSON and add allocated nodes and slots.
 *
 * Given a Slurm job ID, this function retrieves the job resource description,
 * validates the expected JSON structure, and creates one node entry for
 * each allocated node in the job.
 *
 * Slot calculation is based on the number of allocated cores found in the
 * socket/core status data, multiplied by the effective threads-per-core value,
 * and capped by cpus.count:
 *
 * slots = min(allocated_cores * threads_per_core, cpus.count)
 *
 * The resulting nodes are inserted into the provided node list.
 *
 * @param[in] slurm_jobid Slurm job ID.
 * @param[in,out] node_list. A pmix_list_t to add nodes to.
 */
/* One element of the allocation array: its name, and how many of its cores
 * Slurm marked allocated. */
static int prte_ras_slurm_collect_alloc_node(size_t index, json_t *node_obj, void *cbdata)
{
    prte_ras_slurm_alloc_list_t *collected = (prte_ras_slurm_alloc_list_t *) cbdata;
    int err = PRTE_SUCCESS;

    PRTE_HIDE_UNUSED_PARAMS(index);

    if (!json_is_object(node_obj)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    json_t *nodename = json_object_get(node_obj, "name");

    if (NULL == nodename || !json_is_string(nodename)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    const char *nodename_string = json_string_value(nodename);

    if (NULL == nodename_string || '\0' == nodename_string[0]) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    json_t *cpu_info = json_object_get(node_obj, "cpus");

    if (NULL == cpu_info || !json_is_object(cpu_info)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    json_t *cpu_count_obj = json_object_get(cpu_info, "count");

    if (NULL == cpu_count_obj || !json_is_integer(cpu_count_obj)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    json_int_t cpu_count_num = json_integer_value(cpu_count_obj);

    if (0 >= cpu_count_num || INT_MAX < cpu_count_num) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    int cpu_max_count = (int)cpu_count_num;

    int core_count = 0;

    json_t *sockets = json_object_get(node_obj, "sockets");

    if(NULL == sockets || !json_is_array(sockets)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    size_t socket_idx;
    json_t *socket_obj;

    json_array_foreach(sockets, socket_idx, socket_obj) {

        if (!json_is_object(socket_obj)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
        }

        json_t *cores = json_object_get(socket_obj, "cores");

        if (NULL == cores || !json_is_array(cores)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
        }

        size_t core_idx;
        json_t *core_obj;

        json_array_foreach(cores, core_idx, core_obj) {

        if(!json_is_object(core_obj)) {
            err = PRTE_ERR_JSON_PARSE_FAILURE;
            PRTE_ERROR_LOG(err);
            return err;
        }

        json_t *statuses = json_object_get(core_obj, "status");
        if (NULL == statuses || !json_is_array(statuses)) {
            err = PRTE_ERR_JSON_PARSE_FAILURE;
            PRTE_ERROR_LOG(err);
            return err;
        }

        size_t status_idx;
        json_t *status_obj;

        json_array_foreach(statuses, status_idx, status_obj) {

            if(!json_is_string(status_obj)) {
                err = PRTE_ERR_JSON_PARSE_FAILURE;
                PRTE_ERROR_LOG(err);
                return err;
            }

            if (0 == strcmp(json_string_value(status_obj), "ALLOCATED")) {
                core_count++;

                if(PRTE_SLURM_MAX_CORE_COUNT < core_count) {
                err = PRTE_ERR_JSON_PARSE_FAILURE;
                PRTE_ERROR_LOG(err);
                return err;
                }

                break;
            }
        }
        }
    }

    if(0 >= core_count) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    return prte_ras_slurm_alloc_list_add(collected, nodename_string, core_count,
                                        cpu_max_count);
}

typedef struct {
    prte_ras_slurm_alloc_list_t collected;
    pmix_list_t *node_list;
    prte_ras_slurm_done_fn_t done;
    void *cbdata;
} prte_ras_slurm_add_read_t;

static void prte_ras_slurm_added_walked(int err, int threads_per_core, void *cbdata)
{
    prte_ras_slurm_add_read_t *a = (prte_ras_slurm_add_read_t *) cbdata;

    if(PRTE_SUCCESS == err) {
        err = prte_ras_slurm_alloc_list_to_nodes(&a->collected, threads_per_core, a->node_list);
    }

    prte_ras_slurm_alloc_list_destruct(&a->collected);
    a->done(err, a->cbdata);
    free(a);
}

int prte_ras_slurm_add_modified_resources(const char *slurm_jobid, pmix_list_t *node_list,
                                          prte_ras_slurm_done_fn_t done, void *cbdata)
{
    prte_ras_slurm_add_read_t *a;
    uint32_t jobid_val;
    int err;

    if(NULL == slurm_jobid || NULL == node_list || NULL == done) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    err = prte_ras_slurm_convert_jobid(slurm_jobid, &jobid_val);

    if(PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    a = (prte_ras_slurm_add_read_t *) calloc(1, sizeof(*a));
    if (NULL == a) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    a->node_list = node_list;
    a->done = done;
    a->cbdata = cbdata;

    err = prte_ras_slurm_walk_alloc_nodes(slurm_jobid, NULL, prte_ras_slurm_collect_alloc_node,
                                          &a->collected, prte_ras_slurm_added_walked, a);
    if (PRTE_SUCCESS != err) {
        free(a);
    }

    return err;
}

/**
 * Synchronize a session's node list with a reduced Slurm allocation.
 *
 * The record is read first and the session's nodes matched against it only
 * once the whole of it is in: the walk collects the names Slurm lists, and
 * the session is consulted at the end, so nothing of the session is held
 * across the wait for scontrol. Its node count is taken at the start, so
 * that the count Slurm states can be judged as soon as it arrives, and taken
 * again at the end - a session whose nodes changed in between is refused
 * rather than matched against a record of what it was.
 *
 * Nodes no longer present in the allocation are handed to done in
 * removed_nodes, each still carrying the session's reference to it, which
 * done must drop. The array is the caller's only for the call.
 *
 * @param[in] slurm_jobid Slurm job identifier.
 * @param[in] session     Session to update; retained until done.
 */
typedef struct {
    prte_session_t *session;
    char *jobid;
    char **names;
    size_t session_nodes;
    prte_ras_slurm_detach_fn_t done;
    void *cbdata;
} prte_ras_slurm_detach_t;

static size_t prte_ras_slurm_session_node_count(prte_session_t *session)
{
    size_t n = 0;

    for (int i = 0; i < session->nodes->size; i++) {
        if (NULL != pmix_pointer_array_get_item(session->nodes, i)) {
            n++;
        }
    }
    return n;
}

static int prte_ras_slurm_detach_count(size_t node_count, void *cbdata)
{
    prte_ras_slurm_detach_t *detach = (prte_ras_slurm_detach_t *) cbdata;

    /* Sanity checks the matching below relies on. Slurm states this count
     * ahead of the nodes themselves, and the walk holds the list to it. */
    if (0 == node_count || 0 == detach->session_nodes || node_count >= detach->session_nodes) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    return PRTE_SUCCESS;
}

static int prte_ras_slurm_detach_node(size_t index, json_t *node_obj, void *cbdata)
{
    prte_ras_slurm_detach_t *detach = (prte_ras_slurm_detach_t *) cbdata;
    const char *nodename_string;
    json_t *nodename;
    int err;

    /* the walk holds the array to the stated count, which the count check
     * holds below the session's; this is the bound for a record that
     * states none */
    if (index >= detach->session_nodes) {
        err = PRTE_ERR_NOT_FOUND;
        PRTE_ERROR_LOG(err);
        return err;
    }

    if (!json_is_object(node_obj)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    nodename = json_object_get(node_obj, "name");

    if (NULL == nodename || !json_is_string(nodename)) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    nodename_string = json_string_value(nodename);

    if (NULL == nodename_string || '\0' == nodename_string[0]) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    if (PMIX_SUCCESS != PMIx_Argv_append_nosize(&detach->names, nodename_string)) {
        err = PRTE_ERR_OUT_OF_RESOURCE;
        PRTE_ERROR_LOG(err);
        return err;
    }

    return PRTE_SUCCESS;
}

/* Match the names the record listed against the session's nodes */
static int prte_ras_slurm_detach_match(prte_ras_slurm_detach_t *detach,
                                       pmix_pointer_array_t *removed_nodes)
{
    prte_session_t *session = detach->session;
    pmix_pointer_array_t matched_nodes, unmatched_nodes;
    int err = PRTE_SUCCESS;
    int i, j;

    if (prte_ras_slurm_session_node_count(session) != detach->session_nodes) {
        pmix_output(0, "ras:slurm:detach_nodes: the nodes of job %s changed while its"
                       " record was read; not detaching any.", detach->jobid);
        return PRTE_ERR_RESOURCE_BUSY;
    }

    PMIX_CONSTRUCT(&matched_nodes, pmix_pointer_array_t);
    PMIX_CONSTRUCT(&unmatched_nodes, pmix_pointer_array_t);

    for (i = 0; i < session->nodes->size; i++) {
        prte_node_t *node_ptr = (prte_node_t *)pmix_pointer_array_get_item(session->nodes, i);

        if (NULL != node_ptr) {
            pmix_pointer_array_add(&unmatched_nodes, node_ptr);
        }
    }

    for (size_t n = 0; NULL != detach->names && NULL != detach->names[n]; n++) {
        const char *nodename_string = detach->names[n];
        int session_node_idx = (int) n;
        bool found = false;

        /* find the equivalent node in the list of unmatched nodes.
         * We expect (but do not strictly require) the ordering here
         * to be favorable; i.e. node at index i should be the
         * one we are looking for */
        for (j = 0; j < unmatched_nodes.size; j++) {
            prte_node_t *curr = (prte_node_t *) pmix_pointer_array_get_item(&unmatched_nodes,
                                                                            session_node_idx);

            if (NULL != curr && NULL != curr->name && 0 == strcmp(curr->name, nodename_string)) {
                pmix_pointer_array_add(&matched_nodes, curr);
                pmix_pointer_array_set_item(&unmatched_nodes, session_node_idx, NULL);
                found = true;
                break;
            }

            if (++session_node_idx >= unmatched_nodes.size) {
                session_node_idx = 0;
            }
        }

        if (!found) {
            err = PRTE_ERR_NOT_FOUND;
            PRTE_ERROR_LOG(err);
            goto cleanup;
        }
    }

    /* success, clear out old entries and reconstruct the node list*/

    pmix_pointer_array_remove_all(session->nodes);

    for (i = 0; i < matched_nodes.size; i++) {
        prte_node_t *curr = (prte_node_t *)pmix_pointer_array_get_item(&matched_nodes, i);
        if(NULL != curr) {
            pmix_pointer_array_set_item(session->nodes, i, curr);
        }
    }

    pmix_pointer_array_remove_all(&matched_nodes);

    for (i = 0; i < unmatched_nodes.size; i++) {
        prte_node_t *curr = (prte_node_t *)pmix_pointer_array_get_item(&unmatched_nodes, i);
        if(NULL != curr) {
            pmix_pointer_array_add(removed_nodes, curr);
        }
    }

    pmix_pointer_array_remove_all(&unmatched_nodes);

cleanup:

    PMIX_DESTRUCT(&matched_nodes);
    PMIX_DESTRUCT(&unmatched_nodes);

    return err;
}

static void prte_ras_slurm_detach_free(prte_ras_slurm_detach_t *detach)
{
    PMIX_RELEASE(detach->session);
    free(detach->jobid);
    PMIx_Argv_free(detach->names);
    free(detach);
}

static void prte_ras_slurm_detach_walked(int err, int threads_per_core, void *cbdata)
{
    prte_ras_slurm_detach_t *detach = (prte_ras_slurm_detach_t *) cbdata;
    pmix_pointer_array_t removed_nodes;
    PRTE_HIDE_UNUSED_PARAMS(threads_per_core);

    PMIX_CONSTRUCT(&removed_nodes, pmix_pointer_array_t);
    if (PRTE_SUCCESS == err) {
        err = prte_ras_slurm_detach_match(detach, &removed_nodes);
    }
    detach->done(err, &removed_nodes, detach->cbdata);
    PMIX_DESTRUCT(&removed_nodes);
    prte_ras_slurm_detach_free(detach);
}

int prte_ras_slurm_detach_nodes(const char *slurm_jobid, prte_session_t *session,
                                prte_ras_slurm_detach_fn_t done, void *cbdata)
{
    prte_ras_slurm_detach_t *detach;
    int err;

    if (NULL == slurm_jobid || NULL == done ||
        NULL == session || NULL == session->nodes) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    err = prte_ras_slurm_validate_jobid(slurm_jobid);

    if(PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    detach = (prte_ras_slurm_detach_t *) calloc(1, sizeof(*detach));
    if (NULL == detach || NULL == (detach->jobid = strdup(slurm_jobid))) {
        free(detach);
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    PMIX_RETAIN(session);
    detach->session = session;
    detach->session_nodes = prte_ras_slurm_session_node_count(session);
    detach->done = done;
    detach->cbdata = cbdata;

    err = prte_ras_slurm_walk_alloc_nodes(slurm_jobid, prte_ras_slurm_detach_count,
                                          prte_ras_slurm_detach_node, detach,
                                          prte_ras_slurm_detach_walked, detach);
    if (PRTE_SUCCESS != err) {
        prte_ras_slurm_detach_free(detach);
    }

    return err;
}
