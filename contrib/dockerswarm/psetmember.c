/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * psetmember -- a minimal PMIx client that defines and deletes process sets
 * while it runs, and says what each of its ranks, on its own node, is told of
 * them.
 *
 *   psetmember loop <count>
 *       Change the members of a set, count times over: one rank defines the
 *       set "ocean" over the whole job, deletes it, defines it over rank 0
 *       alone, and deletes it again. A different rank does it each time round.
 *       After each step every rank asks for the sets it is in (PMIX_PSET_NAMES),
 *       and for the set's members, and says so if either is not as the step
 *       left it. Nothing but a fence lies between the step and the question.
 *
 *   psetmember hold <name> <file>
 *       Rank 0 defines the set over the whole job, saying so before it asks and
 *       again when it is answered, and every rank then waits for the file to
 *       exist on its node.
 *
 *   psetmember members <name>
 *       Print how many members the set has, -1 if there is no such set.
 *
 *   psetmember delete <name>
 *       Rank 0 deletes the set.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pmix.h>

static pmix_proc_t myproc;
static int bad = 0;

static pmix_status_t change(const char *key, const char *name, const pmix_proc_t *members,
                            size_t nmembers)
{
    pmix_info_t dir;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&dir, key, name, PMIX_STRING);
    rc = PMIx_Job_control(members, nmembers, &dir, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&dir);
    return rc;
}

static void expect(int round, const char *what, long got, long want)
{
    if (got != want) {
        ++bad;
        printf("PSETMEMBER WRONG rank %u round %d %s: %ld, not %ld\n", myproc.rank, round, what,
               got, want);
    }
}

/* are we in this set? */
static long is_member(const char *name)
{
    pmix_value_t *val = NULL;
    char **names;
    long found = 0;
    int n;

    if (PMIX_SUCCESS != PMIx_Get(&myproc, PMIX_PSET_NAMES, NULL, 0, &val) || NULL == val) {
        return 0;
    }
    if (PMIX_STRING == val->type && NULL != val->data.string) {
        names = PMIx_Argv_split(val->data.string, ',');
        for (n = 0; NULL != names && NULL != names[n]; n++) {
            found |= (0 == strcmp(names[n], name));
        }
        PMIx_Argv_free(names);
    }
    PMIX_VALUE_RELEASE(val);
    return found;
}

/* how many members does it have? */
static long num_members(const char *name)
{
    pmix_query_t query;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    long num = -1;

    PMIX_QUERY_CONSTRUCT(&query);
    PMIx_Argv_append_nosize(&query.keys, PMIX_QUERY_PSET_MEMBERSHIP);
    query.nqual = 1;
    PMIX_INFO_CREATE(query.qualifiers, query.nqual);
    PMIX_INFO_LOAD(&query.qualifiers[0], PMIX_PSET_NAME, name, PMIX_STRING);
    if (PMIX_SUCCESS == PMIx_Query_info(&query, 1, &results, &nresults) && 0 < nresults &&
        PMIX_DATA_ARRAY == results[0].value.type && NULL != results[0].value.data.darray) {
        num = (long) results[0].value.data.darray->size;
    }
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_QUERY_DESTRUCT(&query);
    return num;
}

static void loop(int count, const pmix_proc_t *procs, uint32_t size)
{
    int n;
    bool mine;

    for (n = 0; n < count; n++) {
        mine = (myproc.rank == n % size);
        if (mine) {
            expect(n, "define", change(PMIX_JOB_CTRL_DEFINE_PSET, "ocean", procs, size),
                   PMIX_SUCCESS);
        }
        PMIx_Fence(NULL, 0, NULL, 0);
        expect(n, "is a member once defined", is_member("ocean"), 1);
        expect(n, "members once defined", num_members("ocean"), size);
        PMIx_Fence(NULL, 0, NULL, 0);
        if (mine) {
            expect(n, "define a name in use",
                   change(PMIX_JOB_CTRL_DEFINE_PSET, "ocean", procs, 1), PMIX_ERR_EXISTS);
            expect(n, "delete", change(PMIX_JOB_CTRL_DELETE_PSET, "ocean", NULL, 0),
                   PMIX_SUCCESS);
        }
        PMIx_Fence(NULL, 0, NULL, 0);
        expect(n, "is a member once deleted", is_member("ocean"), 0);
        expect(n, "members once deleted", num_members("ocean"), -1);
        PMIx_Fence(NULL, 0, NULL, 0);
        if (mine) {
            expect(n, "define again", change(PMIX_JOB_CTRL_DEFINE_PSET, "ocean", procs, 1),
                   PMIX_SUCCESS);
        }
        PMIx_Fence(NULL, 0, NULL, 0);
        expect(n, "is a member once defined again", is_member("ocean"), 0 == myproc.rank);
        expect(n, "members once defined again", num_members("ocean"), 1);
        PMIx_Fence(NULL, 0, NULL, 0);
        if (mine) {
            expect(n, "delete again", change(PMIX_JOB_CTRL_DELETE_PSET, "ocean", NULL, 0),
                   PMIX_SUCCESS);
        }
        PMIx_Fence(NULL, 0, NULL, 0);
    }
    printf("PSETMEMBER LOOP rank %u rounds %d wrong %d\n", myproc.rank, count, bad);
}

int main(int argc, char **argv)
{
    pmix_proc_t wildcard, *procs;
    pmix_value_t *val = NULL;
    pmix_status_t rc = PMIX_SUCCESS;
    uint32_t size, n;

    if (3 > argc || (0 == strcmp(argv[1], "hold") && 4 > argc)) {
        fprintf(stderr, "usage: %s loop <count> | hold <name> <file> | members <name> | "
                        "delete <name>\n", argv[0]);
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_LOAD_PROCID(&wildcard, myproc.nspace, PMIX_RANK_WILDCARD);
    rc = PMIx_Get(&wildcard, PMIX_JOB_SIZE, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_Get of the job size: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    size = val->data.uint32;
    PMIX_VALUE_RELEASE(val);
    PMIX_PROC_CREATE(procs, size);
    for (n = 0; n < size; n++) {
        PMIX_LOAD_PROCID(&procs[n], myproc.nspace, n);
    }

    if (0 == strcmp(argv[1], "loop")) {
        loop(atoi(argv[2]), procs, size);
    } else if (0 == strcmp(argv[1], "hold")) {
        if (0 == myproc.rank) {
            printf("PSETMEMBER ASKING %s\n", argv[2]);
            rc = change(PMIX_JOB_CTRL_DEFINE_PSET, argv[2], procs, size);
            printf("PSETMEMBER HOLD %s\n", PMIx_Error_string(rc));
        }
        while (0 != access(argv[3], F_OK)) {
            usleep(100000);
        }
    } else if (0 == strcmp(argv[1], "members")) {
        printf("PSETMEMBER MEMBERS %s %ld\n", argv[2], num_members(argv[2]));
    } else if (0 == strcmp(argv[1], "delete") && 0 == myproc.rank) {
        rc = change(PMIX_JOB_CTRL_DELETE_PSET, argv[2], NULL, 0);
        printf("PSETMEMBER DELETE %s\n", PMIx_Error_string(rc));
    }

    PMIX_PROC_FREE(procs, size);
    PMIx_Finalize(NULL, 0);
    return (0 == bad) ? 0 : 1;
}
