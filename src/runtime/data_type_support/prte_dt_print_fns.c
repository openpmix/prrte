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
 * Copyright (c) 2010      Oracle and/or its affiliates.  All rights reserved.
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Advanced Micro Devices, Inc. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "types.h"

#include <sys/types.h>

#include "src/hwloc/hwloc-internal.h"
#include "src/util/pmix_argv.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/ras/base/base.h"
#include "src/mca/rmaps/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/util/error_strings.h"
#include "src/util/name_fns.h"



/* This function is a modified version of the one found in src/mca/ras/base/ras_base_allocate.c*/
static void display_cpus(prte_topology_t *t,
                         prte_job_t *jdata,
                         char *node, char**output)
{
    char *tmp;
    unsigned pkg, npkgs;
    bool use_hwthread_cpus, physical;
    hwloc_obj_t obj;
    hwloc_cpuset_t avail = NULL;
    hwloc_cpuset_t allowed;
    PRTE_HIDE_UNUSED_PARAMS(node);

    char *tmp1, *tmp2;

    use_hwthread_cpus = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_HWT_CPUS);
    physical = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_REPORT_PHYSICAL_CPUS);
    avail = hwloc_bitmap_alloc();
    pmix_asprintf(&tmp1, "        <processors>\n");
    npkgs = prte_hwloc_base_get_nbobjs_by_type(t->topo, HWLOC_OBJ_PACKAGE);
    allowed = (hwloc_cpuset_t)hwloc_topology_get_allowed_cpuset(t->topo);
    for (pkg = 0; pkg < npkgs; pkg++) {
        obj = prte_hwloc_base_get_obj_by_type(t->topo, HWLOC_OBJ_PACKAGE, pkg);
        hwloc_bitmap_and(avail, obj->cpuset, allowed);
        if (hwloc_bitmap_iszero(avail)) {
            pmix_asprintf(&tmp2, "%s            <package id=\"%d\" cpus=\"%s\"/>\n", tmp1, pkg, "NONE");
            /* fall through to the accumulate step below rather than
             * continuing: skipping it both dropped this package from the
             * output and leaked the string just built for it */
            free(tmp1);
            tmp1 = tmp2;
            tmp2 = NULL;
            continue;
        }
        /* the bits are PU OS indices; what the user needs to read back out
         * (and hand to --cpu-set) is the list of cores, or of hwthreads if
         * that is what this job is using as cpus */
        tmp = prte_hwloc_base_cpuset2ranges(t->topo, avail, use_hwthread_cpus, physical);
        pmix_asprintf(&tmp2, "%s            <package id=\"%d\" cpus=\"%s\"/>\n", tmp1, pkg,
                      (NULL == tmp) ? "NONE" : tmp);
        free(tmp);
        free(tmp1);
        tmp1 = tmp2;
        tmp2 = NULL;
    }
    hwloc_bitmap_free(avail);

    pmix_asprintf(output, "%s        </processors>\n", tmp1);
    free(tmp1);
    return;
}


/*
 * JOB
 */
void prte_job_print(char **output, prte_job_t *src)
{
    char *tmp, *tmp2, *tmp3;
    int32_t i;
    prte_app_context_t *app;
    prte_proc_t *proc;

    /* set default result */
    *output = NULL;

    tmp2 = PMIx_Argv_join(src->personality, ',');
    pmix_asprintf(&tmp,
                  "\nData for job: %s\tPersonality: %s\tRecovery: %s\n\tNum apps: %ld\tStdin "
                  "target: %s\tState: %s\tAbort: %s",
                  PRTE_JOBID_PRINT(src->nspace), tmp2,
                  (PRTE_ATTR_IS_TRUE(&src->attributes, PRTE_JOB_RECOVERABLE)) ? "ENABLED" : "DISABLED",
                  (long) src->num_apps, PRTE_VPID_PRINT(src->stdin_target),
                  prte_job_state_to_str(src->state),
                  (PRTE_FLAG_TEST(src, PRTE_JOB_FLAG_ABORTED)) ? "True" : "False");
    free(tmp2);

    for (i = 0; i < src->apps->size; i++) {
        if (NULL == (app = (prte_app_context_t *) pmix_pointer_array_get_item(src->apps, i))) {
            continue;
        }
        prte_app_print(&tmp2, src, app);
        pmix_asprintf(&tmp3, "%s\n%s", tmp, tmp2);
        free(tmp);
        free(tmp2);
        tmp = tmp3;
    }

    if (NULL != src->map) {
        prte_map_print(&tmp2, src);
        pmix_asprintf(&tmp3, "%s%s", tmp, tmp2);
        free(tmp);
        free(tmp2);
        tmp = tmp3;
    } else {
        pmix_asprintf(&tmp2, "%s\nNo Map", tmp);
        free(tmp);
        tmp = tmp2;
    }

    pmix_asprintf(&tmp2, "%s\nNum procs: %ld\tOffset: %ld", tmp, (long) src->num_procs,
                  (long) src->offset);
    free(tmp);
    tmp = tmp2;

    for (i = 0; i < src->procs->size; i++) {
        if (NULL == (proc = (prte_proc_t *) pmix_pointer_array_get_item(src->procs, i))) {
            continue;
        }
        prte_proc_print(&tmp2, src, proc);
        pmix_asprintf(&tmp3, "%s%s", tmp, tmp2);
        free(tmp);
        free(tmp2);
        tmp = tmp3;
    }

    pmix_asprintf(&tmp2, "%s\n\tNum launched: %ld\tNum reported: %ld\tNum terminated: %ld", tmp,
                  (long) src->num_launched, (long) src->num_reported, (long) src->num_terminated);
    free(tmp);
    tmp = tmp2;

    /* set the return */
    *output = tmp;
    return;
}

/*
 * NODE
 */
void prte_node_print(char **output, prte_job_t *jdata, prte_node_t *src)
{
    char *tmp, *tmp1 = NULL, *tmp2, *tmp3;
    int32_t i,j;
    prte_proc_t *proc;
    prte_topology_t *t;

    /* set default result */
    *output = NULL;

    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT)) {
        pmix_asprintf(&tmp, "    <host name=\"%s\" slots=\"%d\" max_slots=\"%d\">\n",
                      (NULL == src->name) ? "UNKNOWN" : src->name, (int) src->slots,
                      (int) src->slots_max);

        tmp2 = (char*)malloc(1);
        tmp2[0] = '\0';
        for (j=0; j < prte_node_topologies->size; j++) {
            t = (prte_topology_t*)pmix_pointer_array_get_item(prte_node_topologies, j);
            if (NULL != t) {
                display_cpus(t, jdata, "N/A", &tmp1);
                pmix_asprintf(&tmp3, "%s%s",tmp2, tmp1);
                free(tmp1);
                tmp1 = NULL;
                free(tmp2);
                tmp2 = NULL;
                tmp2 = tmp3;
            }
        }

        pmix_asprintf(&tmp3, "%s%s", tmp,tmp2);
        free(tmp2);
        tmp2 = NULL;
        free(tmp1);
        tmp1 = NULL;
        free(tmp);
        tmp = tmp3;

        /* loop through procs and print their rank */
        for (j = 0; j < src->procs->size; j++) {
            if (NULL == (proc = (prte_proc_t *) pmix_pointer_array_get_item(src->procs, j))) {
                continue;
            }
            if (!PMIX_CHECK_NSPACE(proc->name.nspace, jdata->nspace)) {
                continue;
            }
            prte_proc_print(&tmp2, jdata, proc);
            pmix_asprintf(&tmp3, "%s%s", tmp, tmp2);
            free(tmp2);
            tmp2 = NULL;
            free(tmp);
            tmp = tmp3;
        }
        pmix_asprintf(&tmp3, "%s    </host>\n", tmp);
        free(tmp);
        *output = tmp3;
        return;
    }

    if (!PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_DEVEL_MAP)) {
        /* just provide a simple output for users */
        pmix_asprintf(&tmp, "\nData for node: %s\tNum slots: %ld\tMax slots: %ld\tNum procs: %ld",
                      (NULL == src->name) ? "UNKNOWN" : src->name, (long) src->slots,
                      (long) src->slots_max, (long) src->num_procs);
        if (0 == src->num_procs) {
            *output = tmp;
            return;
        }
        goto PRINT_PROCS;
    }

    tmp3 = prte_ras_base_flag_string(src);
    pmix_asprintf(&tmp, "\nData for node: %s\tState: %0x\t%s",
                  (NULL == src->name) ? "UNKNOWN" : src->name, src->state, tmp3);
    free(tmp3);
    tmp3 = NULL;

    /* does this node have any aliases? */
    if (NULL != src->aliases) {
        for (i = 0; NULL != src->aliases[i]; i++) {
            pmix_asprintf(&tmp2, "%s\n                resolved from %s", tmp, src->aliases[i]);
            free(tmp);
            tmp = tmp2;
        }
    }

    pmix_asprintf(&tmp2, "%s\n        Daemon: %s\tDaemon launched: %s", tmp,
                  (NULL == src->daemon) ? "Not defined" : PRTE_NAME_PRINT(&(src->daemon->name)),
                  PRTE_FLAG_TEST(src, PRTE_NODE_FLAG_DAEMON_LAUNCHED) ? "True" : "False");
    free(tmp);
    tmp = tmp2;

    pmix_asprintf(&tmp2, "%s\n            Num slots: %ld\tSlots in use: %ld\tOversubscribed: %s",
                  tmp, (long) src->slots, (long) src->slots_inuse,
                  PRTE_FLAG_TEST(src, PRTE_NODE_FLAG_OVERSUBSCRIBED) ? "TRUE" : "FALSE");
    free(tmp);
    tmp = tmp2;

    pmix_asprintf(&tmp2, "%s\n            Num slots allocated: %ld\tMax slots: %ld\tNum procs: %ld", tmp,
                  (long) src->slots, (long) src->slots_max, (long) src->num_procs);
    free(tmp);
    tmp = tmp2;

PRINT_PROCS:
    /* we want to print these procs in their job-rank'd order, but they
     * will be in the node array based on the order in which they were
     * mapped - which doesn't match job-rank'd order in many cases */
    for (i = 0; i < jdata->procs->size; i++) {
        if (NULL == (proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, i))) {
            continue;
        }
        if (proc->node != src) {
            continue;
        }
        prte_proc_print(&tmp2, jdata, proc);
        pmix_asprintf(&tmp3, "%s%s", tmp, tmp2);
        free(tmp);
        free(tmp2);
        tmp = tmp3;
    }

    /* set the return */
    *output = tmp;

    return;
}

/*
 * PROC
 */
void prte_proc_print(char **output, prte_job_t *jdata, prte_proc_t *src)
{
    char *tmp, *tmp3, *tmp4, *pfx2 = "        ";
    char *tmp2;
    hwloc_cpuset_t mycpus;
    char *str;
    pmix_data_array_t *devarray;
    bool use_hwthread_cpus;
    int npus;
    int npkgs;
    char *cores = NULL;
    char xmlsp = ' ';
    bool physical;

    /* set default result */
    *output = NULL;

    /* check for type of cpu being used - the proc's own app says, if it
     * said anything, since an app may count hwthreads while the job does
     * not; reporting its binding in core terms would show a single hwthread
     * as the whole core it sits in */
    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_HWT_CPUS)) {
        use_hwthread_cpus = true;
    } else {
        use_hwthread_cpus = false;
    }
    {
        prte_app_context_t *papp;

        papp = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, src->app_idx);
        if (NULL != papp) {
            if (PRTE_ATTR_IS_TRUE(&papp->attributes, PRTE_APP_HWT_CPUS)) {
                use_hwthread_cpus = true;
            } else if (PRTE_ATTR_IS_TRUE(&papp->attributes, PRTE_APP_CORE_CPUS)) {
                use_hwthread_cpus = false;
            }
        }
    }

    physical = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_REPORT_PHYSICAL_CPUS);

    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT)) {
        if (NULL != src->cpuset && NULL != src->node &&
            NULL != src->node->topology && NULL != src->node->topology->topo) {
            mycpus = hwloc_bitmap_alloc();
            hwloc_bitmap_list_sscanf(mycpus, src->cpuset);

            npus = prte_hwloc_base_get_nbobjs_by_type(src->node->topology->topo, HWLOC_OBJ_PU);
            npkgs = prte_hwloc_base_get_nbobjs_by_type(src->node->topology->topo,
                                                       HWLOC_OBJ_PACKAGE);
            /* There can be one element per PU, and each is 20 spaces of
             * indent plus "<core>%d</core>\n" - 34 characters for a
             * single-digit index and more as the index grows. The estimate
             * used to be 20 per element, so a process bound to more than
             * about half the cores of a non-SMT node had its site list
             * silently truncated (and, before the writes were bounded,
             * overran this buffer outright). Each package the process
             * touches also costs an opening and a closing element, so budget
             * for the whole topology's worth of them rather than one. */
            int sz = sizeof(char) * (npus * 48 + npkgs * 64 + 64);
            cores = (char*)malloc(sz);
            if (NULL == cores) {
                pmix_asprintf(&tmp, "\n%*c<MemoryError/>\n", 8, xmlsp);
                *output = tmp;
                return;
            }
            /* the renderer emits the <package> elements itself: a process
             * bound across two packages has two of them, and the shape this
             * used to wrap around it could only ever name one */
            prte_hwloc_get_binding_info(mycpus, use_hwthread_cpus, physical,
                                        src->node->topology->topo, cores, sz);

            hwloc_bitmap_free(mycpus);

            pmix_asprintf(&tmp, "\n%*c<rank id=\"%s\" appid=\"%ld\">\n%*c<binding>\n"
                          "%s%*c</binding>\n%*c</rank>\n",
                          8, xmlsp, PRTE_VPID_PRINT(src->name.rank), (long) src->app_idx, 12, xmlsp,
                          cores, 12, xmlsp, 8, xmlsp);

            free (cores);
        } else {
            pmix_asprintf(&tmp, "\n%*c<rank id=\"%s\">\n%*c<binding></binding>\n%*c</rank>\n",
                          8, xmlsp, PRTE_VPID_PRINT(src->name.rank), 12, xmlsp, 8, xmlsp);
        }

        /* set the return */
        *output = tmp;
        return;
    }

    if (!PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_DEVEL_MAP)) {
        if (NULL != src->cpuset && NULL != src->node
            && NULL != src->node->topology && NULL != src->node->topology->topo) {
            mycpus = hwloc_bitmap_alloc();
            hwloc_bitmap_list_sscanf(mycpus, src->cpuset);
            str = prte_hwloc_base_cset2str(mycpus, use_hwthread_cpus, physical,
                                           src->node->topology->topo);
            if (NULL == str) {
                str = strdup("UNBOUND");
            }
            hwloc_bitmap_free(mycpus);
            pmix_asprintf(&tmp, "\n%sProcess jobid: %s App: %ld Process rank: %s Bound: %s", pfx2,
                          PRTE_JOBID_PRINT(src->name.nspace), (long) src->app_idx,
                          PRTE_VPID_PRINT(src->name.rank), str);
            free(str);
        } else {
            /* just print a very simple output for users */
            pmix_asprintf(&tmp, "\n%sProcess jobid: %s App: %ld Process rank: %s Bound: N/A", pfx2,
                          PRTE_JOBID_PRINT(src->name.nspace), (long) src->app_idx,
                          PRTE_VPID_PRINT(src->name.rank));
        }

        /* When the job was mapped by device, say which device this proc got.
         * A placement the user cannot see is a placement they will not
         * trust, and --display map is the first thing they will check. */
        devarray = NULL;
        if (prte_get_attribute(&src->attributes, PRTE_PROC_DEVICE_ID,
                               (void **) &devarray, PMIX_DATA_ARRAY)
            && NULL != devarray) {
            pmix_device_t *dv = (pmix_device_t *) devarray->array;
            char *dlist = NULL, *dt;
            size_t dn;
            /* the assignment is always an array, so render every entry -
             * showing only the first would misreport a job using "ndev" */
            for (dn = 0; dn < devarray->size; dn++) {
                const char *nm = (NULL != dv[dn].osname) ? dv[dn].osname
                                                         : dv[dn].uuid;
                if (NULL == nm) {
                    continue;
                }
                if (NULL == dlist) {
                    dlist = strdup(nm);
                } else {
                    pmix_asprintf(&dt, "%s,%s", dlist, nm);
                    free(dlist);
                    dlist = dt;
                }
            }
            if (NULL != dlist) {
                pmix_asprintf(&tmp2, "%s Device: %s", tmp, dlist);
                free(tmp);
                free(dlist);
                tmp = tmp2;
            }
            PMIX_DATA_ARRAY_FREE(devarray);
        }

        /* set the return */
        *output = tmp;
        return;
    }

    pmix_asprintf(&tmp, "\n%sData for proc: %s", pfx2, PRTE_NAME_PRINT(&src->name));

    pmix_asprintf(&tmp3, "%s\n%s        Pid: %ld\tLocal rank: %lu\tNode rank: %lu\tApp rank: %d",
                  tmp, pfx2, (long) src->pid, (unsigned long) src->local_rank,
                  (unsigned long) src->node_rank, src->app_rank);
    free(tmp);
    tmp = tmp3;

    /* the topology has to be reachable to render a cpuset: a proc that was
     * never mapped (or whose node has already been torn down - the node
     * clears the backpointer on the procs it knows about) has no node, and
     * this path had none of the guards its two siblings above carry */
    if (NULL != src->cpuset && NULL != src->node &&
        NULL != src->node->topology && NULL != src->node->topology->topo) {
        mycpus = hwloc_bitmap_alloc();
        hwloc_bitmap_list_sscanf(mycpus, src->cpuset);
        tmp2 = prte_hwloc_base_cset2str(mycpus, use_hwthread_cpus,
                                        physical, src->node->topology->topo);
        hwloc_bitmap_free(mycpus);
        if (NULL == tmp2) {
            tmp2 = strdup("UNBOUND");
        }
    } else {
        tmp2 = strdup("UNBOUND");
    }
    pmix_asprintf(&tmp4,
                  "%s\n%s        State: %s\tApp_context: %ld\n%s\tBinding: %s",
                  tmp, pfx2, prte_proc_state_to_str(src->state), (long) src->app_idx, pfx2, tmp2);
    free(tmp);
    free(tmp2);

    /* set the return */
    *output = tmp4;

    return;
}

/*
 * APP CONTEXT
 */
void prte_app_print(char **output, prte_job_t *jdata, prte_app_context_t *src)
{
    char *tmp, *tmp2, *tmp3;
    int i, count;
    PRTE_HIDE_UNUSED_PARAMS(jdata);

    /* set default result */
    *output = NULL;

    pmix_asprintf(&tmp,
                  "\nData for app_context: index %lu\tapp: %s\n\tNum procs: %lu\tFirstRank: %s",
                  (unsigned long) src->idx, (NULL == src->app) ? "NULL" : src->app,
                  (unsigned long) src->num_procs, PRTE_VPID_PRINT(src->first_rank));

    count = PMIx_Argv_count(src->argv);
    for (i = 0; i < count; i++) {
        pmix_asprintf(&tmp2, "%s\n\tArgv[%d]: %s", tmp, i, src->argv[i]);
        free(tmp);
        tmp = tmp2;
    }

    count = PMIx_Argv_count(src->env);
    for (i = 0; i < count; i++) {
        pmix_asprintf(&tmp2, "%s\n\tEnv[%lu]: %s", tmp, (unsigned long) i, src->env[i]);
        free(tmp);
        tmp = tmp2;
    }

    tmp3 = NULL;
    for (i=0; NULL != src->env && NULL != src->env[i]; i++) {
        if (0 == strncmp(src->env[i], "PMIX_PREFIX", strlen("PMIX_PREFIX"))) {
            tmp3 = src->env[i];
            tmp3 += strlen("PMIX_PREFIX=");
        }
    }
    pmix_asprintf(&tmp2, "%s\n\tWorking dir: %s\n\tPMIxPrefix: %s\n\tUsed on node: %s", tmp,
                  (NULL == src->cwd) ? "NULL" : src->cwd, (NULL == tmp3) ? "NULL" : tmp3,
                  PRTE_FLAG_TEST(src, PRTE_APP_FLAG_USED_ON_NODE) ? "TRUE" : "FALSE");
    free(tmp);
    tmp = tmp2;

    /* set the return */
    *output = tmp;

    return;
}


/* Decide whether to print per-app policy lines instead of a single job-level
 * line. We do so only when the per-app dispatch recorded resolved policies for
 * two or more apps AND those policies are not all identical: that is the case
 * where "per-app policies were given" produced genuinely different placement.
 * A single app, or multiple apps that all resolved to the same map/rank/bind,
 * is effectively a single job-level policy and uses the existing output. */
static bool job_show_per_app_policy(prte_job_t *jdata)
{
    prte_app_context_t *app;
    int i;
    bool have_first = false;
    uint16_t m0 = 0, r0 = 0, b0 = 0;
    uint16_t u16, *u16ptr;

    for (i = 0; i < jdata->apps->size; i++) {
        uint16_t m, r, b;

        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i);
        if (NULL == app) {
            continue;
        }
        u16ptr = &u16;
        if (!prte_get_attribute(&app->attributes, PRTE_APP_RESOLVED_MAPBY,
                                (void **) &u16ptr, PMIX_UINT16)) {
            /* nothing recorded for this app (non-per-app dispatch records
             * nothing) - cannot be a per-app job */
            return false;
        }
        m = u16;
        u16ptr = &u16;
        r = prte_get_attribute(&app->attributes, PRTE_APP_RESOLVED_RANKBY,
                               (void **) &u16ptr, PMIX_UINT16) ? u16 : 0;
        u16ptr = &u16;
        b = prte_get_attribute(&app->attributes, PRTE_APP_RESOLVED_BINDTO,
                               (void **) &u16ptr, PMIX_UINT16) ? u16 : 0;
        /* An app that was mapped by something other than the job's own
         * policy has to be shown, even if all its siblings were mapped the
         * same way: the job-level line would otherwise report the default
         * the job never used. That is what every app saying "--map-by
         * pe-list=..." looks like - the apps agree with each other and
         * disagree with the job. */
        if (m != jdata->map->mapping || r != jdata->map->ranking
            || b != jdata->map->binding) {
            return true;
        }
        if (!have_first) {
            m0 = m;
            r0 = r;
            b0 = b;
            have_first = true;
        } else if (m != m0 || r != r0 || b != b0) {
            return true;
        }
    }
    return false;
}

/* The mapping component that placed this job, for the single-policy display.
 * There is no such field on the map: which component ran is recorded on each
 * app by the rmaps base, because with per-app policies two apps of one job
 * can be placed by two different components and one job-level name could
 * only ever be half the answer. Every app of a single-policy job carries the
 * same name, so the first one that has it speaks for the job. */
static char *job_mapper(prte_job_t *jdata)
{
    prte_app_context_t *app;
    char *mapper;
    int i;

    for (i = 0; i < jdata->apps->size; i++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i);
        if (NULL == app) {
            continue;
        }
        mapper = NULL;
        if (prte_get_attribute(&app->attributes, PRTE_APP_LAST_MAPPER,
                               (void **) &mapper, PMIX_STRING) && NULL != mapper) {
            return mapper;
        }
    }
    return strdup("N/A");
}

/* Build one "App N: Mapping/Ranking/Binding policy" line per app for a job
 * that was mapped with per-app policies, joined by newlines and each prefixed
 * with 'indent'. An app that did not record a resolved policy falls back to
 * the job-level value. The mapping component that placed the app is named
 * too: with each app's own policy deciding which mapper claims it, two apps
 * of one job can be placed by two different components, and the job-level
 * "Last mapper" line can only name one of them. Caller frees the returned
 * string. */
static char *per_app_policy_lines(prte_job_t *jdata, const char *indent)
{
    prte_job_map_t *src = jdata->map;
    prte_app_context_t *app;
    char *block, *tmp, *mapper;
    int i;
    uint16_t u16, *u16ptr;

    block = strdup("");
    for (i = 0; i < jdata->apps->size; i++) {
        prte_mapping_policy_t m;
        prte_ranking_policy_t r;
        prte_binding_policy_t b;

        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i);
        if (NULL == app) {
            continue;
        }
        u16ptr = &u16;
        m = prte_get_attribute(&app->attributes, PRTE_APP_RESOLVED_MAPBY, (void **) &u16ptr, PMIX_UINT16)
                ? (prte_mapping_policy_t) u16 : src->mapping;
        u16ptr = &u16;
        r = prte_get_attribute(&app->attributes, PRTE_APP_RESOLVED_RANKBY, (void **) &u16ptr, PMIX_UINT16)
                ? (prte_ranking_policy_t) u16 : src->ranking;
        u16ptr = &u16;
        b = prte_get_attribute(&app->attributes, PRTE_APP_RESOLVED_BINDTO, (void **) &u16ptr, PMIX_UINT16)
                ? (prte_binding_policy_t) u16 : src->binding;
        mapper = NULL;
        if (!prte_get_attribute(&app->attributes, PRTE_APP_LAST_MAPPER,
                                (void **) &mapper, PMIX_STRING) || NULL == mapper) {
            mapper = strdup("N/A");
        }
        pmix_asprintf(&tmp,
                      "%s%s%sApp %d: Mapper: %s  Mapping policy: %s  Ranking policy: %s  Binding policy: %s",
                      block, ('\0' == block[0]) ? "" : "\n", indent, (int) app->idx, mapper,
                      prte_rmaps_base_print_mapping(m),
                      prte_rmaps_base_print_ranking(r),
                      prte_hwloc_base_print_binding(b));
        free(mapper);
        free(block);
        block = tmp;
    }
    return block;
}

/*
 * JOB_MAP
 */
void prte_map_print(char **output, prte_job_t *jdata)
{
    char *tmp = NULL, *tmp2 = NULL, *tmp3 = NULL, *tmp4 = NULL;
    char *tmp_node = NULL;
    int32_t i;
    prte_node_t *node;
    prte_job_map_t *src = jdata->map;
    uint16_t u16, *u16ptr = &u16;
    char *ppr, *cpus_per_rank, *cpu_type, *cpuset = NULL, *mapper;

    /* set default result */
    *output = NULL;


    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT)) {
        /* creating the output in an XML format */
        pmix_asprintf(&tmp4, "<?xml version=\"1.0\" ?>\n<map>\n");
        tmp = (char*)malloc(1);
        tmp[0] = '\0';

        /* loop through nodes */
        for (i = 0; i < src->nodes->size; i++) {
            if (NULL == (node = (prte_node_t*)pmix_pointer_array_get_item(src->nodes, i))) {
                continue;
            }
            prte_node_print(&tmp_node, jdata, node);
            pmix_asprintf(&tmp3, "%s%s",tmp,tmp_node);
            free(tmp_node);
            tmp_node = NULL;
            free(tmp);
            tmp = tmp3;
        }

        if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DO_NOT_LAUNCH)) {
            pmix_asprintf(&tmp2, "%s<!-- \n"
                "\tWarning: This map has been generated with the DONOTLAUNCH option;\n"
                "\tThe compute node architecture has not been probed, and the displayed\n"
                "\tmap reflects the HEADNODE ARCHITECTURE. On systems with a different\n"
                "\tarchitecture between headnode and compute nodes, the map can be\n"
                "\tdisplayed using prterun's display `map /bin/true`, which will launch\n"
                "\tenough of the DVM to probe the compute node architecture.\n"
                " -->\n", tmp);
            free(tmp);
            tmp = tmp2;
        }

        /* end of the xml "map" tag */
        pmix_asprintf(&tmp2, "%s%s</map>\n", tmp4,tmp);
        *output = tmp2;
        free(tmp);
        free(tmp4);
        return;
    }

    ppr = NULL;
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_PPR, (void **) &ppr, PMIX_STRING) ||
        NULL == ppr) {
        ppr = strdup("N/A");
    }

    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_PES_PER_PROC, (void **) &u16ptr,
                           PMIX_UINT16)) {
        pmix_asprintf(&cpus_per_rank, "%d", (int) u16);
    } else {
        cpus_per_rank = strdup("N/A");
    }

    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_HWT_CPUS)) {
        cpu_type = "HWT";
    } else {
        cpu_type = "CORE";
    }

    cpuset = NULL;
    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_CPUSET, (void **) &cpuset, PMIX_STRING)) {
        if (NULL == prte_hwloc_default_cpu_list) {
            cpuset = strdup("N/A");
        } else {
            cpuset = strdup(prte_hwloc_default_cpu_list);
        }
    } else if (NULL == cpuset) {
        cpuset = strdup("N/A");
    }

    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DISPLAY_DEVEL_MAP)) {
        if (job_show_per_app_policy(jdata)) {
            char *plines = per_app_policy_lines(jdata, "");
            pmix_asprintf(
                &tmp,
                "\n=================================   JOB MAP   =================================\n"
                "Data for JOB %s offset %s Total slots allocated %lu\n"
                "%s\n"
                "Cpu set: %s  PPR: %s  Cpus-per-rank: %s  Cpu Type: %s",
                PRTE_JOBID_PRINT(jdata->nspace), PRTE_VPID_PRINT(jdata->offset),
                (long unsigned) jdata->total_slots_alloc,
                plines, cpuset, ppr, cpus_per_rank, cpu_type);
            free(plines);
        } else {
            mapper = job_mapper(jdata);
            pmix_asprintf(
                &tmp,
                "\n=================================   JOB MAP   =================================\n"
                "Data for JOB %s offset %s Total slots allocated %lu\n"
                "Mapper: %s  Mapping policy: %s  Ranking policy: %s\n"
                "Binding policy: %s  Cpu set: %s  PPR: %s  Cpus-per-rank: %s  Cpu Type: %s",
                PRTE_JOBID_PRINT(jdata->nspace), PRTE_VPID_PRINT(jdata->offset),
                (long unsigned) jdata->total_slots_alloc,
                mapper,
                prte_rmaps_base_print_mapping(src->mapping),
                prte_rmaps_base_print_ranking(src->ranking),
                prte_hwloc_base_print_binding(src->binding), cpuset, ppr, cpus_per_rank, cpu_type);
            free(mapper);
        }

        if (PMIX_RANK_INVALID == src->daemon_vpid_start) {
            pmix_asprintf(
                &tmp2, "%s\nNum new daemons: %ld\tNew daemon starting vpid INVALID\nNum nodes: %ld",
                tmp, (long) src->num_new_daemons, (long) src->num_nodes);
        } else {
            pmix_asprintf(&tmp2,
                          "%s\nNum new daemons: %ld\tNew daemon starting vpid %ld\nNum nodes: %ld",
                          tmp, (long) src->num_new_daemons, (long) src->daemon_vpid_start,
                          (long) src->num_nodes);
        }
        free(tmp);
        tmp = tmp2;
    } else if (job_show_per_app_policy(jdata)) {
        /* per-app (MPMD) job: show a policy line for each app */
        char *plines = per_app_policy_lines(jdata, "    ");
        pmix_asprintf(&tmp,
                      "\n========================   JOB MAP   ========================\n"
                      "Data for JOB %s offset %s Total slots allocated %lu\n"
                      "%s\n"
                      "    Cpu set: %s  PPR: %s  Cpus-per-rank: %s  Cpu Type: %s\n",
                      PRTE_JOBID_PRINT(jdata->nspace), PRTE_VPID_PRINT(jdata->offset),
                      (long unsigned) jdata->total_slots_alloc, plines,
                      cpuset, ppr, cpus_per_rank, cpu_type);
        free(plines);
    } else {
        /* this is being printed for a user, so let's make it easier to see */
        pmix_asprintf(&tmp,
                      "\n========================   JOB MAP   ========================\n"
                      "Data for JOB %s offset %s Total slots allocated %lu\n"
                      "    Mapping policy: %s  Ranking policy: %s Binding policy: %s\n"
                      "    Cpu set: %s  PPR: %s  Cpus-per-rank: %s  Cpu Type: %s\n",
                      PRTE_JOBID_PRINT(jdata->nspace), PRTE_VPID_PRINT(jdata->offset),
                      (long unsigned) jdata->total_slots_alloc,
                      prte_rmaps_base_print_mapping(src->mapping),
                      prte_rmaps_base_print_ranking(src->ranking),
                      prte_hwloc_base_print_binding(src->binding), cpuset, ppr, cpus_per_rank,
                      cpu_type);
    }
    free(ppr);
    free(cpus_per_rank);
    free(cpuset);

    for (i = 0; i < src->nodes->size; i++) {
        if (NULL == (node = (prte_node_t *) pmix_pointer_array_get_item(src->nodes, i))) {
            continue;
        }
        prte_node_print(&tmp2, jdata, node);
        pmix_asprintf(&tmp3, "%s\n%s", tmp, tmp2);
        free(tmp);
        free(tmp2);
        tmp = tmp3;
    }

    /* put some warning out for the donotlaunch case */
    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DO_NOT_LAUNCH)) {
        pmix_asprintf(&tmp2, "%s\n\nWarning: This map has been generated with the DONOTLAUNCH option;\n"
                             "\tThe compute node architecture has not been probed, and the displayed\n"
                             "\tmap reflects the HEADNODE ARCHITECTURE. On systems with a different\n"
                             "\tarchitecture between headnode and compute nodes, the map can be\n"
                             "\tdisplayed using `prte --display map /bin/true`, which will launch\n"
                             "\tenough of the DVM to probe the compute node architecture.", tmp);
        free(tmp);
        tmp = tmp2;
    }

    /* let's make it easier to see */
    pmix_asprintf(&tmp2, "%s\n\n=============================================================\n",
                  tmp);
    free(tmp);
    tmp = tmp2;

    /* set the return */
    *output = tmp;

    return;
}

void prte_setop_print(char **output, prte_setop_t *setop)
{
    char **argv = NULL;
    char *tmp;

    pmix_asprintf(&tmp, "\nSETOP: %s", setop->alloc_id);
    PMIx_Argv_append_nosize(&argv, tmp);
    free(tmp);

    pmix_asprintf(&tmp, "   op = : %d", setop->op);
    PMIx_Argv_append_nosize(&argv, tmp);
    free(tmp);

    if(0 < setop->n_input_names){
        pmix_asprintf(&tmp, "   input[0] = : %s", setop->input_names[0]);
        PMIx_Argv_append_nosize(&argv, tmp);
        free(tmp);
    }

    *output = PMIx_Argv_join(argv, '\n');
    return;
       
}

PRTE_EXPORT void prte_pset_print(char **output, prte_pset_t *pset){
    char **argv = NULL;
    char *tmp;
    size_t n;

    pmix_asprintf(&tmp, "\nPSET: %s", pset->name);
    PMIx_Argv_append_nosize(&argv, tmp);
    free(tmp);

    pmix_asprintf(&tmp, "   range = : %s", pset->range_specifier);
    PMIx_Argv_append_nosize(&argv, tmp);
    free(tmp);

    pmix_asprintf(&tmp, "   size = : %ld", pset->num_members);
    PMIx_Argv_append_nosize(&argv, tmp);
    free(tmp);

    for(n = 0; n < pset->num_members; n++){
        pmix_asprintf(&tmp, "       member[%ld] = : %s", n, PRTE_NAME_PRINT(&pset->members[n]));
        PMIx_Argv_append_nosize(&argv, tmp);
        free(tmp);
    }

    *output = PMIx_Argv_join(argv, '\n');
    return;    
}
