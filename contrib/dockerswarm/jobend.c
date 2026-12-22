/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * jobend -- operations between two jobs, one of which ends without taking
 * part.
 *
 *   jobend wait NSFILE QUITFILE
 *       write our namespace to NSFILE, then do nothing until QUITFILE
 *       appears, or we are killed
 *   jobend connect|fence|group|groupft NSPACE NAME
 *       connect to, fence with, or construct group NAME with rank 0 of
 *       NSPACE - "groupft" asking for a fault-tolerant construct
 *   jobend member|destruct NSFILE PEERFILE NAME QUITFILE
 *       write our namespace to NSFILE, wait for PEERFILE to name the other
 *       job, and construct group NAME with its rank 0. Then "member" waits
 *       as "wait" does, and "destruct" destructs the group
 *   jobend spawn NODE
 *       spawn "jobend nap" on NODE and fence with it
 *   jobend nap
 *       leave after three seconds
 *
 * Each names both procs itself, since neither job knows of the other. The
 * operation prints
 *
 *   JOBEND CALL
 *   JOBEND RESULT <status> MEMBERS <n>
 *
 * before and after, so that a call which never returns shows. MEMBERS is the
 * size of the group constructed, and 0 for everything else.
 */

#define _GNU_SOURCE
#include <pmix.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pmix_proc_t me;

static void say_nspace(const char *file)
{
    char tmp[1024];
    FILE *fp;

    /* renamed into place, so that whoever reads it reads all of it */
    snprintf(tmp, sizeof(tmp), "%s.tmp", file);
    fp = fopen(tmp, "w");
    if (NULL == fp) {
        exit(1);
    }
    fprintf(fp, "%s\n", me.nspace);
    fclose(fp);
    if (0 != rename(tmp, file)) {
        exit(1);
    }
}

static void wait_file(const char *file)
{
    while (0 != access(file, F_OK)) {
        usleep(50000);
    }
}

static pmix_status_t construct(const char *name, pmix_proc_t *procs, int ft, size_t *nmembers)
{
    pmix_info_t info, *results = NULL;
    size_t nresults = 0, n;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info, PMIX_GROUP_FT_COLLECTIVE, NULL, PMIX_BOOL);
    rc = PMIx_Group_construct(name, procs, 2, ft ? &info : NULL, ft ? 1 : 0, &results, &nresults);
    for (n = 0; n < nresults; n++) {
        if (PMIX_CHECK_KEY(&results[n], PMIX_GROUP_MEMBERSHIP)) {
            *nmembers = results[n].value.data.darray->size;
        }
    }
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    return rc;
}

static pmix_status_t spawn(const char *self, const char *node, char *nspace)
{
    pmix_info_t info;
    pmix_app_t *app;
    pmix_status_t rc;

    PMIX_APP_CREATE(app, 1);
    app->cmd = strdup(self);
    app->maxprocs = 1;
    PMIx_Argv_append_nosize(&app->argv, self);
    PMIx_Argv_append_nosize(&app->argv, "nap");
    PMIX_INFO_CREATE(app->info, 1);
    app->ninfo = 1;
    PMIX_INFO_LOAD(&app->info[0], PMIX_HOST, node, PMIX_STRING);
    /* on its own, or its end would be ours */
    PMIX_INFO_LOAD(&info, PMIX_SPAWN_CHILD_SEP, NULL, PMIX_BOOL);
    rc = PMIx_Spawn(&info, 1, app, 1, nspace);
    PMIX_APP_FREE(app, 1);
    return rc;
}

int main(int argc, char **argv)
{
    pmix_proc_t procs[2];
    pmix_nspace_t other;
    pmix_status_t rc;
    size_t nmembers = 0;
    const char *op;
    FILE *fp;

    if (2 > argc) {
        fprintf(stderr, "usage: see the top of jobend.c\n");
        return 2;
    }
    op = argv[1];
    if (PMIX_SUCCESS != (rc = PMIx_Init(&me, NULL, 0))) {
        fprintf(stderr, "JOBEND init failed %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_LOAD_NSPACE(other, NULL);

    if (0 == strcmp(op, "nap")) {
        sleep(3);
        goto done;
    }
    if (0 == strcmp(op, "wait") && 4 == argc) {
        say_nspace(argv[2]);
        wait_file(argv[3]);
        goto done;
    }
    if ((0 == strcmp(op, "member") || 0 == strcmp(op, "destruct")) && 6 == argc) {
        say_nspace(argv[2]);
        wait_file(argv[3]);
        fp = fopen(argv[3], "r");
        if (NULL == fp || 1 != fscanf(fp, "%255s", other)) {
            return 1;
        }
        fclose(fp);
    } else if (0 == strcmp(op, "spawn") && 3 == argc) {
        rc = spawn(argv[0], argv[2], other);
        if (PMIX_SUCCESS != rc) {
            printf("JOBEND SPAWN %s\n", PMIx_Error_string(rc));
            goto done;
        }
    } else if (4 == argc) {
        PMIX_LOAD_NSPACE(other, argv[2]);
    } else {
        fprintf(stderr, "usage: see the top of jobend.c\n");
        PMIx_Finalize(NULL, 0);
        return 2;
    }

    PMIX_LOAD_PROCID(&procs[0], me.nspace, 0);
    PMIX_LOAD_PROCID(&procs[1], other, 0);
    if (0 == strcmp(op, "member") || 0 == strcmp(op, "destruct")) {
        rc = construct(argv[4], procs, 0, &nmembers);
        printf("JOBEND FORMED %s\n", PMIx_Error_string(rc));
        fflush(stdout);
        if (0 == strcmp(op, "member")) {
            wait_file(argv[5]);
            goto done;
        }
        nmembers = 0;
    }

    printf("JOBEND CALL\n");
    fflush(stdout);
    if (0 == strcmp(op, "connect")) {
        rc = PMIx_Connect(procs, 2, NULL, 0);
    } else if (0 == strcmp(op, "destruct")) {
        rc = PMIx_Group_destruct(argv[4], NULL, 0);
    } else if (0 == strncmp(op, "group", 5)) {
        rc = construct(argv[3], procs, 0 == strcmp(op, "groupft"), &nmembers);
    } else {
        rc = PMIx_Fence(procs, 2, NULL, 0);
    }
    printf("JOBEND RESULT %s MEMBERS %d\n", PMIx_Error_string(rc), (int) nmembers);
    fflush(stdout);

done:
    PMIx_Finalize(NULL, 0);
    return 0;
}
