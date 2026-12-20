/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2017 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2013-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#    include <arpa/inet.h>
#endif
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "src/include/prte_socket_errno.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/rmaps/base/base.h"
#include "src/mca/state/state.h"
#include "src/runtime/prte_globals.h"
#include "src/util/proc_info.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"

#include "ras_slurm.h"
#include "src/mca/common/slurm/common_slurm.h"
#include "src/mca/ras/base/base.h"

#define PRTE_SLURM_DYN_MAX_SIZE 256

/*
 * API functions
 */
static int init(void);
static int prte_ras_slurm_allocate(prte_job_t *jdata, pmix_list_t *nodes);
static pmix_status_t modify(prte_pmix_server_req_t *req);
static int prte_ras_slurm_finalize(void);

/*
 * RAS slurm module
 */
prte_ras_base_module_t prte_ras_slurm_module = {
    .scheduler_owned = true,
    .init = init,
    .allocate = prte_ras_slurm_allocate,
    .modify = modify,
    .shrink_complete = prte_ras_slurm_shrink_complete,
    .finalize = prte_ras_slurm_finalize
};

/* Local functions */
static int prte_ras_slurm_discover(char *regexp, char *tasks_per_node, size_t max_nodes,
                                   pmix_list_t *nodelist);
static int prte_ras_slurm_parse_ranges(char *base, char *ranges, char ***nodelist, size_t *room);
static int prte_ras_slurm_parse_range(char *base, char *range, char ***nodelist, size_t *room);

pmix_list_t *prte_slurm_session_stack = NULL;

static void session_stack_item_des(prte_session_stack_item_t *p)
{
    if (NULL != p->session) {
        PMIX_RELEASE(p->session);
    }
}
PMIX_CLASS_INSTANCE(prte_session_stack_item_t,
                    pmix_list_item_t,
                    NULL,
                    session_stack_item_des);

static bool check_taint(char *name, char *evar)
{
    int n;

    for (n=0; n < prte_mca_ras_slurm_component.max_length; n++) {
        if ('\0' == evar[n]) {
            return false;
        }
    }

    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "tainted-envar", true,
                   name, prte_mca_ras_slurm_component.max_length);
    return true;
}

/* init the module */
static int init(void)
{
    int err = PRTE_SUCCESS;

    prte_slurm_session_stack = PMIX_NEW(pmix_list_t);

    if(NULL == prte_slurm_session_stack) {
        err = PRTE_ERR_OUT_OF_RESOURCE;
        PRTE_ERROR_LOG(err);
        goto cleanup;
    }

    err = prte_ras_slurm_modify_release_init();
    if (PRTE_SUCCESS != err) {
        goto cleanup;
    }

    err = prte_ras_slurm_modify_cancel_init();
    if (PRTE_SUCCESS != err) {
        goto cleanup;
    }

    err = prte_ras_slurm_modify_extend_init();
    if (PRTE_SUCCESS != err) {
        goto cleanup;
    }

cleanup:

    if (PRTE_SUCCESS != err) {
        prte_ras_slurm_modify_release_finalize();
        prte_ras_slurm_modify_cancel_finalize();
        prte_ras_slurm_modify_extend_finalize();
        if (NULL != prte_slurm_session_stack) {
            PMIX_RELEASE(prte_slurm_session_stack);
            prte_slurm_session_stack = NULL;
        }
    }

    return err;
}

/**
 * Discover available (pre-allocated) nodes.  Allocate the
 * requested number of nodes/process slots to the job.
 *
 */
static int prte_ras_slurm_allocate(prte_job_t *jdata, pmix_list_t *nodes)
{
    int ret;
    char *regexp;
    char *tasks_per_node, *node_tasks;
    char *nnodes, *end;
    unsigned long v;
    size_t max_nodes = (size_t) INT_MAX;
    char *slurm_jobid;
    prte_session_t *session;
    PRTE_HIDE_UNUSED_PARAMS(jdata);

    if (NULL == (slurm_jobid = prte_common_slurm_jobid())) {
        return PRTE_ERR_TAKE_NEXT_OPTION;
    }

    session = prte_get_session_object_from_id(slurm_jobid);

    /* we have already discovered these resources. Note that
     * SLURM_NODELIST provides per-job information, so the output
     * is always the same, even from distinct job steps */
    if(NULL != session) {
        return PRTE_EXISTS;
    }

    regexp = getenv("SLURM_NODELIST");
    if (NULL == regexp) {
        prte_show_help_job(jdata, "help-ras-slurm.txt", "slurm-env-var-not-found", 1,
                           "SLURM_NODELIST");
        return PRTE_ERR_NOT_FOUND;
    }
    // check for length violation - untaint the envar value
    if (check_taint("SLURM_NODELIST", regexp)) {
        return PRTE_ERR_BAD_PARAM;
    }

    if (prte_mca_ras_slurm_component.use_all) {
        /* this is an oddball case required for debug situations where
         * a tool is started that will then call mpirun. In this case,
         * Slurm will assign only 1 tasks/per node to the tool, but
         * we want mpirun to use the entire allocation. They don't give
         * us a specific variable for this purpose, so we have to fudge
         * a bit - but this is a special edge case, and we'll live with it */
        tasks_per_node = getenv("SLURM_JOB_CPUS_PER_NODE");
        if (NULL == tasks_per_node) {
            /* couldn't find any version - abort */
            prte_show_help_job(jdata, "help-ras-slurm.txt", "slurm-env-var-not-found", 1,
                               "SLURM_JOB_CPUS_PER_NODE");
            return PRTE_ERR_NOT_FOUND;
        }
        if (check_taint("SLURM_JOB_CPUS_PER_NODE", tasks_per_node)) {
            return PRTE_ERR_BAD_PARAM;
        }

        node_tasks = strdup(tasks_per_node);
        if (NULL == node_tasks) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }

    } else {
        /* get the number of process slots we were assigned on each node */
        tasks_per_node = getenv("SLURM_TASKS_PER_NODE");
        if (NULL == tasks_per_node) {
            /* couldn't find any version - abort */
            prte_show_help_job(jdata, "help-ras-slurm.txt", "slurm-env-var-not-found", 1,
                               "SLURM_TASKS_PER_NODE");
            return PRTE_ERR_NOT_FOUND;
        }
        if (check_taint("SLURM_TASKS_PER_NODE", tasks_per_node)) {
            return PRTE_ERR_BAD_PARAM;
        }

        node_tasks = strdup(tasks_per_node);
        if (NULL == node_tasks) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        /* SLURM_CPUS_PER_TASK is not read: nothing here uses it (see
         * AGENTS.md), and an allocation is not refused over a variable
         * whose value does not matter */
    }

    /* The job's node count bounds how many names the nodelist may expand
     * to: a range is otherwise held only at INT_MAX, and "n[0-2147483647]"
     * would be expanded name by name until memory ran out */
    nnodes = getenv("SLURM_NNODES");
    if (NULL != nnodes) {
        if (check_taint("SLURM_NNODES", nnodes)) {
            free(node_tasks);
            return PRTE_ERR_BAD_PARAM;
        }
        errno = 0;
        v = strtoul(nnodes, &end, 10);
        if (!isdigit((unsigned char) nnodes[0]) || '\0' != *end || 0 != errno || 0 == v ||
            (unsigned long) INT_MAX < v) {
            prte_show_help_job(jdata, "help-ras-slurm.txt", "slurm-env-var-bad-value", 1, regexp,
                               node_tasks, "SLURM_NNODES");
            free(node_tasks);
            return PRTE_ERR_BAD_PARAM;
        }
        max_nodes = (size_t) v;
    }

    ret = prte_ras_slurm_discover(regexp, node_tasks, max_nodes, nodes);
    free(node_tasks);
    if (PRTE_SUCCESS != ret) {
        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                             "%s ras:slurm:allocate: discover failed!",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        return ret;
    }

    /* tag each node with the job ID so we can fetch it later */
    ret = prte_ras_slurm_tag_node_allocation(slurm_jobid, nodes);

    if(PRTE_SUCCESS != ret) {
        return ret;
    }

    /* assign the nodes to a new session, allowing us to identify
     * all members of the group later */
    ret = prte_ras_slurm_assign_new_session(slurm_jobid, NULL, nodes, false);
    
    if(PRTE_SUCCESS != ret) {
        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                             "%s ras:slurm:allocate: failed to assign new session",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        return ret;
    }

    /* record the number of allocated nodes */
    prte_num_allocated_nodes = pmix_list_get_size(nodes);

    /* All done */

    PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                         "%s ras:slurm:allocate: success", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
    return PRTE_SUCCESS;
}

static pmix_status_t modify(prte_pmix_server_req_t *req)
{
    int err = PRTE_SUCCESS;

    /* PMIX_ALLOC_NEW is a synonym for PMIX_ALLOC_EXTEND here: Slurm cannot
     * grow an allocation in place, so an extend is always a second, disjoint
     * job - "new" to the scheduler - that the DVM then spans.
     *
     * Both are claimed outright, and a grow this component cannot ask Slurm
     * for is refused rather than passed on: inside a Slurm allocation there
     * is no next module that could legitimately serve it. */
    if(PMIX_ALLOC_EXTEND == req->allocdir || PMIX_ALLOC_NEW == req->allocdir) {
        err = prte_ras_slurm_serve_extend_req(req);
        req->pstatus = prte_pmix_convert_rc(err);
    } else if(PMIX_ALLOC_RELEASE == req->allocdir) {
        err = prte_ras_slurm_serve_release_req(req);
        if (PRTE_ERR_OP_IN_PROGRESS == err) {
            /* We don't want to touch req->pstatus at this stage
             * as it may be freed by the callback */
            return PMIX_SUCCESS;
        }
        req->pstatus = prte_pmix_convert_rc(err);
    } else if(PMIX_ALLOC_REQ_CANCEL == req->allocdir) {
        err = prte_ras_slurm_serve_cancel_req(req);
        req->pstatus = prte_pmix_convert_rc(err);
    } else {
        req->pstatus = PMIX_ERR_NOT_SUPPORTED;
    }

    /* Success at this stage means the request was served atomically.
    * Return PMIX_OPERATION_SUCCEEDED so the RAS base completes the
    * request instead of waiting for an asynchronous callback.
    */
    if (PMIX_SUCCESS == req->pstatus) {
        return PMIX_OPERATION_SUCCEEDED;
    }

    return req->pstatus;
}

static int prte_ras_slurm_finalize(void)
{
    /* The event loop has stopped, so from here a command is waited for */
    prte_ras_slurm_cmds_finalizing();
    /* Cancel first: scancel is what gives the resources back, and killing a
     * salloc child is not */
    prte_ras_slurm_modify_cancel_finalize();
    prte_ras_slurm_modify_extend_finalize();
    prte_ras_slurm_modify_release_finalize();
    if (NULL != prte_slurm_session_stack) {
        prte_ras_slurm_drain_session_stack();
        PMIX_RELEASE(prte_slurm_session_stack);
        prte_slurm_session_stack = NULL;
    }
    /* Last, after every scancel: the salloc children still running */
    prte_ras_slurm_cmds_finalize();
    return PRTE_SUCCESS;
}

/**
 * Discover the available resources.
 *
 * In order to fully support slurm, we need to be able to handle
 * node regexp/task_per_node strings such as:
 * foo,bar    5,3
 * foo        5
 * foo[2-10,12,99-105],bar,foobar[3-11] 2(x10),5,100(x16)
 *
 * @param *regexp A node regular expression from SLURM (i.e. SLURM_NODELIST)
 * @param *tasks_per_node A tasks per node expression from SLURM
 *                        (i.e. SLURM_TASKS_PER_NODE)
 * @param *nodelist A list which has already been constucted to return
 *                  the found nodes in
 */
static int prte_ras_slurm_discover(char *regexp, char *tasks_per_node, size_t max_nodes,
                                   pmix_list_t *nodelist)
{
    int i, j, len, ret, count, reps, num_nodes;
    long lv;
    bool bad = false;
    char *base, **names = NULL;
    char *begptr, *endptr, *orig;
    int *slots;
    bool found_range = false;
    bool more_to_come = false;
    size_t room = max_nodes;  /* names the list may still add */

    orig = base = strdup(regexp);
    if (NULL == base) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                         "%s ras:slurm:allocate:discover: checking nodelist: %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), regexp));

    do {
        /* Find the base */
        len = strlen(base);
        for (i = 0; i <= len; ++i) {
            if (base[i] == '[') {
                /* we found a range. this gets dealt with below */
                base[i] = '\0';
                found_range = true;
                break;
            }
            if (base[i] == ',') {
                /* we found a singleton node, and there are more to come */
                base[i] = '\0';
                found_range = false;
                more_to_come = true;
                break;
            }
            if (base[i] == '\0') {
                /* we found a singleton node */
                found_range = false;
                more_to_come = false;
                break;
            }
        }
        if (i == 0) {
            /* we found a special character at the beginning of the string */
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "slurm-env-var-bad-value", 1, regexp,
                           tasks_per_node, "SLURM_NODELIST");
            PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
            free(orig);
            return PRTE_ERR_BAD_PARAM;
        }

        if (found_range) {
            /* If we found a range, now find the end of the range */
            for (j = i; j < len; ++j) {
                if (base[j] == ']') {
                    base[j] = '\0';
                    break;
                }
            }
            if (j >= len) {
                /* we didn't find the end of the range */
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "slurm-env-var-bad-value", 1, regexp,
                               tasks_per_node, "SLURM_NODELIST");
                PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
                free(orig);
                return PRTE_ERR_BAD_PARAM;
            }

            ret = prte_ras_slurm_parse_ranges(base, base + i + 1, &names, &room);
            if (PRTE_ERR_VALUE_OUT_OF_BOUNDS == ret) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "slurm-nodelist-too-many", 1,
                               regexp, (unsigned long) max_nodes);
                PMIx_Argv_free(names);
                free(orig);
                return PRTE_ERR_BAD_PARAM;
            }
            if (PRTE_SUCCESS != ret) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "slurm-env-var-bad-value", 1, regexp,
                               tasks_per_node, "SLURM_NODELIST");
                PRTE_ERROR_LOG(ret);
                PMIx_Argv_free(names);
                free(orig);
                return ret;
            }
            if (base[j + 1] == ',') {
                more_to_come = true;
                base = &base[j + 2];
            } else if (base[j + 1] == '\0') {
                more_to_come = false;
            } else {
                /* anything else after the range would be silently lost */
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "slurm-env-var-bad-value", 1, regexp,
                               tasks_per_node, "SLURM_NODELIST");
                PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
                PMIx_Argv_free(names);
                free(orig);
                return PRTE_ERR_BAD_PARAM;
            }
        } else {
            /* If we didn't find a range, just add the node */

            PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                                 "%s ras:slurm:allocate:discover: found node %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), base));

            if (0 == room) {
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "slurm-nodelist-too-many", 1,
                               regexp, (unsigned long) max_nodes);
                PMIx_Argv_free(names);
                free(orig);
                return PRTE_ERR_BAD_PARAM;
            }
            --room;
            if (PRTE_SUCCESS != (ret = PMIx_Argv_append_nosize(&names, base))) {
                PRTE_ERROR_LOG(ret);
                PMIx_Argv_free(names);
                free(orig);
                return ret;
            }
            /* set base equal to the (possible) next base to look at */
            base = &base[i + 1];
        }
    } while (more_to_come);

    free(orig);

    num_nodes = PMIx_Argv_count(names);

    /* Find the number of slots per node */

    slots = malloc(sizeof(int) * num_nodes);
    if (NULL == slots) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        PMIx_Argv_free(names);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    memset(slots, 0, sizeof(int) * num_nodes);

    orig = begptr = strdup(tasks_per_node);
    if (NULL == begptr) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        free(slots);
        PMIx_Argv_free(names);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    j = 0;
    while (begptr) {
        /* a count of slots, optionally repeated: "4" or "4(x3)" */
        errno = 0;
        lv = strtol(begptr, &endptr, 10);
        if (endptr == begptr || 0 != errno || 0 > lv || INT_MAX < lv) {
            bad = true;
            break;
        }
        count = (int) lv;
        if ((endptr[0] == '(') && (endptr[1] == 'x')) {
            begptr = endptr + 2;
            errno = 0;
            lv = strtol(begptr, &endptr, 10);
            if (endptr == begptr || 0 != errno || 1 > lv || INT_MAX < lv) {
                bad = true;
                break;
            }
            reps = (int) lv;
            if (endptr[0] == ')') {
                endptr++;
            }
        } else {
            reps = 1;
        }

        /**
         * TBP: it seems like it would be an error to have more slot
         * descriptions than nodes. Turns out that this valid, and SLURM will
         * return such a thing. For instance, if I did:
         * srun -A -N 30 -w odin001
         * I would get SLURM_NODELIST=odin001 SLURM_TASKS_PER_NODE=4(x30)
         * That is, I am allocated 30 nodes, but since I only requested
         * one specific node, that's what is in the nodelist.
         * I'm not sure this is what users would expect, but I think it is
         * more of a SLURM issue than a prte issue, since SLURM is OK with it,
         * I'm ok with it
         */
        for (i = 0; i < reps && j < num_nodes; i++) {
            slots[j++] = count;
        }

        if (*endptr == ',') {
            begptr = endptr + 1;
        } else if (*endptr == '\0' || j >= num_nodes) {
            break;
        } else {
            bad = true;
            break;
        }
    }
    if (bad) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-ras-slurm.txt", "slurm-env-var-bad-value", 1, regexp,
                       tasks_per_node, "SLURM_TASKS_PER_NODE");
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        free(slots);
        free(orig);
        PMIx_Argv_free(names);
        return PRTE_ERR_BAD_PARAM;
    }

    free(orig);

    /* Convert the argv of node names to a list of node_t's */

    for (i = 0; NULL != names && NULL != names[i]; ++i) {
        prte_node_t *node;

        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                             "%s ras:slurm:allocate:discover: adding node %s (%d slot%s)",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), names[i], slots[i],
                             (1 == slots[i]) ? "" : "s"));

        node = PMIX_NEW(prte_node_t);
        if (NULL == node) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
            free(slots);
            PMIx_Argv_free(names);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        node->name = strdup(names[i]);
        node->state = PRTE_NODE_STATE_UP;
        node->slots_inuse = 0;
        node->slots_max = 0;
        node->slots = slots[i];
        /* This count came from the scheduler, so it is authoritative: mark it
         * given or the launch path will discard it and re-derive the node's
         * size from its core count, silently handing the job more slots than
         * SLURM allocated and hiding real oversubscription from the mapper. */
        PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
        pmix_list_append(nodelist, &node->super);
    }
    free(slots);
    PMIx_Argv_free(names);

    /* All done */
    return ret;
}

/*
 * Parse one or more ranges in a set
 *
 * @param base     The base text of the node name
 * @param *ranges  A pointer to a range. This can contain multiple ranges
 *                 (i.e. "1-3,10" or "5" or "9,0100-0130,250")
 * @param ***names An argv array to add the newly discovered nodes to
 * @param *room    How many more names may be added; reduced by those added
 */
static int prte_ras_slurm_parse_ranges(char *base, char *ranges, char ***names, size_t *room)
{
    int i, len, ret;
    char *start, *orig;

    /* Look for commas, the separator between ranges */

    len = strlen(ranges);
    for (orig = start = ranges, i = 0; i < len; ++i) {
        if (',' == ranges[i]) {
            ranges[i] = '\0';
            ret = prte_ras_slurm_parse_range(base, start, names, room);
            if (PRTE_SUCCESS != ret) {
                return ret;
            }
            start = ranges + i + 1;
        }
    }

    /* Pick up the last range, if it exists */

    if (start < orig + len) {

        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                             "%s ras:slurm:allocate:discover: parse range %s (2)",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), start));

        ret = prte_ras_slurm_parse_range(base, start, names, room);
        if (PRTE_SUCCESS != ret) {
            return ret;
        }
    }

    /* All done */
    return PRTE_SUCCESS;
}

/*
 * Parse a single range in a set and add the full names of the nodes
 * found to the names argv
 *
 * @param base     The base text of the node name
 * @param *ranges  A pointer to a single range. (i.e. "1-3" or "5")
 * @param ***names An argv array to add the newly discovered nodes to
 * @param *room    How many more names may be added; a range naming more
 *                 is refused with PRTE_ERR_VALUE_OUT_OF_BOUNDS before any
 *                 of it is added
 */
/* read one node index of a range: digits, no larger than a node count
 * can be - so the loop over the range always ends */
static bool range_number(const char *p, size_t *val)
{
    char *end;
    unsigned long v;

    errno = 0;
    v = strtoul(p, &end, 10);
    if (end == p || 0 != errno || (unsigned long) INT_MAX < v) {
        return false;
    }
    *val = (size_t) v;
    return true;
}

static int prte_ras_slurm_parse_range(char *base, char *range, char ***names, size_t *room)
{
    char *str, temp1[BUFSIZ];
    size_t i, j, start, end;
    size_t base_len, len, num_len;
    size_t num_str_len;
    bool found;
    int ret;

    len = strlen(range);
    base_len = strlen(base);
    /* Silence compiler warnings; start and end are always assigned
       properly, below */
    start = end = 0;

    /* Look for the beginning of the first number */

    for (found = false, i = 0; i < len; ++i) {
        if (isdigit((unsigned char) range[i])) {
            if (!found) {
                if (!range_number(range + i, &start)) {
                    break;
                }
                found = true;
                break;
            }
        }
    }
    if (!found) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        return PRTE_ERR_NOT_FOUND;
    }

    /* Look for the end of the first number */

    for (found = false, num_str_len = 0; i < len; ++i, ++num_str_len) {
        if (!isdigit((int) range[i])) {
            break;
        }
    }

    /* Was there no range, just a single number? */

    if (i >= len) {
        end = start;
        found = true;
    }

    /* Nope, there was a range.  Look for the beginning of the second
       number */

    else {
        for (; i < len; ++i) {
            if (isdigit((unsigned char) range[i])) {
                found = range_number(range + i, &end);
                break;
            }
        }
    }
    if (!found || end < start) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        return PRTE_ERR_NOT_FOUND;
    }
    /* both ends are at most INT_MAX, so this cannot wrap */
    if (end - start + 1 > *room) {
        return PRTE_ERR_VALUE_OUT_OF_BOUNDS;
    }
    *room -= end - start + 1;

    /* Make strings for all values in the range */

    len = base_len + num_str_len + 32;
    str = malloc(len);
    if (NULL == str) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    strcpy(str, base);
    for (i = start; i <= end; ++i) {
        str[base_len] = '\0';
        snprintf(temp1, BUFSIZ - 1, "%lu", (long) i);

        /* Do we need zero pading? */

        if ((num_len = strlen(temp1)) < num_str_len) {
            for (j = base_len; j < base_len + (num_str_len - num_len); ++j) {
                str[j] = '0';
            }
            str[j] = '\0';
        }
        strcat(str, temp1);
        ret = PMIx_Argv_append_nosize(names, str);
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            free(str);
            return ret;
        }
    }
    free(str);

    /* All done */
    return PRTE_SUCCESS;
}


/*
 * Validate that a Slurm job ID is valid according to expected syntax
 *
 * A valid Slurm job ID must be non-NULL, non-empty, must not exceed
 * PRTE_SLURM_JOB_ID_MAX_LEN characters, and must contain only decimal digits.
 *
 * @param[in] slurm_jobid  Null-terminated Slurm job ID string to validate.
 */
int prte_ras_slurm_validate_jobid(const char *slurm_jobid) {

    if (NULL == slurm_jobid) {
        return PRTE_ERR_BAD_PARAM;
    }

    size_t id_len = strnlen(slurm_jobid, PRTE_SLURM_JOB_ID_MAX_LEN+1);
    if (0 == id_len || id_len > PRTE_SLURM_JOB_ID_MAX_LEN) {
        return PRTE_ERR_BAD_PARAM;
    }

    for (size_t i = 0; i < id_len; ++i) {
        if (!isdigit((unsigned char)slurm_jobid[i])) {
            return PRTE_ERR_BAD_PARAM;
        }
    }

    return PRTE_SUCCESS;
}

/*
 * Validate that a Slurm hostname does not contain unexpected characters.
 *
 * A valid Slurm hostname must be non-NULL, non-empty, must not exceed
 * PRTE_SLURM_HOSTNAME_MAX_LEN characters, and may contain only characters
 * from a restricted allowlist.
 *
 * @param[in] hostname  Null-terminated Slurm hostname string to validate.
 */
int prte_ras_slurm_validate_hostname(const char *hostname)
{
    if (NULL == hostname) {
        return PRTE_ERR_BAD_PARAM;
    }

    size_t len = strnlen(hostname, PRTE_SLURM_HOSTNAME_MAX_LEN + 1);
    if (0 == len || len > PRTE_SLURM_HOSTNAME_MAX_LEN) {
        return PRTE_ERR_BAD_PARAM;
    }

    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char) hostname[i];

        if (!(isalnum(c) ||
              c == '-' || c == '_' || c == '.' ||
              c == '+' || c == ':' || c == '@' ||
              c == '%' || c == '=')) {
            return PRTE_ERR_BAD_PARAM;
        }
    }

    return PRTE_SUCCESS;
}

/*
 * Convert a Slurm job ID string to uint32_t.
 *
 * Expects a strictly decimal, non-negative string.
 *
 * @param[in]  slurm_jobid           Input string containing digits only.
 * @param[out] slurm_jobid_numeric   Converted value.
 */
int prte_ras_slurm_convert_jobid(const char *slurm_jobid, uint32_t *slurm_jobid_numeric) {

    if (NULL == slurm_jobid || NULL == slurm_jobid_numeric) {
        return PRTE_ERR_BAD_PARAM;
    }

    if (!isdigit((unsigned char)slurm_jobid[0])) {
        return PRTE_ERR_BAD_PARAM;
    }

    char *end = NULL;

    unsigned long slurm_id_ulong;

    errno = 0;
    slurm_id_ulong = strtoul(slurm_jobid, &end, 10);

    if ('\0' != *end || ERANGE == errno || slurm_id_ulong > UINT32_MAX) {
        return PRTE_ERR_BAD_PARAM;
    }

    *slurm_jobid_numeric = (uint32_t)slurm_id_ulong;

    return PRTE_SUCCESS;
}

/*
 * Create and register a PRRTE session from a node list belonging to a Slurm allocation.
 *
 * Creates a new prte_session_t using slurm_jobid as the session ID,
 * associates the nodes in node_list with the session, and adds it to
 * the global session table and the internal session tracker list.
 * 
 * @note Nodes in the list are duplicates of the originals
 *
 * @param[in] slurm_jobid  Slurm job ID string (must be convertible to uint32_t)
 * @param[in] user_refid   Optional user-provided allocation reference ID (may be NULL)
 * @param[in] node_list    List of prte_node_t to attach to the session
 * @param[in] dynamic      Whether the session was created by a modify request
 *
 * The session belongs to the DVM's own user and group: that is whose job
 * Slurm made it, since salloc runs as that user. See the note on
 * prte_ras_slurm_serve_extend_req for asking Slurm for another.
 *
 * An extend's session already exists by the time it is granted: it was
 * registered pending when Slurm queued the job
 * (prte_ras_slurm_register_pending_session). That one is taken over here -
 * its nodes attached and PRTE_SESSION_FLAG_PENDING cleared - rather than a
 * second one registered under the same id, which prte_set_session_object
 * would refuse. On a failure it is left pending, for the extend's own
 * cleanup to drop with the rest of the request.
 */
int prte_ras_slurm_assign_new_session(const char *slurm_jobid, const char *user_refid,
                                      pmix_list_t *node_list, bool dynamic)
{
    if(NULL == slurm_jobid || NULL == node_list) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    int err = PRTE_SUCCESS;

    err = prte_ras_slurm_validate_jobid(slurm_jobid);

    if(PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    prte_session_t *session = NULL;

    uint32_t slurm_id_uint;

    err = prte_ras_slurm_convert_jobid(slurm_jobid, &slurm_id_uint);

    if(PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    char *user_refid_dup = NULL;

    if(NULL != user_refid) {
        user_refid_dup = strdup(user_refid);
        if(NULL == user_refid_dup) {
            err = PRTE_ERR_OUT_OF_RESOURCE;
            PRTE_ERROR_LOG(err);
            return err;
        }
    }

    char *slurm_jobid_dup = NULL;
    bool adopted = false;

    session = prte_get_pending_session(slurm_jobid);
    if (NULL != session) {
        /* registered when Slurm queued it, with everything below already
         * set - only the nodes are new */
        adopted = true;
    } else {
        slurm_jobid_dup = strdup(slurm_jobid);
        if(NULL == slurm_jobid_dup) {
            err = PRTE_ERR_OUT_OF_RESOURCE;
            PRTE_ERROR_LOG(err);
            goto cleanup;
        }

        session = PMIX_NEW(prte_session_t);

        if (NULL == session) {
            err = PRTE_ERR_OUT_OF_RESOURCE;
            PRTE_ERROR_LOG(err);
            goto cleanup;
        }

        session->session_id = slurm_id_uint;
        session->owner_uid = prte_process_info.euid;
        session->owner_gid = prte_process_info.egid;

        if(NULL != user_refid_dup) {
            session->user_refid = user_refid_dup;
            /* Now owned by the session */
            user_refid_dup = NULL;
        }

        session->alloc_refid = slurm_jobid_dup;
        slurm_jobid_dup = NULL;

        if (dynamic) {
            PRTE_FLAG_SET(session, PRTE_SESSION_FLAG_DYNAMIC);
        }
    }

    prte_node_t *node = NULL;

    PMIX_LIST_FOREACH(node, node_list, prte_node_t) {

        /* Hold a retained *reference* to the very node object that will be
         * inserted into the global pool by prte_ras_base_node_insert after
         * this module's allocate() returns - never a prte_node_copy()
         * duplicate, which would be daemon-less and unusable by the mapper and
         * launch path. This is the hard reference-model invariant of the
         * node-reservation design (docs/plans/node_reservation).
         *
         * These nodes form the DVM's startup (default) session, so
         * node->session is intentionally left NULL: they remain in the general
         * pool rather than being withheld from it. The session object here is
         * a per-Slurm-jobid tracking handle used to identify and release the
         * group later; it is not a reservation. */
        PMIX_RETAIN(node);
        /* NOTE: pmix_pointer_array_add returns the assigned INDEX, not a
         * status - a negative value just means the array could not grow */
        if (0 > pmix_pointer_array_add(session->nodes, node)) {
            err = PRTE_ERR_OUT_OF_RESOURCE;
            PMIX_RELEASE(node);
            PRTE_ERROR_LOG(err);
            goto cleanup;
        }
    }

    if (!adopted) {
        err = prte_set_session_object(session);
        if (PRTE_SUCCESS != err) {
            PRTE_ERROR_LOG(err);
            goto cleanup;
        }
    }

    prte_session_stack_item_t *item = PMIX_NEW(prte_session_stack_item_t);

    if(NULL == item) {
        err = PRTE_ERR_OUT_OF_RESOURCE;
        PRTE_ERROR_LOG(err);
        goto cleanup;
    }

    PMIX_RETAIN(session);
    item->session = session;
    item->nodes_in_session = pmix_list_get_size(node_list);

    pmix_list_append(prte_slurm_session_stack, &item->super);

    /* granted: from here on it is found as any other session is */
    PRTE_FLAG_UNSET(session, PRTE_SESSION_FLAG_PENDING);

    cleanup:

    free(user_refid_dup);
    free(slurm_jobid_dup);

    /* an adopted session is the registry's, and stays pending for the
     * extend's cleanup to drop (prte_ras_slurm_drop_pending_session) */
    if(NULL != session && err != PRTE_SUCCESS && !adopted) {
        PMIX_RELEASE(session);
    }

    return err;
}

int prte_ras_slurm_register_pending_session(const char *slurm_jobid, const char *user_refid,
                                            const pmix_proc_t *requester)
{
    prte_session_t *session;
    uint32_t slurm_id_uint;
    int err;

    if (NULL == slurm_jobid || NULL == requester) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }
    err = prte_ras_slurm_validate_jobid(slurm_jobid);
    if (PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }
    err = prte_ras_slurm_convert_jobid(slurm_jobid, &slurm_id_uint);
    if (PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }
    /* recorded already - the pending request it belongs to is, too */
    if (NULL != prte_get_pending_session(slurm_jobid)) {
        return PRTE_SUCCESS;
    }

    session = PMIX_NEW(prte_session_t);
    if (NULL == session) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    /* everything the granted session will have but its nodes, so taking it
     * over at the grant changes nothing a query has already reported */
    session->session_id = slurm_id_uint;
    /* the DVM's own user and group, as the granted session will have - see
     * prte_ras_slurm_assign_new_session */
    session->owner_uid = prte_process_info.euid;
    session->owner_gid = prte_process_info.egid;
    session->alloc_refid = strdup(slurm_jobid);
    if (NULL != user_refid) {
        session->user_refid = strdup(user_refid);
    }
    if (NULL == session->alloc_refid || (NULL != user_refid && NULL == session->user_refid)) {
        PMIX_RELEASE(session);
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    PRTE_FLAG_SET(session, PRTE_SESSION_FLAG_DYNAMIC);
    PRTE_FLAG_SET(session, PRTE_SESSION_FLAG_PENDING);
    PMIX_XFER_PROCID(&session->requestor, requester);
    prte_session_set_requested_by(session, requester);

    err = prte_set_session_object(session);
    if (PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        PMIX_RELEASE(session);
        return err;
    }
    return PRTE_SUCCESS;
}

void prte_ras_slurm_drop_pending_session(const char *slurm_jobid)
{
    prte_session_t *session;

    /* NULL once it has been granted, and once prte_finalize has released
     * the session table - which it does before this component's finalize */
    session = prte_get_pending_session(slurm_jobid);
    if (NULL == session) {
        return;
    }
    /* the registry holds the only reference to a pending session, and
     * session_des takes it out of the registry */
    PMIX_RELEASE(session);
}

/*
 * Tag each node in the given list with the given Slurm job ID
 *
 * Convert the given Slurm job ID to uint32, then set
 * the PRTE_NODE_ALLOC_ID attribute of each node to
 * the converted ID. 
 *
 * @param[in] slurm_jobid  Slurm job ID string
 * @param[in] node_list    List of prte_node_t to attach to the session
 */
int prte_ras_slurm_tag_node_allocation(const char *slurm_jobid, pmix_list_t *node_list)
{
    if(NULL == slurm_jobid || NULL == node_list) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    int err = PRTE_SUCCESS;

    err = prte_ras_slurm_validate_jobid(slurm_jobid);

    if(PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    uint32_t slurm_id_uint;

    err = prte_ras_slurm_convert_jobid(slurm_jobid, &slurm_id_uint);

    if(PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    prte_node_t *node = NULL;

    PMIX_LIST_FOREACH(node, node_list, prte_node_t) {

        /* Tag the nodes with the allocation ID */
        err = prte_set_attribute(&node->attributes, PRTE_NODE_ALLOC_ID, PRTE_ATTR_LOCAL,
            &slurm_id_uint, PMIX_UINT32);

        if(PRTE_SUCCESS != err) {
            PRTE_ERROR_LOG(err);
            return err;
        }
    }

    return err;
}
