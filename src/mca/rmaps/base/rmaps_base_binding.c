/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2021 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2017 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2018      Inria.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"

#include <sys/types.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif /* HAVE_UNISTD_H */
#include <string.h>

#include "src/hwloc/hwloc-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/mca.h"
#include "src/threads/pmix_tsd.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/runtime/prte_globals.h"
#include "src/util/dash_host/dash_host.h"
#include "src/util/hostfile/hostfile.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "types.h"

#include "src/mca/rmaps/base/base.h"
#include "src/mca/rmaps/base/rmaps_private.h"

/* Record the cpuset a proc bound to "obj" is to get: every cpu of the
 * object, less any cpu this job is not permitted to use.
 *
 * Binding to an object means binding to the whole object - but "the whole
 * object" has to be read within the cpu-set the user restricted the job to.
 * This used to hand back obj->cpuset raw, so a DVM cpu-set was honored by
 * --bind-to core (where the object is inside the set anyway) and silently
 * ignored by --bind-to package or numa: the rank came back owning every core
 * of the object. The documented intent is the opposite - see the cpu_list
 * comment in src/hwloc/hwloc.c.
 *
 * The constraint is taken from node->jobcache, the node's availability as
 * this job first found it, because that is where a DVM-wide cpu-set has
 * already been applied and - unlike node->available - it does not shrink as
 * procs are placed. Every proc bound to the same object therefore gets the
 * same answer. A per-job --cpu-set does not narrow node->available at all,
 * so it is applied separately from options->job_cpuset.
 *
 * With no cpu-set in force the intersection is a no-op: jobcache is then the
 * node's entire allowed set.
 */
static void set_proc_cpuset(prte_proc_t *proc, prte_node_t *node,
                            hwloc_obj_t obj, prte_rmaps_options_t *options)
{
    hwloc_bitmap_and(prte_rmaps_base.baseset, obj->cpuset, node->jobcache);
    if (NULL != options->cpuset) {
        hwloc_bitmap_and(prte_rmaps_base.baseset, prte_rmaps_base.baseset,
                         options->job_cpuset);
    }
    if (hwloc_bitmap_iszero(prte_rmaps_base.baseset)) {
        /* Should be unreachable - this object was chosen precisely because it
         * had free cpus in this intersection, and prte_rmaps_base_map_job()
         * populates jobcache for every node before anything is placed. Bind
         * to the object rather than to nothing should a caller ever bind
         * without going through it. */
        hwloc_bitmap_copy(prte_rmaps_base.baseset, obj->cpuset);
    }
    hwloc_bitmap_list_asprintf(&proc->cpuset, prte_rmaps_base.baseset);
}

/* A proc placed against devices takes its cpus from where the devices
 * are, not from the whole object it was placed against.
 *
 * With one device per proc the two are the same.  With several ("ndev") the
 * object is their common ancestor, and that decides how coarse a binding
 * may be - binding to the package holding two GPUs is legitimate.  But a
 * FINER binding has to be picked from inside the devices' own localities:
 * picked from the ancestor it was simply its first core or NUMA domain, so
 * a proc given the GPUs on NUMA domains 1 and 2 was bound to domain 0,
 * local to neither of them. */
static void narrow_to_devices(prte_rmaps_options_t *options)
{
    if (NULL == options->devcpus) {
        return;
    }
    if (PRTE_MAPPING_BYDEVICE != options->map &&
        HWLOC_OBJ_OS_DEVICE != options->maptype) {
        return;
    }
    hwloc_bitmap_and(prte_rmaps_base.baseset, prte_rmaps_base.baseset, options->devcpus);
}

void prte_rmaps_base_take_cpus(prte_proc_t *proc, prte_node_t *node, hwloc_const_cpuset_t cpus)
{
    hwloc_cpuset_t got = NULL;

    free(proc->cpus_taken);
    proc->cpus_taken = NULL;
    if (!hwloc_bitmap_isincluded(cpus, node->available)) {
        /* some are in use already, and are not this proc's to give back */
        got = hwloc_bitmap_alloc();
        hwloc_bitmap_and(got, cpus, node->available);
        hwloc_bitmap_list_asprintf(&proc->cpus_taken, got);
        hwloc_bitmap_free(got);
    }
    hwloc_bitmap_andnot(node->available, node->available, cpus);
}

/* The proc shares cpus that are all in use, and took none */
static void took_no_cpus(prte_proc_t *proc)
{
    free(proc->cpus_taken);
    proc->cpus_taken = strdup("");
}

static int bind_generic(prte_job_t *jdata, prte_proc_t *proc,
                        prte_node_t *node, hwloc_obj_t obj,
                        prte_rmaps_options_t *options)
{
    hwloc_obj_t trg_obj = NULL, tmp_obj = NULL;
    unsigned ncpus;
    hwloc_obj_type_t type;
    hwloc_obj_t target;
    hwloc_cpuset_t tgtcpus, tmpcpus;
    int nobjs, n;
    prte_hwloc_obj_data_t *objcnt;
    prte_binding_policy_t policy = PRTE_RMAPS_BIND_WORD(jdata, options);
    prte_proc_t *pptr = NULL;
    unsigned *count = NULL;

    pmix_output_verbose(5, prte_rmaps_base_framework.framework_output,
                        "mca:rmaps: bind %s to %s with policy %s",
                        PRTE_NAME_PRINT(&proc->name),
                        hwloc_obj_type_string(options->maptype),
                        prte_hwloc_base_print_binding(policy));
    /* initialize */
    if (NULL == obj) {
        target = hwloc_get_root_obj(node->topology->topo);
    } else {
        target = obj;
    }
    if (NULL == options->target) {
        return PRTE_ERROR;
    }
    tgtcpus = target->cpuset;
    hwloc_bitmap_and(prte_rmaps_base.baseset, options->target, tgtcpus);
    narrow_to_devices(options);

    nobjs = prte_hwloc_base_get_nbobjs_by_type(node->topology->topo, options->hwb);

    // check for target object existence
    if (0 == nobjs) {
        // if this is not a default binding policy, then error out
        if (PRTE_BINDING_POLICY_IS_SET(policy)) {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "rmaps:binding-target-not-found",
                               true, prte_hwloc_base_print_binding(policy), node->name);
            return PRTE_ERR_SILENT;
        }
        // fallback to not binding
        return PRTE_SUCCESS;
    }

    for (n=0; n < nobjs; n++) {
        tmp_obj = prte_hwloc_base_get_obj_by_type(node->topology->topo, options->hwb, n);
        // if a limit on the number of procs/object has been set,
        // then check it here
        if (NULL == tmp_obj->userdata) {
            objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
            tmp_obj->userdata = (void*)objcnt;
        } else {
            objcnt = (prte_hwloc_obj_data_t*)tmp_obj->userdata;
        }
        if (0 < options->limit) {
            count = prte_hwloc_base_node_count(objcnt, node->index);
            if (NULL == count) {
                PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                return PRTE_ERR_OUT_OF_RESOURCE;
            }
            if (options->limit <= *count) {
                // skip this object
                continue;
            }
        }
        tmpcpus = tmp_obj->cpuset;
        hwloc_bitmap_and(prte_rmaps_base.available, node->available, tmpcpus);
        hwloc_bitmap_and(prte_rmaps_base.available, prte_rmaps_base.available, prte_rmaps_base.baseset);

        if (options->use_hwthreads || HWLOC_OBJ_PU == options->hwb) {
            /* count available hwthreads when treating them as cpus, or when
             * the binding target itself is a hwthread - a single PU is finer
             * than a core, so counting whole cores "inside" it would yield
             * zero on an SMT topology and wrongly reject every PU
             */
            ncpus = hwloc_bitmap_weight(prte_rmaps_base.available);
        } else {
            /* if we are treating cores as cpus, then we really
             * want to know how many cores are in this object.
             * hwloc sets a bit for each "pu", so we can't just
             * count bits in this case as there may be more than
             * one hwthread/core. Instead, find the number of cores
             * under the object
             */
            ncpus = hwloc_get_nbobjs_inside_cpuset_by_type(node->topology->topo,
                                                           prte_rmaps_base.available,
                                                           HWLOC_OBJ_CORE);
        }
        if (0 < ncpus) {
            trg_obj = tmp_obj;
            if (0 < options->limit) {
                objcnt->nprocs++;
                ++*count;
            }
            break;
        }
    }
    if (NULL == trg_obj) {
        /* None of the candidate objects has a free CPU. If overload binding
         * is permitted, this is not an error: the node is oversubscribed -
         * typically because another still-running job (e.g., the parent of a
         * PMIx_Spawn) already consumed the CPUs - and the caller has
         * explicitly accepted binding more procs to a CPU than there are
         * CPUs. Pick a target object by round-robin (the one carrying the
         * fewest procs from this pass) and bind to it anyway. We deliberately
         * do not consume node->available here: those CPUs remain accounted to
         * whatever job holds them, so a later job that does not allow overload
         * still sees the node as full and is not bound on top of them. */
        if (options->overload) {
            unsigned least = 0;
            for (n = 0; n < nobjs; n++) {
                tmp_obj = prte_hwloc_base_get_obj_by_type(node->topology->topo,
                                                          options->hwb, n);
                if (NULL == tmp_obj) {
                    continue;
                }
                if (NULL == tmp_obj->userdata) {
                    objcnt = PMIX_NEW(prte_hwloc_obj_data_t);
                    tmp_obj->userdata = (void *) objcnt;
                } else {
                    objcnt = (prte_hwloc_obj_data_t *) tmp_obj->userdata;
                }
                if (NULL == trg_obj || objcnt->nprocs < least) {
                    least = objcnt->nprocs;
                    trg_obj = tmp_obj;
                }
            }
            if (NULL == trg_obj) {
                PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                return PRTE_ERR_SILENT;
            }
            objcnt = (prte_hwloc_obj_data_t *) trg_obj->userdata;
            objcnt->nprocs++;
            set_proc_cpuset(proc, node, trg_obj, options);
            took_no_cpus(proc);
            pmix_output_verbose(5, prte_rmaps_base_framework.framework_output,
                                "%s BOUND PROC %s[%s] TO %s (overloaded)",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                PRTE_NAME_PRINT(&proc->name), node->name,
                                (NULL == proc->cpuset) ? "NULL" : proc->cpuset);
            return PRTE_SUCCESS;
        }
        /* there aren't any appropriate targets under this object */
        if (PRTE_BINDING_REQUIRED(policy)) {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "rmaps:no-available-cpus", true,
                               node->name);
            return PRTE_ERR_SILENT;
        } else {
            return PRTE_SUCCESS;
        }
    }

    if (NULL == trg_obj->cpuset) {
        return PRTE_ERROR;
    }
    set_proc_cpuset(proc, node, trg_obj, options);
    if (4 < pmix_output_get_verbosity(prte_rmaps_base_framework.framework_output)) {
        char *tmp1;
        bool physical;
        physical = PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_REPORT_PHYSICAL_CPUS);
        tmp1 = prte_hwloc_base_cset2str(trg_obj->cpuset, options->use_hwthreads,
                                        physical, node->topology->topo);
        pmix_output(prte_rmaps_base_framework.framework_output, "%s BOUND PROC %s[%s] TO %s",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(&proc->name),
                    node->name, tmp1);
        free(tmp1);
    }

    /* mark the assigned cpus as having been consumed. If we are binding to
     * an object that has multiple CPUs, then we only mark one here to indicate
     * that a process was bound to that object. This provides an accounting
     * mechanism that lets us know when we become overloaded - i.e., more procs
     * are bound to the object than there are CPUs. We must also mark the bits
     * in the options->target cpuset so that the next proc we assign doesn't
     * attempt to take the same location. */
    if (options->use_hwthreads) {
        type = HWLOC_OBJ_PU;
    } else {
        type = HWLOC_OBJ_CORE;
    }
    tmp_obj = hwloc_get_obj_inside_cpuset_by_type(node->topology->topo,
                                                  prte_rmaps_base.available,
                                                  type, 0);
    if (NULL == tmp_obj && HWLOC_OBJ_CORE == type) {
        /* the binding target is finer than a core (e.g. --bind-to hwthread
         * while treating cores as cpus): the consumed core is not *inside*
         * the target's cpuset, it *covers* it. Consume the containing core so
         * the whole core is accounted for - one process per core. */
        tmp_obj = hwloc_get_obj_covering_cpuset(node->topology->topo,
                                                prte_rmaps_base.available);
        while (NULL != tmp_obj && HWLOC_OBJ_CORE != tmp_obj->type) {
            tmp_obj = tmp_obj->parent;
        }
    }
    if (NULL == tmp_obj) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        if (PRTE_BINDING_REQUIRED(policy)) {
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "rmaps:no-available-cpus", true,
                               node->name);
            return PRTE_ERR_SILENT;
        } else {
            return PRTE_SUCCESS;
        }
    }

    hwloc_bitmap_andnot(node->available, node->available, tmp_obj->cpuset);
    if (hwloc_bitmap_iszero(node->available) && options->overload) {
        /* reset the availability - which gives back what this job's procs
         * took on the node, so none of them has any left to give back */
        hwloc_bitmap_copy(node->available, node->jobcache);
        for (n = 0; n < node->procs->size; n++) {
            pptr = (prte_proc_t *) pmix_pointer_array_get_item(node->procs, n);
            if (NULL != pptr && NULL != pptr->cpuset &&
                PMIX_CHECK_NSPACE(pptr->name.nspace, jdata->nspace)) {
                took_no_cpus(pptr);
            }
        }
        took_no_cpus(proc);
    }
    return PRTE_SUCCESS;
}

static int bind_to_cpuset(prte_job_t *jdata,
                          prte_proc_t *proc,
                          prte_node_t *node,
                          prte_rmaps_options_t *options)
{
    /* bind each process to prte_hwloc_base_cpu_list */
    unsigned idx;
    hwloc_bitmap_t tset;
    hwloc_obj_t obj, root, pkg;
    char **cpus;
    hwloc_obj_type_t type;
    unsigned n, npkgs;
    int rc;
    bool included;

    pmix_output_verbose(5, prte_rmaps_base_framework.framework_output,
                        "mca:rmaps: bind job %s to cpus %s %s",
                        PRTE_JOBID_PRINT(jdata->nspace),
                        (NULL == options->cpuset) ? "(all assigned)" : options->cpuset,
                        options->ordered ? "ordered" : "not-ordered");

    /* Every entry in the list has a proc already.  That is the end of an
     * ordered list, and of a list that may not be overloaded - but an
     * unordered list binds each proc to the whole set, and when overloading
     * is allowed the next proc simply shares it.  Failing here refused
     * "pe-list=0,1 --bind-to core:overload-allowed -n 3" with nothing but an
     * error log. */
    if (NULL == options->cpuset && (options->ordered || !options->overload)) {
        /* not enough cpus were specified */
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    cpus = (NULL == options->cpuset) ? NULL : PMIx_Argv_split(options->cpuset, ',');
    /* take the first one */
    idx = (NULL == cpus) ? 0 : strtoul(cpus[0], NULL, 10);
    if (options->use_hwthreads) {
        type = HWLOC_OBJ_PU;
    } else {
        type = HWLOC_OBJ_CORE;
    }

    /* the CPU numbers would have been given to us based on the total
     * available CPUs on the machine. Thus, we cannot use the node->available
     * CPU set as we are removing CPUs for accounting purposes there.
     * Instead, refer back to the root-level information */
    root = hwloc_get_root_obj(node->topology->topo);

    if (options->ordered) {
        /* assign each proc to the next available
         * cpu in the list. Since we are assigning
         * procs as they are mapped, this ensures they
         * will be assigned in order */
        tset = root->cpuset;
        obj = hwloc_get_obj_inside_cpuset_by_type(node->topology->topo, tset, type, idx);
        if (NULL == obj) {
            PMIx_Argv_free(cpus);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        tset = obj->cpuset;
    } else {
        /* bind the proc to all assigned cpus - the ones still free, or, once
         * every one of them is taken and overloading is allowed, the whole
         * list again.  Binding to what is still free alone handed the proc
         * after that an EMPTY cpuset. */
        tset = options->target;
        if (options->overload
            && (NULL == tset || hwloc_bitmap_iszero(tset))
            && NULL != options->job_cpuset) {
            tset = options->job_cpuset;
        }
    }
    /* sanity check - are all the target cpus in a single
     * package, or do they span packages?
     */
    npkgs = prte_hwloc_base_get_nbobjs_by_type(node->topology->topo, HWLOC_OBJ_PACKAGE);
    included = false;
    for (n=0; n < npkgs; n++) {
        pkg = prte_hwloc_base_get_obj_by_type(node->topology->topo, HWLOC_OBJ_PACKAGE, n);
        rc = hwloc_bitmap_isincluded(tset, pkg->cpuset);
        if (1 == rc) {
            included = true;
            break;
        }
    }
    if (!included) {
        prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "span-packages-cpuset", true,
                           prte_rmaps_base_print_mapping(jdata->map->mapping),
                           prte_hwloc_base_print_binding(jdata->map->binding),
                           options->cpuset);
        PMIx_Argv_free(cpus);
        return PRTE_ERR_SILENT;
    }
    /* bind to the specified cpuset */
    hwloc_bitmap_list_asprintf(&proc->cpuset, tset);

    if (NULL == cpus) {
        /* an overloading proc on a list already fully assigned - there is
         * no entry left to consume and no cpu left to mark */
        took_no_cpus(proc);
        return PRTE_SUCCESS;
    }

    /* remove one of the CPUs from the cpuset to indicate that
     * we assigned a proc to this range */
    free(options->cpuset);
    if (NULL == cpus[1]) {
        options->cpuset = NULL;
    } else {
        options->cpuset = PMIx_Argv_join(&cpus[1], ',');
    }
    PMIx_Argv_free(cpus);

    /* mark that we used ONE of these cpus - we do this each time we
     * the cpuset is assigned to a proc. When all the cpus in the
     * set have been removed, we know that the set will be overloaded
     * if any more procs are assigned to it. */
    tset = root->cpuset;
    obj = hwloc_get_obj_inside_cpuset_by_type(node->topology->topo, tset, type, idx);
    if (NULL != obj) {
        hwloc_bitmap_andnot(node->available, node->available, obj->cpuset);
    }
    return PRTE_SUCCESS;
}

static int bind_multiple(prte_job_t *jdata, prte_proc_t *proc,
                         prte_node_t *node, hwloc_obj_t obj,
                         prte_rmaps_options_t *options)
{
    hwloc_obj_type_t type;
    hwloc_cpuset_t result, tgtcpus;
    hwloc_obj_t target, tmp_obj, pkg;
    unsigned n, npkgs, ncpus;
    bool moveon = false;
    PRTE_HIDE_UNUSED_PARAMS(jdata);

    pmix_output_verbose(5, prte_rmaps_base_framework.framework_output,
                        "mca:rmaps: bind proc %s to %d cpus",
                        PRTE_NAME_PRINT(&proc->name),
                        options->cpus_per_rank);

    /* the caller's per-node scratch cpuset is what we carve the envelope
     * out of - bind_generic makes the same check */
    if (NULL == options->target) {
        return PRTE_ERROR;
    }
    /* initialize */
    result = hwloc_bitmap_alloc();
    hwloc_bitmap_zero(result);
    if (NULL == obj) {
        target = hwloc_get_root_obj(node->topology->topo);
    } else {
        target = obj;
    }
    tgtcpus = target->cpuset;
    hwloc_bitmap_and(prte_rmaps_base.baseset, options->target, tgtcpus);
    narrow_to_devices(options);
    if (options->use_hwthreads) {
        type = HWLOC_OBJ_PU;
    } else {
        type = HWLOC_OBJ_CORE;
    }
    if (NULL == obj) {
        /* we do not want the cpu envelope to split across
         * packages, so we need to ensure we set the
         * available processors to cover whichever package
         * has enough CPUs to fill the request */
        npkgs = prte_hwloc_base_get_nbobjs_by_type(node->topology->topo, HWLOC_OBJ_PACKAGE);
        for (n=0; n < npkgs; n++) {
            pkg = prte_hwloc_base_get_obj_by_type(node->topology->topo, HWLOC_OBJ_PACKAGE, n);
            hwloc_bitmap_and(prte_rmaps_base.available, prte_rmaps_base.baseset, pkg->cpuset);
            hwloc_bitmap_and(prte_rmaps_base.available, prte_rmaps_base.available, node->available);
            ncpus = hwloc_get_nbobjs_inside_cpuset_by_type(node->topology->topo, prte_rmaps_base.available, type);
            if (ncpus >= options->cpus_per_rank) {
                /* this is a good spot */
                moveon = true;
                break;
            }
        }
        if (!moveon) {
            /* if we get here, then there are no packages that can completely
             * cover the request - so return an error */
            hwloc_bitmap_free(result);
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "span-packages-multiple", true,
                               prte_rmaps_base_print_mapping(jdata->map->mapping),
                               prte_hwloc_base_print_binding(jdata->map->binding),
                               options->cpus_per_rank,
                               node->name);
            return PRTE_ERR_SILENT;
        }
    } else {
        hwloc_bitmap_and(prte_rmaps_base.available, prte_rmaps_base.baseset, node->available);
    }
    /* we bind-to-cpu for the number of cpus that was specified,
     * restricting ourselves to the available cpus in the object */
    for (n=0; n < options->cpus_per_rank; n++) {
        tmp_obj = hwloc_get_obj_inside_cpuset_by_type(node->topology->topo, prte_rmaps_base.available, type, n);
        if (NULL != tmp_obj) {
            hwloc_bitmap_or(result, result, tmp_obj->cpuset);
            hwloc_bitmap_andnot(node->available, node->available, tmp_obj->cpuset);
            hwloc_bitmap_andnot(options->target, options->target, tmp_obj->cpuset);
        }
    }
    hwloc_bitmap_list_asprintf(&proc->cpuset, result);
    hwloc_bitmap_free(result);
    if (NULL == proc->cpuset || 0 == strlen(proc->cpuset)) {
        prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "not-enough-cpus", true,
                           options->pprn, hwloc_obj_type_string(options->maptype),
                           options->cpus_per_rank);
        return PRTE_ERR_SILENT;
    }
    return PRTE_SUCCESS;
}

int prte_rmaps_base_bind_proc(prte_job_t *jdata,
                              prte_proc_t *proc,
                              prte_node_t *node,
                              hwloc_obj_t obj,
                              prte_rmaps_options_t *options)
{
    int rc;

    pmix_output_verbose(5, prte_rmaps_base_framework.framework_output,
                        "mca:rmaps: compute bindings for job %s with policy %s[%x]",
                        PRTE_JOBID_PRINT(jdata->nspace),
                        prte_hwloc_base_print_binding(jdata->map->binding), jdata->map->binding);

    if (PRTE_MAPPING_BYUSER == options->map) {
        /* user specified binding by rankfile or it was computed
         * by the likwid mapper - nothing for us to do */
        return PRTE_SUCCESS;
    }

    if (PRTE_BIND_TO_NONE == options->bind) {
        rc = PRTE_SUCCESS;
        if (NULL != options->cpuset &&
            !(PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL))) {
            /* "soft" cgroup was given but no other
             * binding directive was provided, so bind
             * to those specific cpus */
            if (PRTE_SUCCESS != (rc = bind_to_cpuset(jdata, proc, node, options))) {
                PRTE_ERROR_LOG(rc);
            }
        }
        return rc;
    }

    /* some systems do not report cores, and so we can get a situation where our
     * default binding policy will fail for no necessary reason. So if we are
     * computing a binding due to our default policy, and no cores are found
     * on this node, just silently skip it - we will not bind
     */
    if (!PRTE_BINDING_POLICY_IS_SET(PRTE_RMAPS_BIND_WORD(jdata, options)) &&
        HWLOC_TYPE_DEPTH_UNKNOWN == hwloc_get_type_depth(node->topology->topo, HWLOC_OBJ_CORE)) {
        pmix_output_verbose(5, prte_rmaps_base_framework.framework_output,
                            "Unable to bind-to core by default on node %s as no cores detected",
                            node->name);
        return PRTE_SUCCESS;
    }

    if (PRTE_MAPPING_PELIST == options->map) {
        rc = bind_to_cpuset(jdata, proc, node, options);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
        }
        return rc;
    }

    if (1 < options->cpus_per_rank) {
        rc = bind_multiple(jdata, proc, node, obj, options);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
        }
        return rc;
    }

    rc = bind_generic(jdata, proc, node, obj, options);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
    }

    return rc;
}
