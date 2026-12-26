/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * A PMIx client that asks what a node, or a process, is using - and reports
 * whose numbers came back.
 *
 *   usage <asker> monitor nodes <host>[,<host>...]
 *   usage <asker> monitor procs <rank>|all
 *   usage <asker> query node [host <host>|id <nodeid>]
 *   usage <asker> query procs <rank>|all [host <host>]
 *   usage <asker> query topo [host <host>]
 *   usage <asker> repeat <rank> cancel|exit
 *
 * Rank <asker> does the asking, and every other rank is there to be asked
 * about. It prints:
 *
 *   USED <host> NODE <node> [<form>]   the numbers of a node came back
 *   USED <host> PROC <rank> [<form>]   the numbers of a process came back
 *   TOPO <host> <bytes>         a topology came back
 *   STATUS <host> <status>      how the request ended
 *
 * <form> is how a query's answer gave them: "flat" as the value of the key, or
 * "list" as an entry of an array that is.
 *
 * "repeat" samples a rank every second. The asker then cancels, or leaves
 * without canceling, and the other ranks stay for a while. They print QUIET
 * once the samples should have stopped, so any the daemons still report
 * after that line came from a monitor that was not ended.
 *
 * Why this exists: a daemon that answers about the wrong node answers with
 * success and with numbers of the right shape. Only asking from one node
 * about another, and checking the name on the answer, shows it.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pmix.h>

static pmix_proc_t myproc;
static char host[256];
static volatile int nupdates = 0;

static void update(size_t id, pmix_status_t status, const pmix_proc_t *source, pmix_info_t info[],
                   size_t ninfo, pmix_info_t results[], size_t nresults,
                   pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id;
    (void) status;
    (void) source;
    (void) info;
    (void) ninfo;
    (void) results;
    (void) nresults;
    ++nupdates;
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* Say whose numbers these are, which the first of them tells, given how a
 * query returned them */
static void print_one(const pmix_info_t *stats, size_t nstats, const char *form)
{
    if (0 == nstats) {
        return;
    }
    if (PMIX_CHECK_KEY(&stats[0], PMIX_HOSTNAME) && PMIX_STRING == stats[0].value.type) {
        printf("USED %s NODE %s%s\n", host, stats[0].value.data.string, form);
    } else if (PMIX_CHECK_KEY(&stats[0], PMIX_PROCID) && PMIX_PROC == stats[0].value.type) {
        printf("USED %s PROC %u%s\n", host, stats[0].value.data.proc->rank, form);
    }
}

static void print_usage(const pmix_info_t *info, size_t ninfo, const char *form)
{
    const pmix_info_t *iptr;
    size_t n, sz;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_HWLOC_XML_V2)) {
            printf("TOPO %s %zu\n", host,
                   (PMIX_STRING == info[n].value.type && NULL != info[n].value.data.string)
                       ? strlen(info[n].value.data.string) : 0);
            continue;
        }
        if (PMIX_DATA_ARRAY != info[n].value.type || NULL == info[n].value.data.darray ||
            PMIX_INFO != info[n].value.data.darray->type) {
            continue;
        }
        iptr = (const pmix_info_t *) info[n].value.data.darray->array;
        sz = info[n].value.data.darray->size;
        if (PMIX_CHECK_KEY(&info[n], PMIX_QUERY_NODE_RESOURCE_USAGE) ||
            PMIX_CHECK_KEY(&info[n], PMIX_QUERY_PROC_RESOURCE_USAGE)) {
            if (0 < sz && (PMIX_CHECK_KEY(&iptr[0], PMIX_NODE_RESOURCE_USAGE) ||
                           PMIX_CHECK_KEY(&iptr[0], PMIX_PROC_RESOURCE_USAGE))) {
                print_usage(iptr, sz, " list");
            } else {
                print_one(iptr, sz, " flat");
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_NODE_RESOURCE_USAGE) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_PROC_RESOURCE_USAGE)) {
            print_one(iptr, sz, form);
        }
    }
}

static pmix_rank_t which_rank(const char *arg)
{
    return (0 == strcmp(arg, "all")) ? PMIX_RANK_WILDCARD : (pmix_rank_t) strtoul(arg, NULL, 10);
}

static pmix_status_t monitor(const char *what, const char *arg, bool repeat)
{
    pmix_info_t mon, dirs[3], *results = NULL;
    pmix_data_array_t all, tgt;
    pmix_proc_t proc;
    size_t nresults = 0, ndirs = 0;
    uint32_t rate = 1;
    pmix_status_t rc;
    char **names = NULL;

    /* every field there is */
    all.type = PMIX_INFO;
    all.array = NULL;
    all.size = 0;
    if (0 == strcmp(what, "nodes")) {
        PMIX_INFO_LOAD(&mon, PMIX_MONITOR_NODE_RESOURCE_USAGE, &all, PMIX_DATA_ARRAY);
        names = PMIx_Argv_split(arg, ',');
        tgt.type = PMIX_STRING;
        tgt.array = names;
        tgt.size = PMIx_Argv_count(names);
        PMIX_INFO_LOAD(&dirs[ndirs], PMIX_MONITOR_TARGET_NODES, &tgt, PMIX_DATA_ARRAY);
    } else {
        PMIX_INFO_LOAD(&mon, PMIX_MONITOR_PROC_RESOURCE_USAGE, &all, PMIX_DATA_ARRAY);
        PMIX_LOAD_PROCID(&proc, myproc.nspace, which_rank(arg));
        tgt.type = PMIX_PROC;
        tgt.array = &proc;
        tgt.size = 1;
        PMIX_INFO_LOAD(&dirs[ndirs], PMIX_MONITOR_TARGET_PROCS, &tgt, PMIX_DATA_ARRAY);
    }
    ++ndirs;
    if (repeat) {
        PMIX_INFO_LOAD(&dirs[ndirs], PMIX_MONITOR_ID, "usage", PMIX_STRING);
        ++ndirs;
        PMIX_INFO_LOAD(&dirs[ndirs], PMIX_MONITOR_RESOURCE_RATE, &rate, PMIX_UINT32);
        ++ndirs;
    }
    rc = PMIx_Process_monitor(&mon, PMIX_MONITOR_RESUSAGE_UPDATE, dirs, ndirs, &results,
                              &nresults);
    print_usage(results, nresults, "");
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIx_Argv_free(names);
    return rc;
}

static pmix_status_t query(int argc, char **argv)
{
    pmix_query_t *q;
    pmix_info_t *results = NULL, quals[3];
    size_t nresults = 0, nquals = 0, n;
    pmix_rank_t rank;
    pmix_status_t rc;
    uint32_t id;
    char *key;
    int k = 1;

    if (0 == strcmp(argv[0], "node")) {
        key = PMIX_QUERY_NODE_RESOURCE_USAGE;
    } else if (0 == strcmp(argv[0], "topo")) {
        key = PMIX_HWLOC_XML_V2;
    } else {
        key = PMIX_QUERY_PROC_RESOURCE_USAGE;
        if (2 > argc) {
            return PMIX_ERR_BAD_PARAM;
        }
        rank = which_rank(argv[1]);
        PMIX_INFO_LOAD(&quals[nquals], PMIX_NSPACE, myproc.nspace, PMIX_STRING);
        ++nquals;
        PMIX_INFO_LOAD(&quals[nquals], PMIX_RANK, &rank, PMIX_PROC_RANK);
        ++nquals;
        k = 2;
    }
    if (k + 1 < argc && 0 == strcmp(argv[k], "host")) {
        PMIX_INFO_LOAD(&quals[nquals], PMIX_HOSTNAME, argv[k + 1], PMIX_STRING);
        ++nquals;
    } else if (k + 1 < argc && 0 == strcmp(argv[k], "id")) {
        id = (uint32_t) strtoul(argv[k + 1], NULL, 10);
        PMIX_INFO_LOAD(&quals[nquals], PMIX_NODEID, &id, PMIX_UINT32);
        ++nquals;
    }

    PMIX_QUERY_CREATE(q, 1);
    PMIx_Argv_append_nosize(&q->keys, key);
    if (0 < nquals) {
        PMIX_QUERY_QUALIFIERS_CREATE(q, nquals);
        for (n = 0; n < nquals; n++) {
            PMIX_INFO_XFER(&q->qualifiers[n], &quals[n]);
        }
    }
    rc = PMIx_Query_info(q, 1, &results, &nresults);
    print_usage(results, nresults, "");
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_QUERY_FREE(q, 1);
    return rc;
}

/* Sample a rank every second, then cancel or just leave */
static pmix_status_t repeat(const char *rank, bool cancel)
{
    pmix_status_t rc, code = PMIX_MONITOR_RESUSAGE_UPDATE;
    pmix_info_t mon, *results = NULL;
    size_t nresults = 0;
    int n;

    rc = PMIx_Register_event_handler(&code, 1, NULL, 0, update, NULL, NULL);
    if (0 > rc) {
        return rc;
    }
    rc = monitor("procs", rank, true);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* without one, there would be nothing to end */
    for (n = 0; n < 100 && 2 > nupdates; n++) {
        usleep(100000);
    }
    printf("UPDATES %s %d\n", host, nupdates);
    if (cancel) {
        PMIX_INFO_LOAD(&mon, PMIX_MONITOR_CANCEL, "usage", PMIX_STRING);
        rc = PMIx_Process_monitor(&mon, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    }
    return rc;
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_proc_t all;
    bool asker, repeating;

    if (4 > argc) {
        fprintf(stderr, "usage: %s <asker> monitor|query|repeat <args>\n", argv[0]);
        return 1;
    }
    if (0 != gethostname(host, sizeof(host))) {
        snprintf(host, sizeof(host), "unknown");
    }
    host[sizeof(host) - 1] = '\0';
    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    asker = (myproc.rank == (pmix_rank_t) strtoul(argv[1], NULL, 10));
    repeating = (0 == strcmp(argv[2], "repeat"));
    PMIX_LOAD_PROCID(&all, myproc.nspace, PMIX_RANK_WILDCARD);

    /* everyone is there to be asked about before anyone asks */
    PMIx_Fence(&all, 1, NULL, 0);
    if (asker) {
        if (repeating) {
            rc = repeat(argv[3], 4 < argc && 0 == strcmp(argv[4], "cancel"));
        } else if (0 == strcmp(argv[2], "monitor")) {
            rc = (4 < argc) ? monitor(argv[3], argv[4], false) : PMIX_ERR_BAD_PARAM;
        } else {
            rc = query(argc - 3, &argv[3]);
        }
        printf("STATUS %s %s\n", host, PMIx_Error_string(rc));
        fflush(stdout);
    }
    if (!repeating) {
        PMIx_Fence(&all, 1, NULL, 0);
    } else if (!asker) {
        /* the asker needs a few seconds for its updates, and what it
         * started needs a moment to end */
        sleep(6);
        printf("QUIET\n");
        fflush(stdout);
        sleep(4);
    }
    PMIx_Finalize(NULL, 0);
    return 0;
}
