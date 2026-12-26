/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * childout -- spawn a job on a named node, and let its output go wherever
 * output of a spawned job goes.
 *
 *   childout <host> [file]
 *       Rank 0 spawns one process on <host> that writes CHILD-OUT to its
 *       stdout and CHILD-ERR to its stderr, asking for its output in "file"
 *       when one is given, and waits for that job to end.
 *
 * Why this needs the swarm.  The output of a spawned job follows its
 * parent's, to a tool that may be attached to any daemon.  The tool, the
 * parent and the child have to be on three different nodes for all of the
 * child's output to depend on the DVM master knowing where that tool is: a
 * daemon hands its own processes' output to the tools attached to it
 * whatever the master knows.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pmix.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int ended = 0;

static void job_ended(size_t id, pmix_status_t status, const pmix_proc_t *source,
                      pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id;
    (void) status;
    (void) source;
    (void) info;
    (void) ninfo;
    (void) results;
    (void) nresults;

    pthread_mutex_lock(&lock);
    ended = 1;
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

static int spawn_child(const char *host, const char *file)
{
    char *argv[] = {"sh", "-c", "echo CHILD-OUT; echo CHILD-ERR 1>&2", NULL};
    pmix_status_t code = PMIX_EVENT_JOB_END, rc;
    pmix_info_t jinfo[2], ainfo;
    pmix_nspace_t child;
    struct timespec until;
    pmix_app_t app;
    size_t n = 0;
    int waited = 0;

    rc = PMIx_Register_event_handler(&code, 1, NULL, 0, job_ended, NULL, NULL);
    if (0 > rc) {
        fprintf(stderr, "ERROR register: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup("/bin/sh");
    app.argv = PMIx_Argv_copy(argv);
    app.maxprocs = 1;
    PMIX_INFO_LOAD(&ainfo, PMIX_HOST, host, PMIX_STRING);
    app.info = &ainfo;
    app.ninfo = 1;
    PMIX_INFO_LOAD(&jinfo[n], PMIX_NOTIFY_COMPLETION, NULL, PMIX_BOOL);
    ++n;
    if (NULL != file) {
        PMIX_INFO_LOAD(&jinfo[n], PMIX_IOF_OUTPUT_TO_FILE, file, PMIX_STRING);
        ++n;
    }
    rc = PMIx_Spawn(jinfo, n, &app, 1, child);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Spawn: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* our own job's end can take the tool with it, so outlive the child */
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 20;
    pthread_mutex_lock(&lock);
    while (0 == ended && 0 == waited) {
        waited = pthread_cond_timedwait(&cond, &lock, &until);
    }
    pthread_mutex_unlock(&lock);
    printf("CHILDOUT-DONE %s\n", (0 == ended) ? "timeout" : "ended");
    return 0;
}

int main(int argc, char **argv)
{
    pmix_proc_t me;
    pmix_status_t rc;
    int ret = 0;

    if (2 > argc) {
        fprintf(stderr, "usage: childout <host> [file]\n");
        return 2;
    }
    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    if (0 == me.rank) {
        ret = spawn_child(argv[1], (2 < argc) ? argv[2] : NULL);
    }
    PMIx_Finalize(NULL, 0);
    return ret;
}
