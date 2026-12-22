/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * regrow -- grow a job after its processes on some node have all finished.
 *
 *   prterun -n 2 regrow [rounds [whole]]
 *
 * Every process but rank 0 leaves at once.  Rank 0 then adds one process to
 * the job (PMIX_SPAWN_ADD_TO_NSPACE), rounds times over, each time waiting
 * for the last one added to be gone.  So a daemon is told of a job growing
 * after it has reported its own part of the job finished and let go of what
 * it held for it - which it is whether the new process is its own or another
 * daemon's, since the launch message goes to all of them.
 *
 * Rank 0 and the process added check that the job works between them:
 *
 *   - both see the job's new size, where every process of it is or was, and
 *     on how many nodes that is;
 *   - each reads a value the other posted, after a fence.  With "whole" that
 *     is a fence of the whole job, which completes only if the PMIx server on
 *     the new process's node counts the processes there that have ended out.
 *     It needs the node of every process that left to have a new one;
 *   - a request for something the first process to leave never posted is
 *     answered, and not held until the job ends - from its own node as well
 *     as from another.
 *
 * Each prints "REGROW <round> <rank> <host> OK", or what went wrong.
 */

#include <pmix.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* PMIX_SPAWN_ADD_TO_NSPACE is newer than some of the PMIx releases this
 * builds against: without it there is nothing to show */
#if !defined(PMIX_SPAWN_ADD_TO_NSPACE)

int main(int argc, char **argv)
{
    (void) argc;
    fprintf(stderr, "%s: this PMIx does not define PMIX_SPAWN_ADD_TO_NSPACE\n", argv[0]);
    return 1;
}

#else

#define FAIL(...)                                          \
    do {                                                   \
        fprintf(stdout, "REGROWFAIL rank %u: ", me.rank);  \
        fprintf(stdout, __VA_ARGS__);                      \
        fprintf(stdout, "\n");                             \
        fflush(stdout);                                    \
        return 1;                                          \
    } while (0)

/* long enough for a busy machine, short enough to be told from a hang */
#define PATIENCE 15

static pmix_proc_t me;

static int check(int round, uint32_t size, pmix_rank_t other, bool whole)
{
    pmix_proc_t proc, procs[2];
    pmix_value_t *val = NULL, value;
    pmix_info_t info[2];
    pmix_status_t rc;
    bool yes = true;
    int patience = PATIENCE;
    uint32_t n;
    char key[64], host[256];
    char **hosts = NULL;

    gethostname(host, sizeof(host));

    /* an earlier size may be cached */
    PMIX_LOAD_PROCID(&proc, me.nspace, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&info[0], PMIX_GET_REFRESH_CACHE, &yes, PMIX_BOOL);
    rc = PMIx_Get(&proc, PMIX_JOB_SIZE, info, 1, &val);
    if (PMIX_SUCCESS != rc) {
        FAIL("no job size: %s", PMIx_Error_string(rc));
    }
    n = val->data.uint32;
    PMIX_VALUE_RELEASE(val);
    if (size != n) {
        FAIL("job size is %u, not %u", n, size);
    }
    for (n = 0; n < size; n++) {
        proc.rank = n;
        val = NULL;
        rc = PMIx_Get(&proc, PMIX_HOSTNAME, NULL, 0, &val);
        if (PMIX_SUCCESS != rc) {
            FAIL("no host for rank %u: %s", n, PMIx_Error_string(rc));
        }
        if (me.rank == n && 0 != strcmp(host, val->data.string)) {
            FAIL("told it is on %s, but is on %s", val->data.string, host);
        }
        PMIx_Argv_append_unique_nosize(&hosts, val->data.string);
        PMIX_VALUE_RELEASE(val);
    }
    PMIX_LOAD_PROCID(&proc, me.nspace, PMIX_RANK_WILDCARD);
    val = NULL;
    rc = PMIx_Get(&proc, PMIX_NUM_NODES, info, 1, &val);
    if (PMIX_SUCCESS != rc) {
        FAIL("no number of nodes: %s", PMIx_Error_string(rc));
    }
    if ((uint32_t) PMIx_Argv_count(hosts) != val->data.uint32) {
        FAIL("job is on %d nodes, not %u", PMIx_Argv_count(hosts), val->data.uint32);
    }
    PMIx_Argv_free(hosts);
    PMIX_VALUE_RELEASE(val);

    /* exchange a value */
    snprintf(key, sizeof(key), "regrow.%d", round);
    PMIX_VALUE_LOAD(&value, &me.rank, PMIX_UINT32);
    rc = PMIx_Put(PMIX_GLOBAL, key, &value);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Commit();
    }
    if (PMIX_SUCCESS != rc) {
        FAIL("post failed: %s", PMIx_Error_string(rc));
    }
    PMIX_LOAD_PROCID(&procs[0], me.nspace, me.rank < other ? me.rank : other);
    PMIX_LOAD_PROCID(&procs[1], me.nspace, me.rank < other ? other : me.rank);
    PMIX_INFO_LOAD(&info[0], PMIX_COLLECT_DATA, &yes, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_TIMEOUT, &patience, PMIX_INT);
    rc = whole ? PMIx_Fence(NULL, 0, info, 2) : PMIx_Fence(procs, 2, info, 2);
    if (PMIX_SUCCESS != rc) {
        FAIL("fence failed: %s", PMIx_Error_string(rc));
    }
    proc.rank = other;
    val = NULL;
    rc = PMIx_Get(&proc, key, &info[1], 1, &val);
    if (PMIX_SUCCESS != rc) {
        FAIL("no value from rank %u: %s", other, PMIx_Error_string(rc));
    }
    if (other != val->data.uint32) {
        FAIL("rank %u posted %u", other, val->data.uint32);
    }
    PMIX_VALUE_RELEASE(val);

    /* rank 1 left without posting anything */
    proc.rank = 1;
    val = NULL;
    rc = PMIx_Get(&proc, "regrow.never", &info[1], 1, &val);
    if (PMIX_ERR_NOT_FOUND != rc) {
        FAIL("asking for data of a process that has gone: %s", PMIx_Error_string(rc));
    }

    fprintf(stdout, "REGROW %d %u %s OK\n", round, me.rank, host);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    pmix_value_t *val = NULL;
    pmix_proc_t proc;
    pmix_app_t app;
    pmix_info_t info;
    pmix_status_t rc;
    char nspace[PMIX_MAX_NSLEN + 1], buf[64];
    char *added = getenv("REGROW_ROUND");
    int rounds = (1 < argc) ? atoi(argv[1]) : 1;
    bool whole = (2 < argc && 0 == strcmp(argv[2], "whole"));
    uint32_t size;
    int round, ret = 0;

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "REGROWFAIL init: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    if (NULL != added) {
        ret = check(atoi(added), me.rank + 1, 0, whole);
        PMIx_Finalize(NULL, 0);
        return ret;
    }
    if (0 != me.rank) {
        PMIx_Finalize(NULL, 0);
        return 0;
    }

    PMIX_LOAD_PROCID(&proc, me.nspace, PMIX_RANK_WILDCARD);
    rc = PMIx_Get(&proc, PMIX_JOB_SIZE, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        FAIL("no job size: %s", PMIx_Error_string(rc));
    }
    size = val->data.uint32;
    PMIX_VALUE_RELEASE(val);

    for (round = 1; round <= rounds && 0 == ret; round++) {
        /* the others exit, and their daemons finish with the job */
        sleep(3);
        PMIX_APP_CONSTRUCT(&app);
        app.cmd = strdup(argv[0]);
        PMIx_Argv_append_nosize(&app.argv, argv[0]);
        snprintf(buf, sizeof(buf), "%d", rounds);
        PMIx_Argv_append_nosize(&app.argv, buf);
        PMIx_Argv_append_nosize(&app.argv, whole ? "whole" : "pair");
        snprintf(buf, sizeof(buf), "REGROW_ROUND=%d", round);
        PMIx_Argv_append_nosize(&app.env, buf);
        app.maxprocs = 1;
        PMIX_INFO_LOAD(&info, PMIX_SPAWN_ADD_TO_NSPACE, me.nspace, PMIX_STRING);
        rc = PMIx_Spawn(&info, 1, &app, 1, nspace);
        PMIX_INFO_DESTRUCT(&info);
        PMIX_APP_DESTRUCT(&app);
        if (PMIX_SUCCESS != rc) {
            FAIL("spawn failed: %s", PMIx_Error_string(rc));
        }
        ++size;
        ret = check(round, size, size - 1, whole);
    }
    PMIx_Finalize(NULL, 0);
    return ret;
}

#endif
