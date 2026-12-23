/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Advanced Micro Devices, Inc. All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"

#include <limits.h>
#include <math.h>
#include <string.h>
#include <sys/time.h>
#ifdef HAVE_STRINGS_H
#    include <strings.h>
#endif

#include "constants.h"
#include "types.h"

#include "src/class/pmix_list.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/mca.h"
#include "src/mca/preg/preg.h"
#include "src/pmix/pmix-internal.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/iof/base/base.h"
#include "src/mca/state/base/base.h"
#include "src/mca/odls/odls_types.h"
#include "src/mca/plm/base/base.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/rmaps/base/base.h"
#include "src/mca/state/state.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_quit.h"
#include "src/runtime/prte_wait.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_argv.h"
#include "src/util/dash_host/dash_host.h"
#include "src/util/error_strings.h"
#include "src/util/hostfile/hostfile.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/proc_info.h"
#include "src/util/prte_cmd_line.h"

#include "src/mca/ras/base/base.h"

char *prte_ras_base_flag_string(prte_node_t *node)
{
    char *tmp, *t3, **t2 = NULL;

    if (0 == node->flags) {
        tmp = strdup("Flags: NONE");
        return tmp;
    }

    if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_DAEMON_LAUNCHED)) {
        PMIx_Argv_append_nosize(&t2, "DAEMON_LAUNCHED");
    }
    if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_LOC_VERIFIED)) {
        PMIx_Argv_append_nosize(&t2, "LOCATION_VERIFIED");
    }
    if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_OVERSUBSCRIBED)) {
        PMIx_Argv_append_nosize(&t2, "OVERSUBSCRIBED");
    }
    if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_MAPPED)) {
        PMIx_Argv_append_nosize(&t2, "MAPPED");
    }
    if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_SLOTS_GIVEN)) {
        PMIx_Argv_append_nosize(&t2, "SLOTS_GIVEN");
    }
    if (PRTE_FLAG_TEST(node, PRTE_NODE_NON_USABLE)) {
        PMIx_Argv_append_nosize(&t2, "NONUSABLE");
    }
    if (NULL != t2) {
        t3 = PMIx_Argv_join(t2, ':');
        pmix_asprintf(&tmp, "Flags: %s", t3);
        free(t3);
        PMIx_Argv_free(t2);
    } else {
        tmp = strdup("Flags: NONE");
    }
    return tmp;
}

/* function to display allocation */
/* Find the pool entry for a host a request or a command line names.  Such
 * a name enters the system here, so it is looked up in the form the pool's
 * names already have - without its domain, unless we keep them - rather
 * than as written ("n01.cluster.org" is the node the pool knows as "n01").
 * The caller's string is left as it is, so a refusal can quote it. */
static prte_node_t *ras_base_match_given(const char *name)
{
    prte_node_t *node;
    char *nm;

    if (NULL == name || NULL == (nm = strdup(name))) {
        return NULL;
    }
    prte_hostname_strip_domain(nm);
    node = prte_node_match(NULL, nm);
    free(nm);
    return node;
}

void prte_ras_base_display_alloc(prte_job_t *jdata)
{
    char *tmp = NULL, *tmp2, *tmp3;
    int i, istart;
    prte_node_t *alloc;
    char *flgs, *aliases;
    bool parsable;
    pmix_proc_t source;

    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_ALLOC_DISPLAYED)) {
        return;
    }

    parsable = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT);
    PMIX_LOAD_PROCID(&source, jdata->nspace, PMIX_RANK_WILDCARD);

    if (parsable) {
        pmix_asprintf(&tmp, "<allocation>\n");
    } else {
        pmix_asprintf(&tmp,
                      "\n======================   ALLOCATED NODES FOR JOB %s  ======================\n", jdata->nspace);
    }
    if (prte_hnp_is_allocated) {
        istart = 0;
    } else {
        istart = 1;
    }
    for (i = istart; i < prte_node_pool->size; i++) {
        if (NULL == (alloc = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i))) {
            continue;
        }
        if (parsable) {
            /* need to create the output in XML format. The element has
             * nothing inside it, so it closes itself - no </host> ever
             * followed it, and the document did not parse - and the name
             * is escaped, since a resource manager's may hold any of
             * & < > " ' (prte_util_node_name_ok) */
            char *xname = prte_xml_escape((NULL == alloc->name) ? "UNKNOWN" : alloc->name);

            pmix_asprintf(&tmp2,
                          "\t<host name=\"%s\" slots=\"%d\" max_slots=\"%d\" slots_inuse=\"%d\"/>\n",
                          (NULL == xname) ? "" : xname, (int) alloc->slots,
                          (int) alloc->slots_max, (int) alloc->slots_inuse);
            free(xname);
        } else {
            /* build the flags string */
            flgs = prte_ras_base_flag_string(alloc);
            /* build the aliases string */
            if (NULL != alloc->aliases) {
                aliases = PMIx_Argv_join(alloc->aliases, ',');
            } else {
                aliases = NULL;
            }
            pmix_asprintf(&tmp2, "    %s: slots=%d max_slots=%d slots_inuse=%d state=%s\n\t%s\n\taliases: %s\n",
                          (NULL == alloc->name) ? "UNKNOWN" : alloc->name, (int) alloc->slots,
                          (int) alloc->slots_max, (int) alloc->slots_inuse,
                          prte_node_state_to_str(alloc->state), flgs,
                          (NULL == aliases) ? "NONE" : aliases);
            free(flgs);
            if (NULL != aliases) {
                free(aliases);
            }
        }
        if (NULL == tmp) {
            tmp = tmp2;
        } else {
            pmix_asprintf(&tmp3, "%s%s", tmp, tmp2);
            free(tmp);
            free(tmp2);
            tmp = tmp3;
        }
    }
    if (parsable) {
        pmix_asprintf(&tmp2, "%s</allocation>\n", tmp);
    } else {
        pmix_asprintf(&tmp2,
                    "%s=================================================================\n", tmp);
    }
    free(tmp);
    if (prte_persistent) {
        fprintf(stdout, "%s", tmp2);
        /* prte_iof_base_output would have taken ownership of the string;
         * this branch does not hand it anywhere, so it has to free it */
        free(tmp2);
    } else {
        prte_iof_base_output(&source, PMIX_FWD_STDOUT_CHANNEL, tmp2);
    }
    prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_ALLOC_DISPLAYED, PRTE_ATTR_LOCAL, true);
}

static void display_cpus(prte_topology_t *t,
                         prte_job_t *jdata,
                         char *node)
{
    char *tmp;
    unsigned pkg, npkgs;
    bool use_hwthread_cpus, physical;
    hwloc_obj_t obj;
    hwloc_cpuset_t avail = NULL;
    hwloc_cpuset_t allowed;
    bool parsable;

    parsable = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT);

    use_hwthread_cpus = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_HWT_CPUS);
    physical = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_REPORT_PHYSICAL_CPUS);
    avail = hwloc_bitmap_alloc();
    if (NULL == avail) {
        return;
    }

    if (parsable) {
        /* "parseable" has to actually parse. This element carried an
         * unquoted attribute value and wrapped a "<pkg=0 cpus=0-7>" that is
         * not an element at all, while the very same information inside
         * "--display map:parseable" is written as
         * <package id="0" cpus="0-7"/> - the two spellings of one fact, one
         * of them unusable by any XML reader. Follow the map document's
         * shape; see prte_node_print() in runtime/data_type_support. */
        char *xname = prte_xml_escape(node);

        pmix_output(prte_clean_output, "<processors node=\"%s\">", (NULL == xname) ? "" : xname);
        free(xname);
    } else {
        pmix_output(prte_clean_output,
                    "\n======================   AVAILABLE PROCESSORS [node: %s]   ======================\n\n", node);
    }
    npkgs = prte_hwloc_base_get_nbobjs_by_type(t->topo, HWLOC_OBJ_PACKAGE);
    allowed = (hwloc_cpuset_t)hwloc_topology_get_allowed_cpuset(t->topo);
    for (pkg = 0; pkg < npkgs; pkg++) {
        obj = prte_hwloc_base_get_obj_by_type(t->topo, HWLOC_OBJ_PACKAGE, pkg);
        hwloc_bitmap_and(avail, obj->cpuset, allowed);
        if (hwloc_bitmap_iszero(avail)) {
            if (parsable) {
                pmix_output(prte_clean_output, "    <package id=\"%d\" cpus=\"%s\"/>", pkg, "NONE");
            } else {
                pmix_output(prte_clean_output, "PKG[%d]: NONE", pkg);
            }
            continue;
        }
        /* the bits are PU OS indices; what the user needs to read back out
         * (and hand to --cpu-set) is the list of cores, or of hwthreads if
         * that is what this job is using as cpus */
        tmp = prte_hwloc_base_cpuset2ranges(t->topo, avail, use_hwthread_cpus, physical);
        if (parsable) {
            pmix_output(prte_clean_output, "    <package id=\"%d\" cpus=\"%s\"/>", pkg,
                        (NULL == tmp) ? "NONE" : tmp);
        } else {
            pmix_output(prte_clean_output, "PKG[%d]: %s", pkg, (NULL == tmp) ? "NONE" : tmp);
        }
        free(tmp);
    }
    hwloc_bitmap_free(avail);
    if (parsable) {
        pmix_output(prte_clean_output, "</processors>\n");
    } else {
        pmix_output(prte_clean_output,
                    "\n======================================================================\n");
    }
    return;
}

void prte_ras_base_display_cpus(prte_job_t *jdata, char *nodelist)
{
    char **nodes = NULL;
    int i, j;
    prte_topology_t *t;
    prte_node_t *nptr;

    if (NULL == nodelist) {
        /* output the available cpus for all topologies */
        for (i=0; i < prte_node_topologies->size; i++) {
            t = (prte_topology_t*)pmix_pointer_array_get_item(prte_node_topologies, i);
            if (NULL != t) {
                display_cpus(t, jdata, "N/A");
            }
        }
        return;
    }

    nodes = PMIx_Argv_split(nodelist, ';');
    if (NULL == nodes) {
        /* the nodelist held nothing we can resolve */
        return;
    }
    for (j=0; NULL != nodes[j]; j++) {
        /* prte_node_match is the one place that knows how a name resolves to
         * a pool entry - the local-host aliases, the per-node alias list, and
         * the fact that a pool entry may carry no name at all.  This walk used
         * to be spelled out here and had already drifted from it: it compared
         * nptr->name without a NULL check, which faults on any pool entry that
         * has not been named yet. */
        nptr = ras_base_match_given(nodes[j]);
        if (NULL == nptr) {
            continue;
        }
        /* a node that has not yet been launched upon carries no topology -
         * there is nothing to display for it */
        if (NULL != nptr->topology) {
            display_cpus(nptr->topology, jdata, nodes[j]);
        }
    }
    PMIx_Argv_free(nodes);
}


/*
 * Function for selecting one component from all those that are
 * available.
 */
void prte_ras_base_allocate(int fd, short args, void *cbdata)
{
    prte_state_caddy_t *caddy = (prte_state_caddy_t *) cbdata;
    int rc;
    prte_job_t *jdata;
    pmix_list_t nodes;
    prte_node_t *node;
    int32_t j;
    pmix_status_t ret;
    prte_ras_base_selected_module_t *mod;
    char *hosts;
    char **hostlist;
    char *ptr;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    PMIX_ACQUIRE_OBJECT(caddy);

    PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                         "%s ras:base:allocate",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    /* convenience */
    jdata = caddy->jdata;
    /* construct a list to hold the results */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);

    /* The nodes discovered for the DVM's initial (daemon-job) allocation
     * constitute the fixed base allocation for the entire session, whoever
     * provided them - a scheduler, a hostfile, or -host. Once that base has
     * been established, a subsequent job (for example, the child of a
     * PMIx_Spawn) must not re-run discovery. Re-reading a hostfile overwrites
     * the established per-node slot counts while clearing
     * PRTE_NODE_FLAG_SLOTS_GIVEN, which lets the node be re-sized to its core
     * count - hiding genuine oversubscription from the mapper and binding
     * spawned processes on a node that is actually oversubscribed. Re-reading
     * a resource manager is no better: an RM component that has already
     * recorded this allocation has to spend a return code saying so
     * (ras/slurm answers PRTE_EXISTS to avoid double-inserting the whole
     * node set), and one that does not would insert it twice.
     *
     * The only sanctioned way to change an established allocation is an
     * explicit add-host/add-hostfile or allocation request, which is handled
     * separately (prte_ras_base_add_hosts / prte_ras_base_modify) before we
     * ever reach this point. So if the base allocation already exists and
     * this is not the DVM's own daemon job, simply reuse it.
     *
     * The "established" test is deliberately independent of whether the HNP
     * node is part of the allocation (prte_ras_base.allocation_established is
     * set when the first allocation completes), so the protection holds even
     * for allocations that exclude the head node. */
    if (prte_ras_base.allocation_established &&
        0 != strcmp(jdata->nspace, PRTE_PROC_MY_NAME->nspace)) {
        PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                             "%s ras:base:allocate reusing established base allocation for job %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_JOBID_PRINT(jdata->nspace)));
        PMIX_LIST_DESTRUCT(&nodes);
        goto DISPLAY;
    }

    PMIX_LIST_FOREACH(mod, &prte_ras_base.selected_modules, prte_ras_base_selected_module_t) {
        // give each module an opportunity to try to make the allocation
        if (NULL == mod->module->allocate) {
            continue;
        }
        rc = mod->module->allocate(jdata, &nodes);
        if (PRTE_SUCCESS == rc) {
            // got an allocation, so we are done
            break;
        }
        if (PRTE_ERR_ALLOCATION_PENDING == rc) {
            /* an allocation request is underway, so just do nothing */
            PMIX_LIST_DESTRUCT(&nodes);
            PMIX_RELEASE(caddy);
            return;
        } else if (PRTE_ERR_TAKE_NEXT_OPTION == rc) {
            // this module didn't contribute anything
            continue;
        } else if (PRTE_EXISTS == rc) {
            /* fixed allocation has already been discovered */
            PMIX_LIST_DESTRUCT(&nodes);
            goto DISPLAY;
        } else {
            PRTE_ERROR_LOG(rc);
            PMIX_LIST_DESTRUCT(&nodes);
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOC_FAILED);
            PMIX_RELEASE(caddy);
            return;
        }
    }

    /* if we didn't find anything, and an allocation is required,
     * then that's an error
     */
    if (pmix_list_is_empty(&nodes)) {
        if (prte_allocation_required) {
            /* an allocation is required, so this is fatal */
            PMIX_LIST_DESTRUCT(&nodes);
            prte_show_help_job(jdata, "help-ras-base.txt", "ras-base:no-allocation", true);
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOC_FAILED);
            PMIX_RELEASE(caddy);
            return;
        }

        /* if nothing was found by any of the above methods, then we have no
         * earthly idea what to do - so just add the local host
         */
        node = PMIX_NEW(prte_node_t);
        if (NULL == node) {
            PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
            PMIX_LIST_DESTRUCT(&nodes);
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOC_FAILED);
            PMIX_RELEASE(caddy);
            return;
        }
        /* use the same name we got in prte_process_info so we avoid confusion in
         * the session directories
         */
        node->name = strdup(prte_process_info.nodename);
        node->state = PRTE_NODE_STATE_UP;
        node->slots_inuse = 0;
        node->slots_max = 0;
        node->slots = 1;
        pmix_list_append(&nodes, &node->super);
        /* mark the HNP as "allocated" since we have nothing else to use */
        prte_hnp_is_allocated = true;
    }

    /* store the results in the global resource pool - this removes the
     * list items
     */
    if (PRTE_SUCCESS != (rc = prte_ras_base_node_insert(&nodes, jdata))) {
        PRTE_ERROR_LOG(rc);
        PMIX_LIST_DESTRUCT(&nodes);
        PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOC_FAILED);
        PMIX_RELEASE(caddy);
        return;
    }
    PMIX_LIST_DESTRUCT(&nodes);

DISPLAY:
    /* the DVM's base allocation is now established; any later job that does
     * not bring its own scheduler/add-host directives will reuse it */
    prte_ras_base.allocation_established = true;

    /* shall we display the results? */
    if (4 < pmix_output_get_verbosity(prte_ras_base_framework.framework_output) &&
        0 == strcmp(jdata->nspace, PRTE_PROC_MY_NAME->nspace)) {
        prte_ras_base_display_alloc(jdata);
    }

    /* are we to report this event? */
    if (prte_report_events) {
        pmix_info_t info;
        PMIX_INFO_LOAD(&info, "prte.notify.donotloop", NULL, PMIX_BOOL);

        ret = PMIx_Notify_event(PMIX_NOTIFY_ALLOC_COMPLETE, NULL, PMIX_GLOBAL,
                                &info, 1, NULL, NULL);
        PMIX_INFO_DESTRUCT(&info);
        if (PMIX_SUCCESS != ret && PMIX_OPERATION_SUCCEEDED != ret) {
            PMIX_ERROR_LOG(ret);
            PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOC_FAILED);
            PMIX_RELEASE(caddy);
            return;
        }
    }

    /* set total slots alloc */
    jdata->total_slots_alloc = prte_ras_base.total_slots_alloc;

    hosts = NULL;
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_TOPO, (void**)&hosts, PMIX_STRING)) {
        if (NULL != hosts) {
            hostlist = PMIx_Argv_split(hosts, ';');
            free(hosts);
            /* a specification that holds no name at all - "" or ";;" - splits
             * to nothing, and PMIx_Argv_split says that with a NULL array
             * rather than an empty one */
            if (NULL == hostlist) {
                goto topodone;
            }
            for (j=0; NULL != hostlist[j]; j++) {
                node = ras_base_match_given(hostlist[j]);
                /* a node only acquires a topology once its daemon has
                 * reported in - a node that is allocated but not yet
                 * launched upon (e.g. one just added by a grow) has none */
                if (NULL == node || NULL == node->topology) {
                    continue;
                }
                pmix_output(prte_clean_output,
                            "=================================================================\n");
                pmix_output(prte_clean_output, "TOPOLOGY FOR NODE %s", node->name);
                if (PRTE_SUCCESS == prte_hwloc_print(&ptr, NULL, node->topology->topo)) {
                    pmix_output(prte_clean_output, "%s", ptr);
                    free(ptr);
                } else {
                    pmix_output(prte_clean_output, "TOPOLOGY NOT AVAILABLE");
                }
                pmix_output(prte_clean_output,
                            "=================================================================\n");
            }
            PMIx_Argv_free(hostlist);
        } else {
            for (j=0; j < prte_node_pool->size; j++) {
                node = (prte_node_t*)pmix_pointer_array_get_item(prte_node_pool, j);
                if (NULL == node || NULL == node->topology) {
                    continue;
                }
                pmix_output(prte_clean_output,
                            "=================================================================\n");
                pmix_output(prte_clean_output, "TOPOLOGY FOR NODE %s", node->name);
                if (PRTE_SUCCESS == prte_hwloc_print(&ptr, NULL, node->topology->topo)) {
                    pmix_output(prte_clean_output, "%s", ptr);
                    free(ptr);
                } else {
                    pmix_output(prte_clean_output, "TOPOLOGY NOT AVAILABLE");
                }
                pmix_output(prte_clean_output,
                            "=================================================================\n");
            }
        }
    }

topodone:
    /* set the job state to the next position */
    PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_ALLOCATION_COMPLETE);

    /* cleanup */
    PMIX_RELEASE(caddy);
}

void prte_ras_base_release_allocation(prte_session_t *session)
{
    prte_ras_base_selected_module_t *mod;
    int rc;

    /* Only the HNP opens the ras framework - ess/hnp does it, because no
     * other role is permitted to allocate - so on a prted this list has
     * never been PMIX_CONSTRUCT'ed.  It is not empty-but-walkable in that
     * state: PMIX_LIST_STATIC_INIT leaves the sentinel's "next" NULL rather
     * than pointing at itself, so PMIX_LIST_FOREACH starts at NULL, fails
     * its "!= &sentinel" test, and dereferences it.
     *
     * That matters because session_des() calls this unconditionally, and
     * EVERY prted releases prte_default_session in prte_finalize().  So
     * every daemon on every node but the head node was segfaulting on the
     * way out, of every job, successful or not.  It went unnoticed because
     * a daemon's stderr is not forwarded - the backtrace only appears under
     * --leave-session-attached, long after the job's own output.
     *
     * Guard on the framework's own open count rather than on
     * PRTE_PROC_IS_MASTER: that is the condition that actually decides
     * whether the list was constructed, so it stays correct if some other
     * role is ever allowed to open ras. */
    if (0 == prte_ras_base_framework.framework_refcnt) {
        return;
    }

    PMIX_LIST_FOREACH(mod, &prte_ras_base.selected_modules, prte_ras_base_selected_module_t) {
        if (NULL == mod->module->release_allocation) {
            continue;
        }
        if (NULL != session->alloc_module &&
            0 != strcmp(session->alloc_module, mod->component->pmix_mca_component_name)) {
            continue;
        }
        rc = mod->module->release_allocation(session);
        if (PRTE_ERR_TAKE_NEXT_OPTION != rc) {
            return;
        }
    }
}


typedef struct {
    pmix_list_item_t super;
    prte_pmix_server_req_t *req;
} deferred_release_t;
static PMIX_CLASS_INSTANCE(deferred_release_t, pmix_list_item_t, NULL, NULL);

/* A shrink held until the DVM stops growing - see ras_base_send_dvm_shrink() */
typedef struct {
    pmix_list_item_t super;
    prte_shrink_campaign_t *camp;   /* NULL outside elastic mode */
    pmix_rank_t *ranks;
    int32_t nranks;
    bool report_xcast_failure;
} deferred_shrink_t;
static void dscon(deferred_shrink_t *p)
{
    p->camp = NULL;
    p->ranks = NULL;
    p->nranks = 0;
    p->report_xcast_failure = false;
}
static void dsdes(deferred_shrink_t *p)
{
    free(p->ranks);
}
static PMIX_CLASS_INSTANCE(deferred_shrink_t, pmix_list_item_t, dscon, dsdes);

static int ras_base_send_dvm_shrink(prte_shrink_campaign_t *camp,
                                    pmix_rank_t *ranks, int32_t nranks,
                                    bool report_xcast_failure);
static void ras_base_abort_dvm_shrink(prte_shrink_campaign_t *camp,
                                      bool notify, pmix_status_t status);

/* Is any daemon still joining the DVM?
 *
 * A shrink cannot be started while one is.  The shrink is broadcast to the
 * whole DVM and its campaign drains only when the broadcast has reached every
 * daemon, and a daemon that has not reported home cannot be reached - so the
 * campaign would neither complete nor abort, prte_shrink_campaigns would stay
 * non-empty forever, and every later job would park at the LAUNCH_APPS hold
 * (#2617).  The precondition is DVM-wide rather than per-target: what stalls
 * the campaign is the reachability of daemons the caller never selected.
 *
 * Three terms, because the growing DVM passes through three states:
 *
 *  - PRTE_JOB_EXTEND_DVM on the daemon job covers the window between
 *    prte_ras_base_activate_dvm_grow() - which only activates LAUNCH_DAEMONS -
 *    and setup_virtual_machine actually running.  In that window there is no
 *    campaign yet, and the new daemons have no proc objects to inspect.  The
 *    attribute is consumed and removed inside setup_virtual_machine.
 *  - a recorded grow campaign covers launch-in-progress, from
 *    setup_virtual_machine to prte_plm_base_grow_drain() at VM_READY.  Only in
 *    elastic mode, which is the only mode that records campaigns at all.
 *  - a daemon we have recorded but never heard from is the exact statement of
 *    the precondition, and catches any path that reaches neither of the above.
 *    rml_uri is the right test and the only right one: it is written solely by
 *    prte_plm_base_daemon_callback, i.e. only by the daemon itself reporting
 *    in, whereas PRTE_PROC_FLAG_ALIVE and a RUNNING state are both set when the
 *    launch is merely *recorded* (see the matching note in errmgr_dvm.c).  The
 *    ALIVE test is still needed to exclude a daemon that failed to start, which
 *    never reports a URI and must not park releases forever.
 */
bool prte_ras_base_dvm_is_growing(void)
{
    prte_job_t *daemons;
    prte_proc_t *dproc;
    int i;

    if (!pmix_list_is_empty(&prte_grow_campaigns)) {
        return true;
    }

    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    if (NULL == daemons) {
        return false;
    }
    if (PRTE_ATTR_IS_TRUE(&daemons->attributes, PRTE_JOB_EXTEND_DVM)) {
        return true;
    }
    for (i = 0; i < daemons->procs->size; i++) {
        dproc = (prte_proc_t *) pmix_pointer_array_get_item(daemons->procs, i);
        if (NULL == dproc) {
            continue;
        }
        if (PRTE_PROC_MY_NAME->rank == dproc->name.rank) {
            continue;
        }
        if (PRTE_FLAG_TEST(dproc, PRTE_PROC_FLAG_ALIVE) &&
            NULL == dproc->rml_uri) {
            return true;
        }
    }
    return false;
}

void prte_ras_base_replay_deferred_releases(void)
{
    deferred_release_t *dr;

    /* Replay from scratch rather than resuming mid-flight: everything a
     * deferred request had done before it was parked is in-memory target
     * selection, and no scheduler command runs until a campaign drains.
     * Re-running it also re-selects against the post-grow state, which is what
     * the requester meant in the first place.
     *
     * This is called from both of grow_drain's outcomes.  On the failure path
     * the rolled-back nodes have had node->daemon cleared by
     * prte_plm_base_reset_dvm_node, so a replayed request simply re-evaluates
     * and fails through the ordinary error paths - no separate handling.
     *
     * Guard on the framework's open count, as prte_ras_base_release_allocation
     * does: this is called from plm, whose grow_drain has no way to know
     * whether ras is still open, and the list is only constructed when it
     * is. */
    if (0 == prte_ras_base_framework.framework_refcnt) {
        return;
    }

    /* Shrinks first: they were decided before any release still parked, and
     * a release replayed now re-selects against the DVM they leave. Each is
     * taken off a list of its own before it is sent, because sending
     * re-checks for a grow and holds the shrink again if one has started
     * since - it must not land back on the list being drained. */
    {
        pmix_list_t held;
        deferred_shrink_t *ds;
        int ret;

        PMIX_CONSTRUCT(&held, pmix_list_t);
        pmix_list_join(&held, pmix_list_get_end(&held), &prte_ras_base.deferred_shrinks);
        while (NULL != (ds = (deferred_shrink_t *) pmix_list_remove_first(&held))) {
            ret = ras_base_send_dvm_shrink(ds->camp, ds->ranks, ds->nranks,
                                           ds->report_xcast_failure);
            if (PRTE_SUCCESS != ret) {
                PRTE_ERROR_LOG(ret);
            }
            PMIX_RELEASE(ds);
        }
        PMIX_DESTRUCT(&held);
    }

    while (NULL != (dr = (deferred_release_t *)
                             pmix_list_remove_first(&prte_ras_base.deferred_releases))) {
        prte_pmix_server_req_t *req = dr->req;
        PMIX_RELEASE(dr);
        prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE,
                       prte_ras_base_modify, req);
        PMIX_POST_OBJECT(req);
        prte_event_active(&req->ev, PRTE_EV_WRITE, 1);
    }
}

void prte_ras_base_flush_deferred_releases(pmix_status_t status)
{
    deferred_release_t *dr;
    deferred_shrink_t *ds;

    /* A shrink held behind the grow is never going to be sent: give its
     * campaign up, telling whoever asked for it */
    while (NULL != (ds = (deferred_shrink_t *)
                             pmix_list_remove_first(&prte_ras_base.deferred_shrinks))) {
        if (NULL != ds->camp) {
            ras_base_abort_dvm_shrink(ds->camp, true, status);
        }
        PMIX_RELEASE(ds);
    }

    /* The DVM is going away with requests still parked.  Answer each one - a
     * requester released nothing and must not be left waiting on an event that
     * can no longer be raised. */
    while (NULL != (dr = (deferred_release_t *)
                             pmix_list_remove_first(&prte_ras_base.deferred_releases))) {
        prte_pmix_server_req_t *req = dr->req;
        PMIX_RELEASE(dr);
        req->pstatus = status;
        if (NULL != req->infocbfunc) {
            req->infocbfunc(req->pstatus, req->info, req->ninfo, req->cbdata,
                            prte_pmix_server_req_release, req);
            continue;
        }
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                    req->local_index, NULL);
        PMIX_RELEASE(req);
    }
}

#if defined(PMIX_ALLOC_ACTIVATE)
/*
 * PMIX_ALLOC_ACTIVATE - the programmatic form of the "--activate" command
 * line option: start daemons on nodes the requester already holds.
 *
 * This is served here, at the driver, rather than by a ras module, because
 * there is nothing for a module to do.  The directive adds nothing to the
 * allocation, changes no slot count and asks no scheduler for anything - it
 * can only name nodes the node pool already contains - so it is neither
 * gated on prte_ras_base.scheduler_owned nor routed to whichever component
 * owns the allocation.  Sending it around the module loop would make the
 * answer depend on which RM is in play, and refuse under a scheduler exactly
 * the request that is always safe under one.
 *
 * The nodes are named with PMIX_HOST and/or PMIX_HOSTFILE and resolved by
 * the same code that resolves an "--activate" specification, so the two
 * cannot drift apart: the syntax, the refusals, and the treatment of a node
 * that is already in the DVM are one implementation.
 */
static void ras_base_activate_request(prte_pmix_server_req_t *req)
{
    const char *hosts = NULL, *hostfile = NULL, *req_id = NULL;
    int rc, nactivated = 0;
    size_t n;
    uid_t uid;
    gid_t gid;
    pmix_info_t *rq;
    size_t nrq;

    for (n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_HOST)) {
            /* the value arrived over the wire, so it may be anything */
            if (PMIX_STRING != req->info[n].value.type) {
                req->pstatus = PMIX_ERR_BAD_PARAM;
                return;
            }
            hosts = req->info[n].value.data.string;

        } else if (PMIx_Check_key(req->info[n].key, PMIX_HOSTFILE)) {
            if (PMIX_STRING != req->info[n].value.type) {
                req->pstatus = PMIX_ERR_BAD_PARAM;
                return;
            }
            hostfile = req->info[n].value.data.string;

        } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_REQ_ID)) {
            if (PMIX_STRING == req->info[n].value.type) {
                /* echoed back in the completion event so a requester with
                 * several requests in flight can tell them apart */
                req_id = req->info[n].value.data.string;
            }
        }
    }

    if ((NULL == hosts || '\0' == *hosts) &&
        (NULL == hostfile || '\0' == *hostfile)) {
        prte_show_help_proc(&req->tproc, "help-ras-base.txt", "ras-base:activate-nothing-named",
                            true);
        req->pstatus = PMIX_ERR_BAD_PARAM;
        return;
    }

    /* a hostfile it names is read as whoever asked, and what is wrong
     * with the request is told to them */
    prte_pmix_server_request_user(req->info, req->ninfo, &uid, &gid);
    rc = prte_requester_info_proc(&req->tproc, uid, gid, &rq, &nrq);
    if (PRTE_SUCCESS != rc) {
        req->pstatus = prte_pmix_convert_rc(rc);
        return;
    }
    rc = prte_ras_base_activate_nodes(hosts, hostfile, rq, nrq, &nactivated);
    PMIX_INFO_FREE(rq, nrq);
    if (PRTE_SUCCESS != rc) {
        /* the resolver reports what it refused, and why, through show_help;
         * a refusal is always the specification's fault (a host this DVM
         * does not hold, a slot count activate may not grant, a hostfile it
         * cannot read), so it comes back as a bad parameter */
        req->pstatus = (PRTE_ERR_SILENT == rc) ? PMIX_ERR_BAD_PARAM
                                               : prte_pmix_convert_rc(rc);
        return;
    }

    req->pstatus = PMIX_SUCCESS;
    if (0 == nactivated) {
        /* every named node is already in the DVM, or already on its way in.
         * The request is met and nothing will be launched, so answer now -
         * promising a completion event here would leave the requester
         * waiting on a grow that never runs. */
        PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                             "%s ras:base:activate request had nothing to activate",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        return;
    }

    /* hold the DVM not-ready until the new daemons are up, so a job submitted
     * behind this request waits for them - the VM_READY re-entry at the end
     * of the grow marks it ready again and releases the cached jobs */
    prte_dvm_ready = false;

#if PRTE_HAVE_DVM_MOD_EVENTS
    if (prte_elastic_mode &&
        PRTE_SUCCESS == prte_plm_base_add_grow_requester(&req->tproc, NULL, req_id)) {
        /* An activated node is not usable until its daemon is up, so the
         * campaign's PMIX_DVM_IS_READY is the answer - as it is for an
         * extend.  Only where that event can arrive: outside elastic mode no
         * campaign is recorded, and there the grant stays the answer. */
        req->pstatus = PMIX_OPERATION_IN_PROGRESS;
    }
#endif

    prte_ras_base_activate_dvm_grow();
}
#endif /* defined(PMIX_ALLOC_ACTIVATE) */

/*
 * Only an elastic DVM changes size.
 *
 * Outside elastic mode the set of daemons is fixed for the life of the DVM,
 * and none of the machinery a size change needs exists: no grow or shrink
 * campaign is recorded, no launch fence is raised, and a daemon that fails to
 * start on an added node has nothing to roll it back.  Requests that would
 * have changed the DVM were nonetheless served - an --add-host launched its
 * daemon, and when that daemon did not start, the job that asked for it
 * waited forever on a daemon count that could no longer be reached, as did
 * every later launch that needed a new daemon.  Refuse them instead, before
 * anything is inserted, launched, or asked of a scheduler.
 */
static bool ras_base_resize_allowed(const char *request, const prte_job_t *jdata,
                                    const pmix_proc_t *requester)
{
    if (prte_elastic_mode) {
        return true;
    }
    /* told to whoever asked: the job's requester, or the one that made the
     * allocation request */
    if (NULL != jdata) {
        prte_show_help_job(jdata, "help-ras-base.txt", "ras-base:dvm-not-elastic", true, request);
    } else {
        prte_show_help_proc(requester, "help-ras-base.txt", "ras-base:dvm-not-elastic", true,
                            request);
    }
    return false;
}

/* does this request name nodes to bring into the DVM? */
static bool ras_base_request_names_nodes(prte_pmix_server_req_t *req)
{
    for (size_t n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_NODE_LIST) ||
            PMIx_Check_key(req->info[n].key, PMIX_ADD_HOST) ||
            PMIx_Check_key(req->info[n].key, PMIX_ADD_HOSTFILE)) {
            return true;
        }
    }
    return false;
}

/* would returning this reservation's nodes shrink the DVM - does any member
 * node run a daemon other than our own? */
static bool ras_base_session_has_daemons(prte_session_t *session)
{
    prte_node_t *nd;

    if (NULL == session || NULL == session->nodes) {
        return false;
    }
    for (int i = 0; i < session->nodes->size; i++) {
        nd = (prte_node_t *) pmix_pointer_array_get_item(session->nodes, i);
        if (NULL != nd && NULL != nd->daemon &&
            nd->daemon->name.rank != PRTE_PROC_MY_NAME->rank) {
            return true;
        }
    }
    return false;
}

/* Does this request bring hosts into the DVM, or start daemons on hosts it
 * holds, by naming them - and does it name them in a file (`files`, which
 * only changes what a refusal says), or name an account to reach a host as
 * (`user`, "user@host", which is refused from anyone)? A node list is looked
 * at as it will be read, so an account hidden in a regex is seen. One
 * inside a file is found when the file is read. */
static bool ras_base_names_hosts(prte_pmix_server_req_t *req, bool *files, bool *user)
{
    bool named = false, activate = false;
    char *ndstring;

    *files = false;
    *user = false;
#if defined(PMIX_ALLOC_ACTIVATE)
    activate = (PMIX_ALLOC_ACTIVATE == req->allocdir);
#endif
    if (!activate && PMIX_ALLOC_NEW != req->allocdir && PMIX_ALLOC_EXTEND != req->allocdir) {
        return false;
    }
    for (size_t n = 0; n < req->ninfo; n++) {
        pmix_info_t *info = &req->info[n];

        if (activate ? PMIx_Check_key(info->key, PMIX_HOSTFILE)
                     : PMIx_Check_key(info->key, PMIX_ADD_HOSTFILE)) {
            named = true;
            *files = true;
        } else if (activate ? PMIx_Check_key(info->key, PMIX_HOST)
                            : PMIx_Check_key(info->key, PMIX_ADD_HOST)) {
            named = true;
            if (PMIX_STRING == info->value.type && NULL != info->value.data.string &&
                NULL != strchr(info->value.data.string, '@')) {
                *user = true;
            }
        } else if (!activate && PMIx_Check_key(info->key, PMIX_ALLOC_NODE_LIST)) {
            named = true;
            ndstring = NULL;
            if (PMIX_SUCCESS == prte_ras_base_parse_node_list(info, &ndstring) &&
                NULL != ndstring && NULL != strchr(ndstring, '@')) {
                *user = true;
            }
            free(ndstring);
        }
    }
    return named;
}

/* is the request decided by a scheduler the DVM hands it to? Only ras/pmix
 * does that, telling it who asked; every other module acts on the names
 * itself - with ras/hosts, or with a resource manager's grant made in the
 * DVM's own name */
static bool ras_base_scheduler_decides(void)
{
    prte_ras_base_selected_module_t *mod;

    mod = (prte_ras_base_selected_module_t *) pmix_list_get_first(&prte_ras_base.selected_modules);
    return (pmix_list_get_end(&prte_ras_base.selected_modules) != &mod->super &&
            0 == strcmp(mod->component->pmix_mca_component_name, "pmix"));
}

/* May the requester take what this release names out of the DVM? A release
 * naming an allocation is its owner's to make (prte_pmix_server_session_permitted).
 * One naming nodes is, node by node, the owner's of the reservation holding
 * the node, and for a node of the general pool - which every user's jobs run
 * on - whoever may change what the DVM consists of
 * (prte_pmix_server_dvm_permitted), as bringing a node in is. So is a node we
 * cannot find, since we cannot say whose it is. One naming neither leaves the
 * DVM to choose which nodes go, which is a change to the DVM. *what is set to
 * what was refused. */
static bool ras_base_release_permitted(prte_pmix_server_req_t *req, const char **what)
{
    prte_session_t *session;
    prte_node_t *node;
    char *ndstring = NULL, **nodes;
    bool named = false, ok = true;
    size_t n;
    int k;

    for (n = 0; ok && n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_ID)) {
            named = true;
            if (PMIX_STRING != req->info[n].value.type ||
                NULL == req->info[n].value.data.string) {
                /* refused as malformed where it is read */
                continue;
            }
            session = prte_get_session_object_from_id(req->info[n].value.data.string);
            if (NULL == session) {
                /* nothing to release - answered as such where it is read */
                continue;
            }
            *what = "an allocation";
            ok = (prte_default_session == session)
                     ? prte_pmix_server_dvm_permitted(&req->tproc, req->info, req->ninfo)
                     : prte_pmix_server_session_permitted(session, &req->tproc, req->info,
                                                          req->ninfo);
        } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_NODE_LIST)) {
            named = true;
            if (PMIX_SUCCESS != prte_ras_base_parse_node_list(&req->info[n], &ndstring)) {
                /* refused as malformed where it is read */
                continue;
            }
            nodes = PMIx_Argv_split(ndstring, ',');
            free(ndstring);
            ndstring = NULL;
            *what = "nodes";
            for (k = 0; ok && NULL != nodes && NULL != nodes[k]; k++) {
                node = ras_base_match_given(nodes[k]);
                session = (NULL == node) ? NULL : node->session;
                ok = (NULL == session || prte_default_session == session)
                         ? prte_pmix_server_dvm_permitted(&req->tproc, req->info, req->ninfo)
                         : prte_pmix_server_session_permitted(session, &req->tproc, req->info,
                                                              req->ninfo);
            }
            PMIx_Argv_free(nodes);
        }
    }
    if (ok && !named) {
        *what = "a number of nodes the DVM chooses";
        ok = prte_pmix_server_dvm_permitted(&req->tproc, req->info, req->ninfo);
    }
    return ok;
}

/* Does this request grow the DVM's general pool from --add-host or
 * --add-hostfile, rather than ask for an allocation? */
static bool ras_base_is_add_host(prte_pmix_server_req_t *req)
{
    size_t n;

    for (n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ADD_HOST) ||
            PMIx_Check_key(req->info[n].key, PMIX_ADD_HOSTFILE)) {
            return true;
        }
    }
    return false;
}

/* Read a request's PMIX_ALLOC_UID and PMIX_ALLOC_GID. A value that is not
 * a number is an error; one that is absent leaves its have_ flag false. */
static pmix_status_t ras_base_get_alloc_owner(const pmix_info_t *info, size_t ninfo,
                                              uint32_t *uid, bool *have_uid,
                                              uint32_t *gid, bool *have_gid)
{
    size_t n;

    *have_uid = false;
    *have_gid = false;
    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_ALLOC_UID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, uid, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
            *have_uid = true;
        } else if (PMIx_Check_key(info[n].key, PMIX_ALLOC_GID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, gid, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
            *have_gid = true;
        }
    }
    return PMIX_SUCCESS;
}

pmix_status_t prte_ras_base_alloc_owner(prte_pmix_server_req_t *req)
{
    uid_t ruid;
    gid_t rgid;
    uint32_t uid = 0, gid = 0;
    bool have_uid, have_gid;
    pmix_info_t *xfer;
    size_t n, nadd;
    pmix_status_t rc;
    bool add_host;

    if (PMIX_ALLOC_NEW != req->allocdir && PMIX_ALLOC_EXTEND != req->allocdir) {
        return PMIX_SUCCESS;
    }
    rc = ras_base_get_alloc_owner(req->info, req->ninfo, &uid, &have_uid, &gid, &have_gid);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* hosts added to the DVM are no one's allocation, so nothing is filled
     * in for one - but whom it names, if it names anyone, is judged as for
     * any other request */
    add_host = ras_base_is_add_host(req);
    if (add_host && !have_uid && !have_gid) {
        return PMIX_SUCCESS;
    }
    /* whether a reservation made for it is shared with its group - only if
     * the group was asked for (PRTE_SESSION_FLAG_GROUP_ACCESS) */
    req->alloc_gid_named = have_gid;

    /* who is asking. PMIx names the requester of every request a client or
     * tool makes, so a request naming none is one we made ourselves */
    if (prte_pmix_server_requester_uid(req->info, req->ninfo, &ruid)) {
        rgid = prte_pmix_server_requester_gid(req->info, req->ninfo);
    } else {
        ruid = prte_process_info.euid;
        rgid = prte_process_info.egid;
    }

    /* Root may ask on behalf of any user; anyone else only for themselves,
     * as they could not act as another user in any case. A group may be
     * any the requester belongs to */
    if (have_uid && 0 != ruid && (uid_t) uid != ruid) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    if (have_gid && !prte_pmix_server_in_group(ruid, (gid_t) gid)) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    /* a user other than the requester comes with its group: the
     * requester's own would be one that user need not belong to */
    if (have_uid && !have_gid && (uid_t) uid != ruid) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* the component, and any scheduler behind it, is always told whom the
     * allocation is for - the requester, unless it said otherwise */
    nadd = (have_uid ? 0 : 1) + (have_gid ? 0 : 1);
    if (0 == nadd || add_host) {
        return PMIX_SUCCESS;
    }
    if (!have_gid && PRTE_INVALID_GID == rgid) {
        /* nothing says which group to ask for */
        return PMIX_ERR_BAD_PARAM;
    }
    PMIX_INFO_CREATE(xfer, req->ninfo + nadd);
    if (NULL == xfer) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < req->ninfo; n++) {
        PMIX_INFO_XFER(&xfer[n], &req->info[n]);
    }
    if (!have_uid) {
        uid = (uint32_t) ruid;
        PMIX_INFO_LOAD(&xfer[n], PMIX_ALLOC_UID, &uid, PMIX_UINT32);
        ++n;
    }
    if (!have_gid) {
        gid = (uint32_t) rgid;
        PMIX_INFO_LOAD(&xfer[n], PMIX_ALLOC_GID, &gid, PMIX_UINT32);
        ++n;
    }
    /* the original array is the caller's unless the request already owned
     * it - see ras/pmix's modify */
    if (req->copy && NULL != req->info) {
        PMIX_INFO_FREE(req->info, req->ninfo);
    }
    req->info = xfer;
    req->ninfo = n;
    req->copy = true;
    return PMIX_SUCCESS;
}

static bool ras_base_get_string(const pmix_info_t *info, char **value);

pmix_status_t prte_ras_base_add_alloc_id(prte_pmix_server_req_t *req, const char *id)
{
    pmix_info_t *info;
    size_t n;

    PMIX_INFO_CREATE(info, req->ninfo + 1);
    if (NULL == info) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < req->ninfo; n++) {
        PMIX_INFO_XFER(&info[n], &req->info[n]);
    }
    PMIX_INFO_LOAD(&info[req->ninfo], PMIX_ALLOC_ID, id, PMIX_STRING);
    if (req->copy && NULL != req->info) {
        PMIX_INFO_FREE(req->info, req->ninfo);
    }
    req->info = info;
    req->ninfo = req->ninfo + 1;
    req->copy = true;
    return PMIX_SUCCESS;
}

/* Turn an EXTEND's PMIX_ALLOC_REQ_ID into the PMIX_ALLOC_ID of the
 * allocation the requesting job made under it - see the note at its call. */
static pmix_status_t ras_base_resolve_req_id(prte_pmix_server_req_t *req)
{
    char *alloc_id = NULL, *req_id = NULL;
    prte_session_t *session;
    size_t n;
    int rc;

    for (n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_ID)) {
            if (!ras_base_get_string(&req->info[n], &alloc_id)) {
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_REQ_ID)) {
            if (!ras_base_get_string(&req->info[n], &req_id)) {
                return PMIX_ERR_BAD_PARAM;
            }
        }
    }
    if (NULL != alloc_id || NULL == req_id) {
        return PMIX_SUCCESS;
    }
    rc = prte_get_session_object_from_refid(req->tproc.nspace, req_id, &session);
    if (PRTE_ERR_BAD_PARAM == rc) {
        prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                            "ras-base:req-id-ambiguous", true, req_id);
        return PMIX_ERR_BAD_PARAM;
    }
    if (PRTE_SUCCESS != rc || NULL == session->alloc_refid) {
        return PMIX_SUCCESS;
    }
    return prte_ras_base_add_alloc_id(req, session->alloc_refid);
}


/* Is this request one that can be served at all?  Every directive given has
 * the type the PMIx standard gives it and a value it can take, and the
 * directives agree with each other - the same rules DynaSched applies to a
 * request when it arrives, so a request is refused for the same reasons
 * whether or not a scheduler is to see it.  Whether what it asks for can
 * be had is for the module serving it to say.  A NEW has to ask for some
 * resource, though: nodes (by list, host or hostfile), a number of nodes or
 * cpus, cpus, memory, or resource blocks.  Nothing is changed or kept;
 * *what and *why say what was wrong, for the requester. */
static pmix_status_t ras_base_check_request(const prte_pmix_server_req_t *req,
                                            const char **what, const char **why)
{
    const pmix_info_t *info;
    const pmix_data_array_t *darray;
    char *str, *nodes;
    uint64_t u64;
    uint32_t u32;
    float fl;
    pmix_status_t rc;
    bool has_time = false, has_tlimit = false, has_apps = false, has_job = false;
    bool asks = false;
    size_t n;

    *what = NULL;
    *why = NULL;
    for (n = 0; n < req->ninfo; n++) {
        info = &req->info[n];
        *what = info->key;
        if (PMIx_Check_key(info->key, PMIX_ALLOC_REQ_ID) ||
            PMIx_Check_key(info->key, PMIX_ALLOC_ID) ||
            PMIx_Check_key(info->key, PMIX_ALLOC_QUEUE) ||
            PMIx_Check_key(info->key, PMIX_ALLOC_LEND) ||
            PMIx_Check_key(info->key, PMIX_ALLOC_IMAGE) ||
            PMIx_Check_key(info->key, PMIX_ALLOC_DEPENDENCY) ||
            PMIx_Check_key(info->key, PMIX_ALLOC_BEGIN)) {
            if (!ras_base_get_string(info, &str)) {
                *why = "it is not a string";
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_NUM_CPU_LIST) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_CPU_LIST)) {
            if (!ras_base_get_string(info, &str)) {
                *why = "it is not a string";
                return PMIX_ERR_BAD_PARAM;
            }
            asks = true;
        } else if (PMIx_Check_key(info->key, PMIX_ADD_HOST) ||
                   PMIx_Check_key(info->key, PMIX_ADD_HOSTFILE)) {
            if (!ras_base_get_string(info, &str)) {
                *why = "it is not a string";
                return PMIX_ERR_BAD_PARAM;
            }
            asks = true;
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_NODE_LIST) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_EXCLUDE)) {
            /* a list of hosts, or a regex of them */
            nodes = NULL;
            rc = prte_ras_base_parse_node_list((pmix_info_t *) info, &nodes);
            free(nodes);
            if (PMIX_SUCCESS != rc) {
                *why = "it is not a list or regex of hosts";
                return PMIX_ERR_BAD_PARAM;
            }
            if (PMIx_Check_key(info->key, PMIX_ALLOC_NODE_LIST)) {
                asks = true;
            }
        } else if (PMIx_Check_key(info->key, PMIX_SESSION_ID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info->value, &u32, PMIX_UINT32)) {
                *why = "it is not a session id";
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_UID) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_GID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info->value, &u32, PMIX_UINT32)) {
                *why = "it is not a uint32";
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_NUM_NODES) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_NUM_CPUS)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info->value, &u64, PMIX_UINT64) ||
                (uint64_t) INT_MAX < u64) {
                *why = "it is not a count of at most INT_MAX";
                return PMIX_ERR_BAD_PARAM;
            }
            if (0 < u64) {
                asks = true;
            }
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_MEM_SIZE)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info->value, &fl, PMIX_FLOAT) ||
                !isfinite(fl) || 0.0f > fl) {
                *why = "it is not a size in Mbytes";
                return PMIX_ERR_BAD_PARAM;
            }
            if (0.0f < fl) {
                asks = true;
            }
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_RES_BLOCK)) {
            if (!ras_base_get_string(info, &str)) {
                *why = "it is not a string";
                return PMIX_ERR_BAD_PARAM;
            }
            asks = true;
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_NUM_BLOCKS)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info->value, &u64, PMIX_UINT64) ||
                0 == u64) {
                *why = "it is not a count of at least one";
                return PMIX_ERR_BAD_PARAM;
            }
            asks = true;
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_TIME)
#if defined(PMIX_ALLOC_TIME_LIMIT)
                   || PMIx_Check_key(info->key, PMIX_ALLOC_TIME_LIMIT)
#endif
                   ) {
            if (!ras_base_get_string(info, &str) ||
                0 > prte_pmix_server_parse_session_time(str)) {
                *why = "it is not a time of the form [[[[months:]days:]hours:]minutes:]seconds";
                return PMIX_ERR_BAD_PARAM;
            }
            if (PMIx_Check_key(info->key, PMIX_ALLOC_TIME)) {
                has_time = true;
            } else {
                has_tlimit = true;
            }
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_PREEMPTIBLE) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_WAIT_ALL_NODES) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_SHARE) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_NOSHELL) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_NOT_WAITING) ||
                   PMIx_Check_key(info->key, PMIX_ALLOC_CHILD_SEP)) {
            if (PMIX_NON_BOOL == PMIx_Value_true(&info->value)) {
                *why = "it is not a boolean";
                return PMIX_ERR_BAD_PARAM;
            }
#if defined(PMIX_ALLOC_INHERITANCE)
        } else if (PMIx_Check_key(info->key, PMIX_ALLOC_INHERITANCE)) {
            pmix_alloc_inheritance_t inh;

            if (PMIX_SUCCESS != PMIx_Value_get_number(&info->value, &inh, PMIX_ALLOC_INHERIT) ||
                PMIX_ALLOC_INHERIT_NONE > inh || PMIX_ALLOC_INHERIT_CHILD_DEFAULT < inh) {
                *why = "it is not an inheritance rule";
                return PMIX_ERR_BAD_PARAM;
            }
#endif
        } else if (PMIx_Check_key(info->key, PMIX_SESSION_APP) ||
                   PMIx_Check_key(info->key, PMIX_SESSION_JOB)) {
            bool apps = PMIx_Check_key(info->key, PMIX_SESSION_APP);

            darray = info->value.data.darray;
            if (PMIX_DATA_ARRAY != info->value.type || NULL == darray ||
                (apps ? PMIX_APP : PMIX_INFO) != darray->type ||
                (apps && (0 == darray->size || NULL == darray->array))) {
                *why = apps ? "it is not an array of apps" : "it is not an array of info";
                return PMIX_ERR_BAD_PARAM;
            }
            if (apps) {
                has_apps = true;
            } else {
                has_job = true;
            }
        }
    }

    /* and do they agree */
    *what = "(the request as a whole)";
    /* PMIX_ALLOC_TIME_LIMIT is the limit an existing allocation is to have
     * from now on: not for a new one, whose limit PMIX_ALLOC_TIME gives,
     * and not together with PMIX_ALLOC_TIME */
    if (has_tlimit && (has_time || PMIX_ALLOC_NEW == req->allocdir)) {
        *why = "it gives PMIX_ALLOC_TIME_LIMIT with PMIX_ALLOC_TIME, or for a new allocation";
        return PMIX_ERR_BAD_PARAM;
    }
    if ((has_apps || has_job) && (PMIX_ALLOC_NEW != req->allocdir || !has_apps)) {
        *why = "it brings a job other than with the apps of a new allocation";
        return PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_ALLOC_NEW == req->allocdir && !asks) {
        *why = "it asks for no nodes, cpus, memory or resource blocks";
        return PMIX_ERR_BAD_PARAM;
    }
    *what = NULL;
    return PMIX_SUCCESS;
}

void prte_ras_base_modify(int fd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t*)cbdata;
    prte_ras_base_selected_module_t *mod;
    deferred_release_t *dr;
    prte_job_t *jptr;
    pmix_status_t rc;
    int i;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    /* When the request reached us, before anything here can delay it */
    gettimeofday(&req->submitted, NULL);

    /* an offered set operation on process sets has its own path - see
     * pmix_server_dpp.c */
    /* refused there when DPP is not built or not enabled */
#ifdef PMIX_ALLOC_SETOP
    if (PMIX_ALLOC_SETOP == req->allocdir) {
        prte_pmix_server_dpp_request(req);
        return;
    }
#endif

    /* a request that cannot be served is refused before anything acts on
     * it, a scheduler included */
    {
        const char *what, *why;

        rc = ras_base_check_request(req, &what, &why);
        if (PMIX_SUCCESS != rc) {
            prte_show_help_proc(&req->tproc, "help-ras-base.txt", "ras-base:bad-request", true,
                                PMIx_Alloc_directive_string(req->allocdir),
                                (NULL == what) ? "" : what, (NULL == why) ? "" : why);
            req->pstatus = rc;
            goto respond;
        }
    }

    /* Hold a release while the DVM is still growing, and replay it once the
     * grow resolves.  Deferring beats rejecting: a caller has no way to know a
     * grow is in flight - ras/slurm's extend acknowledges phase one as soon as
     * the scheduler answers, long before its daemons join - and a target that
     * is still joining becomes removable seconds later, so parking is what
     * keeps the semantics the caller expects.
     *
     * The guard sits here, at the driver's entry, rather than beside campaign
     * creation, so it covers both routes into the shrink machinery at once:
     * the component path (ras/slurm's modify) and the base's own
     * ras_base_complete_release_request, which runs downstream of this. */
    if (PMIX_ALLOC_RELEASE == req->allocdir && prte_ras_base_dvm_is_growing()) {
        PMIX_OUTPUT_VERBOSE((2, prte_ras_base_framework.framework_output,
                             "%s ras:base:modify deferring release - the DVM is"
                             " still growing",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        dr = PMIX_NEW(deferred_release_t);
        if (NULL == dr) {
            req->pstatus = PMIX_ERR_NOMEM;
            goto respond;
        }
        dr->req = req;
        pmix_list_append(&prte_ras_base.deferred_releases, &dr->super);
        return;
    }

    // set the default response
    req->pstatus = PMIX_ERR_NOT_SUPPORTED;

    /* Refuse a size change outside elastic mode before any module acts on
     * it: the scheduler-owned ones ask their scheduler first, and an
     * allocation granted to a request we then refuse would be stranded.
     * ACTIVATE always grows the DVM.  Under a scheduler, so do NEW and EXTEND
     * (they are served by asking for nodes) and RELEASE (the nodes go back).
     * Without one, a NEW or EXTEND that names no nodes asks for nothing the
     * DVM does not already have - an EXTEND of that kind changes only the
     * time limit or the disposition - and a release shrinks only if its
     * nodes carry daemons, which is decided where the nodes are known,
     * below. */
    if (!prte_elastic_mode) {
        bool resize = false;

        switch (req->allocdir) {
#if defined(PMIX_ALLOC_ACTIVATE)
        case PMIX_ALLOC_ACTIVATE:
            resize = true;
            break;
#endif
        case PMIX_ALLOC_NEW:
        case PMIX_ALLOC_EXTEND:
            resize = prte_ras_base.scheduler_owned || ras_base_request_names_nodes(req);
            break;
        case PMIX_ALLOC_RELEASE:
            resize = prte_ras_base.scheduler_owned;
            break;
        default:
            break;
        }
        if (resize &&
            !ras_base_resize_allowed(PMIx_Alloc_directive_string(req->allocdir), NULL,
                                     &req->tproc)) {
            goto respond;
        }
    }

    /* Naming hosts to bring into the DVM, or to start daemons on, is for
     * whoever may change the DVM - whether named directly or in a file of
     * them, which is read as the requester (prte_pmix_server_grow_permitted).
     * Activation is served here, so it is always judged here; a grow is
     * judged here unless a scheduler is to decide it. A host naming an
     * account to reach it as is refused from anyone, and before a scheduler
     * is asked: the DVM runs no daemon as another user, so it would only
     * refuse the grant once the scheduler had made it.
     *
     * A NEW or EXTEND that a resource manager grants in the DVM's own name -
     * every scheduler-owned module but ras/pmix, which hands the request to
     * a scheduler along with who asked - is judged by the same rule whether
     * or not it names hosts: the nodes it is served with join the DVM, and
     * the allocation is the DVM's, not the requester's. */
    {
        bool files, user, named, as_dvm, activate = false;

#if defined(PMIX_ALLOC_ACTIVATE)
        activate = (PMIX_ALLOC_ACTIVATE == req->allocdir);
#endif
        as_dvm = (PMIX_ALLOC_NEW == req->allocdir || PMIX_ALLOC_EXTEND == req->allocdir) &&
                 prte_ras_base.scheduler_owned && !ras_base_scheduler_decides();
        named = ras_base_names_hosts(req, &files, &user);
        if (user) {
            prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                "ras-base:user-host", true,
                                PMIx_Alloc_directive_string(req->allocdir));
            req->pstatus = PMIX_ERR_BAD_PARAM;
            goto respond;
        }
        if (((named && (activate || !ras_base_scheduler_decides())) || as_dvm) &&
            !prte_pmix_server_grow_permitted(&req->tproc, req->info, req->ninfo)) {
            prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                "ras-base:grow-not-permitted", true,
                                PMIx_Alloc_directive_string(req->allocdir),
                                named ? (files ? "a file of hosts" : "hosts")
                                      : "an allocation the DVM is to be granted");
            req->pstatus = PMIX_ERR_NO_PERMISSIONS;
            goto respond;
        }
    }

    /* Taking nodes out of the DVM is judged the same way, unless a
     * scheduler is to decide it */
    if (PMIX_ALLOC_RELEASE == req->allocdir && !ras_base_scheduler_decides()) {
        const char *what = "nodes";

        if (!ras_base_release_permitted(req, &what)) {
            prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                "ras-base:release-not-permitted", true, what);
            req->pstatus = PMIX_ERR_NO_PERMISSIONS;
            goto respond;
        }
    }

    /* A request names its allocation, the nodes it means, and the user and
     * group it is for, once: the paths after this - and the scheduler the
     * request is passed to - read whichever entry they look for first or
     * last, and must all read the same one */
    {
        static const char *const once[] = {PMIX_ALLOC_ID, PMIX_ALLOC_NODE_LIST,
                                           PMIX_ALLOC_UID, PMIX_ALLOC_GID, NULL};
        const char *repeated = NULL;
        size_t k, count;

        for (k = 0; NULL == repeated && NULL != once[k]; k++) {
            count = 0;
            for (size_t n = 0; n < req->ninfo; n++) {
                if (PMIx_Check_key(req->info[n].key, once[k])) {
                    ++count;
                }
            }
            if (1 < count) {
                repeated = once[k];
            }
        }
        if (NULL != repeated) {
            prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                "ras-base:key-repeated", true,
                                PMIx_Alloc_directive_string(req->allocdir), repeated);
            req->pstatus = PMIX_ERR_BAD_PARAM;
            goto respond;
        }
    }

    /* An allocation's PMIX_ALLOC_ID is the scheduler's to assign - or, with
     * no scheduler, ras/hosts' - and is how the allocation is named from then
     * on. A requester names its request with PMIX_ALLOC_REQ_ID instead, so a
     * PMIX_ALLOC_ID on a new request is refused rather than passed to the
     * module that assigns one. Checked before any module sees the request,
     * as nothing after this point could tell the two apart. */
    if (PMIX_ALLOC_NEW == req->allocdir) {
        for (size_t n = 0; n < req->ninfo; n++) {
            if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_ID)) {
                prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                    "ras-base:alloc-id-requested", true);
                req->pstatus = PMIX_ERR_BAD_PARAM;
                goto respond;
            }
        }
    }

    /* An EXTEND may name the allocation by the PMIX_ALLOC_REQ_ID it was
     * requested under rather than by its PMIX_ALLOC_ID. Everything past this
     * point - the scheduler included - works by PMIX_ALLOC_ID, so the req_id
     * is turned into it here. A req_id need not be unique, so it names an
     * allocation only to the job that requested it, and only if that job
     * made one request under it (prte_get_session_object_from_refid). One
     * that names none of that job's allocations is left as it is: ras/slurm
     * reads an EXTEND's req_id as the name of a new request, and the base
     * refuses it as not found (ras_base_prepare_grow). */
    if (PMIX_ALLOC_EXTEND == req->allocdir) {
        rc = ras_base_resolve_req_id(req);
        if (PMIX_SUCCESS != rc) {
            req->pstatus = rc;
            goto respond;
        }
    }

    /* Whom an allocation is for: what the requester may name, and the
     * requester itself where it names nothing. Settled before any module
     * sees the request, since a module passes it on to its scheduler */
    rc = prte_ras_base_alloc_owner(req);
    if (PMIX_SUCCESS != rc) {
        req->pstatus = rc;
        goto respond;
    }

#if defined(PMIX_ALLOC_ACTIVATE)
    if (PMIX_ALLOC_ACTIVATE == req->allocdir) {
        /* served here rather than by a module - see the note on
         * ras_base_activate_request */
        ras_base_activate_request(req);
        goto respond;
    }
#endif

    // cycle across the modules and give each a chance to execute request
    PMIX_LIST_FOREACH(mod, &prte_ras_base.selected_modules, prte_ras_base_selected_module_t) {
        if (NULL != req->key &&
            0 != strcasecmp(req->key, mod->component->pmix_mca_component_name)) {
            continue;
        }
        if (NULL != mod->module->modify) {
            rc = mod->module->modify(req);
            if (PMIX_SUCCESS == rc ||
                PMIX_OPERATION_IN_PROGRESS == req->pstatus) {
                // the module is handling it and will call
                // the callback function when complete
                return;
            } else if (PMIX_OPERATION_SUCCEEDED == rc) {
                // the change was atomically accomplished
                req->pstatus = PMIX_SUCCESS;
                break;
            } else if (PMIX_ERR_TAKE_NEXT_OPTION == rc ||
                       PMIX_ERR_NOT_SUPPORTED == rc) {
                // module couldn't do it
                continue;
            } else {
                // true error
                req->pstatus = rc;
                break;
            }
        }
    }

    // get here if the module isn't handling the results itself

    // if we met the request, then process the results
    if (PMIX_SUCCESS == req->pstatus) {
        prte_ras_base_complete_request(req);
    }

respond:
    /* A request that parked the DVM owes it back if it fails.
     *
     * prte_ras_base_add_hosts() clears prte_dvm_ready and its caller parks
     * the requesting job in prte_cache; only the grow's VM_READY re-entry
     * (state_dvm.c) sets the flag again and drains the cache.  A request that
     * never reaches a grow therefore left that job - and every job cached
     * behind it - waiting on a DVM that would never be ready again.  One
     * mistyped --add-hostfile path was enough to hang a tool for the life of
     * the DVM, and nothing timed it out.
     *
     * Fail the job that asked before releasing the rest: it asked for nodes
     * it did not get, so launching it on the old allocation would be
     * answering a question nobody put.  The flag is on the request rather
     * than inferred from prte_dvm_ready because that flag is also false while
     * somebody else's grow is in flight, and this must not cut that short. */
    PMIX_OUTPUT_VERBOSE((2, prte_ras_base_framework.framework_output,
                         "%s ras:base:modify respond dvm_held=%s pstatus=%s jdata=%s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         req->dvm_held ? "true" : "false",
                         PMIx_Error_string(req->pstatus),
                         (NULL == req->jdata) ? "NULL" : PRTE_JOBID_PRINT(req->jdata->nspace)));
    if (req->dvm_held && PMIX_SUCCESS != req->pstatus) {
        prte_dvm_ready = true;
        if (NULL != req->jdata) {
            /* Take the requester out of the cache BEFORE draining it.
             * prte_plm_base_release_cached_jobs() spawns each cached job
             * synchronously, while PRTE_ACTIVATE_JOB_STATE only posts an
             * event - so leaving it there launches the very job we are about
             * to fail, and the failure then arrives while the plm is still
             * building that job's launch message and destructs its state
             * caddy underneath it.  Removing it is also what stops a later
             * drain from spawning a job that has since been terminated; the
             * cache holds a borrowed pointer, so clearing the slot is all it
             * takes. */
            for (i = 0; i < prte_cache->size; i++) {
                jptr = (prte_job_t *) pmix_pointer_array_get_item(prte_cache, i);
                if (jptr == req->jdata) {
                    pmix_pointer_array_set_item(prte_cache, i, NULL);
                    break;
                }
            }
        }
        /* everything else was only queued behind us - nothing was wrong
         * with those */
        prte_plm_base_release_cached_jobs();
        if (NULL != req->jdata) {
            /* Answer the requester directly rather than through the state
             * machine.  This job has not been through prte_plm.spawn(), so it
             * has no namespace yet, and there is nothing for the state
             * machine to do with one: nothing is running under it and nothing
             * downstream can address it.  All that is owed is an answer, and
             * prte_plm_base_spawn_response() delivers it by the job's
             * originator and room number rather than by its name -
             * prte_plm_base_spawn_alloc_failed() reaches for it directly for
             * the same reason.  (errmgr/dvm's job_errors() also handles a
             * nameless job now, and safely; this does not depend on that.) */
            prte_plm_base_spawn_response(prte_pmix_convert_job_state_to_error(PRTE_JOB_STATE_ALLOC_FAILED),
                                         req->jdata);
        }
    }

    // execute the callback
    if (NULL != req->infocbfunc) {
        req->infocbfunc(req->pstatus, req->info, req->ninfo, req->cbdata, prte_pmix_server_req_release, req);
        return;
    }

    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);

    PMIX_RELEASE(req);
}

void prte_ras_base_shrink_complete(prte_shrink_campaign_t *campaign)
{
    prte_ras_base_selected_module_t *mod;

    /* cycle across the active modules and give each that supports the
     * entry point a chance to release the freed resources back to the
     * scheduler. Unlike modify, a shrink completion is not keyed to a
     * single component, so every module is offered the campaign. */
    PMIX_LIST_FOREACH(mod, &prte_ras_base.selected_modules, prte_ras_base_selected_module_t) {
        if (NULL != mod->module->shrink_complete) {
            mod->module->shrink_complete(campaign);
        }
    }
}

/* Report the application procs killed by the release of this node.  Nothing
 * else does: the target daemon's proc-state updates race the routing teardown
 * its departure starts, and its later comm failure is ignored (errmgr_dvm.c).
 * An unaccounted proc holds its job below PRTE_JOB_STATE_TERMINATED forever.
 *
 * KILLED_BY_RELEASE, not TERMINATED: the release is planned, the kill is not.
 * Reported as a normal termination it left prun exiting 0 for a job that lost
 * ranks mid-fence.  errmgr/dvm decides what it costs.  Accounting is
 * unchanged - proc_errors force-marks WAITPID_FIRED and IOF_COMPLETE for a
 * remote proc, driving the same TERMINATED activation raised here before.
 *
 * A node lists procs that exited earlier until their whole job terminates, so
 * without the RECORDED test the release of an idle node would abort a healthy
 * job.  Runs before prte_plm_base_reset_dvm_node(), which can drop the map's
 * last reference to the node.
 *
 * Then every application proc the node still lists - the ones just killed
 * and the ones that finished earlier alike - is taken off it, and the node
 * out of each job's map once the job has nothing left there
 * (prte_state_base_recover_resources).  Keeping a finished proc on the node
 * until its job ends is right while the node is in the DVM, because its
 * daemon reports the job's procs in one message when they are all done.  It
 * is wrong once the node leaves: the job's map would still place the proc
 * there, and every daemon that later joins is told of the job through that
 * map - so a daemon started on the same node again took the proc for its own
 * and registered it as a local client of a job it had been told has none
 * there, and with no daemon on the node at all the job could not be read
 * back.  The slot the proc held would also stay counted against the node.
 * Recovery is idempotent, so the errmgr's own recovery of a killed proc in a
 * recoverable job finds nothing left to do. */
static void release_node_procs(prte_node_t *node)
{
    prte_proc_t *proc;
    prte_job_t *jdata;
    int i;

    if (NULL == node || NULL == node->procs) {
        return;
    }

    for (i = 0; i < node->procs->size; i++) {
        proc = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, i);
        if (NULL == proc) {
            continue;
        }
        /* defensive: only application procs are recorded on a node, but the
         * daemon job is not ours to account for -- the per-target block owns
         * the target daemon's teardown */
        if (PMIX_CHECK_NSPACE(proc->name.nspace, PRTE_PROC_MY_NAME->nspace)) {
            continue;
        }
        /* already accounted for: it reported its own termination before the
         * release reached it, so the release did not kill it */
        if (PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_RECORDED)) {
            continue;
        }
        PMIX_OUTPUT_VERBOSE((2, prte_ras_base_framework.framework_output,
                             "%s ras:base:shrink killing live proc %s with node %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_NAME_PRINT(&proc->name), node->name));
        PRTE_ACTIVATE_PROC_STATE(&proc->name, PRTE_PROC_STATE_KILLED_BY_RELEASE);
    }

    for (i = 0; i < node->procs->size; i++) {
        proc = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, i);
        if (NULL == proc) {
            continue;
        }
        if (PMIX_CHECK_NSPACE(proc->name.nspace, PRTE_PROC_MY_NAME->nspace)) {
            continue;
        }
        jdata = prte_get_job_data_object(proc->name.nspace);
        if (NULL == jdata) {
            continue;
        }
        PMIX_OUTPUT_VERBOSE((2, prte_ras_base_framework.framework_output,
                             "%s ras:base:shrink recovering proc %s from node %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_NAME_PRINT(&proc->name), node->name));
        /* may release proc: it is not touched again */
        prte_state_base_recover_resources(jdata, proc);
    }
}

/* A campaign that returned a session the scheduler instantiated has run its
 * course - completed, or abandoned with the nodes back in the general pool -
 * and the scheduler is told the session is over */
static void ras_base_report_returned(prte_shrink_campaign_t *camp)
{
    if (NULL != camp->session) {
        prte_pmix_server_session_complete(camp->session);
        PMIX_RELEASE(camp->session);
        camp->session = NULL;
    }
}

/* Nodes a shrink took out of a session that goes on: the session no longer
 * holds them, and the scheduler, if it instantiated the session, is told
 * they have come back (prte_pmix_server_session_returned) */
typedef struct {
    pmix_list_item_t super;
    prte_session_t *session;    /* retained */
    char **nodes;
} ras_base_returned_t;

static void rtcon(ras_base_returned_t *p)
{
    p->session = NULL;
    p->nodes = NULL;
}
static void rtdes(ras_base_returned_t *p)
{
    if (NULL != p->session) {
        PMIX_RELEASE(p->session);
    }
    PMIx_Argv_free(p->nodes);
}
static PMIX_CLASS_INSTANCE(ras_base_returned_t, pmix_list_item_t, rtcon, rtdes);

static void ras_base_leave_session(pmix_list_t *returned, prte_node_t *node)
{
    prte_session_t *s = node->session;
    ras_base_returned_t *rt;
    int k;

    for (k = 0; k < s->nodes->size; k++) {
        if (node == (prte_node_t *) pmix_pointer_array_get_item(s->nodes, k)) {
            pmix_pointer_array_set_item(s->nodes, k, NULL);
            PMIX_RELEASE(node);
            break;
        }
    }
    node->session = NULL;
    if (!(s->flags & PRTE_SESSION_FLAG_SCHEDULER)) {
        return;
    }
    PMIX_LIST_FOREACH(rt, returned, ras_base_returned_t) {
        if (rt->session == s) {
            PMIx_Argv_append_nosize(&rt->nodes, node->name);
            return;
        }
    }
    rt = PMIX_NEW(ras_base_returned_t);
    if (NULL == rt) {
        return;
    }
    PMIX_RETAIN(s);
    rt->session = s;
    PMIx_Argv_append_nosize(&rt->nodes, node->name);
    pmix_list_append(returned, &rt->super);
}

/* A completed shrink campaign waiting for its departing daemons to go before
 * it reports. The broadcast completing means every daemon has received the
 * shrink, not that the targets have left: each lingers until its part of the
 * broadcast's acknowledgement is through (prted_comm.c), and until it exits
 * it still holds its node - its PMIx session rendezvous among other things,
 * so a daemon started there in the meantime cannot start. So the campaign's
 * completion event, and the nodes it returns to a scheduler, wait until the
 * targets are seen to go (prte_ras_base_daemon_departed), or for
 * prte_ras_base.departure_timeout seconds if that is never seen. */
typedef struct {
    pmix_list_item_t super;
    prte_shrink_campaign_t *camp;   // owned: released once reported
    pmix_list_t returned;           // ras_base_returned_t to report
    pmix_rank_t *waiting;           // the targets not yet seen to go
    int nwaiting;
    prte_event_t timer;
    bool armed;
} ras_base_departure_t;

static void dpcon(ras_base_departure_t *p)
{
    p->camp = NULL;
    PMIX_CONSTRUCT(&p->returned, pmix_list_t);
    p->waiting = NULL;
    p->nwaiting = 0;
    /* set when the wait begins; armed says whether it has */
    memset(&p->timer, 0, sizeof(p->timer));
    p->armed = false;
}
static void dpdes(ras_base_departure_t *p)
{
    if (p->armed) {
        prte_event_evtimer_del(&p->timer);
    }
    if (NULL != p->camp) {
        PMIX_RELEASE(p->camp);
    }
    PMIX_LIST_DESTRUCT(&p->returned);
    free(p->waiting);
}
static PMIX_CLASS_INSTANCE(ras_base_departure_t, pmix_list_item_t, dpcon, dpdes);

/* Report what a shrink campaign returns, now its targets have gone: the RAS
 * modules' release hook, a whole session's completion, the sessions it took
 * nodes from, and the requester's phase-two completion event */
static void ras_base_report_departed(ras_base_departure_t *dp)
{
    prte_shrink_campaign_t *camp = dp->camp;
    ras_base_returned_t *rt;

    pmix_list_remove_item(&prte_ras_base.departures, &dp->super);
    prte_ras_base_shrink_complete(camp);
    ras_base_report_returned(camp);
    PMIX_LIST_FOREACH(rt, &dp->returned, ras_base_returned_t) {
        prte_pmix_server_session_returned(rt->session, rt->nodes);
    }
    if (camp->have_requester) {
        prte_plm_base_dvm_mod_notify(&camp->requester, camp->alloc_id,
                                     camp->req_id, true, PMIX_SUCCESS);
    }
    PMIX_RELEASE(dp);
}

static void ras_base_departure_timeout(int sd, short args, void *cbdata)
{
    ras_base_departure_t *dp = (ras_base_departure_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    dp->armed = false;
    pmix_output_verbose(2, prte_ras_base_framework.framework_output,
                        "%s ras:base: %d of a shrink's daemons not seen to depart in %d seconds"
                        " - reporting the shrink done",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), dp->nwaiting,
                        prte_ras_base.departure_timeout);
    ras_base_report_departed(dp);
}

void prte_ras_base_daemon_departed(pmix_rank_t rank)
{
    ras_base_departure_t *dp, *next;
    int k;

    PMIX_LIST_FOREACH_SAFE(dp, next, &prte_ras_base.departures, ras_base_departure_t) {
        for (k = 0; k < dp->nwaiting; k++) {
            if (rank == dp->waiting[k]) {
                dp->waiting[k] = dp->waiting[--dp->nwaiting];
                break;
            }
        }
        if (0 == dp->nwaiting) {
            pmix_output_verbose(2, prte_ras_base_framework.framework_output,
                                "%s ras:base: a shrink's daemons have all departed",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            ras_base_report_departed(dp);
        }
    }
}

void prte_ras_base_drop_departures(void)
{
    ras_base_departure_t *dp;

    while (NULL != (dp = (ras_base_departure_t *) pmix_list_remove_first(&prte_ras_base.departures))) {
        PMIX_RELEASE(dp);
    }
}

/* Thread-shift target: collectively complete a DVM shrink campaign.  Runs once
 * per campaign on the DVM master, on a fresh event (posted from the grpcomm
 * xcast-completion callback below) so it never executes nested inside the xcast
 * call stack.  By this point the reliable shrink broadcast has been received by
 * every daemon, so the master tears the whole set of targets out of the DVM in
 * a single batch — one routing-tree repair for all of them — rather than once
 * per daemon as each departs.  Because every target is marked failed and its
 * node detached here, the later real departures fall through the errmgr as
 * harmless no-ops (see errmgr_dvm.c). */
static void shrink_campaign_complete(int sd, short args, void *cbdata)
{
    prte_shrink_campaign_t *camp = (prte_shrink_campaign_t *) cbdata;
    ras_base_departure_t *dp;
    struct timeval tv = {0, 0};
    prte_job_t *daemons;
    prte_proc_t *dproc;
    prte_node_t *node;
    pmix_data_array_t failed = PMIX_DATA_ARRAY_STATIC_INIT;
    pmix_rank_t *fr;
    pmix_list_t returned;
    ras_base_returned_t *rt;
    int t;

    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_CONSTRUCT(&returned, pmix_list_t);

    dp = PMIX_NEW(ras_base_departure_t);
    dp->waiting = (pmix_rank_t *) malloc((0 < camp->ntargets ? camp->ntargets : 1) *
                                         sizeof(pmix_rank_t));

    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);

    /* one batch routing-tree repair for the whole campaign: report every target
     * as failed in a single promotion/descendant pass, replacing the up-to-m
     * per-daemon repairs the individual departures would otherwise drive. */
    failed.type = PMIX_PROC_RANK;
    failed.size = camp->ntargets;
    failed.array = malloc(camp->ntargets * sizeof(pmix_rank_t));
    if (NULL != failed.array) {
        fr = (pmix_rank_t *) failed.array;
        for (t = 0; t < camp->ntargets; t++) {
            fr[t] = camp->targets[t];
        }
        prte_rml_repair_routing_tree(&failed, false, /* epoch = */ 0);
        free(failed.array);
        failed.array = NULL;
    }

    /* per-target HNP teardown: mark the daemon gone and detach its node from the
     * DVM's usable set so a released job cannot remap onto it.  This mirrors the
     * comm-failure bookkeeping (unset ALIVE, set state, decrement num_daemons)
     * plus the node detach the grow-rollback path uses. */
    if (NULL != daemons) {
        for (t = 0; t < camp->ntargets; t++) {
            dproc = (prte_proc_t *) pmix_pointer_array_get_item(daemons->procs,
                                                                camp->targets[t]);
            if (NULL == dproc) {
                continue;
            }
            node = dproc->node;
            release_node_procs(node);
            if (PRTE_FLAG_TEST(dproc, PRTE_PROC_FLAG_ALIVE)) {
                PRTE_FLAG_UNSET(dproc, PRTE_PROC_FLAG_ALIVE);
                dproc->state = PRTE_PROC_STATE_TERMINATED;
                if (0 < prte_process_info.num_daemons) {
                    --prte_process_info.num_daemons;
                }
                /* still running: the report waits for it to go */
                if (NULL != dp->waiting) {
                    dp->waiting[dp->nwaiting++] = dproc->name.rank;
                }
            }
            if (NULL != node) {
                if (NULL != node->session && node->session != prte_default_session) {
                    /* a session torn down whole has let go of its nodes
                     * already; this one goes on without the node */
                    ras_base_leave_session(&returned, node);
                }
                if (node->daemon == dproc) {
                    node->daemon = NULL;
                    PMIX_RELEASE(dproc);
                }
                /* return the node to a pristine, never-launched state so a later
                 * grow can relaunch a daemon on it (clears the launch flags and
                 * drops it from the daemon-job map) */
                prte_plm_base_reset_dvm_node(node);
            }
        }
    }

    /* the campaign has drained: drop the fence it raised, give the RAS modules
     * their release hook, tell the requester the DVM now reflects the new size,
     * and release any jobs held behind the fence once it reaches zero. */
    prte_dvm_launch_fence -= camp->pending;
    pmix_list_remove_item(&prte_shrink_campaigns, &camp->super);
    if (0 == prte_dvm_launch_fence) {
        prte_plm_base_fence_release();
    }

    /* What the campaign reports waits for its targets to go. The campaign
     * passes to the departure record, with the list's reference on it, and so
     * do the sessions it took nodes from. */
    dp->camp = camp;
    while (NULL != (rt = (ras_base_returned_t *) pmix_list_remove_first(&returned))) {
        pmix_list_append(&dp->returned, &rt->super);
    }
    PMIX_LIST_DESTRUCT(&returned);
    pmix_list_append(&prte_ras_base.departures, &dp->super);
    if (0 == dp->nwaiting) {
        ras_base_report_departed(dp);
        return;
    }
    tv.tv_sec = (0 < prte_ras_base.departure_timeout) ? prte_ras_base.departure_timeout : 0;
    prte_event_evtimer_set(prte_event_base, &dp->timer, ras_base_departure_timeout, dp);
    prte_event_evtimer_add(&dp->timer, &tv);
    dp->armed = true;
}

/* grpcomm xcast-completion callback: fires on the master, inside the xcast call
 * stack, once the whole DVM has received the shrink broadcast.  Keep it trivial
 * — thread-shift the real teardown onto a fresh event, because that teardown
 * drives routing-tree fault handlers that must not run nested inside grpcomm. */
static void shrink_xcast_complete(void *cbdata)
{
    prte_shrink_campaign_t *camp = (prte_shrink_campaign_t *) cbdata;
    prte_event_set(prte_event_base, &camp->ev, -1, PRTE_EV_WRITE,
                   shrink_campaign_complete, camp);
    PMIX_POST_OBJECT(camp);
    prte_event_active(&camp->ev, PRTE_EV_WRITE, 1);
}

/* monotonic counter used to assign unique session ids to reservations - a
 * session id is PRRTE's own, unlike the allocation's PMIX_ALLOC_ID */
static uint32_t prte_ras_reservation_counter = 0;

/* Create a new reservation owned by the given namespace, and belonging to
 * owner_uid/owner_gid - the PMIX_ALLOC_UID/GID the allocation was granted
 * for. The group's members may use it only if the request named the group
 * (group_named). alloc_id is the PMIX_ALLOC_ID the module that served the
 * request assigned, and is required; req_id, the requester's
 * PMIX_ALLOC_REQ_ID, is optional. Returns NULL on failure. */
static prte_session_t *create_reservation(const char *nspace, uint8_t inherit,
                                          pmix_proc_t *requestor,
                                          const char *alloc_id, const char *req_id,
                                          uid_t owner_uid, gid_t owner_gid, bool group_named)
{
    prte_session_t *s;
    prte_job_t *ownerjob;
    int rc;

    s = PMIX_NEW(prte_session_t);
    if (NULL == s) {
        return NULL;
    }
    /* assign a fresh, unique session id - never 0, the default session's,
     * nor UINT32_MAX, which is no session's */
    do {
        s->session_id = ++prte_ras_reservation_counter;
    } while (0 == s->session_id || UINT32_MAX == s->session_id ||
             prte_session_id_in_use(s->session_id));
    s->alloc_refid = strdup(alloc_id);
    if (NULL != req_id) {
        s->user_refid = strdup(req_id);
    }
    if (NULL == s->alloc_refid || (NULL != req_id && NULL == s->user_refid)) {
        PMIX_RELEASE(s);
        return NULL;
    }
    s->flags |= PRTE_SESSION_FLAG_RESERVED | PRTE_SESSION_FLAG_DYNAMIC;
    PMIX_LOAD_NSPACE(s->owner, nspace);
    s->inheritance = inherit;
    if (NULL != requestor) {
        PMIX_XFER_PROCID(&s->requestor, requestor);
        prte_session_set_requested_by(s, requestor);
    }
    /* retain the owning namespace's job object so its children subtree stays
     * walkable for CHILD-flavored drain; NULL for a tool with no job object */
    ownerjob = prte_get_job_data_object(nspace);
    if (NULL != ownerjob) {
        PMIX_RETAIN(ownerjob);
        s->owner_job = ownerjob;
    }
    /* The user owns the reservation: who may use or change it is decided by
     * uid (prte_pmix_server_session_usable_uid,
     * prte_pmix_server_session_permitted_uid), since a tool's namespace
     * lives only as long as the command that made it */
    s->owner_uid = owner_uid;
    s->owner_gid = owner_gid;
    if (group_named) {
        PRTE_FLAG_SET(s, PRTE_SESSION_FLAG_GROUP_ACCESS);
    }
    rc = prte_set_session_object(s);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_RELEASE(s);
        return NULL;
    }
    return s;
}

/* Give a reservation just made for the allocation a spawn carries
 * (PMIX_SPAWN_ALLOC) to the job being spawned.
 *
 * The request is made in the name of whoever asked for the spawn, because
 * that is who is asking - but the allocation is for the job, and a
 * reservation lives as long as the namespace that owns it
 * (prte_ras_base_check_reservations_on_term). Left with the requester, it
 * ends when the requester does: a tool that spawns and leaves while its job
 * runs takes the job's nodes with it, and a parent that outlives its child
 * keeps the child's nodes held after the child is done. Owned by the job,
 * it ends with the job, whoever asked for it and whenever they leave.
 *
 * The job is named when the DVM first receives it (prte_plm_base_receive),
 * before its allocation is asked for, so it can own the reservation from
 * the moment there is one. It is not yet in prte_job_data, so it is
 * retained here rather than looked up. A job with no name, which should not
 * happen, leaves the reservation with the requester as before: an empty
 * namespace would match every other one.
 *
 * Only a reservation made for this request: an EXTEND of an existing one,
 * or one the request named an owner for (PMIX_ALLOC_TARGET), is not the
 * job's to take. */
static void ras_base_give_to_spawned_job(prte_session_t *s, prte_pmix_server_req_t *req)
{
    if (!req->spawn_alloc || NULL == req->jdata ||
        PMIX_NSPACE_INVALID(req->jdata->nspace)) {
        return;
    }
    PMIX_LOAD_NSPACE(s->owner, req->jdata->nspace);
    if (s->owner_job != req->jdata) {
        if (NULL != s->owner_job) {
            PMIX_RELEASE(s->owner_job);
        }
        PMIX_RETAIN(req->jdata);
        s->owner_job = req->jdata;
    }
}

/* Register the named nodes with the destination reservation: set each node's
 * session backpointer and store a retained reference in the reservation. The
 * node objects themselves live in the global pool, which is why this takes the
 * node *names* and resolves them with prte_node_match: the caller's working
 * list has already been drained into the pool by prte_ras_base_node_insert, so
 * the names must be snapshotted before that insert and handed in here. */
static void add_nodes_to_session(char **names, prte_session_t *dest)
{
    prte_node_t *gnode;
    int k, i;
    bool present;

    if (NULL == dest || dest == prte_default_session || NULL == names) {
        return;
    }
    for (i = 0; NULL != names[i]; i++) {
        gnode = prte_node_match(NULL, names[i]);
        if (NULL == gnode) {
            continue;
        }
        gnode->session = dest;
        /* avoid a double reference on EXTEND */
        present = false;
        for (k = 0; k < dest->nodes->size; k++) {
            if (gnode == (prte_node_t *) pmix_pointer_array_get_item(dest->nodes, k)) {
                present = true;
                break;
            }
        }
        if (!present) {
            PMIX_RETAIN(gnode);
            pmix_pointer_array_add(dest->nodes, gnode);
        }
    }
}

static int ras_base_start_dvm_shrink(prte_pmix_server_req_t *req,
                                     pmix_rank_t *ranks, int32_t nranks,
                                     prte_shrink_campaign_t **campaign,
                                     bool report_xcast_failure);
static int ras_base_create_shrink_campaign(prte_pmix_server_req_t *req,
                                           pmix_rank_t *ranks, int32_t nranks,
                                           prte_shrink_campaign_t **campaign);
static int ras_base_send_dvm_shrink(prte_shrink_campaign_t *camp,
                                    pmix_rank_t *ranks, int32_t nranks,
                                    bool report_xcast_failure);

void prte_ras_base_teardown_reservation(prte_session_t *session,
                                        bool return_to_scheduler)
{
    prte_node_t *nd;
    prte_shrink_campaign_t *camp = NULL;
    int k;
    pmix_rank_t *ranks = NULL;
    int32_t m = 0;
    int ret;
    bool report;

    if (NULL == session || session == prte_default_session) {
        return;
    }
    /* A session the scheduler instantiated is reported complete when it is
     * over (prte_pmix_server_session_complete) - whatever ended it, and
     * whether its nodes leave the DVM or stay in its general pool: either
     * way no session holds them any more. The report says everything has
     * been recovered, so where the nodes are shrunk out of the DVM it waits
     * until they have gone. Hold the session until then: teardown gives up
     * the registry's reference below, which may be the last. */
    report = (0 != (session->flags & PRTE_SESSION_FLAG_SCHEDULER));
    PMIX_RETAIN(session);

    /* Returning the nodes means shrinking their daemons out of the DVM, so
     * that whoever holds the allocation - the scheduler, or the resource
     * manager - has them back. That needs both someone to return them to
     * and a DVM that can change size. Without a scheduler the nodes are the
     * DVM's own and there is nobody to hand them to, and a DVM that is not
     * elastic cannot shed a daemon: either way the nodes go back to the
     * DVM's general pool, as any other teardown sends them. Taking nodes out
     * of a DVM with no scheduler is for whoever may change the DVM, by
     * releasing them from the general pool (ras_base_release_permitted). */
    if (return_to_scheduler && !(prte_ras_base.scheduler_owned && prte_elastic_mode)) {
        pmix_output_verbose(2, prte_ras_base_framework.framework_output,
                            "%s ras:base: session %u returns its nodes to the general pool: %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), session->session_id,
                            prte_ras_base.scheduler_owned ? "the DVM is not elastic"
                                                          : "there is no scheduler");
        return_to_scheduler = false;
    }

    /* The session is over: drop what the jobs that ran in it published to
     * last exactly this long.  It has to happen here rather than at any
     * job's end, because that is the whole meaning of PMIX_PERSIST_SESSION
     * - the data outlives the job that published it - and there is nothing
     * later that would know to look.  Each item carries the session id it
     * was published under, which is what selects: by now the publishing
     * jobs are gone and there may be no namespace left to name.
     *
     * The default session is excluded above, and rightly: it ends when the
     * DVM does, which takes the store with it. */
    prte_state_base_purge_session(session->session_id);

    /* if the nodes are being returned to the scheduler, collect the daemon
     * ranks of the member nodes BEFORE detaching so the DVM can shrink them
     * out. The shrink machinery terminates any jobs/daemons on those nodes. */
    if (return_to_scheduler) {
        ranks = (pmix_rank_t *) malloc(session->nodes->size * sizeof(pmix_rank_t));
        if (NULL != ranks) {
            for (k = 0; k < session->nodes->size; k++) {
                nd = (prte_node_t *) pmix_pointer_array_get_item(session->nodes, k);
                if (NULL == nd || NULL == nd->daemon) {
                    continue;
                }
                /* Never shrink ourselves out of our own DVM. A reservation may
                 * legitimately include the head node - a single-node DVM whose
                 * whole allocation is carved into one session is the extreme
                 * case - and ordering the master's own daemon to depart takes
                 * the DVM down with it, losing every other job still running
                 * on it. The head node simply reverts to the general pool. */
                if (nd->daemon->name.rank == PRTE_PROC_MY_NAME->rank) {
                    continue;
                }
                ranks[m++] = nd->daemon->name.rank;
            }
        }
    }

    /* clear the reservation's hold on its nodes BEFORE any shrink so the
     * reservation bookkeeping does not race the shrink-campaign accounting.
     * Each member node reverts to the default pool. */
    for (k = 0; k < session->nodes->size; k++) {
        nd = (prte_node_t *) pmix_pointer_array_get_item(session->nodes, k);
        if (NULL == nd) {
            continue;
        }
        if (nd->session == session) {
            nd->session = NULL;
        }
        pmix_pointer_array_set_item(session->nodes, k, NULL);
        PMIX_RELEASE(nd);
    }

    /* the reservation no longer withholds nodes */
    session->flags &= ~PRTE_SESSION_FLAG_RESERVED;
    /* drop the retained owning-job reference taken in create_reservation */
    if (NULL != session->owner_job) {
        PMIX_RELEASE(session->owner_job);
        session->owner_job = NULL;
    }

    /* Disarm the time limit, if one was in force.  The limit is on the
     * session's lifetime and that lifetime has just ended; leaving the event
     * armed would fire session_timeout_cb() on a reservation that no longer
     * exists and terminate whatever jobs are still recorded in session->jobs.
     * This mirrors what session_des() does, and has to be done here as well
     * because the session object is deliberately not released below. */
    if (NULL != session->timer) {
        prte_event_evtimer_del(session->timer->ev);
        PMIX_RELEASE(session->timer);
        session->timer = NULL;
    }
    session->timeout.tv_sec = 0;
    session->timeout.tv_usec = 0;
    session->expires = 0;

    /* Deregister so the reservation can no longer be looked up or targeted,
     * and give up the reference the registry held.  Deregistering also puts
     * the object out of reach of prte_finalize's sweep over prte_sessions,
     * so this is the only thing left that can reclaim it - which is why the
     * release has to happen here rather than being left for later.
     *
     * It is safe to let the object go because the job-side pointers into it
     * are counted: a job still running in this reservation - the very case
     * that used to make releasing it impossible - holds its own reference,
     * and the object survives until the last such job is destroyed.  See
     * prte_job_t::session and prte_set_job_session().
     *
     * Conditioning this on the session still being registered is what makes
     * the call idempotent: a second teardown of the same reservation drops
     * no second reference. */
    if (0 <= session->index) {
        pmix_pointer_array_set_item(prte_sessions, session->index, NULL);
        session->index = -1;
        PMIX_RELEASE(session);
    }

    if (return_to_scheduler && NULL != ranks && 0 < m) {
        /* Shrink them out through the ordinary machinery rather than by hand.
         * This used to pack and broadcast the shrink command itself, which
         * told the daemons to go but left the master still believing they
         * were there: node->daemon still pointing at a departed proc, the
         * node still in the daemon job's map, the daemon count unreduced.
         * A later grow onto that same node then "reused" the dead daemon and
         * sent its launch message to nobody ("node has gone down"), so a node
         * that had once been released could never be allocated again.  The
         * campaign's completion is what does that bookkeeping - one routing
         * repair and one node reset for the whole set - and it costs nothing
         * to go through it. */
        ret = ras_base_create_shrink_campaign(NULL, ranks, m, &camp);
        if (PRTE_SUCCESS == ret && NULL != camp && report) {
            /* reported when the campaign is done with the nodes */
            PMIX_RETAIN(session);
            camp->session = session;
            report = false;
        }
        if (PRTE_SUCCESS == ret) {
            ret = ras_base_send_dvm_shrink(camp, ranks, m, false);
        }
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
        }
    }
    if (NULL != ranks) {
        free(ranks);
    }
    if (report) {
        prte_pmix_server_session_complete(session);
    }
    PMIX_RELEASE(session);
}

#if defined(PMIX_ALLOC_INHERIT_CHILD)
/* True if nspace is the root job's namespace or any transitive spawn
 * descendant of it (a recursive walk of prte_job_t::children). */
static bool job_subtree_contains(prte_job_t *root, const pmix_nspace_t nspace)
{
    prte_job_t *child;

    if (NULL == root) {
        return false;
    }
    if (PMIX_CHECK_NSPACE(root->nspace, nspace)) {
        return true;
    }
    PMIX_LIST_FOREACH(child, &root->children, prte_job_t) {
        if (job_subtree_contains(child, nspace)) {
            return true;
        }
    }
    return false;
}

/* True if any job in the subtree rooted at root is still running (has not yet
 * reached PRTE_JOB_STATE_TERMINATED). */
static bool job_subtree_running(prte_job_t *root)
{
    prte_job_t *child;

    if (NULL == root) {
        return false;
    }
    if (root->state < PRTE_JOB_STATE_TERMINATED) {
        return true;
    }
    PMIX_LIST_FOREACH(child, &root->children, prte_job_t) {
        if (job_subtree_running(child)) {
            return true;
        }
    }
    return false;
}

/* True if nspace is the reservation's owning namespace or one of its derived
 * children (the transitive spawn subtree). Roots at the retained owner_job
 * when present, else at the jobs spawned directly into the reservation (the
 * tool-owner case). */
static bool reservation_term_in_genealogy(prte_session_t *s,
                                          const pmix_nspace_t nspace)
{
    int k;
    prte_job_t *j;

    if (PMIX_CHECK_NSPACE(s->owner, nspace)) {
        return true;
    }
    if (NULL != s->owner_job) {
        return job_subtree_contains(s->owner_job, nspace);
    }
    for (k = 0; k < s->jobs->size; k++) {
        j = (prte_job_t *) pmix_pointer_array_get_item(s->jobs, k);
        if (NULL != j && job_subtree_contains(j, nspace)) {
            return true;
        }
    }
    return false;
}

/* True if the owning namespace or any of its derived children is still
 * running - i.e. the CHILD-flavored reservation has not yet drained. */
static bool reservation_has_running_descendant(prte_session_t *s)
{
    int k;
    prte_job_t *j;

    if (NULL != s->owner_job) {
        return job_subtree_running(s->owner_job);
    }
    for (k = 0; k < s->jobs->size; k++) {
        j = (prte_job_t *) pmix_pointer_array_get_item(s->jobs, k);
        if (NULL != j && job_subtree_running(j)) {
            return true;
        }
    }
    return false;
}
#endif

void prte_ras_base_check_reservations_on_term(prte_job_t *jdata)
{
    int i;
    prte_session_t *s;

    if (NULL == prte_sessions || NULL == jdata) {
        return;
    }

    for (i = 0; i < prte_sessions->size; i++) {
        s = (prte_session_t *) pmix_pointer_array_get_item(prte_sessions, i);
        if (NULL == s || s == prte_default_session) {
            continue;
        }
        if (!(s->flags & PRTE_SESSION_FLAG_RESERVED)) {
            continue;
        }
        /* a session separated from its parent (PMIX_SESSION_SEP) terminates
         * independently of the namespace that owns it, so no namespace
         * termination fires its inheritance disposition. It is released only
         * by an explicit PMIX_SESSION_TERMINATE or at DVM teardown. */
        if (s->flags & PRTE_SESSION_FLAG_DETACHED) {
            continue;
        }

        switch (s->inheritance) {
#if defined(PMIX_ALLOC_INHERIT_NONE)
        case PMIX_ALLOC_INHERIT_NONE:
            /* release to scheduler when the owning namespace terminates */
            if (PMIX_CHECK_NSPACE(s->owner, jdata->nspace)) {
                prte_ras_base_teardown_reservation(s, true);
            }
            break;
#endif
#if defined(PMIX_ALLOC_INHERIT_CHILD)
        case PMIX_ALLOC_INHERIT_CHILD:
            /* release to scheduler once the last derived child terminates */
            if (reservation_term_in_genealogy(s, jdata->nspace) &&
                !reservation_has_running_descendant(s)) {
                prte_ras_base_teardown_reservation(s, true);
            }
            break;
#endif
#if defined(PMIX_ALLOC_INHERIT_CHILD_DEFAULT)
        case PMIX_ALLOC_INHERIT_CHILD_DEFAULT:
            /* unreserve into the session once the last derived child terminates */
            if (reservation_term_in_genealogy(s, jdata->nspace) &&
                !reservation_has_running_descendant(s)) {
                prte_ras_base_teardown_reservation(s, false);
            }
            break;
#endif
        default:
            /* PMIX_ALLOC_INHERIT_DEFAULT (also the absent-attribute default):
             * unreserve into the session when the owning namespace terminates */
            if (PMIX_CHECK_NSPACE(s->owner, jdata->nspace)) {
                prte_ras_base_teardown_reservation(s, false);
            }
            break;
        }
    }
}

pmix_status_t prte_ras_base_check_node_resources(const pmix_info_t *info, char **node)
{
    const pmix_data_array_t *nodes, *ninfo;
    const pmix_info_t *iptr, *nptr;
    const char *host;
    bool part;
    size_t m, k;

    *node = NULL;
    nodes = info->value.data.darray;
    if (PMIX_DATA_ARRAY != info->value.type || NULL == nodes ||
        (0 < nodes->size && PMIX_INFO != nodes->type)) {
        return PMIX_ERR_BAD_PARAM;
    }
    iptr = (const pmix_info_t *) nodes->array;
    for (m = 0; m < nodes->size; m++) {
        ninfo = iptr[m].value.data.darray;
        if (!PMIx_Check_key(iptr[m].key, PMIX_NODE_INFO_ARRAY) ||
            PMIX_DATA_ARRAY != iptr[m].value.type || NULL == ninfo ||
            (0 < ninfo->size && PMIX_INFO != ninfo->type)) {
            return PMIX_ERR_BAD_PARAM;
        }
        nptr = (const pmix_info_t *) ninfo->array;
        host = NULL;
        part = false;
        for (k = 0; k < ninfo->size; k++) {
            if (PMIx_Check_key(nptr[k].key, PMIX_HOSTNAME)) {
                if (PMIX_STRING != nptr[k].value.type || NULL == nptr[k].value.data.string) {
                    return PMIX_ERR_BAD_PARAM;
                }
                host = nptr[k].value.data.string;
            } else if (PMIx_Check_key(nptr[k].key, PMIX_ALLOC_CPUSET) ||
                       PMIx_Check_key(nptr[k].key, PMIX_ALLOC_DEVICES)) {
                part = true;
            }
        }
        if (NULL == host) {
            return PMIX_ERR_BAD_PARAM;
        }
        if (part) {
            *node = strdup(host);
            return PMIX_ERR_NOT_SUPPORTED;
        }
    }
    return PMIX_SUCCESS;
}

pmix_status_t prte_ras_base_parse_node_list(pmix_info_t *info, char **ndstring)
{
    pmix_status_t rc;
    char **nodes = NULL;

    *ndstring = NULL;
    if (PMIX_STRING == info->value.type ||
        PMIX_REGEX == info->value.type) {
        rc = pmix_preg.parse_nodes(info->value.data.string, &nodes);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        *ndstring = PMIx_Argv_join(nodes, ',');
        PMIx_Argv_free(nodes);
        if (NULL == *ndstring) {
            return PMIX_ERR_NOMEM;
        }
        return PMIX_SUCCESS;
    }

#if PRTE_PMIX_HAVE_REGEX2
    if (PMIX_REGEX2 == info->value.type) {
        /* this is a regex value identifying the nodes that were allocated by
         * the scheduler (may match what we requested) */
        rc = PMIx_parse_regex2(info->value.data.regex2, NULL, 0, ndstring);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        return rc;
    }
#endif

    /* we only support those options */
    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
    return PMIX_ERR_BAD_PARAM;
}

/* Read a string-valued directive out of a request.
 *
 * req->info is the requester's own array - pmix_server_alloc_fn hands the
 * client's data straight through - so every value in it arrived from a
 * client or a tool and may be of any type.  Taking value.data.string from an
 * entry that is not a string yields whatever the union happened to hold, and
 * the first strdup/strcmp/PMIX_LOAD_NSPACE of it faults the HNP.  Refuse
 * instead, as PMIX_ALLOC_NODE_LIST and the activate directives already do -
 * a caller that mistyped a key has to be told, not quietly handed a
 * reservation it cannot name.
 */
static bool ras_base_get_string(const pmix_info_t *info, char **value)
{
    if (PMIX_STRING != info->value.type || NULL == info->value.data.string) {
        return false;
    }
    *value = info->value.data.string;
    return true;
}

/* The time limit a request asks for (PMIX_ALLOC_TIME), in seconds, or -1 if
 * it names none. */
/* The time a request asks for: PMIX_ALLOC_TIME, a duration that is a new
 * allocation's limit, is added to an existing one's limit by EXTEND and
 * taken off it by RELEASE - or PMIX_ALLOC_TIME_LIMIT, the limit an existing
 * allocation is to have from now on (*set). Not both, and a new allocation
 * has no limit yet to set. *limit is -1 if the request names no time. */
static pmix_status_t ras_base_get_limit(prte_pmix_server_req_t *req, long *limit, bool *set)
{
    char *str;
    long secs;
    bool given = false;

    *limit = -1;
    *set = false;
    for (size_t n = 0; n < req->ninfo; n++) {
        bool is_set = false;

        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_TIME)) {
            is_set = false;
#if defined(PMIX_ALLOC_TIME_LIMIT)
        } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_TIME_LIMIT)) {
            is_set = true;
#endif
        } else {
            continue;
        }
        if (!ras_base_get_string(&req->info[n], &str)) {
            return PMIX_ERR_BAD_PARAM;
        }
        secs = prte_pmix_server_parse_session_time(str);
        if (0 > secs || (given && is_set != *set)) {
            return PMIX_ERR_BAD_PARAM;
        }
        given = true;
        *limit = secs;
        *set = is_set;
    }
    if (*set && PMIX_ALLOC_NEW == req->allocdir) {
        return PMIX_ERR_BAD_PARAM;
    }
    return PMIX_SUCCESS;
}

/* What a NEW or EXTEND says about where its resources go and whom they
 * follow: the reservation-routing directives, and the ids. Strings point
 * into req->info. */
typedef struct {
    char *target;           /* PMIX_ALLOC_TARGET namespace, if any */
    bool share;             /* default: reserve (do not share) */
    bool have_share;
    uint8_t inherit;
    bool have_inherit;
    bool sep;               /* PMIX_SESSION_SEP: false asks to follow the requester */
    bool have_sep;
    bool child_sep;         /* PMIX_ALLOC_CHILD_SEP: whether it outlives the requester */
    bool have_child_sep;
    char *alloc_id;         /* PMIX_ALLOC_ID (scheduler-assigned) */
    char *req_id;           /* PMIX_ALLOC_REQ_ID (user-provided) */
} ras_base_routing_t;

static pmix_status_t ras_base_scan_routing(prte_pmix_server_req_t *req,
                                           ras_base_routing_t *r)
{
    size_t n;

    r->target = NULL;
    r->share = false;
    r->have_share = false;
    r->inherit = PRTE_INHERIT_DEFAULT_VALUE;
    r->have_inherit = false;
    r->sep = true;
    r->have_sep = false;
    r->child_sep = true;
    r->have_child_sep = false;
    r->alloc_id = NULL;
    r->req_id = NULL;

    /* The PMIX_ALLOC_NODE_LIST entries are handled by the caller;
     * PMIX_ALLOC_WARN_TIMEOUT is intentionally left in req->info to be
     * forwarded verbatim to the scheduler. */
    for (n = 0; n < req->ninfo; n++) {
#if defined(PMIX_ALLOC_TARGET)
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_TARGET)) {
            if (!ras_base_get_string(&req->info[n], &r->target)) {
                return PMIX_ERR_BAD_PARAM;
            }
            continue;
        }
#endif
#if defined(PMIX_ALLOC_SHARE)
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_SHARE)) {
            r->share = PMIX_INFO_TRUE(&req->info[n]);
            r->have_share = true;
            continue;
        }
#endif
#if defined(PMIX_ALLOC_INHERITANCE)
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_INHERITANCE)) {
            /* the disposition decides whether the nodes go back to the
             * scheduler, so it must be the one the caller asked for and not
             * one a type confusion produced */
            if (PMIX_SUCCESS != PMIx_Value_get_number(&req->info[n].value,
                                                      &r->inherit,
                                                      PMIX_ALLOC_INHERIT)) {
                return PMIX_ERR_BAD_PARAM;
            }
            r->have_inherit = true;
            continue;
        }
#endif
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_CHILD_SEP)) {
            /* the allocation API's own word for the same question */
            if (PMIX_BOOL != req->info[n].value.type) {
                return PMIX_ERR_BAD_PARAM;
            }
            r->child_sep = PMIX_INFO_TRUE(&req->info[n]);
            r->have_child_sep = true;
            continue;
        }
        if (PMIx_Check_key(req->info[n].key, PMIX_SESSION_SEP)) {
            /* a value that is not a boolean cannot say which lifetime is
             * wanted, and guessing would decide when the nodes are lost */
            if (PMIX_BOOL != req->info[n].value.type) {
                return PMIX_ERR_BAD_PARAM;
            }
            r->sep = PMIX_INFO_TRUE(&req->info[n]);
            r->have_sep = true;
            continue;
        }
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_ID)) {
            if (!ras_base_get_string(&req->info[n], &r->alloc_id)) {
                return PMIX_ERR_BAD_PARAM;
            }
            continue;
        }
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_REQ_ID)) {
            if (!ras_base_get_string(&req->info[n], &r->req_id)) {
                return PMIX_ERR_BAD_PARAM;
            }
        }
    }
#if !defined(PMIX_ALLOC_INHERITANCE)
    /* an inheritance value this build cannot honor is rejected rather than
     * silently dropped (it may have arrived over the wire from a newer
     * peer) */
    if (r->have_inherit && PRTE_INHERIT_DEFAULT_VALUE != r->inherit) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
#endif
    return PMIX_SUCCESS;
}

/* Resolve the session a NEW or EXTEND is for, creating it for a NEW.
 *
 * `limit` is the time limit the request asks for (-1 for none). Without a
 * scheduler the DVM serves it - see ras_base_complete_grow_request - and a
 * limit the scheduler or a user who may change the DVM set
 * (PRTE_SESSION_FLAG_LIMIT_HELD) is changed only by them, which is judged
 * here, before anything about the session is changed. Under a scheduler the
 * scheduler decided the time, and tells us by session control. */
static pmix_status_t ras_base_prepare_grow(prte_pmix_server_req_t *req,
                                           uid_t owner_uid, gid_t owner_gid,
                                           long limit,
                                           prte_session_t **dest_out,
                                           bool *created)
{
    ras_base_routing_t r;
    char *target, *alloc_id, *req_id;
    bool share, have_share, have_inherit;
    uint8_t inherit;
    const char *owner_nspace;
    prte_session_t *dest = NULL;
    prte_job_t *reqjob;
    bool is_tool;
    pmix_status_t rc;

    rc = ras_base_scan_routing(req, &r);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    target = r.target;
    share = r.share;
    have_share = r.have_share;
    inherit = r.inherit;
    have_inherit = r.have_inherit;
    alloc_id = r.alloc_id;
    req_id = r.req_id;

    reqjob = prte_get_job_data_object(req->tproc.nspace);
    is_tool = (NULL == reqjob) || PRTE_FLAG_TEST(reqjob, PRTE_JOB_FLAG_TOOL);
    /* the namespace the reservation is created for / must be owned by */
    owner_nspace = (NULL != target) ? target : req->tproc.nspace;

    if (have_share && share) {
        /* the general pool has no time limit for anyone to set */
        if (0 <= limit && !prte_ras_base.scheduler_owned) {
            return PMIX_ERR_BAD_PARAM;
        }
        dest = prte_default_session;            /* general use */
    } else if (NULL != target && !is_tool) {
        return PMIX_ERR_NO_PERMISSIONS;         /* app may not retarget */
    } else if (PMIX_ALLOC_EXTEND == req->allocdir) {
        /* extend an existing reservation, named by its PMIX_ALLOC_ID. A
         * req_id that named one of the requester's own was turned into its
         * id on the way in (ras_base_resolve_req_id), so a req_id with no id
         * beside it names none */
        if (NULL == alloc_id && NULL == req_id) {
            return PMIX_ERR_BAD_PARAM;          /* nothing names the target */
        }
        dest = (NULL != alloc_id) ? prte_get_session_object_from_id(alloc_id)
                                  : NULL;
        /* growing a reservation is an operation on it, decided by who is
         * asking - see prte_pmix_server_session_permitted */
        if (NULL == dest ||
            !prte_pmix_server_session_permitted(dest, &req->tproc, req->info, req->ninfo)) {
            return (NULL == dest) ? PMIX_ERR_NOT_FOUND : PMIX_ERR_NO_PERMISSIONS;
        }
        if (!prte_ras_base.scheduler_owned) {
            /* with nothing to add, no time and no disposition, an extend
             * extends nothing - which is an error, as it is for session
             * control, not a success that did nothing */
            if (0 > limit && !have_inherit && !ras_base_request_names_nodes(req)) {
                return PMIX_ERR_BAD_PARAM;
            }
            /* the owner may change a limit it set, but not one set by those
             * who decide what the DVM's sessions hold */
            if (0 <= limit && PRTE_FLAG_TEST(dest, PRTE_SESSION_FLAG_LIMIT_HELD) &&
                !prte_pmix_server_dvm_permitted(&req->tproc, req->info, req->ninfo)) {
                prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                    "ras-base:limit-not-permitted", true,
                                    (NULL != dest->alloc_refid) ? dest->alloc_refid : "(none)");
                return PMIX_ERR_NO_PERMISSIONS;
            }
        }
        /* a new inheritance value on EXTEND updates the disposition */
        if (have_inherit) {
            dest->inheritance = inherit;
        }
        /* refresh the requestor so a timeout warning follows the most
         * recent requester */
        PMIX_XFER_PROCID(&dest->requestor, &req->tproc);
    } else {                                    /* PMIX_ALLOC_NEW */
        /* The module that served the request assigned the allocation's id:
         * the scheduler's answer carries it, and ras/hosts adds one when
         * there is no scheduler. The requester could not have supplied it
         * (prte_ras_base_modify refuses that), so an id here is the
         * module's, and its absence is the module's error. The scheduler is
         * responsible for keeping its ids unique, but one already naming
         * another reservation would make both unreachable by it. */
        if (NULL == alloc_id) {
            prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                "ras-base:alloc-id-missing", true);
            return PMIX_ERR_BAD_PARAM;
        }
        if (prte_session_alloc_id_in_use(alloc_id)) {
            prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                                "ras-base:alloc-id-in-use", true, alloc_id);
            return PMIX_ERR_EXISTS;
        }
        dest = create_reservation(owner_nspace, inherit, &req->tproc,
                                  alloc_id, req_id, owner_uid, owner_gid, req->alloc_gid_named);
        if (NULL == dest) {
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        if (NULL == target) {
            ras_base_give_to_spawned_job(dest, req);
        }
        /* A reservation the DVM makes for itself lasts as long as the
         * namespace it was made for - unless the request said outright that
         * it is separate (PMIX_ALLOC_CHILD_SEP), when it stands until it is
         * released, its time runs out or the DVM ends. The allocation a
         * spawn carries is the job's, and follows the job whatever it says. */
        if (r.have_child_sep && r.child_sep && !req->spawn_alloc) {
            dest->flags |= PRTE_SESSION_FLAG_DETACHED;
        }
        *created = true;
    }

    *dest_out = dest;
    return PMIX_SUCCESS;
}

int prte_ras_base_insert_node_string(char *ndstring, prte_session_t *dest,
                                     const pmix_proc_t *requester)
{
    pmix_list_t ndlist;
    prte_node_t *snap;
    char **rsv_names = NULL;
    pmix_info_t *rq;
    size_t nrq;
    int ret;

    /* add these nodes to our node pool - what is wrong with the list is
     * told to whoever asked. It names no file, so whose permissions to use
     * does not come into it */
    ret = prte_requester_info_proc(requester, prte_process_info.euid, prte_process_info.egid,
                                   &rq, &nrq);
    if (PRTE_SUCCESS != ret) {
        return ret;
    }
    PMIX_CONSTRUCT(&ndlist, pmix_list_t);
    ret = prte_util_add_dash_host_nodes(&ndlist, ndstring, rq, nrq);
    PMIX_INFO_FREE(rq, nrq);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        PMIX_LIST_DESTRUCT(&ndlist);
        return ret;
    }

    /* Judge every node before taking any, so a refusal changes nothing. */
    PMIX_LIST_FOREACH(snap, &ndlist, prte_node_t) {
        prte_node_t *gnode = prte_node_match(NULL, snap->name);

        /* a node with no daemon of ours makes the DVM bigger, which only
         * an elastic DVM can be (ras_base_resize_allowed) */
        if (NULL == gnode || NULL == gnode->daemon) {
            char *why = NULL;

            pmix_asprintf(&why, "add node %s", snap->name);
            if (!ras_base_resize_allowed((NULL == why) ? snap->name : why, NULL, requester)) {
                free(why);
                PMIX_LIST_DESTRUCT(&ndlist);
                return PRTE_ERR_SILENT;
            }
            free(why);
        }
        /* and one a session holds is that session's until it lets it go -
         * taking it would leave its jobs placed on a node it no longer has */
        if (NULL != gnode && NULL != gnode->session && gnode->session != dest &&
            gnode->session != prte_default_session) {
            prte_show_help_proc(requester, "help-ras-base.txt", "ras-base:node-in-session", true,
                                snap->name, (unsigned) gnode->session->session_id);
            PMIX_LIST_DESTRUCT(&ndlist);
            return PRTE_ERR_SILENT;
        }
    }

    /* prte_ras_base_node_insert() drains ndlist into the global
     * pool, so snapshot the node names first: add_nodes_to_session()
     * below needs them to re-find the pool objects and set their
     * session backpointer (which carries the requestor for the
     * phase-two completion event). */
    PMIX_LIST_FOREACH(snap, &ndlist, prte_node_t) {
        PMIx_Argv_append_nosize(&rsv_names, snap->name);
        /* mark as newly added so the DVM extension will include it
         * despite any static -host filter given when the DVM was
         * started */
        snap->state = PRTE_NODE_STATE_ADDED;
    }

    ret = prte_ras_base_node_insert(&ndlist, NULL);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        PMIX_LIST_DESTRUCT(&ndlist);
        PMIx_Argv_free(rsv_names);
        return ret;
    }

    /* when reserving, withhold these nodes from the default pool by
     * registering them with the destination session */
    add_nodes_to_session(rsv_names, dest);
    PMIx_Argv_free(rsv_names);
    PMIX_LIST_DESTRUCT(&ndlist);
    return PRTE_SUCCESS;
}

void prte_ras_base_activate_dvm_grow(void)
{
    prte_job_t *daemons;

    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    /* mark that we need to extend the DVM */
    prte_set_bool_attribute(&daemons->attributes, PRTE_JOB_EXTEND_DVM, PRTE_ATTR_LOCAL, true);
    /* mark that an updated nidmap must be communicated to existing daemons */
    prte_nidmap_communicated = false;
    PRTE_ACTIVATE_JOB_STATE(daemons, PRTE_JOB_STATE_LAUNCH_DAEMONS);
}

static void ras_base_set_alloc_response(prte_pmix_server_req_t *req,
                                        prte_session_t *dest)
{
    pmix_info_t *rinfo;
    size_t rn;

    if (NULL == dest || dest == prte_default_session ||
        NULL == dest->alloc_refid) {
        return;
    }

    /* report the destination allocation id back to the requester so it can
     * later target, extend, or release the reservation. The default
     * (shared) session carries no allocation id, so nothing is reported. */
    rn = (NULL != dest->user_refid) ? 2 : 1;
    PMIX_INFO_CREATE(rinfo, rn);
    if (NULL == rinfo) {
        /* the grow itself succeeded - report it, minus the id */
        return;
    }
    PMIX_INFO_LOAD(&rinfo[0], PMIX_ALLOC_ID, dest->alloc_refid, PMIX_STRING);
    if (2 == rn) {
        PMIX_INFO_LOAD(&rinfo[1], PMIX_ALLOC_REQ_ID, dest->user_refid,
                       PMIX_STRING);
    }
    /* Repoint to our response array and let the req destructor free it.
     * The original req->info is usually borrowed from the PMIx caller and
     * needs no action, but a request that already owns its array (one
     * relayed from a remote peer, or one an RM module replaced with a
     * scheduler answer) would strand it here. */
    if (req->copy && NULL != req->info) {
        PMIX_INFO_FREE(req->info, req->ninfo);
    }
    req->info = rinfo;
    req->ninfo = rn;
    req->copy = true;
}

static void ras_base_complete_grow_request(prte_pmix_server_req_t *req)
{
    prte_session_t *dest = NULL;
    pmix_status_t rc;
    size_t n;
    bool found = false;
    bool created = false;
    uint32_t auid = 0, agid = 0;
    bool have_uid, have_gid;
    long limit = -1;
    bool setlimit = false;

    /* an add-host/add-hostfile request (from the --add-host and
     * --add-hostfile cmd line options) grows the DVM's general pool.
     * The nodes were already inserted by the module that claimed the
     * request, and there is no reservation to route them to - so all
     * that remains is to extend the DVM across the new nodes. The
     * grow must be activated even if the request only adjusted slots
     * on existing nodes: initiating the request marked the DVM as
     * not-ready and parked the requesting job in the job cache, and
     * it is the VM_READY re-entry at the end of the (possibly empty)
     * daemon launch that marks the DVM ready again and releases the
     * cached jobs */
    if (ras_base_is_add_host(req)) {
        prte_ras_base_activate_dvm_grow();
        return;
    }

    /* The answer says whom the allocation was granted for - every module
     * that serves one returns it, having checked it against what it asked
     * for (prte_ras_base_alloc_owner). Without it there is no owner to
     * record, and guessing one could be wrong */
    rc = ras_base_get_alloc_owner(req->info, req->ninfo, &auid, &have_uid, &agid, &have_gid);
    if (PMIX_SUCCESS != rc || !have_uid || !have_gid) {
        prte_show_help_proc(&req->tproc, "help-ras-base.txt",
                            "ras-base:alloc-owner-missing", true,
                            PMIx_Alloc_directive_string(req->allocdir));
        req->pstatus = (PMIX_SUCCESS != rc) ? rc : PMIX_ERROR;
        return;
    }

    rc = ras_base_get_limit(req, &limit, &setlimit);
    if (PMIX_SUCCESS != rc) {
        req->pstatus = rc;
        return;
    }

    rc = ras_base_prepare_grow(req, (uid_t) auid, (gid_t) agid, limit, &dest, &created);
    if (PMIX_SUCCESS != rc) {
        req->pstatus = rc;
        return;
    }

    for (n = 0; n < req->ninfo; n++) {
        char *ndstring = NULL;
        int ret;

        if (!PMIx_Check_key(req->info[n].key, PMIX_ALLOC_NODE_LIST)) {
            continue;
        }

        rc = prte_ras_base_parse_node_list(&req->info[n], &ndstring);
        if (PMIX_SUCCESS != rc) {
            req->pstatus = rc;
            goto unwind;
        }

        ret = prte_ras_base_insert_node_string(ndstring, dest, &req->tproc);
        free(ndstring);
        if (PRTE_SUCCESS != ret) {
            req->pstatus = prte_pmix_convert_rc(ret);
            goto unwind;
        }
        found = true;
    }

    if (found) {
        prte_ras_base_activate_dvm_grow();
    }
    /* With no scheduler, we are what serves the time a request asks for:
     * the session is terminated when it runs out, as a session control
     * PMIX_SESSION_TERMINATE would. Whoever may change the DVM sets a limit
     * the owner may not then change. Under a scheduler the scheduler decided
     * the time, and tells us so with session control. */
    if (0 <= limit && !prte_ras_base.scheduler_owned) {
        bool held = prte_pmix_server_dvm_permitted(&req->tproc, req->info, req->ninfo);

        /* a new allocation's time is its limit; an extension's is more,
         * unless it gives the limit itself */
        if (setlimit) {
            prte_pmix_server_session_change_limit(dest, PRTE_SESSION_LIMIT_SET, limit, held);
        } else if (PMIX_ALLOC_EXTEND == req->allocdir) {
            prte_pmix_server_session_extend_limit(dest, limit, held);
        } else {
            prte_pmix_server_session_set_limit(dest, limit, held);
        }
    }
    ras_base_set_alloc_response(req, dest);
    return;

unwind:
    /* A PMIX_ALLOC_NEW that fails after its reservation was created must not
     * leave that reservation behind: the requester is told the request failed
     * and never learns the allocation id, so nothing can ever release it, and
     * until the owning namespace terminates it holds a reference on the owner
     * job and a slot in prte_sessions that a later lookup can still find.
     * Unwind it exactly as pmix_server_session.c unwinds a half-built session.
     * An EXTEND target, or the shared default session, is not ours to touch.
     *
     * Any nodes an earlier PMIX_ALLOC_NODE_LIST already contributed stay in
     * the pool - a pool index is a PMIX_NODEID and must never be reused - and
     * revert to the general pool as the reservation lets them go.  They keep
     * PRTE_NODE_STATE_ADDED, so the next grow brings them into the DVM, which
     * is the right answer for a node the allocator did grant us. */
    if (created) {
        /* teardown deregisters the reservation and drops the registry's
         * reference with it, which is the only one a never-launched
         * reservation has */
        prte_ras_base_teardown_reservation(dest, false);
    }
}

pmix_status_t prte_ras_base_adopt_session(prte_pmix_server_req_t *req, const char *alloc_id)
{
    ras_base_routing_t r;
    prte_session_t *s;
    prte_job_t *reqjob, *ownerjob;
    uint32_t auid = 0, agid = 0;
    bool have_uid, have_gid, is_tool, follow;
    char answered[64];
    pmix_status_t rc;

    if (NULL == alloc_id) {
        prte_show_help_proc(&req->tproc, "help-ras-base.txt", "ras-base:alloc-id-missing", true);
        return PMIX_ERR_BAD_PARAM;
    }
    s = prte_get_session_object_from_id(alloc_id);
    if (NULL == s || !(s->flags & PRTE_SESSION_FLAG_SCHEDULER)) {
        /* the scheduler granted it, but never had us make it */
        prte_show_help_proc(&req->tproc, "help-ras-base.txt", "ras-base:grant-not-instantiated",
                            true, PMIx_Alloc_directive_string(req->allocdir), alloc_id);
        return PMIX_ERR_NOT_FOUND;
    }

    rc = ras_base_scan_routing(req, &r);
    if (PMIX_SUCCESS != rc) {
        goto abandon;
    }
    reqjob = prte_get_job_data_object(req->tproc.nspace);
    is_tool = (NULL == reqjob) || PRTE_FLAG_TEST(reqjob, PRTE_JOB_FLAG_TOOL);
    if (r.have_share && r.share) {
        /* refused before it was passed on (ras/pmix) - not granted to
         * anyone's pool */
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto abandon;
    }
    if (NULL != r.target && !is_tool) {
        rc = PMIX_ERR_NO_PERMISSIONS;           /* app may not retarget */
        goto abandon;
    }
    /* the scheduler made it for the user and group it was asked for
     * (prte_ras_base_alloc_owner put them in the request), or the grant is
     * not the one asked for */
    rc = ras_base_get_alloc_owner(req->info, req->ninfo, &auid, &have_uid, &agid, &have_gid);
    if (PMIX_SUCCESS != rc) {
        goto abandon;
    }
    if (have_uid && have_gid &&
        ((uid_t) auid != s->owner_uid || (gid_t) agid != s->owner_gid)) {
        snprintf(answered, sizeof(answered), "uid %u, gid %u", (unsigned) s->owner_uid,
                 (unsigned) s->owner_gid);
        prte_show_help_proc(&req->tproc, "help-ras-base.txt", "ras-base:alloc-owner-mismatch",
                            true, PMIx_Alloc_directive_string(req->allocdir), auid, agid,
                            answered);
        rc = PMIX_ERROR;
        goto abandon;
    }

    /* Everything the directive could not know: it is the requester's
     * reservation, owned by the namespace it named (or its own), with the
     * disposition it asked for. */
    PMIX_LOAD_NSPACE(s->owner, (NULL != r.target) ? r.target : req->tproc.nspace);
    s->inheritance = r.inherit;
    /* How long it lives.  The session the directive made is detached: it
     * stands until it is released, its time runs out or the scheduler ends
     * it, which is what an allocation asked for through the DVM is - the
     * tool that asked for it may be gone the moment it has its answer, and
     * the allocation is for whatever runs in it next.  It follows its owner
     * instead only when that was asked for: by PMIX_ALLOC_CHILD_SEP or
     * PMIX_SESSION_SEP given as false, or by naming a disposition for when
     * the owner ends (PMIX_ALLOC_INHERITANCE) and nothing to the contrary -
     * a requester that says outright that the allocation is separate gets
     * that.  The allocation a spawn carries is the job's
     * (ras_base_give_to_spawned_job) and always follows it.  A session made
     * to run apps keeps ending when they do
     * (PRTE_SESSION_FLAG_AUTO_COMPLETE). */
    if (req->spawn_alloc) {
        follow = true;
    } else if (r.have_child_sep) {
        follow = !r.child_sep;
    } else if (r.have_sep) {
        follow = !r.sep;
    } else {
        follow = r.have_inherit;
    }
    if (follow) {
        s->flags &= ~PRTE_SESSION_FLAG_DETACHED;
    }
    if (req->alloc_gid_named) {
        PRTE_FLAG_SET(s, PRTE_SESSION_FLAG_GROUP_ACCESS);
    } else {
        PRTE_FLAG_UNSET(s, PRTE_SESSION_FLAG_GROUP_ACCESS);
    }
    if (NULL == s->owner_job) {
        ownerjob = prte_get_job_data_object(s->owner);
        if (NULL != ownerjob) {
            PMIX_RETAIN(ownerjob);
            s->owner_job = ownerjob;
        }
    }
    /* ...unless it is the allocation a spawn carries, which is the job's */
    if (NULL == r.target) {
        ras_base_give_to_spawned_job(s, req);
    }
    PMIX_XFER_PROCID(&s->requestor, &req->tproc);
    prte_session_set_requested_by(s, &req->tproc);
    if (NULL == s->user_refid && NULL != r.req_id) {
        s->user_refid = strdup(r.req_id);
    }
    return PMIX_SUCCESS;

abandon:
    /* The session was made for this request alone, and the request has
     * failed: give it back, which reports it complete to the scheduler */
    prte_ras_base_teardown_reservation(s, true);
    return rc;
}

/* Take a node out of the reservation holding it, back into the general
 * pool. */
static void ras_base_unreserve_node(prte_node_t *node)
{
    prte_session_t *session = node->session;
    prte_node_t *nd;
    int k;

    if (NULL == session || prte_default_session == session) {
        return;
    }
    for (k = 0; k < session->nodes->size; k++) {
        nd = (prte_node_t *) pmix_pointer_array_get_item(session->nodes, k);
        if (nd == node) {
            pmix_pointer_array_set_item(session->nodes, k, NULL);
            PMIX_RELEASE(nd);
            break;
        }
    }
    node->session = NULL;
}

/* The daemons to shrink out for a release naming these nodes. With no
 * scheduler a node a reservation holds is not shrunk: there is nobody to
 * return it to, so it goes back to the general pool, as it would when the
 * reservation ended (prte_ras_base_teardown_reservation) - and a node of the
 * general pool is shrunk, which is for whoever may change the DVM
 * (ras_base_release_permitted). Every node is found before any is acted on,
 * so a name we do not know changes nothing. */
/* The daemons a release of the named nodes shrinks out of the DVM. A node
 * that will not be shrunk - our own, since the master never orders itself
 * out of its DVM, or one with no daemon - still leaves any session holding
 * it, back to the general pool, and is added to returned to be reported
 * (ras_base_leave_session) */
static int ras_base_find_shrink_targets(char **nodes, pmix_rank_t **ranks_out,
                                        int32_t *nranks_out, pmix_list_t *returned)
{
    pmix_rank_t *ranks;
    int32_t cnt, m;
    prte_node_t *node;

    cnt = PMIx_Argv_count(nodes);
    if (0 == cnt) {
        return PRTE_ERR_NOT_FOUND;
    }
    for (int32_t n = 0; NULL != nodes[n]; n++) {
        if (NULL == ras_base_match_given(nodes[n])) {
            return PRTE_ERR_NOT_FOUND;
        }
    }

    ranks = (pmix_rank_t *) malloc(cnt * sizeof(pmix_rank_t));
    if (NULL == ranks) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    m = 0;
    for (int32_t n = 0; NULL != nodes[n]; n++) {
        /* find this node in our global resource pool */
        node = ras_base_match_given(nodes[n]);
        if (!prte_ras_base.scheduler_owned && NULL != node->session &&
            prte_default_session != node->session) {
            ras_base_unreserve_node(node);
            continue;
        }
        if (NULL == node->daemon ||
            node->daemon->name.rank == PRTE_PROC_MY_NAME->rank) {
            /* nothing to shrink: no daemon yet, or ours - ordering the
             * master's own daemon to depart takes the whole DVM, and every
             * job on it, down with it. The node simply leaves its session,
             * as a teardown leaves it (prte_ras_base_teardown_reservation) */
            if (NULL != node->session && prte_default_session != node->session) {
                ras_base_leave_session(returned, node);
            }
            continue;
        }
        ranks[m++] = node->daemon->name.rank;
    }

    *ranks_out = ranks;
    *nranks_out = m;
    return PRTE_SUCCESS;
}

static int ras_base_create_shrink_campaign(prte_pmix_server_req_t *req,
                                           pmix_rank_t *ranks, int32_t nranks,
                                           prte_shrink_campaign_t **campaign)
{
    prte_shrink_campaign_t *camp;

    *campaign = NULL;
    if (!prte_elastic_mode || 0 >= nranks) {
        return PRTE_SUCCESS;
    }

    /* Record the shrink campaign before freeing the ranks array.  Only in
     * elastic mode: outside it the DVM is fixed-size, so the release still
     * xcasts the shrink command below but no campaign is recorded and the
     * fence is never raised — the legacy fire-and-forget behavior.  Also
     * skip when the release removes no daemons (nranks == 0): an empty
     * campaign would never drain (no target ever departs on the comm-failure
     * path), so prte_shrink_campaigns would stay non-empty forever and stall
     * every later job at the LAUNCH_APPS hold, and no completion event would
     * fire. This mirrors the grow path's num_new_daemons > 0 guard and the
     * spec's "no event when nothing changes" clause. */
    camp = PMIX_NEW(prte_shrink_campaign_t);
    if (NULL == camp) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    camp->targets = (pmix_rank_t *) malloc(nranks * sizeof(pmix_rank_t));
    if (NULL == camp->targets) {
        PMIX_RELEASE(camp);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    memcpy(camp->targets, ranks, nranks * sizeof(pmix_rank_t));
    camp->ntargets = nranks;
    camp->pending = nranks;
    /* Record the requester so the phase-two completion event can be directed
     * at the process that issued this PMIX_ALLOC_RELEASE.  There need not be
     * one: a reservation torn down on its own account - by its timeout, by
     * its owner departing, by the inheritance rules at job end - is nobody's
     * request, and the campaign then exists purely for the bookkeeping its
     * completion does. */
    if (NULL != req) {
        PMIX_XFER_PROCID(&camp->requester, &req->tproc);
        for (size_t n = 0; n < req->ninfo; n++) {
            char *sval;
            /* the ids are only echoed back in the completion event, so a
             * mistyped one is not worth failing the shrink over - but it must
             * not be strdup'd off the wrong union member either.  Keep the
             * first of a repeated key rather than leaking the earlier copy. */
            if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_ID)) {
                if (NULL == camp->alloc_id &&
                    ras_base_get_string(&req->info[n], &sval)) {
                    camp->alloc_id = strdup(sval);
                }
            } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_REQ_ID)) {
                if (NULL == camp->req_id &&
                    ras_base_get_string(&req->info[n], &sval)) {
                    camp->req_id = strdup(sval);
                }
            }
        }
        camp->have_requester = true;
    }
    pmix_list_append(&prte_shrink_campaigns, &camp->super);
    prte_dvm_launch_fence += nranks;

    *campaign = camp;
    return PRTE_SUCCESS;
}

static void ras_base_abort_dvm_shrink(prte_shrink_campaign_t *camp,
                                      bool notify, pmix_status_t status)
{
    if (NULL == camp) {
        return;
    }

    pmix_list_remove_item(&prte_shrink_campaigns, &camp->super);
    prte_dvm_launch_fence -= camp->pending;
    /* the nodes were not shrunk out, but no session holds them any more */
    ras_base_report_returned(camp);
    if (notify && camp->have_requester) {
        prte_plm_base_dvm_mod_notify(&camp->requester, camp->alloc_id,
                                     camp->req_id, false, status);
    }
    PMIX_RELEASE(camp);
}

static int ras_base_send_dvm_shrink(prte_shrink_campaign_t *camp,
                                    pmix_rank_t *ranks, int32_t nranks,
                                    bool report_xcast_failure)
{
    pmix_data_buffer_t msg;
    prte_daemon_cmd_flag_t cmd = PRTE_DAEMON_SHRINK_CMD;
    pmix_status_t rc;      /* PMIx codes, from the pack */
    int ret;               /* PRRTE codes, from the xcast */

    /* Nothing to tell the DVM.  A release can legitimately name only nodes
     * that carry no daemon - one a previous shrink handed back, one the DVM
     * was never extended onto - and there is then no target to remove.
     * Broadcasting it anyway is not harmless: the receiver sizes its target
     * array from the count and PMIx refuses an unpack of zero values, so
     * every daemon in the DVM logs PMIX_ERR_UNPACK_INADEQUATE_SPACE for a
     * command that asked nothing of it. */
    if (0 >= nranks) {
        if (NULL != camp) {
            /* cannot happen today - a campaign is only recorded for a
             * non-empty target set - but a campaign left on the list never
             * drains, so do not let that depend on a caller far from here */
            ras_base_abort_dvm_shrink(camp, false, PMIX_SUCCESS);
        }
        return PRTE_SUCCESS;
    }

    /* Not while the DVM is growing.  The broadcast cannot reach a daemon that
     * has not reported home yet (prte_ras_base_dvm_is_growing()), and the
     * daemon this shrink names may be that very one: a scheduler can direct
     * the release of a node it has only just granted, while the daemon the
     * grant called up is still starting.  Sent now, the shrink never reaches
     * it - the daemon joins the DVM afterwards and stays, and the campaign
     * reports the shrink done when it is not.  A release asked of us waits for
     * the grow before it does anything (prte_ras_base_modify()); a shrink
     * waits here, whatever decided it - a release, a scheduler's reduction,
     * a session that ended - and goes out when the grow drains. */
    if (prte_ras_base_dvm_is_growing()) {
        deferred_shrink_t *ds = PMIX_NEW(deferred_shrink_t);

        if (NULL == ds) {
            if (NULL != camp) {
                ras_base_abort_dvm_shrink(camp, true, PMIX_ERR_NOMEM);
            }
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        ds->ranks = (pmix_rank_t *) malloc(nranks * sizeof(pmix_rank_t));
        if (NULL == ds->ranks) {
            PMIX_RELEASE(ds);
            if (NULL != camp) {
                ras_base_abort_dvm_shrink(camp, true, PMIX_ERR_NOMEM);
            }
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        memcpy(ds->ranks, ranks, nranks * sizeof(pmix_rank_t));
        ds->nranks = nranks;
        ds->camp = camp;
        ds->report_xcast_failure = report_xcast_failure;
        pmix_list_append(&prte_ras_base.deferred_shrinks, &ds->super);
        PMIX_OUTPUT_VERBOSE((2, prte_ras_base_framework.framework_output,
                             "%s ras:base: holding a shrink of %d daemon(s) until the DVM "
                             "stops growing",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) nranks));
        return PRTE_SUCCESS;
    }

    /* create the request */
    PMIX_DATA_BUFFER_CONSTRUCT(&msg);
    /* pack the command */
    rc = PMIx_Data_pack(NULL, &msg, &cmd, 1, PMIX_UINT8);
    if (PMIX_SUCCESS == rc) {
        /* pack the daemon ranks to be removed from DVM */
        rc = PMIx_Data_pack(NULL, &msg, &nranks, 1, PMIX_INT32);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &msg, ranks, nranks, PMIX_PROC_RANK);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_DESTRUCT(&msg);
        if (NULL != camp) {
            ras_base_abort_dvm_shrink(camp, false, PMIX_SUCCESS);
        }
        return prte_pmix_convert_status(rc);
    }

    /* goes to all daemons.  When a campaign was recorded, request a
     * completion callback so the collective shrink-completion handler runs
     * exactly once — when the whole DVM has received the command — driving a
     * single routing-tree repair and one completion event, rather than
     * discovering the departures one daemon at a time. */
    if (NULL != camp) {
        ret = prte_grpcomm_xcast_nb(PRTE_RML_TAG_DAEMON, &msg,
                                    shrink_xcast_complete, camp);
    } else {
        ret = prte_grpcomm_xcast(PRTE_RML_TAG_DAEMON, &msg);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&msg);

    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        /* undo the campaign we just added (only if one was created), and
         * tell the requester the DVM modification failed */
        if (NULL != camp) {
            ras_base_abort_dvm_shrink(camp, true, prte_pmix_convert_rc(ret));
        }
        return report_xcast_failure ? ret : PRTE_SUCCESS;
    }

    return PRTE_SUCCESS;
}

int prte_ras_base_prepare_dvm_shrink(prte_pmix_server_req_t *req,
                                     pmix_rank_t *ranks, int32_t nranks,
                                     prte_shrink_campaign_t **campaign)
{
    if (NULL == campaign) {
        return PRTE_ERR_BAD_PARAM;
    }

    return ras_base_create_shrink_campaign(req, ranks, nranks, campaign);
}

int prte_ras_base_commit_dvm_shrink(prte_shrink_campaign_t *campaign)
{
    if (NULL == campaign) {
        return PRTE_ERR_BAD_PARAM;
    }

    return ras_base_send_dvm_shrink(campaign, campaign->targets,
                                   campaign->ntargets, true);
}

void prte_ras_base_abort_dvm_shrink(prte_shrink_campaign_t *campaign)
{
    ras_base_abort_dvm_shrink(campaign, false, PMIX_SUCCESS);
}

static int ras_base_start_dvm_shrink(prte_pmix_server_req_t *req,
                                     pmix_rank_t *ranks, int32_t nranks,
                                     prte_shrink_campaign_t **campaign,
                                     bool report_xcast_failure)
{
    prte_shrink_campaign_t *camp = NULL;
    int ret;

    if (NULL != campaign) {
        *campaign = NULL;
    }

    ret = ras_base_create_shrink_campaign(req, ranks, nranks, &camp);
    if (PRTE_SUCCESS != ret) {
        return ret;
    }

    ret = ras_base_send_dvm_shrink(camp, ranks, nranks, report_xcast_failure);
    if (PRTE_SUCCESS != ret) {
        return ret;
    }

    if (NULL != campaign) {
        *campaign = camp;
    }

    return PRTE_SUCCESS;
}

static bool ras_base_teardown_by_alloc_id(prte_pmix_server_req_t *req)
{
    char *rel_alloc_id = NULL, *ndstring = NULL, **nodes = NULL;
    const pmix_info_t *nlist = NULL;
    prte_session_t *rsession;
    prte_node_t *node;
    pmix_status_t rc;

    for (size_t n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_ID)) {
            if (!ras_base_get_string(&req->info[n], &rel_alloc_id)) {
                req->pstatus = PMIX_ERR_BAD_PARAM;
                return true;
            }
        } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_NODE_LIST)) {
            nlist = &req->info[n];
        }
    }
    if (NULL == rel_alloc_id) {
        return false;
    }

    /* a release naming an allocation id tears down that whole reservation:
     * any owner may release it, the scheduler may release any. The nodes
     * are returned to the scheduler, where there is one, and otherwise go
     * back to the DVM's general pool (prte_ras_base_teardown_reservation). */
    rsession = prte_get_session_object_from_id(rel_alloc_id);
    if (NULL == rsession || rsession == prte_default_session) {
        req->pstatus = PMIX_ERR_NOT_FOUND;
        return true;
    }
    if (!prte_pmix_server_session_permitted(rsession, &req->tproc, req->info, req->ninfo)) {
        req->pstatus = PMIX_ERR_NO_PERMISSIONS;
        return true;
    }
    /* A release that names nodes as well releases those of the allocation's
     * nodes, not all of them - "part or all of the existing allocation", as
     * PMIx has it. Every node named must be one of the allocation's; they
     * are then released by name, below. */
    if (NULL != nlist) {
        rc = prte_ras_base_parse_node_list((pmix_info_t *) nlist, &ndstring);
        if (PMIX_SUCCESS != rc) {
            req->pstatus = rc;
            return true;
        }
        nodes = PMIx_Argv_split(ndstring, ',');
        free(ndstring);
        for (int k = 0; NULL != nodes && NULL != nodes[k]; k++) {
            node = ras_base_match_given(nodes[k]);
            if (NULL == node || node->session != rsession) {
                PMIx_Argv_free(nodes);
                req->pstatus = PMIX_ERR_BAD_PARAM;
                return true;
            }
        }
        PMIx_Argv_free(nodes);
        return false;
    }
    /* returning the nodes to a scheduler shrinks their daemons out of the
     * DVM; with none, nothing shrinks */
    if (prte_ras_base.scheduler_owned && ras_base_session_has_daemons(rsession) &&
        !ras_base_resize_allowed(PMIx_Alloc_directive_string(req->allocdir), NULL, &req->tproc)) {
        req->pstatus = PMIX_ERR_NOT_SUPPORTED;
        return true;
    }
    prte_ras_base_teardown_reservation(rsession, true);
    req->pstatus = PMIX_SUCCESS;
    return true;
}

/* A release of time: PMIX_ALLOC_TIME taken off the limit of the allocation
 * the release names, or PMIX_ALLOC_TIME_LIMIT set as its limit. Time belongs
 * to an allocation, so one must be named. With no scheduler the DVM serves it,
 * and a limit those who decide the DVM's sessions set is theirs to change, as
 * for an extension; under a scheduler, the scheduler decided it and applies
 * it by session control (PMIX_SESSION_REDUCE). *alone is set when the release
 * names no nodes, and so is of time alone - not of the whole allocation. */
static pmix_status_t ras_base_release_time(prte_pmix_server_req_t *req, long limit, bool set,
                                           bool *alone)
{
    char *alloc_id = NULL;
    prte_session_t *session;
    bool held;

    *alone = true;
    for (size_t n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_ID)) {
            if (!ras_base_get_string(&req->info[n], &alloc_id)) {
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_NODE_LIST)) {
            *alone = false;
        }
    }
    if (NULL == alloc_id) {
        return PMIX_ERR_BAD_PARAM;
    }
    session = prte_get_session_object_from_id(alloc_id);
    if (NULL == session || prte_default_session == session) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (!prte_pmix_server_session_permitted(session, &req->tproc, req->info, req->ninfo)) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    if (prte_ras_base.scheduler_owned) {
        return PMIX_SUCCESS;
    }
    held = prte_pmix_server_dvm_permitted(&req->tproc, req->info, req->ninfo);
    if (PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_LIMIT_HELD) && !held) {
        prte_show_help_proc(&req->tproc, "help-ras-base.txt", "ras-base:limit-not-permitted", true,
                            alloc_id);
        return PMIX_ERR_NO_PERMISSIONS;
    }
    prte_pmix_server_session_change_limit(session,
                                          set ? PRTE_SESSION_LIMIT_SET : PRTE_SESSION_LIMIT_TAKE,
                                          limit, held);
    return PMIX_SUCCESS;
}

static void ras_base_complete_release_request(prte_pmix_server_req_t *req)
{
    char *ndstring = NULL;
    char **nodes = NULL;
    pmix_rank_t *ranks = NULL;
    int32_t nranks = 0;
    pmix_list_t returned;
    ras_base_returned_t *rt;
    pmix_status_t rc;
    long limit;
    bool setlimit, alone;
    int ret;

    rc = ras_base_get_limit(req, &limit, &setlimit);
    if (PMIX_SUCCESS != rc) {
        req->pstatus = rc;
        return;
    }
    if (0 <= limit) {
        rc = ras_base_release_time(req, limit, setlimit, &alone);
        if (PMIX_SUCCESS != rc || alone) {
            req->pstatus = rc;
            return;
        }
    }

    if (ras_base_teardown_by_alloc_id(req)) {
        return;
    }

    for (size_t n = 0; n < req->ninfo; n++) {
        if (!PMIx_Check_key(req->info[n].key, PMIX_ALLOC_NODE_LIST)) {
            continue;
        }

        rc = prte_ras_base_parse_node_list(&req->info[n], &ndstring);
        if (PMIX_SUCCESS != rc) {
            req->pstatus = rc;
            return;
        }
        nodes = PMIx_Argv_split(ndstring, ',');
        free(ndstring);
        break;
    }

    if (NULL == nodes) {
        PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
        req->pstatus = PMIX_ERR_NOT_FOUND;
        return;
    }

    PMIX_CONSTRUCT(&returned, pmix_list_t);
    ret = ras_base_find_shrink_targets(nodes, &ranks, &nranks, &returned);
    PMIx_Argv_free(nodes);
    /* the nodes that left their sessions without a shrink are back now */
    PMIX_LIST_FOREACH(rt, &returned, ras_base_returned_t) {
        prte_pmix_server_session_returned(rt->session, rt->nodes);
    }
    PMIX_LIST_DESTRUCT(&returned);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        req->pstatus = prte_pmix_convert_rc(ret);
        return;
    }
    if (0 < nranks && !ras_base_resize_allowed(PMIx_Alloc_directive_string(req->allocdir), NULL,
                                               &req->tproc)) {
        free(ranks);
        req->pstatus = PMIX_ERR_NOT_SUPPORTED;
        return;
    }

    ret = ras_base_start_dvm_shrink(req, ranks, nranks, NULL, false);
    free(ranks);
    if (PRTE_SUCCESS != ret) {
        req->pstatus = prte_pmix_convert_rc(ret);
    }
}

int prte_ras_base_release_session_nodes(prte_session_t *session, char **names,
                                        const pmix_proc_t *requester)
{
    prte_node_t *node;
    pmix_rank_t *ranks = NULL;
    int32_t nranks = 0;
    pmix_list_t returned;
    ras_base_returned_t *rt;
    int k, ret;

    /* every node named must be the session's - check them all first */
    for (k = 0; NULL != names[k]; k++) {
        node = ras_base_match_given(names[k]);
        if (NULL == node || node->session != session) {
            return PRTE_ERR_BAD_PARAM;
        }
    }
    PMIX_CONSTRUCT(&returned, pmix_list_t);
    ret = ras_base_find_shrink_targets(names, &ranks, &nranks, &returned);
    /* the nodes that left without a shrink are back now */
    PMIX_LIST_FOREACH(rt, &returned, ras_base_returned_t) {
        prte_pmix_server_session_returned(rt->session, rt->nodes);
    }
    PMIX_LIST_DESTRUCT(&returned);
    if (PRTE_SUCCESS != ret) {
        free(ranks);
        return ret;
    }
    if (0 < nranks && !ras_base_resize_allowed("SESSION REDUCE", NULL, requester)) {
        free(ranks);
        return PRTE_ERR_NOT_SUPPORTED;
    }
    ret = ras_base_start_dvm_shrink(NULL, ranks, nranks, NULL, false);
    free(ranks);
    return ret;
}

void prte_ras_base_complete_request(prte_pmix_server_req_t *req)
{
    if (PMIX_ALLOC_EXTEND == req->allocdir ||
        PMIX_ALLOC_NEW == req->allocdir) {
        ras_base_complete_grow_request(req);
    } else if (PMIX_ALLOC_RELEASE == req->allocdir) {
        ras_base_complete_release_request(req);
    }
}

/*
 * May an add-host/add-hostfile directive be honored here?
 *
 * Two different noes.  Under an allocation owned by an external resource
 * manager it is not PRRTE's to grant: only the scheduler can say which nodes
 * this DVM holds, and launching a daemon on one it did not grant does not
 * fail locally - the launch fails and takes the whole DVM with it.  That was
 * the behavior before this check existed.
 *
 * Otherwise the request is routed by name to the component that serves it, so
 * refuse if that component is not the active allocator.  A bootstrapped DVM
 * is the case that reaches this: its membership comes from a configuration
 * file every daemon reads, and ras/bootstrap outranks ras/hosts.
 */
static int ras_base_add_hosts_allowed(prte_job_t *jdata)
{
    prte_ras_base_selected_module_t *mod;

    if (!ras_base_resize_allowed("--add-host / --add-hostfile", jdata, NULL)) {
        return PRTE_ERR_NOT_SUPPORTED;
    }

    if (prte_ras_base.scheduler_owned) {
        prte_show_help_job(jdata, "help-ras-base.txt", "ras-base:add-host-managed", true);
        return PRTE_ERR_NOT_SUPPORTED;
    }

    PMIX_LIST_FOREACH(mod, &prte_ras_base.selected_modules, prte_ras_base_selected_module_t) {
        if (0 == strcasecmp("hosts", mod->component->pmix_mca_component_name)) {
            return PRTE_SUCCESS;
        }
    }

    prte_show_help_job(jdata, "help-ras-base.txt", "ras-base:add-host-unsupported", true);
    return PRTE_ERR_NOT_SUPPORTED;
}

int prte_ras_base_add_hosts(prte_job_t *jdata)
{
    int i, rc;
    prte_app_context_t *app;
    char *hosts, **hostfiles, **addhosts, *tmp;
    prte_pmix_server_req_t *req;

    hostfiles = NULL;
    addhosts = NULL;

    // see if we have any add-hostfile or add-host directives
    for (i = 0; i < jdata->apps->size; i++) {
        if (NULL == (app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i))) {
            continue;
        }
        hosts = NULL;
        if (prte_get_attribute(&app->attributes, PRTE_APP_ADD_HOSTFILE,
                       (void **) &hosts, PMIX_STRING) &&
            NULL != hosts) {
            // found one
            PMIx_Argv_append_nosize(&hostfiles, hosts);
            free(hosts);
        }
        hosts = NULL;
        if (prte_get_attribute(&app->attributes, PRTE_APP_ADD_HOST,
                               (void **) &hosts, PMIX_STRING) &&
            NULL != hosts) {
            // found one
            PMIx_Argv_append_nosize(&addhosts, hosts);
            free(hosts);
        }
    }
    if (NULL == hostfiles && NULL == addhosts) {
        // there were no directives
        return PRTE_SUCCESS;
    }

    /* Can this be served at all?  Refuse here, synchronously, rather than
     * posting a request nothing will answer: a few lines below this marks the
     * DVM not-ready and the caller parks the job in the cache, and only the
     * grow's VM_READY re-entry releases it.  A request no module serves would
     * leave the job waiting on a DVM that never becomes ready again. */
    rc = ras_base_add_hosts_allowed(jdata);
    if (PRTE_SUCCESS != rc) {
        PMIx_Argv_free(hostfiles);
        PMIx_Argv_free(addhosts);
        return rc;
    }

    // create an allocation request tracker
    req = PMIX_NEW(prte_pmix_server_req_t);
    if (NULL == req) {
        PMIx_Argv_free(hostfiles);
        PMIx_Argv_free(addhosts);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    req->key = strdup("hosts");
    req->operation = strdup("ADDHOSTS");
    req->allocdir = PMIX_ALLOC_EXTEND;
    /* ours: the job's own request was judged when it arrived
     * (plm_base_receive.c), and this one carries no requester of its own */
    PMIX_LOAD_PROCID(&req->tproc, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    /* the request OWNS whatever job object it carries - its destructor
     * releases it - and this one is not ours to give away: the job is
     * still on its way to launch, and the parent's child list is holding
     * the only other reference to it.  Every other producer of a request
     * hands over a job it just created (PRTE_SPN_REQ); we are borrowing a
     * live one, so take a reference of our own for the request to drop. */
    PMIX_RETAIN(jdata);
    req->jdata = jdata;
    if (NULL != hostfiles) {
        req->ninfo++;
    }
    if (NULL != addhosts) {
        req->ninfo++;
    }
    req->copy = true;
    req->info = PMIx_Info_create(req->ninfo);
    if (NULL == req->info) {
        PMIx_Argv_free(hostfiles);
        PMIx_Argv_free(addhosts);
        req->ninfo = 0;
        PMIX_RELEASE(req);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    i = 0;
    if (NULL != hostfiles) {
        tmp = PMIx_Argv_join(hostfiles, ',');
        PMIX_INFO_LOAD(&req->info[i], PMIX_ADD_HOSTFILE, tmp, PMIX_STRING);
        free(tmp);
        ++i;
        PMIx_Argv_free(hostfiles);
    }
    if (NULL != addhosts) {
        tmp = PMIx_Argv_join(addhosts, ',');
        PMIX_INFO_LOAD(&req->info[i], PMIX_ADD_HOST, tmp, PMIX_STRING);
        free(tmp);
        ++i;
        PMIx_Argv_free(addhosts);
    }
    /* add this request to our local request tracker array */
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);

    // pass this to the RAS framework for handling
    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, prte_ras_base_modify, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);

    // mark that the DVM is not ready so the launch does not continue
    // until we have processed the nodes.  Record that on the request: only
    // the grow's VM_READY re-entry gives this back, so a request that fails
    // before it reaches a grow has to give it back itself.
    req->dvm_held = true;
    prte_dvm_ready = false;

    return PRTE_SUCCESS;
}

/*
 * PMIX_SPAWN_ALLOC - a spawn that carries the allocation it needs.
 *
 * The request is served exactly as a standalone PMIx_Allocation_request
 * would be: the same directive, the same info, the same modules, the same
 * answer.  What differs is only what is done with that answer, and that is
 * plm's business - so the two callbacks below decide nothing themselves,
 * they hand the outcome to prte_plm_base_spawn_alloc_granted/_failed.
 *
 * The requester is the process that asked for the spawn, not the job being
 * spawned: the job has no namespace yet (the HNP assigns it at launch), and
 * an allocation has to be owned by somebody who exists.  That also puts the
 * reservation under the ordinary ownership rules - the spawn requester can
 * release it, target it, and is the one it outlives.
 */
static void spawn_alloc_complete(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                 void *cbdata, pmix_release_cbfunc_t rel, void *relcbdata)
{
    prte_job_t *jdata = (prte_job_t *) cbdata;
    char *alloc_id = NULL;
    size_t n;

    /* the id of what we were given, where the answer carries one - it is
     * what points the job at those resources, and what has to be handed back
     * if the job then fails to launch */
    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_ALLOC_ID) &&
            PMIX_STRING == info[n].value.type) {
            alloc_id = info[n].value.data.string;
            break;
        }
    }

    /* PMIX_OPERATION_IN_PROGRESS is a grant, not a maybe: it is what a
     * resource manager answers when the resources are promised and their
     * daemons are still coming (ras/slurm's extend), and the DVM-ready event
     * that ends it is the same one the job is already waiting on. */
    if (PMIX_SUCCESS == status || PMIX_OPERATION_SUCCEEDED == status ||
        PMIX_OPERATION_IN_PROGRESS == status) {
        prte_plm_base_spawn_alloc_granted(jdata, alloc_id);
    } else {
        prte_plm_base_spawn_alloc_failed(jdata, status);
    }

    if (NULL != rel) {
        rel(relcbdata);
    }
}

int prte_ras_base_spawn_alloc(prte_job_t *jdata, bool *posted)
{
    pmix_data_array_t *darray = NULL;
    pmix_info_t *src, *info = NULL;
    size_t n, ninfo = 0, idx = 0, nalloc;
    pmix_alloc_directive_t directive = 0;
    bool have_directive = false;
    prte_pmix_server_req_t *req;
    pmix_proc_t *proxy = NULL;
    uint32_t owner;

    *posted = false;
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC,
                            (void **) &darray, PMIX_DATA_ARRAY) ||
        NULL == darray) {
        /* this spawn asks for no allocation - the ordinary case */
        return PRTE_SUCCESS;
    }
    /* consumed: the launch is re-driven once the DVM is ready again, and a
     * second pass must not ask for a second allocation */
    prte_remove_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC);

    if (PMIX_INFO != darray->type || 0 == darray->size || NULL == darray->array) {
        PMIX_DATA_ARRAY_FREE(darray);
        return PRTE_ERR_BAD_PARAM;
    }
    src = (pmix_info_t *) darray->array;
    nalloc = darray->size;

    /* Split the request into its directive and its info array - the shape a
     * request has everywhere else in the code, and the shape the modules
     * expect.  Everything that is not the directive is the request - except
     * what says who asked: the array is the client's own, and the only
     * PMIX_USERID a request may carry is one PMIx or the spawn's admission
     * established, so the job owner's is put in its place below. The array
     * is sized for the whole thing plus one, and filled short by at least
     * the directive, which leaves room for the owner's user and group; the
     * tail stays as PMIX_INFO_CREATE left it, which destructs to nothing, so
     * the request may carry the filled count. */
    PMIX_INFO_CREATE(info, nalloc + 1);
    if (NULL == info) {
        PMIX_DATA_ARRAY_FREE(darray);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    for (n = 0; n < nalloc; n++) {
        if (PMIx_Check_key(src[n].key, PMIX_ALLOC_REQ_DIRECTIVE)) {
            if (PMIX_ALLOC_DIRECTIVE != src[n].value.type) {
                PMIX_INFO_FREE(info, nalloc + 1);
                PMIX_DATA_ARRAY_FREE(darray);
                return PRTE_ERR_BAD_PARAM;
            }
            directive = src[n].value.data.adir;
            have_directive = true;
            continue;
        }
        if (prte_pmix_server_is_identity_key(src[n].key)) {
            continue;
        }
        PMIX_INFO_XFER(&info[idx++], &src[n]);
    }
    PMIX_DATA_ARRAY_FREE(darray);

    if (!have_directive) {
        /* the one element that cannot be defaulted: a request whose directive
         * we had to guess would ask for something nobody asked for */
        prte_show_help_job(jdata, "help-ras-base.txt", "ras-base:spawn-alloc-nodirective", true);
        PMIX_INFO_FREE(info, nalloc + 1);
        return PRTE_ERR_BAD_PARAM;
    }
    /* the request is the spawn's, so it is judged as the user the spawn was
     * admitted for (prte_ras_base_modify) and told to a scheduler as that
     * user - as an allocation request is judged and told as its client */
    owner = (uint32_t) prte_pmix_server_job_owner(jdata);
    PMIX_INFO_LOAD(&info[idx++], PMIX_USERID, &owner, PMIX_UINT32);
    {
        gid_t g = prte_pmix_server_job_owner_gid(jdata);
        uint32_t ogid = (uint32_t) g;

        /* and the owner's group, which the allocation is for unless the
         * request names another (prte_ras_base_alloc_owner). The two go
         * together: PMIx keeps a relayed uid only with its gid */
        if (PRTE_INVALID_GID != g) {
            PMIX_INFO_LOAD(&info[idx++], PMIX_GRPID, &ogid, PMIX_UINT32);
        }
    }
    ninfo = idx;

    req = PMIX_NEW(prte_pmix_server_req_t);
    if (NULL == req) {
        PMIX_INFO_FREE(info, nalloc + 1);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    pmix_asprintf(&req->operation, "SPAWN-ALLOC: %s",
                  PMIx_Alloc_directive_string(directive));
    req->allocdir = directive;
    req->info = info;
    req->ninfo = ninfo;
    req->copy = true;
    /* ask in the name of whoever asked for the spawn - but for the job: a
     * reservation made for it is the job's (ras_base_give_to_spawned_job) */
    req->spawn_alloc = true;
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY,
                           (void **) &proxy, PMIX_PROC) &&
        NULL != proxy) {
        PMIX_XFER_PROCID(&req->tproc, proxy);
        PMIX_PROC_RELEASE(proxy);
    } else {
        PMIX_XFER_PROCID(&req->tproc, &jdata->originator);
    }
    /* The request OWNS the job object it carries - and this one is not ours
     * to give away, so take a reference of our own for it to drop (the same
     * borrowing prte_ras_base_add_hosts does).  That reference is what keeps
     * the job alive across the request, so the callbacks may use it freely
     * until they hand the request back. */
    PMIX_RETAIN(jdata);
    req->jdata = jdata;
    req->cbdata = jdata;
    req->infocbfunc = spawn_alloc_complete;
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);

    /* Note what is NOT done here: the job is not parked in the cache and the
     * DVM is not marked un-ready.  The request itself is what holds the job
     * while the allocation is obtained - the cache is drained by the next
     * DVM-ready event whatever it was raised for, which would launch this job
     * before it had the resources it asked for.  Where to wait, and for what,
     * is decided once the answer is in (prte_plm_base_spawn_alloc_granted). */
    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, prte_ras_base_modify, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);

    *posted = true;
    return PRTE_SUCCESS;
}

/*
 * Hand back an allocation obtained for a spawn that then failed to launch.
 *
 * The requester is told the spawn's own error - but only once the resources
 * are on their way back, since a caller that is told its spawn failed is
 * entitled to assume it is no longer holding anything for it.  The release
 * is an ordinary PMIX_ALLOC_RELEASE, so it goes wherever a release goes: to
 * the module that owns the allocation, and through the same deferral if a
 * grow is in flight.  cb is invoked when it resolves, either way - there is
 * no outcome in which the spawn's own error is not delivered.
 */
static void spawn_alloc_release_complete(pmix_status_t status, pmix_info_t *info,
                                         size_t ninfo, void *cbdata,
                                         pmix_release_cbfunc_t rel, void *relcbdata)
{
    prte_job_t *jdata = (prte_job_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(info, ninfo);

    if (PMIX_SUCCESS != status && PMIX_OPERATION_SUCCEEDED != status) {
        /* nothing more can be done about it here - the resources stay held,
         * and the requester still has to be told what became of its spawn */
        PMIX_OUTPUT_VERBOSE((2, prte_ras_base_framework.framework_output,
                             "%s ras:base:spawn_alloc release refused: %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PMIx_Error_string(status)));
    }

    prte_plm_base_spawn_alloc_released(jdata);

    if (NULL != rel) {
        rel(relcbdata);
    }
}

int prte_ras_base_release_spawn_alloc(prte_job_t *jdata, const char *alloc_id)
{
    prte_pmix_server_req_t *req;
    pmix_proc_t *proxy = NULL;

    if (NULL == alloc_id) {
        return PRTE_ERR_BAD_PARAM;
    }

    PMIX_OUTPUT_VERBOSE((2, prte_ras_base_framework.framework_output,
                         "%s ras:base:spawn_alloc releasing %s - the job it was "
                         "obtained for did not launch",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), alloc_id));

    req = PMIX_NEW(prte_pmix_server_req_t);
    if (NULL == req) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    req->operation = strdup("SPAWN-ALLOC-RELEASE");
    req->allocdir = PMIX_ALLOC_RELEASE;
    req->ninfo = 3;
    PMIX_INFO_CREATE(req->info, req->ninfo);
    if (NULL == req->info) {
        PMIX_RELEASE(req);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    req->copy = true;
    PMIX_INFO_LOAD(&req->info[0], PMIX_ALLOC_ID, (void *) alloc_id, PMIX_STRING);
    {
        /* released as the user it was obtained for - the job's owner, as
         * prte_ras_base_spawn_alloc() requested it - or the release check
         * refuses the owner its own allocation. The uid and gid go
         * together: PMIx keeps a relayed uid only with its gid */
        uint32_t owner = (uint32_t) prte_pmix_server_job_owner(jdata);
        gid_t g = prte_pmix_server_job_owner_gid(jdata);
        uint32_t ogid = (uint32_t) g;

        PMIX_INFO_LOAD(&req->info[1], PMIX_USERID, &owner, PMIX_UINT32);
        if (PRTE_INVALID_GID != g) {
            PMIX_INFO_LOAD(&req->info[2], PMIX_GRPID, &ogid, PMIX_UINT32);
        } else {
            req->ninfo = 2;
        }
    }
    /* and in the same name, which is where the outcome is reported */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY,
                           (void **) &proxy, PMIX_PROC) &&
        NULL != proxy) {
        PMIX_XFER_PROCID(&req->tproc, proxy);
        PMIX_PROC_RELEASE(proxy);
    } else {
        PMIX_XFER_PROCID(&req->tproc, &jdata->originator);
    }
    PMIX_RETAIN(jdata);
    req->jdata = jdata;
    req->cbdata = jdata;
    req->infocbfunc = spawn_alloc_release_complete;
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_LOCAL);

    prte_event_set(prte_event_base, &req->ev, -1, PRTE_EV_WRITE, prte_ras_base_modify, req);
    PMIX_POST_OBJECT(req);
    prte_event_active(&req->ev, PRTE_EV_WRITE, 1);

    return PRTE_SUCCESS;
}

/*
 * --activate: bring nodes the allocation already contains into the DVM.
 *
 * The node pool holds every node the allocation contains, but only those the
 * DVM was started across carry a daemon: a --host/--hostfile given to "prte"
 * narrows which pool entries get one, and a released reservation hands its
 * nodes back to the pool without one.  Such a node is up, allocated, and
 * unreachable - nothing in the DVM can use it, and until now nothing could
 * ask for it back.
 *
 * This is deliberately weaker than --add-host, and that is what makes it
 * safe where add-host is not.  It adds nothing to the allocation, changes no
 * slot count, and asks no scheduler for anything: it can only name nodes the
 * allocation already contains, so it is permitted even when a resource
 * manager owns the allocation.  All it does is mark the chosen pool entries
 * PRTE_NODE_STATE_ADDED - which is precisely what every other producer of a
 * grow does - and let the ordinary DVM extension launch daemons on them.
 */

/* Is this pool entry already part of the DVM?  Pool entry 0 is the HNP's own
 * node, which is in the DVM by definition - and which the grow loop in
 * prte_plm_base_setup_virtual_machine() starts past, so it could not be a
 * target even if it somehow carried no daemon. */
static bool ras_base_in_dvm(prte_node_t *node)
{
    return (NULL != node->daemon || 0 == node->index);
}

/* May a daemon be started on this pool entry?  A node already in the DVM is
 * not activatable but is not an error either - see below. */
static bool ras_base_activatable(prte_node_t *node)
{
    if (ras_base_in_dvm(node)) {
        return false;
    }
    /* ADDED means some other pending grow has already claimed it; UP is the
     * ordinary idle case.  Every other state says the node is not to be used
     * (DOWN, REBOOT, DO_NOT_USE) or has been taken back by the scheduler
     * (NOT_INCLUDED), and a daemon launched on one of those fails - taking
     * the DVM with it, since a daemon that cannot start is fatal. */
    return (PRTE_NODE_STATE_UP == node->state || PRTE_NODE_STATE_ADDED == node->state);
}

/* Read a non-negative decimal index, refusing anything that is not wholly
 * digits.  parse_dash_host() takes strtol's answer unchecked, so "+nabc"
 * quietly means "+n0" there; here that would silently activate a node
 * nobody named and report success. */
static bool ras_base_read_count(const char *str, int *val)
{
    char *endp = NULL;
    long v;

    if (NULL == str || '\0' == *str) {
        return false;
    }
    v = strtol(str, &endp, 10);
    if (NULL == endp || '\0' != *endp || 0 > v || INT_MAX < v) {
        return false;
    }
    *val = (int) v;
    return true;
}

/* Is this node already in the selection? */
static bool ras_base_activate_selected(pmix_pointer_array_t *sel, prte_node_t *node)
{
    int i;
    prte_node_t *nptr;

    for (i = 0; i < sel->size; i++) {
        nptr = (prte_node_t *) pmix_pointer_array_get_item(sel, i);
        if (nptr == node) {
            return true;
        }
    }
    return false;
}

static int ras_base_activate_select(pmix_pointer_array_t *sel, prte_node_t *node,
                                    const char *token, const pmix_info_t *req, size_t nreq)
{
    if (ras_base_in_dvm(node)) {
        /* already in the DVM.  Not an error: --activate states what the DVM's
         * membership is to include, and for this node it already does.  A
         * relative token ("+e:2") never lands here - it selects only from
         * daemon-less entries - so this is the user naming a node twice, or
         * naming one they were not sure about. */
        return PRTE_SUCCESS;
    }
    if (!ras_base_activatable(node)) {
        prte_show_help_info(req, nreq, "help-ras-base.txt", "ras-base:activate-unavailable", true,
                            node->name, prte_node_state_to_str(node->state), token);
        return PRTE_ERR_SILENT;
    }
    if (!ras_base_activate_selected(sel, node)) {
        pmix_pointer_array_add(sel, node);
    }
    return PRTE_SUCCESS;
}

/*
 * Resolve a "file=" token: read the hostfile, then look every name it holds
 * up in the node pool.  The parsed nodes are throwaway objects describing
 * what the file said; what goes into the selection is the pool's own entry
 * for each, which is the only thing a grow can act on.
 */
static int ras_base_activate_hostfile(const char *hostfile, pmix_pointer_array_t *sel,
                                      const pmix_info_t *req, size_t nreq)
{
    pmix_list_t nodes;
    prte_node_t *nd, *node;
    int rc;

    if ('\0' == *hostfile) {
        prte_show_help_info(req, nreq, "help-ras-base.txt", "ras-base:activate-nofile", true);
        return PRTE_ERR_SILENT;
    }

    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    /* the parser reports its own failures - a file it cannot open, a bad
     * line, relative syntax inside a file - through show_help */
    rc = prte_util_add_hostfile_nodes(&nodes, (char *) hostfile, req, nreq);
    if (PRTE_SUCCESS != rc) {
        PMIX_LIST_DESTRUCT(&nodes);
        return (PRTE_ERR_SILENT == rc) ? rc : PRTE_ERR_SILENT;
    }

    PMIX_LIST_FOREACH(nd, &nodes, prte_node_t) {
        node = prte_node_match(NULL, nd->name);
        if (NULL == node) {
            prte_show_help_info(req, nreq, "help-ras-base.txt", "ras-base:activate-unknown-in-file",
                                true, nd->name, hostfile);
            PMIX_LIST_DESTRUCT(&nodes);
            return PRTE_ERR_SILENT;
        }
        rc = ras_base_activate_select(sel, node, nd->name, req, nreq);
        if (PRTE_SUCCESS != rc) {
            PMIX_LIST_DESTRUCT(&nodes);
            return rc;
        }
    }
    PMIX_LIST_DESTRUCT(&nodes);

    return PRTE_SUCCESS;
}

/*
 * Resolve one --activate specification against the node pool, appending the
 * nodes it names to sel.  Nothing is modified here: a specification is either
 * wholly acceptable or wholly refused, so that a bad token in a later app
 * segment cannot leave nodes marked for a grow that never happens.
 *
 * The syntax is --host's, minus what activate cannot honor:
 *   node01,node02   - name the nodes directly
 *   +all            - every allocated node that is not in the DVM
 *   +n<K>           - the K'th node of the allocation
 *   file=<path>     - a hostfile, read exactly as --hostfile reads one
 * A ":<slots>" modifier is refused rather than ignored (see below), and so
 * is "+e" - see there for why it cannot mean anything useful here.
 */
static int ras_base_activate_spec(const char *spec, pmix_pointer_array_t *sel,
                                  const pmix_info_t *req, size_t nreq)
{
    char **tokens;
    int rc = PRTE_SUCCESS;
    int k, n, nodeidx;
    prte_node_t *node;

    tokens = PMIx_Argv_split(spec, ',');
    if (NULL == tokens) {
        return PRTE_SUCCESS;
    }

    for (k = 0; NULL != tokens[k]; k++) {
        if (0 == strncmp(tokens[k], "file=", 5)) {
            /* a hostfile, in exactly the format --hostfile reads - which is
             * also what makes it useful here: the file that described the
             * allocation to begin with can be handed straight back.  Only
             * the node NAMES are taken from it.  A "slots=" in the file is
             * not applied, for the same reason the ":N" form below is
             * refused, and this is how a hostfile given to a tool already
             * behaves: it selects, it does not resize.
             *
             * The parser is the real one, so ^exclusion, aliases and its
             * refusal of relative syntax inside a file all come along. */
            rc = ras_base_activate_hostfile(&tokens[k][5], sel, req, nreq);
            if (PRTE_SUCCESS != rc) {
                goto done;
            }

        } else if ('+' != tokens[k][0]) {
            /* an explicit node name.  A ":N" slot modifier is refused, not
             * quietly dropped: activate has no authority to change what the
             * allocation grants, and a request that appears to have been
             * honored but silently was not is worse than a refusal.  Use
             * --add-host where PRRTE owns the allocation and the slot count
             * really is PRRTE's to change. */
            if (NULL != strchr(tokens[k], ':')) {
                prte_show_help_info(req, nreq, "help-ras-base.txt", "ras-base:activate-slots", true,
                                    tokens[k]);
                rc = PRTE_ERR_SILENT;
                goto done;
            }
            node = ras_base_match_given(tokens[k]);
            if (NULL == node) {
                prte_show_help_info(req, nreq, "help-ras-base.txt", "ras-base:activate-unknown",
                                    true, tokens[k]);
                rc = PRTE_ERR_SILENT;
                goto done;
            }
            rc = ras_base_activate_select(sel, node, tokens[k], req, nreq);
            if (PRTE_SUCCESS != rc) {
                goto done;
            }

        } else if (0 == strcasecmp(&tokens[k][1], "all")) {
            /* every allocated node that is not in the DVM.  Finding none is
             * not an error: "activate all" is a statement about what the
             * DVM's membership should include, and if it already includes
             * everything the allocation holds then it is satisfied. */
            for (n = 0; n < prte_node_pool->size; n++) {
                node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, n);
                if (NULL == node || !ras_base_activatable(node)) {
                    continue;
                }
                if (!ras_base_activate_selected(sel, node)) {
                    pmix_pointer_array_add(sel, node);
                }
            }

        } else if ('n' == tokens[k][1] || 'N' == tokens[k][1]) {
            /* a specific node of the allocation, by index */
            if (!ras_base_read_count(&tokens[k][2], &nodeidx)) {
                prte_show_help_info(req, nreq, "help-dash-host.txt", "dash-host:invalid-relative-node-syntax",
                               true, tokens[k]);
                rc = PRTE_ERR_SILENT;
                goto done;
            }
            /* pool entry 0 is the HNP's own node, which is part of the
             * allocation only when the resource manager included it - the
             * same offset parse_dash_host() applies to this syntax */
            if (!prte_hnp_is_allocated) {
                ++nodeidx;
            }
            if (nodeidx >= prte_node_pool->size) {
                prte_show_help_info(req, nreq, "help-dash-host.txt", "dash-host:relative-node-out-of-bounds",
                               true, nodeidx, tokens[k]);
                rc = PRTE_ERR_SILENT;
                goto done;
            }
            node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, nodeidx);
            if (NULL == node) {
                prte_show_help_info(req, nreq, "help-dash-host.txt", "dash-host:relative-node-not-found",
                               true, nodeidx, tokens[k]);
                rc = PRTE_ERR_SILENT;
                goto done;
            }
            rc = ras_base_activate_select(sel, node, tokens[k], req, nreq);
            if (PRTE_SUCCESS != rc) {
                goto done;
            }

        } else if ('e' == tokens[k][1] || 'E' == tokens[k][1]) {
            /* "+e" is valid --host syntax, so it gets its own refusal rather
             * than the generic "that is not relative node syntax".  It means
             * "nodes with no application process running on them", which is
             * not a question about DVM membership at all: the nodes it picks
             * are mostly ones the DVM is already on, so honoring it here
             * would launch nothing and report success. */
            prte_show_help_info(req, nreq, "help-ras-base.txt", "ras-base:activate-empty", true, tokens[k]);
            rc = PRTE_ERR_SILENT;
            goto done;

        } else {
            prte_show_help_info(req, nreq, "help-dash-host.txt", "dash-host:invalid-relative-node-syntax",
                           true, tokens[k]);
            rc = PRTE_ERR_SILENT;
            goto done;
        }
    }

done:
    PMIx_Argv_free(tokens);
    return rc;
}

/*
 * Resolve one activation request - a host specification, a hostfile, or both -
 * into the selection.  This is the single entry point both requesters share:
 * the command line folds its hostfile into the host list as "file=<path>"
 * while the PMIx form carries it as a separate attribute, so the two arrive
 * differently and are parsed identically from here on.  Either argument may be
 * NULL; the hostfile argument may name several files, comma-delimited, as
 * every other hostfile attribute may.
 */
static int ras_base_activate_resolve(const char *hosts, const char *hostfile,
                                     pmix_pointer_array_t *sel, const pmix_info_t *req, size_t nreq)
{
    char **files;
    int k, rc = PRTE_SUCCESS;

    if (NULL != hosts && '\0' != *hosts) {
        rc = ras_base_activate_spec(hosts, sel, req, nreq);
        if (PRTE_SUCCESS != rc) {
            return rc;
        }
    }

    if (NULL == hostfile || '\0' == *hostfile) {
        return PRTE_SUCCESS;
    }
    files = PMIx_Argv_split(hostfile, ',');
    if (NULL == files) {
        return PRTE_SUCCESS;
    }
    for (k = 0; NULL != files[k]; k++) {
        rc = ras_base_activate_hostfile(files[k], sel, req, nreq);
        if (PRTE_SUCCESS != rc) {
            break;
        }
    }
    PMIx_Argv_free(files);

    return rc;
}

/*
 * Commit a resolved selection: mark every entry PRTE_NODE_STATE_ADDED so the
 * next DVM extension launches a daemon there, and report how many entries that
 * actually changed.  A count of zero means every named node is already in the
 * DVM or already on its way in - nothing to launch, and nothing to wait for.
 *
 * Committing is separate from resolving so that a request naming several
 * specifications is all-or-nothing: a bad token in a later one cannot leave
 * nodes marked for a grow that never happens.
 */
static int ras_base_activate_commit(pmix_pointer_array_t *sel)
{
    int i, nactivated = 0;
    prte_node_t *node;

    for (i = 0; i < sel->size; i++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(sel, i);
        if (NULL == node) {
            continue;
        }
        if (PRTE_NODE_STATE_ADDED == node->state) {
            /* already claimed by a pending grow, which will launch it */
            continue;
        }
        node->state = PRTE_NODE_STATE_ADDED;
        ++nactivated;
    }

    return nactivated;
}

int prte_ras_base_activate_nodes(const char *hosts, const char *hostfile,
                                 const pmix_info_t *req, size_t nreq, int *nactivated)
{
    pmix_pointer_array_t sel;
    int rc;

    *nactivated = 0;
    if ((NULL == hosts || '\0' == *hosts) &&
        (NULL == hostfile || '\0' == *hostfile)) {
        /* nothing named at all - the caller asked for an activation without
         * saying what to activate */
        return PRTE_ERR_BAD_PARAM;
    }

    PMIX_CONSTRUCT(&sel, pmix_pointer_array_t);
    pmix_pointer_array_init(&sel, 8, INT_MAX, 8);

    rc = ras_base_activate_resolve(hosts, hostfile, &sel, req, nreq);
    if (PRTE_SUCCESS == rc) {
        *nactivated = ras_base_activate_commit(&sel);
    }
    PMIX_DESTRUCT(&sel);

    return rc;
}

int prte_ras_base_activate_hosts(prte_job_t *jdata)
{
    int i, rc, nactivated;
    prte_app_context_t *app;
    char *spec;
    pmix_pointer_array_t sel;
    bool found = false, adding = false;
    pmix_info_t *req;
    size_t nreq;

    /* a "file=" the spec names is read as the job's owner, and what is
     * refused is told to whoever asked for the job */
    rc = prte_requester_info_job(jdata, &req, &nreq);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }
    PMIX_CONSTRUCT(&sel, pmix_pointer_array_t);
    pmix_pointer_array_init(&sel, 8, INT_MAX, 8);

    for (i = 0; i < jdata->apps->size; i++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i);
        if (NULL == app) {
            continue;
        }
        /* note whether this same request also grows the allocation - it
         * decides who activates the grow, below */
        if (prte_get_attribute(&app->attributes, PRTE_APP_ADD_HOST, NULL, PMIX_STRING) ||
            prte_get_attribute(&app->attributes, PRTE_APP_ADD_HOSTFILE, NULL, PMIX_STRING)) {
            adding = true;
        }
        spec = NULL;
        if (!prte_get_attribute(&app->attributes, PRTE_APP_ACTIVATE_HOSTS,
                                (void **) &spec, PMIX_STRING) ||
            NULL == spec) {
            continue;
        }
        found = true;
        rc = ras_base_activate_resolve(spec, NULL, &sel, req, nreq);
        free(spec);
        if (PRTE_SUCCESS != rc) {
            PMIX_INFO_FREE(req, nreq);
            PMIX_DESTRUCT(&sel);
            return rc;
        }
    }
    PMIX_INFO_FREE(req, nreq);

    if (!found) {
        PMIX_DESTRUCT(&sel);
        return PRTE_SUCCESS;
    }

    if (!ras_base_resize_allowed("--activate", jdata, NULL)) {
        PMIX_DESTRUCT(&sel);
        return PRTE_ERR_NOT_SUPPORTED;
    }

    /* every token resolved, so the selection can now be committed */
    nactivated = ras_base_activate_commit(&sel);
    PMIX_DESTRUCT(&sel);

    if (0 == nactivated) {
        /* every named node is already in the DVM, or already on its way in.
         * There is nothing to launch, so leave the DVM ready and let the job
         * proceed - marking it not-ready here would park the job waiting on
         * a grow that never runs. */
        PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                             "%s ras:base:activate_hosts nothing to activate",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        return PRTE_SUCCESS;
    }

    PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                         "%s ras:base:activate_hosts activating %d node%s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), nactivated,
                         (1 == nactivated) ? "" : "s"));

    if (adding) {
        /* This same request carries --add-host/--add-hostfile, and
         * prte_ras_base_add_hosts() has already posted the asynchronous
         * request that inserts those nodes and then activates a grow.  That
         * grow launches on every node marked PRTE_NODE_STATE_ADDED, ours
         * included, so it is the one to wait for.  Activating a second grow
         * here would race ahead of the insertion and extend the DVM before
         * the added nodes existed. */
        return PRTE_SUCCESS;
    }

    /* mark that the DVM is not ready so the launch does not continue until
     * the new daemons are up - the VM_READY re-entry at the end of the grow
     * marks it ready again and releases the job from the cache */
    prte_dvm_ready = false;
    prte_ras_base_activate_dvm_grow();

    return PRTE_SUCCESS;
}
