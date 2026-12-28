/*
 * Copyright (c) 2024-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Tests for prte_rmaps_base_resolve_app_options() and the
 * prte_rmaps_base_derive_ranking() / derive_binding() helpers.
 *
 * resolve_app_options() only reads app->attributes and writes the per-app
 * options struct, so it can be exercised directly without a node pool,
 * topology, or framework selection.  Attributes are populated through the
 * real set_app_*_policy() parsers so the stored encoding (including the
 * GIVEN/overload directive bits that resolve must mask off) matches production.
 */

#include "prte_config.h"
#include <stdio.h>
#include <string.h>

#include "constants.h"
#include "src/runtime/prte_globals.h"
#include "src/mca/rmaps/base/base.h"
#include "src/mca/rmaps/base/rmaps_private.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/util/attr.h"

int test_resolve_options(void);

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);          \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* Build a baseline "job-level" options struct: map-by slot, rank-by slot,
 * bind-to none - the values a per-app resolve should inherit when the app
 * supplies no directive of its own. */
static void baseline(prte_rmaps_options_t *opts)
{
    memset(opts, 0, sizeof(*opts));
    opts->map = PRTE_MAPPING_BYSLOT;
    opts->rank = PRTE_RANK_BY_SLOT;
    opts->bind = PRTE_BIND_TO_NONE;
    opts->maptype = HWLOC_OBJ_MACHINE;
    opts->app_idx = 0;
}

int test_resolve_options(void)
{
    int failures = 0;
    prte_app_context_t *app;
    prte_rmaps_options_t opts;

    /* === derive_ranking(): map policy -> default ranking === */
    CHECK("derive_rank node", PRTE_RANK_BY_NODE == prte_rmaps_base_derive_ranking(PRTE_MAPPING_BYNODE));
    CHECK("derive_rank slot", PRTE_RANK_BY_SLOT == prte_rmaps_base_derive_ranking(PRTE_MAPPING_BYSLOT));
    CHECK("derive_rank package", PRTE_RANK_BY_FILL == prte_rmaps_base_derive_ranking(PRTE_MAPPING_BYPACKAGE));
    CHECK("derive_rank core", PRTE_RANK_BY_FILL == prte_rmaps_base_derive_ranking(PRTE_MAPPING_BYCORE));
    {
        prte_mapping_policy_t span = PRTE_MAPPING_BYSLOT;
        PRTE_SET_MAPPING_DIRECTIVE(span, PRTE_MAPPING_SPAN);
        /* by-slot resolves before the SPAN check, so by-slot stays by-slot;
         * an object map with SPAN resolves to by-span */
        prte_mapping_policy_t pkgspan = PRTE_MAPPING_BYPACKAGE;
        PRTE_SET_MAPPING_DIRECTIVE(pkgspan, PRTE_MAPPING_SPAN);
        CHECK("derive_rank package+span", PRTE_RANK_BY_SPAN == prte_rmaps_base_derive_ranking(pkgspan));
    }

    /* === derive_binding(): map policy -> default binding ===
     * derive_binding() now reads an options struct; build a minimal one per
     * case.  Object maps bind to their object; bycore now binds to core even
     * with hwtcpus (mirroring the job-level default); the non-object maps
     * (node) bind to a cpu for small jobs (nprocs <= 2). */
    {
        prte_rmaps_options_t b;
        #define DB(MAP, HWT, NP)                                            \
            (memset(&b, 0, sizeof(b)), b.map = (MAP), b.use_hwthreads = (HWT), \
             b.nprocs = (NP), b.maptype = HWLOC_OBJ_MACHINE,                \
             prte_rmaps_base_derive_binding(&b))
        CHECK("derive_bind package", PRTE_BIND_TO_PACKAGE == DB(PRTE_MAPPING_BYPACKAGE, false, 1));
        CHECK("derive_bind numa", PRTE_BIND_TO_NUMA == DB(PRTE_MAPPING_BYNUMA, false, 1));
        CHECK("derive_bind core", PRTE_BIND_TO_CORE == DB(PRTE_MAPPING_BYCORE, false, 1));
        /* an app that counts hwthreads as its cpus binds each proc to its
         * hwthread, not the whole core - it was given the node's hwthreads
         * as its slots, so a core binding would stack two procs */
        CHECK("derive_bind core+hwt", PRTE_BIND_TO_HWTHREAD == DB(PRTE_MAPPING_BYCORE, true, 1));
        CHECK("derive_bind hwthread", PRTE_BIND_TO_HWTHREAD == DB(PRTE_MAPPING_BYHWTHREAD, false, 1));
        CHECK("derive_bind node->core", PRTE_BIND_TO_CORE == DB(PRTE_MAPPING_BYNODE, false, 1));
        CHECK("derive_bind node+hwt", PRTE_BIND_TO_HWTHREAD == DB(PRTE_MAPPING_BYNODE, true, 1));
        CHECK("derive_bind node many->numa", PRTE_BIND_TO_NUMA == DB(PRTE_MAPPING_BYNODE, false, 8));
        #undef DB
    }

    /* === resolve: app with no per-app attributes inherits the job options === */
    app = PMIX_NEW(prte_app_context_t);
    baseline(&opts);
    CHECK("noattr: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("noattr: map", PRTE_MAPPING_BYSLOT == opts.map);
    CHECK("noattr: rank", PRTE_RANK_BY_SLOT == opts.rank);
    CHECK("noattr: bind", PRTE_BIND_TO_NONE == opts.bind);
    PMIX_RELEASE(app);

    /* === resolve: per-app map-by node, no rank/bind -> both default from the
     *     app's own map (node->by-node rank, node->core bind) === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, "node");
    baseline(&opts);
    CHECK("mapnode: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("mapnode: map masked", PRTE_MAPPING_BYNODE == opts.map);   /* no GIVEN bit leaked */
    CHECK("mapnode: maptype", HWLOC_OBJ_MACHINE == opts.maptype);
    CHECK("mapnode: rank default", PRTE_RANK_BY_NODE == opts.rank);
    CHECK("mapnode: bind default", PRTE_BIND_TO_CORE == opts.bind);
    PMIX_RELEASE(app);

    /* === resolve: qualifiers alone leave the mapping to the default, which
     *     is by slot where each proc is to have several cpus === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, ":PE=2");
    baseline(&opts);
    opts.map = PRTE_MAPPING_BYCORE;
    CHECK("pe only: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("pe only: map", PRTE_MAPPING_BYSLOT == opts.map);
    CHECK("pe only: cpus", 2 == opts.cpus_per_rank);
    PMIX_RELEASE(app);
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, ":hwtcpus");
    baseline(&opts);
    opts.map = PRTE_MAPPING_BYCORE;
    CHECK("hwtcpus only: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("hwtcpus only: map", PRTE_MAPPING_BYCORE == opts.map);
    CHECK("hwtcpus only: cpus", opts.use_hwthreads);
    PMIX_RELEASE(app);

    /* === resolve: per-app map-by package refreshes maptype and defaults === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, "package");
    baseline(&opts);
    CHECK("mappkg: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("mappkg: map", PRTE_MAPPING_BYPACKAGE == opts.map);
    CHECK("mappkg: maptype", HWLOC_OBJ_PACKAGE == opts.maptype);
    CHECK("mappkg: rank default fill", PRTE_RANK_BY_FILL == opts.rank);
    CHECK("mappkg: bind default package", PRTE_BIND_TO_PACKAGE == opts.bind);
    PMIX_RELEASE(app);

    /* === resolve: explicit per-app rank-by wins over the map default === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, "node");
    prte_rmaps_base_set_app_ranking_policy(app, "slot");
    baseline(&opts);
    CHECK("explicitrank: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("explicitrank: rank slot", PRTE_RANK_BY_SLOT == opts.rank);  /* not node */
    PMIX_RELEASE(app);

    /* === resolve: explicit bind-to is masked and overload is lifted out === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_binding_policy(app, "package:overload-allowed");
    baseline(&opts);
    CHECK("bindovl: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("bindovl: bind masked", PRTE_BIND_TO_PACKAGE == opts.bind);  /* no overload bit in bind */
    CHECK("bindovl: overload flag", opts.overload);
    /* the whole word is kept for the map display: an app that asked to bind
     * describes that binding itself, so the display must not fall back on the
     * job's binding directives and report the request as IF-SUPPORTED */
    CHECK("bindovl: appbind kept", 0 != opts.appbind);
    CHECK("bindovl: appbind not if-supported", !(PRTE_BIND_IF_SUPPORTED & opts.appbind));
    CHECK("bindovl: appbind overload", 0 != PRTE_BIND_OVERLOAD_ALLOWED(opts.appbind));
    PMIX_RELEASE(app);

    /* === resolve: a bind-to that is qualifiers only - ":overload-allowed" -
     *     keeps the binding the app would otherwise have had.  The parser
     *     used to read the empty policy word as "none", so the app was not
     *     bound at all, and a policy of zero would be no binding either === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_binding_policy(app, ":overload-allowed");
    baseline(&opts);
    CHECK("bindqualonly: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("bindqualonly: job binding stands", PRTE_BIND_TO_NONE == opts.bind);
    CHECK("bindqualonly: overload flag", opts.overload);
    CHECK("bindqualonly: a default binding is a preference",
          0 != (PRTE_BIND_IF_SUPPORTED & opts.appbind));
    PMIX_RELEASE(app);

    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, "package");
    prte_rmaps_base_set_app_binding_policy(app, ":overload-allowed");
    baseline(&opts);
    CHECK("bindqualonly+map: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("bindqualonly+map: binding derived from the app's map",
          PRTE_BIND_TO_PACKAGE == opts.bind);
    CHECK("bindqualonly+map: overload flag", opts.overload);
    PMIX_RELEASE(app);

    /* === resolve: an app that gave only a map-by gets a *derived* binding,
     *     which is best-effort - it must not claim the app asked for it === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, "package");
    baseline(&opts);
    CHECK("derivedbind: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("derivedbind: no appbind", 0 == opts.appbind);
    PMIX_RELEASE(app);

    /* === resolve: pe=N and hwtcpus modifiers feed the cpu fields === */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, "core:pe=2:hwtcpus");
    baseline(&opts);
    CHECK("pehwt: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("pehwt: cpus_per_rank", 2 == opts.cpus_per_rank);
    CHECK("pehwt: use_hwthreads", opts.use_hwthreads);
    PMIX_RELEASE(app);

    /* === resolve: a ppr pattern's count half ===
     * The count is multiplied by an object count into an int, so anything
     * that is not a positive integer fitting one has to be refused here.
     * It used to go through a bare strtoul(): "-2" wrapped back to a
     * NEGATIVE process count, a value past INT_MAX silently truncated, and
     * non-numeric text became zero - which the ppr mapper reads as "this app
     * named no pattern" and quietly maps by the job's instead. */
    app = PMIX_NEW(prte_app_context_t);
    prte_rmaps_base_set_app_mapping_policy(app, "ppr:2:core");
    baseline(&opts);
    CHECK("ppr: rc", PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts));
    CHECK("ppr: policy", PRTE_MAPPING_PPR == opts.map);
    CHECK("ppr: count", 2 == opts.pprn);
    CHECK("ppr: maptype", HWLOC_OBJ_CORE == opts.maptype);
    PMIX_RELEASE(app);

    {
        const char *bad[] = {"ppr:0:core",       /* zero places nothing */
                             "ppr:-2:core",      /* wrapped to a negative count */
                             "ppr:abc:core",     /* not a number at all */
                             "ppr:2x:core",      /* trailing junk */
                             "ppr:4294967296:core", /* past INT_MAX */
                             NULL};
        int b;
        for (b = 0; NULL != bad[b]; b++) {
            app = PMIX_NEW(prte_app_context_t);
            prte_rmaps_base_set_app_mapping_policy(app, (char *) bad[b]);
            baseline(&opts);
            if (PRTE_SUCCESS == prte_rmaps_base_resolve_app_options(NULL, app, &opts)) {
                fprintf(stderr, "FAIL [ppr bad]: %s was accepted (count %d)\n",
                        bad[b], opts.pprn);
                failures++;
            }
            PMIX_RELEASE(app);
        }
    }

    if (0 == failures) {
        fprintf(stdout, "  PASS test_resolve_options\n");
    }
    return failures;
}
