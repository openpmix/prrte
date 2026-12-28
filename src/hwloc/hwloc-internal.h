/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Los Alamos National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Advanced Micro Devices, Inc. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 */

#ifndef PRTE_MCA_HWLOC_H
#define PRTE_MCA_HWLOC_H

#include "prte_config.h"

#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif
#include <stdarg.h>
#include <stdint.h>
#include <hwloc.h>

#include "src/class/pmix_list.h"

BEGIN_C_DECLS

/**
 * Struct used to cache topology-level data used
 * for repeated lookup - the struct is attached
 * to the userdata of the root object of the
 * topology
 */
typedef struct {
    pmix_object_t super;
    bool computed;
    unsigned numa_cutoff;
} prte_hwloc_topo_data_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_hwloc_topo_data_t);

/**
 * Struct used to cache object-level data used
 * when computing process placement - the struct
 * is attached to the userdata of each object
 * in the topology upon first use of that object
 * in a placement computation
 */
typedef struct {
    pmix_object_t super;
    unsigned nprocs;
    /* procs bound here on each node, by the node's index in the pool: nodes
     * that are alike share one topology, and so share this object */
    unsigned *bynode;
    int nnodes;
} prte_hwloc_obj_data_t;
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_hwloc_obj_data_t);

/* define binding policies */
typedef uint16_t prte_binding_policy_t;
#define PRTE_BINDING_POLICY PRTE_UINT16

/* binding directives - these all live in the 0xff00 half of the
 * policy word, which is what lets PRTE_SET_BINDING_POLICY replace
 * the policy while preserving the qualifiers */
#define PRTE_BIND_IF_SUPPORTED   0x1000
#define PRTE_BIND_ALLOW_OVERLOAD 0x2000
#define PRTE_BIND_GIVEN          0x4000
// overload policy was given
#define PRTE_BIND_OVERLOAD_GIVEN 0x0100
#define PRTE_BIND_CPU_ONLY       0x0200

/* binding policies - any changes in these
 * values must be reflected in prte/mca/rmaps/rmaps.h
 */
#define PRTE_BIND_TO_NONE            1
#define PRTE_BIND_TO_PACKAGE         2
#define PRTE_BIND_TO_NUMA            3
#define PRTE_BIND_TO_L3CACHE         4
#define PRTE_BIND_TO_L2CACHE         5
#define PRTE_BIND_TO_L1CACHE         6
#define PRTE_BIND_TO_CORE            7
#define PRTE_BIND_TO_HWTHREAD        8
#define PRTE_GET_BINDING_POLICY(pol) ((pol) &0x00ff)
#define PRTE_SET_BINDING_POLICY(target, pol) \
    (target) = (pol) | (((target) & 0xff00) | PRTE_BIND_GIVEN)
#define PRTE_SET_DEFAULT_BINDING_POLICY(target, pol)                           \
    do {                                                                       \
        if (!PRTE_BINDING_POLICY_IS_SET((target))) {                           \
            (target) = (pol) | (((target) & 0xff00) | PRTE_BIND_IF_SUPPORTED); \
        }                                                                      \
    } while (0);

/* check if policy is set */
#define PRTE_BINDING_POLICY_IS_SET(pol) ((pol) &0x4000)
/* macro to detect if binding was qualified */
#define PRTE_BINDING_REQUIRED(n) (!(PRTE_BIND_IF_SUPPORTED & (n)))
/* macro to detect if binding is forced */
#define PRTE_BIND_OVERLOAD_ALLOWED(n)  (PRTE_BIND_ALLOW_OVERLOAD & (n))
#define PRTE_BIND_OVERLOAD_SET(n) (PRTE_BIND_OVERLOAD_GIVEN & (n))

/* some global values */
PRTE_EXPORT extern hwloc_topology_t prte_hwloc_topology;
PRTE_EXPORT extern prte_binding_policy_t prte_hwloc_default_binding_policy;
PRTE_EXPORT extern char *prte_hwloc_default_cpu_list;
PRTE_EXPORT extern bool prte_hwloc_default_use_hwthread_cpus;

/**
 * Debugging output stream
 */
PRTE_EXPORT extern int prte_hwloc_base_output;
PRTE_EXPORT extern bool prte_hwloc_base_inited;

/* Ring of per-thread scratch buffers behind prte_hwloc_base_print_binding().
 * The ring is what makes two calls in one pmix_output() argument list safe -
 * every call must therefore consume a fresh slot. */
#define PRTE_HWLOC_PRINT_MAX_SIZE 50
#define PRTE_HWLOC_PRINT_NUM_BUFS 16
typedef struct {
    char *buffers[PRTE_HWLOC_PRINT_NUM_BUFS];
    int cntr;
} prte_hwloc_print_buffers_t;
prte_hwloc_print_buffers_t *prte_hwloc_get_print_buffer(void);
extern char *prte_hwloc_print_null;

PRTE_EXPORT extern char *prte_hwloc_base_topo_file;

PRTE_EXPORT int prte_hwloc_base_set_default_binding(void *jdata,
                                                    void *options);
PRTE_EXPORT int prte_hwloc_base_set_binding_policy(void *jdata, char *spec);

/**
 * Enum for what memory allocation policy we want for user allocations.
 * MAP = memory allocation policy.
 */
typedef enum { PRTE_HWLOC_BASE_MAP_NONE, PRTE_HWLOC_BASE_MAP_LOCAL_ONLY } prte_hwloc_base_map_t;

/**
 * Global reflecting the MAP (set by MCA param).
 */
PRTE_EXPORT extern prte_hwloc_base_map_t prte_hwloc_base_map;

/**
 * Enum for what to do if the hwloc framework tries to bind memory
 * and fails.  BFA = bind failure action.
 */
typedef enum {
    PRTE_HWLOC_BASE_MBFA_SILENT,
    PRTE_HWLOC_BASE_MBFA_WARN,
    PRTE_HWLOC_BASE_MBFA_ERROR
} prte_hwloc_base_mbfa_t;

/**
 * Global reflecting the BFA (set by MCA param).
 */
PRTE_EXPORT extern prte_hwloc_base_mbfa_t prte_hwloc_base_mbfa;

/**
 * Enum for which hwloc memory attribute selects the NUMA node(s) that a
 * launched process is bound to. The values map onto the hwloc_memattr_id_t
 * HWLOC_MEMATTR_ID_*; DISABLED (zero) means no attribute-based binding.
 */
typedef enum {
    PRTE_HWLOC_BASE_MEMATTR_DISABLED,
    PRTE_HWLOC_BASE_MEMATTR_CAPACITY,
    PRTE_HWLOC_BASE_MEMATTR_LOCALITY,
    PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH,
    PRTE_HWLOC_BASE_MEMATTR_LATENCY,
    PRTE_HWLOC_BASE_MEMATTR_MAX
} prte_hwloc_base_memattr_t;

/**
 * Global reflecting the memory attribute (set by MCA param).
 */
PRTE_EXPORT extern prte_hwloc_base_memattr_t prte_hwloc_base_memattr;

/**
 * Parse a memory-binding directive: the --membind command-line option and
 * the hwloc_default_membind MCA parameter share this one grammar, so the
 * two spellings of a request cannot be answered differently:
 *
 *     none | capacity | locality | bandwidth | latency
 *
 * These are PRRTE's own directives, and this is where they are translated
 * into the hwloc memory attribute that implements each one: should
 * something other than hwloc ever implement them, the directives stay and
 * only the translation changes. The word is matched against
 * prte_cli_membinders the way every other directive is, through
 * prte_cli_match(): case insensitive, and any unique abbreviation will do.
 * None takes a qualifier, so a ':' anywhere is refused.
 *
 * Reports what is wrong itself, for the job jdata (NULL for a tool's own
 * command line or the DVM's) and naming "option" - the
 * spelling the user wrote - and then returns PRTE_ERR_SILENT, leaving
 * *memattr untouched. Returns PRTE_SUCCESS with *memattr set otherwise.
 */
struct prte_job_t;
PRTE_EXPORT int prte_hwloc_base_parse_membind(const struct prte_job_t *jdata, const char *option,
                                              const char *spec,
                                              prte_hwloc_base_memattr_t *memattr);

/**
 * The canonical spelling of a memory binding - "NONE", "BANDWIDTH" -
 * which prte_hwloc_base_parse_membind() reads back as the same value. A
 * static string: never freed, safe to use twice in one argument list.
 */
PRTE_EXPORT const char *prte_hwloc_base_print_membind(prte_hwloc_base_memattr_t memattr);

/**
 * The memory binding a process of app "app" in job "jdata" asked for: the
 * app's --membind (PRTE_APP_MEMBIND), else the job's (PRTE_JOB_MEMBIND),
 * else the hwloc_default_membind MCA parameter. Reads attribute lists, so
 * it is for the progress thread. "app" may be NULL.
 *
 * The arguments are a prte_job_t and a prte_app_context_t, typed void * as
 * prte_hwloc_base_set_default_binding()'s are, to keep this header free of
 * the job definitions.
 */
PRTE_EXPORT prte_hwloc_base_memattr_t prte_hwloc_base_membind_resolve(void *jdata, void *app);

/**
 * Count the processes of app "app_idx" in job "jdata" that the mapper did
 * not bind to a cpuset (prte_proc_t.cpuset NULL or empty). A memory binding
 * by attribute is computed from that cpuset, so the daemons cannot apply it
 * to these processes. That happens with --bind-to none, and when the mapper
 * drops the default binding of an oversubscribed node. Whether the binding
 * was asked for or derived (from --map-by, or the default core binding)
 * does not matter: only the cpuset does. Reads the job's proc array, so
 * HNP side, after mapping.
 */
PRTE_EXPORT int prte_hwloc_base_membind_count_unbound(void *jdata, int app_idx);

/**
 * Compute the NUMA nodeset a process whose cpuset is "cpuset" should be
 * memory-bound to, given the hwloc memory attribute "memattr".
 *
 * The candidates are the NUMA nodes local to the cpuset - those whose
 * locality contains it, or is contained in it - less any not in "allowed".
 * LOCALITY selects all of them; the other attributes select the one(s) with
 * the best value as seen from the cpuset, all of them when tied. The
 * choice is never made across the whole machine: CAPACITY and LOCALITY
 * have no initiator in hwloc, and judged globally they would send every
 * process to the same node.
 *
 * A pure function of the topology and its arguments: it reads no process
 * state and changes no binding, so it is safe to call against any topology
 * - though the result only means something when the topology is the one the
 * process will run on. It allocates and may log, so it belongs on the
 * daemon side of the fork.
 *
 * memattr: the attribute. PRTE_HWLOC_BASE_MEMATTR_DISABLED yields an empty
 *          nodeset and PRTE_SUCCESS.
 * cpuset:  the cpuset the process is bound to (PU OS indices, as in
 *          prte_proc_t.cpuset once parsed). NULL means "unbound", i.e. the
 *          topology's allowed cpuset.
 * allowed: if not NULL, the nodes the process may use; candidates outside
 *          it are dropped before the choice is made. The odls passes the
 *          topology's allowed nodeset.
 * nodeset: caller-allocated, overwritten with the result, and left EMPTY on
 *          any error.
 *
 * Returns PRTE_SUCCESS with a non-empty nodeset when a node was chosen,
 * PRTE_ERR_NOT_FOUND when no local, allowed node has a value for the
 * attribute (BANDWIDTH and LATENCY need HMAT data), and
 * PRTE_ERR_NOT_SUPPORTED from a build against hwloc older than 2.3, which
 * has no memory attribute interface. This deliberately works on every NUMA
 * node hwloc reports, not only the CPU ones that
 * prte_hwloc_base_get_nbobjs_by_type() counts: selecting the node with the
 * best bandwidth is how a process reaches memory that no cpu is local to.
 */
PRTE_EXPORT int prte_hwloc_base_get_membind_nodeset(hwloc_topology_t topo,
                                                    prte_hwloc_base_memattr_t memattr,
                                                    hwloc_const_cpuset_t cpuset,
                                                    hwloc_const_nodeset_t allowed,
                                                    hwloc_nodeset_t nodeset);

/**
 * Discover / load the hwloc topology (i.e., call hwloc_topology_init() and
 * hwloc_topology_load()).
 */
PRTE_EXPORT int prte_hwloc_base_get_topology(void);

/**
 * Compute and cache the per-topology summary PRRTE hangs off the root
 * object's userdata. This must be done before any NUMA-level query is
 * made against a topology - prte_hwloc_base_get_nbobjs_by_type() and
 * prte_hwloc_base_get_obj_by_type() call it for you if it has not been
 * done yet.
 */
PRTE_EXPORT void prte_hwloc_base_setup_summary(hwloc_topology_t topo);

/* A cpu the list names that topo lacks is reported for the job nspace
 * names (see prte_show_help) - our own for the DVM's default list */
PRTE_EXPORT hwloc_cpuset_t prte_hwloc_base_generate_cpuset(const pmix_nspace_t nspace,
                                                           hwloc_topology_t topo,
                                                           bool use_hwthread_cpus,
                                                           char **cpulist);

PRTE_EXPORT hwloc_cpuset_t prte_hwloc_base_filter_cpus(hwloc_topology_t topo);

/* Does a node that reported "cpus" (a hwloc list of PU OS indices - the
 * cpus its daemon may use) agree with the cpus "topo" allows? Used where a
 * node is handed another node's topology instead of reporting its own
 * (--uniform-nodes): identical hardware may still be confined to different
 * cpus. On a mismatch, and when topo_cpus is not NULL, *topo_cpus is set to
 * the topology's allowed cpus in the same notation, for the diagnostic; the
 * caller frees it. A NULL or unparsable "cpus" cannot be shown to agree, so
 * it does not. */
PRTE_EXPORT bool prte_hwloc_base_allowed_cpus_match(hwloc_topology_t topo, const char *cpus,
                                                    char **topo_cpus);

PRTE_EXPORT unsigned int prte_hwloc_base_get_nbobjs_by_type(hwloc_topology_t topo,
                                                            hwloc_obj_type_t target);

PRTE_EXPORT hwloc_obj_t prte_hwloc_base_get_obj_by_type(hwloc_topology_t topo,
                                                        hwloc_obj_type_t target,
                                                        unsigned int instance);

// reset all obj counters
PRTE_EXPORT void prte_hwloc_base_reset_counters(void);

/* The count of procs bound to an object on the node with this pool index -
 * NULL if there is no such index, or no memory for it */
PRTE_EXPORT unsigned *prte_hwloc_base_node_count(prte_hwloc_obj_data_t *objcnt, int index);

/**
 * Release the cached data objects PRRTE attaches to the userdata of a
 * topology's objects, and to the topology's root. Must be called before
 * the topology itself is destroyed - hwloc does not know these pointers
 * are ours to free.
 */
PRTE_EXPORT void prte_hwloc_base_release_userdata(hwloc_topology_t topo);

/**
 * Get the number of pu's under a given hwloc object.
 */
PRTE_EXPORT unsigned int prte_hwloc_base_get_npus(hwloc_topology_t topo, bool use_hwthread_cpus,
                                                  hwloc_cpuset_t envelope, hwloc_obj_t target);
PRTE_EXPORT char *prte_hwloc_base_print_binding(prte_binding_policy_t binding);

/**
 * Provide a utility to parse a slot list against the local
 * cpus of given type, and produce a cpuset for the described binding
 */
PRTE_EXPORT int prte_hwloc_base_cpu_list_parse(const char *slot_str, hwloc_topology_t topo,
                                                bool use_hwthread_cpus, hwloc_cpuset_t cpumask);

/**
 * Make a prettyprint string for a hwloc_cpuset_t (e.g., "package
 * 2[core 3]").
 */
PRTE_EXPORT char *prte_hwloc_base_cset2str(hwloc_const_cpuset_t cpuset,
                                           bool use_hwthread_cpus,
                                           bool physical,
                                           hwloc_topology_t topo);

/**
 * Render a binding as XML into the caller's buffer: one <package id="N">
 * element per package the cpuset touches, each holding one <core>/<hwt>
 * element per site. Writes at most "sz" bytes and always NUL-terminates.
 */
PRTE_EXPORT void prte_hwloc_get_binding_info(hwloc_const_cpuset_t cpuset,
                                             bool use_hwthread_cpus,
                                             bool physical,
                                             hwloc_topology_t topo,
                                             char *cores, int sz);

/**
 * Render the set bits of a cpuset as a comma-separated list of index
 * ranges - "0-3,7" - in terms of cores, or of hwthreads when
 * "use_hwthread_cpus" is set. Indices are hwloc logical indices unless
 * "physical" is set, in which case they are OS indices.
 *
 * This is the only correct way to turn a cpuset into a list of cpu numbers
 * for a user to read: the bits themselves are PU OS indices, so printing
 * them raw mislabels every topology whose logical and OS numbering differ.
 *
 * Returns an allocated string the caller must free, or NULL if the set is
 * empty or a bit could not be resolved.
 */
PRTE_EXPORT char *prte_hwloc_base_cpuset2ranges(hwloc_topology_t topo,
                                                hwloc_const_cpuset_t bitmap,
                                                bool use_hwthread_cpus,
                                                bool physical);

/* get the hwloc object that corresponds to the given processor id  and type */
PRTE_EXPORT hwloc_obj_t prte_hwloc_base_get_pu(hwloc_topology_t topo, bool use_hwthread_cpus,
                                               int lid);

PRTE_EXPORT int prte_hwloc_base_open(void);
PRTE_EXPORT void prte_hwloc_base_close(void);
PRTE_EXPORT int prte_hwloc_base_register(void);
PRTE_EXPORT int prte_hwloc_print(char **output, char *prefix, hwloc_topology_t src);

PRTE_EXPORT bool prte_hwloc_base_core_cpus(hwloc_topology_t topo);

/* Returns true if the topology reports any HWLOC_OBJ_CORE objects. This is
 * distinct from prte_hwloc_base_core_cpus(), which also returns false when
 * cores exist but each holds a single hwthread (so cores and PUs coincide):
 * in that case cores are still usable and "core" remains a valid object to
 * map and bind to. */
PRTE_EXPORT bool prte_hwloc_base_has_cores(hwloc_topology_t topo);

/* The host bridge above an I/O object - the PCI root its device hangs
 * off - or NULL if the object is not in the I/O tree or no host bridge is
 * recorded above it.  Two devices under the same host bridge share a root
 * complex.
 *
 * This is a question the CPU side of the topology cannot answer: two host
 * bridges routinely report the same cpuset, so devices with identical
 * localities can still be under different complexes.  The returned object
 * belongs to the topology and is only meaningful as long as it is. */
PRTE_EXPORT hwloc_obj_t prte_hwloc_base_host_bridge(hwloc_obj_t obj);

END_C_DECLS

#endif /* PRTE_HWLOC_H_ */
