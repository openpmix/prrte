/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * spawnloop -- call PMIx_Spawn many times from one long-lived process, from a
 * node that is NOT the DVM master.
 *
 * Every other spawn client here spawns once.  One spawn cannot reach the
 * state that only exists between spawns, and there is a good deal of it:
 *
 *   - The requesting daemon tracks each spawn in a slot of
 *     prte_pmix_server_globals.local_reqs (the "room number"), writes that
 *     index onto the job as PRTE_JOB_ROOM_NUM, and ships it to the master so
 *     the answer can be matched back.  Slots are recycled by
 *     pmix_pointer_array_add as requests retire, and the room number is never
 *     cleared from the job - so a second, later use of a job's stored room
 *     number does not fail, it completes whatever spawn now holds that slot.
 *     There IS a second user: prted_comm.c answers again out of
 *     DVM_CLEANUP_JOB_CMD when the job ends.  It is guarded, and the guard is
 *     a flag on the daemon's own copy of the job; repetition is what makes a
 *     window in that guard show up as a wrong or missing completion.
 *
 *   - The response only travels by RML - and the room number only means
 *     anything on a remote daemon - when the requesting process is NOT on the
 *     master's node.  On one node prte_plm_base_spawn_response takes the
 *     local shortcut and none of the above is exercised, which is why this
 *     client belongs in this harness rather than in a unit test.
 *
 * The child is this same binary run with --child: it finds its parent through
 * PMIX_PARENT_ID, connects, and disconnects, so each iteration also builds and
 * dissolves a connected assemblage - the shape MPI_Comm_spawn and
 * MPI_Comm_disconnect produce, and the thing mpi4py's spawn tests do over and
 * over.
 *
 *   spawnloop [--iters N] [--kids N] [--apps N] [--self] [--child] [--hold S]
 *             [--cmd PATH]
 *   spawnloop --events PATH|stop
 *
 * --self makes EVERY rank spawn on its own, and connect only to the children
 * it asked for - the shape MPI_Comm_spawn_multiple on COMM_SELF produces, and
 * the one mpi4py's TestSpawnMultipleSelf drives.  It is the concurrent case:
 * several spawn requests are in flight at the master at once, each of which
 * joins its session before it is named, while earlier children are completing.
 * --apps gives each spawn several app contexts, as spawn_multiple does.
 *
 * --cmd PATH spawns that program instead, and does not connect to it: a spawn
 * counts as good if PMIx_Spawn returned success. It is for a child that ends
 * at once, whose end the master can hear of before it hears of its launch.
 *
 * --hold turns it into a placeholder instead: report where the runtime put
 * this proc, stay alive S seconds, leave.  That is what makes the OTHER
 * cross-job property checkable - a node rank names a proc among everything
 * alive on its node, across every job there, so it takes three overlapping
 * jobs to show whether the runtime is handing out duplicates.
 *
 * --events spawns PATH once and says which of the events the runtime raises
 * about a launch came to us, and whether each came before PMIx_Spawn returned.
 * "stop" spawns this binary held in PMIx_Init for a debugger instead. Run from
 * a shell it attaches to the daemon on its node as a tool; launched as a job it
 * is an application process.
 *
 * Output lines, all prefixed SPWN so the harness can grep:
 *
 *   SPWN PARENT <rank> HOST <hostname> NODERANK <nr>
 *   SPWN CHILD <nspace> <rank> HOST <hostname> NODERANK <nr>
 *   SPWN ITER <i> OK <child nspace> <seconds>
 *   SPWN FAIL <what> <iter> <status string>
 *   SPWN DONE <iterations completed>
 *   SPWN EVENT <event> BEFORE|AFTER
 *   SPWN SPAWNED <status string>
 *
 * A hang is a failure too, and the harness times the whole run out; the
 * per-iteration line is what tells you which iteration it hung on.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pmix.h>
#include <pmix_tool.h>

static pmix_proc_t myproc;

/* Where am I, and what node rank did the runtime give me?  Printed rather
 * than checked: two live procs sharing a node rank is a real defect, but it
 * is the harness that can compare across jobs, not a proc inside one. */
static void whereami(const char *role, const char *nspace)
{
    pmix_value_t *val = NULL;
    char host[256];
    unsigned nr = 0;

    if (0 > gethostname(host, sizeof(host))) {
        snprintf(host, sizeof(host), "?");
    }
    host[sizeof(host) - 1] = '\0';
    if (PMIX_SUCCESS == PMIx_Get(&myproc, PMIX_NODE_RANK, NULL, 0, &val) &&
        NULL != val) {
        nr = (unsigned) val->data.uint16;
        PMIX_VALUE_RELEASE(val);
    }
    if (NULL == nspace) {
        printf("SPWN %s %u HOST %s NODERANK %u\n", role, myproc.rank, host, nr);
    } else {
        printf("SPWN %s %s %u HOST %s NODERANK %u\n", role, nspace, myproc.rank,
               host, nr);
    }
    fflush(stdout);
}

/* The child half: attach to the parent named by PMIX_PARENT_ID, then leave
 * cleanly.  A child that cannot find its parent is a failure of the spawn,
 * not of the child - PMIX_PARENT_ID is what the runtime publishes to say who
 * asked for this job. */
static int be_child(void)
{
    pmix_proc_t parent, procs[2];
    pmix_value_t *val = NULL;
    pmix_status_t rc;

    if (PMIX_SUCCESS != (rc = PMIx_Init(&myproc, NULL, 0))) {
        printf("SPWN FAIL child-init 0 %s\n", PMIx_Error_string(rc));
        fflush(stdout);
        return 1;
    }
    whereami("CHILD", myproc.nspace);

    PMIX_PROC_LOAD(&parent, myproc.nspace, myproc.rank);
    rc = PMIx_Get(&parent, PMIX_PARENT_ID, NULL, 0, &val);
    if (PMIX_SUCCESS != rc || NULL == val) {
        printf("SPWN FAIL child-parentid 0 %s\n", PMIx_Error_string(rc));
        fflush(stdout);
        return 2;
    }
    memcpy(&parent, val->data.proc, sizeof(pmix_proc_t));
    PMIX_VALUE_RELEASE(val);

    /* PMIX_PARENT_ID names a PROC.  Connect to exactly that proc, so a
     * COMM_SELF-style spawn does not demand the spawner's whole job. */
    PMIX_PROC_LOAD(&procs[0], parent.nspace, parent.rank);
    PMIX_PROC_LOAD(&procs[1], myproc.nspace, PMIX_RANK_WILDCARD);

    if (PMIX_SUCCESS != (rc = PMIx_Connect(procs, 2, NULL, 0))) {
        printf("SPWN FAIL child-connect 0 %s\n", PMIx_Error_string(rc));
        fflush(stdout);
        return 3;
    }
    if (PMIX_SUCCESS != (rc = PMIx_Disconnect(procs, 2, NULL, 0))) {
        printf("SPWN FAIL child-disconnect 0 %s\n", PMIx_Error_string(rc));
        fflush(stdout);
        return 4;
    }
    PMIx_Finalize(NULL, 0);
    return 0;
}

static volatile bool spawn_returned = false;

static void launch_event(size_t id, pmix_status_t status, const pmix_proc_t *source,
                         pmix_info_t info[], size_t ninfo, pmix_info_t *results, size_t nresults,
                         pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id;
    (void) source;
    (void) info;
    (void) ninfo;
    (void) results;
    (void) nresults;
    printf("SPWN EVENT %s %s\n", PMIx_Error_string(status), spawn_returned ? "AFTER" : "BEFORE");
    fflush(stdout);
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* spawn one job, and say what we were told about its launch */
static int show_events(const char *cmd, const char *self)
{
    pmix_status_t codes[] = {PMIX_ERR_JOB_FAILED_TO_LAUNCH, PMIX_LAUNCH_COMPLETE,
                             PMIX_EVENT_JOB_START, PMIX_READY_FOR_DEBUG};
    bool client = (NULL != getenv("PMIX_NAMESPACE"));
    bool stop = (0 == strcmp(cmd, "stop"));
    pmix_nspace_t nspace;
    pmix_info_t info;
    pmix_app_t *app;
    pmix_status_t rc;
    size_t n;

    rc = client ? PMIx_Init(&myproc, NULL, 0) : PMIx_tool_init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        printf("SPWN FAIL events-init 0 %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* a handler for each: they are not delivered to a default handler */
    for (n = 0; n < sizeof(codes) / sizeof(codes[0]); n++) {
        PMIx_Register_event_handler(&codes[n], 1, NULL, 0, launch_event, NULL, NULL);
    }

    PMIX_APP_CREATE(app, 1);
    app->cmd = strdup(stop ? self : cmd);
    app->maxprocs = 1;
    PMIx_Argv_append_nosize(&app->argv, app->cmd);
    if (stop) {
        PMIx_Argv_append_nosize(&app->argv, "--hold");
        PMIx_Argv_append_nosize(&app->argv, "1");
    }
    PMIX_INFO_LOAD(&info, PMIX_DEBUG_STOP_IN_INIT, NULL, PMIX_BOOL);
    rc = PMIx_Spawn(stop ? &info : NULL, stop ? 1 : 0, app, 1, nspace);
    spawn_returned = true;
    printf("SPWN SPAWNED %s\n", PMIx_Error_string(rc));
    fflush(stdout);
    PMIX_APP_FREE(app, 1);

    /* long enough for one that comes later */
    sleep(3);
    if (client) {
        PMIx_Finalize(NULL, 0);
    } else {
        PMIx_tool_finalize();
    }
    return 0;
}

int main(int argc, char **argv)
{
    pmix_proc_t procs[2];
    pmix_app_t *app;
    pmix_status_t rc;
    char nsp2[PMIX_MAX_NSLEN + 1];
    char selfpath[4096];
    const char *cmd = NULL, *events = NULL;
    ssize_t len;
    int iters = 25, kids = 2, hold = 0, napps = 1, nfailed = 0, i, n;
    size_t a;
    bool orphan = false;
    struct timespec t0, t1;

    for (n = 1; n < argc; n++) {
        if (0 == strcmp(argv[n], "--child")) {
            return be_child();
        } else if (0 == strcmp(argv[n], "--iters") && n + 1 < argc) {
            iters = atoi(argv[++n]);
        } else if (0 == strcmp(argv[n], "--kids") && n + 1 < argc) {
            kids = atoi(argv[++n]);
        } else if (0 == strcmp(argv[n], "--apps") && n + 1 < argc) {
            napps = atoi(argv[++n]);
        } else if (0 == strcmp(argv[n], "--orphan")) {
            /* spawn children that will connect back to us, and then leave
             * without ever joining that connect.  A collective cannot
             * complete without every participant, so the children are stuck
             * unless the runtime ends the fence when we die. */
            orphan = true;
        } else if (0 == strcmp(argv[n], "--hold") && n + 1 < argc) {
            hold = atoi(argv[++n]);
        } else if (0 == strcmp(argv[n], "--cmd") && n + 1 < argc) {
            cmd = argv[++n];
        } else if (0 == strcmp(argv[n], "--events") && n + 1 < argc) {
            events = argv[++n];
        } else {
            fprintf(stderr, "usage: %s [--iters N] [--kids N] [--apps N] "
                            "[--child] [--hold S] [--orphan] [--cmd PATH] "
                            "[--events PATH|stop]\n", argv[0]);
            return 1;
        }
    }

    if (0 < hold) {
        if (PMIX_SUCCESS != (rc = PMIx_Init(&myproc, NULL, 0))) {
            printf("SPWN FAIL hold-init 0 %s\n", PMIx_Error_string(rc));
            fflush(stdout);
            return 1;
        }
        whereami("HOLD", myproc.nspace);
        sleep((unsigned) hold);
        PMIx_Finalize(NULL, 0);
        return 0;
    }

    /* The child is this same binary, and the spawn names it by absolute path
     * because /tmp and the cwd are per-container while the install volume is
     * shared - so the path has to be one that resolves on whatever node the
     * child is mapped onto. */
    len = readlink("/proc/self/exe", selfpath, sizeof(selfpath) - 1);
    if (0 >= len) {
        printf("SPWN FAIL self-path 0 cannot read /proc/self/exe\n");
        fflush(stdout);
        return 1;
    }
    selfpath[len] = '\0';

    if (NULL != events) {
        return show_events(events, selfpath);
    }

    if (PMIX_SUCCESS != (rc = PMIx_Init(&myproc, NULL, 0))) {
        printf("SPWN FAIL parent-init 0 %s\n", PMIx_Error_string(rc));
        fflush(stdout);
        return 1;
    }
    whereami("PARENT", NULL);

    for (i = 0; i < iters; i++) {
        clock_gettime(CLOCK_MONOTONIC, &t0);

        PMIX_APP_CREATE(app, (size_t) napps);
        for (a = 0; a < (size_t) napps; a++) {
            app[a].cmd = strdup((NULL == cmd) ? selfpath : cmd);
            app[a].maxprocs = kids;
            PMIX_ARGV_APPEND(rc, app[a].argv, app[a].cmd);
            if (NULL == cmd) {
                PMIX_ARGV_APPEND(rc, app[a].argv, "--child");
            }
        }
        rc = PMIx_Spawn(NULL, 0, app, (size_t) napps, nsp2);
        PMIX_APP_FREE(app, (size_t) napps);
        if (PMIX_SUCCESS != rc) {
            /* Report and carry on, rather than leaving.  A caller that walks
             * out on a failed spawn is not what an application does - mpi4py
             * catches the error and runs the next test - and it changes what
             * is under test: an earlier child of this rank may still be
             * parked in PMIx_Connect waiting for us, and abandoning it turns
             * every later measurement into a study of that. */
            printf("SPWN FAIL spawn %d %s\n", i, PMIx_Error_string(rc));
            fflush(stdout);
            ++nfailed;
            continue;
        }

        if (NULL != cmd) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            printf("SPWN ITER %d OK %s %.3f\n", i, nsp2,
                   (double) (t1.tv_sec - t0.tv_sec) +
                       1.0e-9 * (double) (t1.tv_nsec - t0.tv_nsec));
            fflush(stdout);
            continue;
        }

        if (orphan) {
            printf("SPWN ORPHANED %d %s\n", i, nsp2);
            fflush(stdout);
            continue;
        }
        /* Name THIS rank, never a wildcard.  It has to agree exactly with
         * what the child asks for - the child connects to the proc named by
         * PMIX_PARENT_ID - and PMIx compares participant lists literally, so
         * "nspace/0" and "nspace/WILDCARD" are different sets.  A mismatch is
         * not a slow connect; it matches nothing and blocks both halves
         * forever.  A wildcard would also demand every rank of this job join
         * a connect the others are not making, each being off spawning
         * children of its own. */
        PMIX_PROC_LOAD(&procs[0], myproc.nspace, myproc.rank);
        PMIX_PROC_LOAD(&procs[1], nsp2, PMIX_RANK_WILDCARD);
        if (PMIX_SUCCESS != (rc = PMIx_Connect(procs, 2, NULL, 0))) {
            printf("SPWN FAIL connect %d %s\n", i, PMIx_Error_string(rc));
            fflush(stdout);
            return 11;
        }
        if (PMIX_SUCCESS != (rc = PMIx_Disconnect(procs, 2, NULL, 0))) {
            printf("SPWN FAIL disconnect %d %s\n", i, PMIx_Error_string(rc));
            fflush(stdout);
            return 12;
        }

        clock_gettime(CLOCK_MONOTONIC, &t1);
        printf("SPWN ITER %d OK %s %.3f\n", i, nsp2,
               (double) (t1.tv_sec - t0.tv_sec) + 1.0e-9 * (double) (t1.tv_nsec - t0.tv_nsec));
        fflush(stdout);
    }

    printf("SPWN DONE %d (%d spawns failed)\n", iters, nfailed);
    fflush(stdout);
    PMIx_Finalize(NULL, 0);
    return 0;
}
