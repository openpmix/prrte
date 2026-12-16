/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

/*
 * Grow a running job: rank 0 asks for more processes to be added to its own
 * job (PMIx_Spawn with PMIX_SPAWN_ADD_TO_NSPACE) instead of starting a job of
 * their own.  Then every process, old and new, checks that it sees the job's
 * new size, posts a value, and reads the one its neighbor posted after one
 * data-collecting fence across the whole job - so an original process reads
 * from an added one and the other way round.
 *
 *   prterun -n 2 spawn_grow [nadd [mapby [bindto]]]
 *
 * adds nadd processes (default 2), running this same program.  The added
 * processes are mapped and bound as the job was unless mapby or bindto is
 * given (and is not "-"): those are passed on the request as PMIX_MAPBY and
 * PMIX_BINDTO.  Each process prints one line -
 *
 *   spawn_grow: rank R of N [original|added] on HOST cpuset CPUSET OK
 *
 * where CPUSET is what PMIx says the process is bound to ("none" if
 * unbound) - or says what went wrong and exits non-zero.
 *
 * A job need not grow itself: a tool run by the job's owner may grow it.
 *
 *   prun -n 2 spawn_grow --wait nadd
 *
 * starts a job whose processes print
 *
 *   spawn_grow: rank R of N waiting in NSPACE
 *
 * and wait - up to two minutes - for nadd processes to join them before
 * going on as above.  Then
 *
 *   spawn_grow --tool URI NSPACE N nadd [mapby [bindto]]
 *
 * connects to the PMIx server at URI as a tool (a URI of "-" lets PMIx find
 * one) and adds the nadd processes to NSPACE, whose N processes are waiting.
 * It prints "spawn_grow: tool grew NSPACE from N by nadd OK", or what went
 * wrong.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "examples.h"
#include <pmix.h>
#include <pmix_tool.h>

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

static pmix_proc_t myproc;

/* Ask for nadd more processes, running cmd, in the job named target - of
 * norig processes until now.  mapby and bindto, unless NULL or "-", replace
 * the job's own policies for the processes added. */
static pmix_status_t grow(const char *target, uint32_t norig, uint32_t nadd, const char *cmd,
                          const char *mapby, const char *bindto)
{
    pmix_app_t app;
    pmix_info_t jinfo[3];
    size_t ninfo = 0, n;
    char nspace[PMIX_MAX_NSLEN + 1];
    char envar[64], count[16], cwd[1024];
    pmix_status_t rc;

    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup(cmd);
    PMIx_Argv_append_nosize(&app.argv, cmd);
    snprintf(count, sizeof(count), "%u", nadd);
    PMIx_Argv_append_nosize(&app.argv, count);
    /* the processes this program adds are told how many there were before */
    snprintf(envar, sizeof(envar), "SPAWN_GROW_ORIGINAL=%u", norig);
    PMIx_Argv_append_nosize(&app.env, envar);
    if (NULL != getcwd(cwd, sizeof(cwd))) {
        app.cwd = strdup(cwd);
    }
    app.maxprocs = nadd;

    PMIX_INFO_LOAD(&jinfo[ninfo], PMIX_SPAWN_ADD_TO_NSPACE, target, PMIX_STRING);
    ++ninfo;
    if (NULL != mapby && 0 != strcmp(mapby, "-")) {
        PMIX_INFO_LOAD(&jinfo[ninfo], PMIX_MAPBY, mapby, PMIX_STRING);
        ++ninfo;
    }
    if (NULL != bindto && 0 != strcmp(bindto, "-")) {
        PMIX_INFO_LOAD(&jinfo[ninfo], PMIX_BINDTO, bindto, PMIX_STRING);
        ++ninfo;
    }
    memset(nspace, 0, sizeof(nspace));
    rc = PMIx_Spawn(jinfo, ninfo, &app, 1, nspace);
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&jinfo[n]);
    }
    PMIX_APP_DESTRUCT(&app);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "spawn_grow: PMIx_Spawn failed: %s\n", PMIx_Error_string(rc));
        return rc;
    }
    /* a host that does not know PMIX_SPAWN_ADD_TO_NSPACE starts a job of
     * their own instead */
    if (!PMIX_CHECK_NSPACE(nspace, target)) {
        fprintf(stderr, "spawn_grow: PMIx_Spawn returned namespace %s, not %s\n", nspace,
                target);
        return PMIX_ERROR;
    }
    return PMIX_SUCCESS;
}

/* spawn_grow --tool URI NSPACE N nadd [mapby [bindto]] */
static int tool_main(int argc, char **argv)
{
    pmix_info_t iinfo;
    size_t ninit = 0;
    pmix_status_t rc;
    uint32_t norig, nadd;

    if (6 > argc) {
        fprintf(stderr, "usage: %s --tool URI NSPACE N nadd [mapby [bindto]]\n", argv[0]);
        return 1;
    }
    if (0 != strcmp(argv[2], "-")) {
        PMIX_INFO_LOAD(&iinfo, PMIX_SERVER_URI, argv[2], PMIX_STRING);
        ninit = 1;
    }
    rc = PMIx_tool_init(&myproc, (0 == ninit) ? NULL : &iinfo, ninit);
    if (0 < ninit) {
        PMIX_INFO_DESTRUCT(&iinfo);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "spawn_grow: PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    norig = strtoul(argv[4], NULL, 10);
    nadd = strtoul(argv[5], NULL, 10);
    rc = grow(argv[3], norig, nadd, argv[0], (6 < argc) ? argv[6] : NULL,
              (7 < argc) ? argv[7] : NULL);
    if (PMIX_SUCCESS == rc) {
        printf("spawn_grow: tool grew %s from %u by %u OK\n", argv[3], norig, nadd);
    }
    PMIx_tool_finalize();
    return (PMIX_SUCCESS == rc) ? 0 : 1;
}

/* the job's size as this process's PMIx server now has it */
static uint32_t job_size(void)
{
    pmix_proc_t wild;
    pmix_value_t *val = NULL;
    pmix_info_t info;
    bool refresh = true;
    uint32_t size = 0;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&wild, myproc.nspace, PMIX_RANK_WILDCARD);
    /* an original process cached the size the job started with */
    PMIX_INFO_LOAD(&info, PMIX_GET_REFRESH_CACHE, &refresh, PMIX_BOOL);
    rc = PMIx_Get(&wild, PMIX_JOB_SIZE, &info, 1, &val);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc || NULL == val) {
        fprintf(stderr, "spawn_grow: rank %u: get of the job size failed: %s\n",
                myproc.rank, PMIx_Error_string(rc));
        return 0;
    }
    PMIx_Value_get_number(val, &size, PMIX_UINT32);
    PMIX_VALUE_RELEASE(val);
    return size;
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_info_t info;
    pmix_proc_t *orig = NULL;
    pmix_value_t *val = NULL;
    char host[256];
    uint32_t nadd = 2, norig = 0, size, n, peer;
    bool added, collect = true, wait = false;
    int exitcode = 0, a = 1;

    if (1 < argc && 0 == strcmp(argv[1], "--tool")) {
        return tool_main(argc, argv);
    }
    if (1 < argc && 0 == strcmp(argv[1], "--wait")) {
        wait = true;
        a = 2;
    }

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "spawn_grow: PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        exit(1);
    }
    if (a < argc) {
        nadd = strtoul(argv[a], NULL, 10);
    }

    /* the processes this program adds are told how many there were before */
    added = (NULL != getenv("SPAWN_GROW_ORIGINAL"));
    if (added) {
        norig = strtoul(getenv("SPAWN_GROW_ORIGINAL"), NULL, 10);
    } else {
        norig = job_size();
    }
    if (0 == norig) {
        exitcode = 1;
        goto done;
    }

    if (!added && wait) {
        /* somebody else - a tool - grows this job; wait to see it happen */
        printf("spawn_grow: rank %u of %u waiting in %s\n", myproc.rank, norig, myproc.nspace);
        fflush(stdout);
        for (n = 0; n < 1200 && job_size() < norig + nadd; n++) {
            usleep(100000);
        }
    } else if (!added) {
        /* Every original has to have read the size before the grow
         * starts. One that reads it after rank 0 has begun the grow can
         * see the grown size, take the added ranks for originals, and
         * then fence over a set the others do not - and the fence below
         * never completes. Nothing in the job size says which number a
         * process saw, so the originals settle it here: no grow can begin
         * until all of them have passed this fence. */
        rc = PMIx_Fence(NULL, 0, NULL, 0);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "spawn_grow: rank %u: fence before the grow failed: %s\n",
                    myproc.rank, PMIx_Error_string(rc));
            exitcode = 1;
            goto done;
        }
        /* the originals agree on when the grow is done: rank 0 joins this
         * fence once PMIx_Spawn has returned, so it completes after that */
        PMIX_PROC_CREATE(orig, norig);
        for (n = 0; n < norig; n++) {
            PMIX_LOAD_PROCID(&orig[n], myproc.nspace, n);
        }
        if (0 == myproc.rank &&
            PMIX_SUCCESS != grow(myproc.nspace, norig, nadd, argv[0],
                                 (a + 1 < argc) ? argv[a + 1] : NULL,
                                 (a + 2 < argc) ? argv[a + 2] : NULL)) {
            exitcode = 1;
        }
        rc = PMIx_Fence(orig, norig, NULL, 0);
        PMIX_PROC_FREE(orig, norig);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "spawn_grow: rank %u: fence of the original processes failed: %s\n",
                    myproc.rank, PMIx_Error_string(rc));
            exitcode = 1;
            goto done;
        }
        if (0 != exitcode) {
            goto done;
        }
    }

    /* everyone sees the job as it now is */
    size = job_size();
    if (norig + nadd != size) {
        fprintf(stderr, "spawn_grow: rank %u: job size is %u, expected %u\n", myproc.rank, size,
                norig + nadd);
        exitcode = 1;
        goto done;
    }
    if (added != (myproc.rank >= norig)) {
        fprintf(stderr, "spawn_grow: rank %u is %s, but %u processes were original\n",
                myproc.rank, added ? "added" : "original", norig);
        exitcode = 1;
        goto done;
    }
    /* and can find out where the added ones are */
    {
        pmix_proc_t last;

        PMIX_LOAD_PROCID(&last, myproc.nspace, size - 1);
        rc = PMIx_Get(&last, PMIX_HOSTNAME, NULL, 0, &val);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "spawn_grow: rank %u: get of rank %u's host failed: %s\n",
                    myproc.rank, size - 1, PMIx_Error_string(rc));
            exitcode = 1;
            goto done;
        }
        PMIX_VALUE_RELEASE(val);
    }

    /* post a value and exchange it in one collective across the job as it
     * now is */
    {
        pmix_value_t mine;

        PMIX_VALUE_LOAD(&mine, &myproc.rank, PMIX_UINT32);
        rc = PMIx_Put(PMIX_GLOBAL, "spawn_grow.rank", &mine);
        PMIX_VALUE_DESTRUCT(&mine);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Commit();
        }
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "spawn_grow: rank %u: put failed: %s\n", myproc.rank,
                    PMIx_Error_string(rc));
            exitcode = 1;
            goto done;
        }
    }
    PMIX_INFO_LOAD(&info, PMIX_COLLECT_DATA, &collect, PMIX_BOOL);
    rc = PMIx_Fence(NULL, 0, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "spawn_grow: rank %u: fence across the job failed: %s\n", myproc.rank,
                PMIx_Error_string(rc));
        exitcode = 1;
        goto done;
    }
    {
        pmix_proc_t next;
        uint32_t got = UINT32_MAX;

        peer = (myproc.rank + 1) % size;
        PMIX_LOAD_PROCID(&next, myproc.nspace, peer);
        rc = PMIx_Get(&next, "spawn_grow.rank", NULL, 0, &val);
        if (PMIX_SUCCESS == rc) {
            PMIx_Value_get_number(val, &got, PMIX_UINT32);
            PMIX_VALUE_RELEASE(val);
        }
        if (PMIX_SUCCESS != rc || got != peer) {
            fprintf(stderr, "spawn_grow: rank %u: value posted by rank %u: %s (got %u)\n",
                    myproc.rank, peer, PMIx_Error_string(rc), got);
            exitcode = 1;
            goto done;
        }
    }
    if (0 != gethostname(host, sizeof(host))) {
        snprintf(host, sizeof(host), "unknown");
    }
    host[sizeof(host) - 1] = '\0';
    /* where this process is bound, as its job's data says */
    {
        pmix_proc_t self;
        char *cpuset = NULL;

        PMIX_LOAD_PROCID(&self, myproc.nspace, myproc.rank);
        val = NULL;
        if (PMIX_SUCCESS == PMIx_Get(&self, PMIX_CPUSET, NULL, 0, &val) && NULL != val &&
            PMIX_STRING == val->type && NULL != val->data.string) {
            cpuset = strdup(val->data.string);
        }
        if (NULL != val) {
            PMIX_VALUE_RELEASE(val);
        }
        printf("spawn_grow: rank %u of %u %s on %s cpuset %s OK\n", myproc.rank, size,
               added ? "added" : "original", host, (NULL == cpuset) ? "none" : cpuset);
        free(cpuset);
    }

done:
    PMIx_Finalize(NULL, 0);
    return exitcode;
}

#endif
