/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Elastic-DVM test client.
 *
 * Connects to a running PRRTE DVM as a PMIx tool, registers handlers for the
 * two DVM size-change completion events, and issues a grow or shrink request
 * naming a node list.  It then waits for the directed PMIX_DVM_IS_READY
 * (success) or PMIX_ERR_DVM_MOD (failure) event so the two-phase completion
 * contract can be observed end to end.
 *
 *   elastic grow       <node[:slots],...>   # PMIX_ALLOC_NEW     + NODE_LIST
 *   elastic shrink     <node,...>           # PMIX_ALLOC_RELEASE + NODE_LIST
 *   elastic extend     <num-nodes|node,...> # PMIX_ALLOC_EXTEND  + NUM_NODES/NODE_LIST
 *   elastic new        <num-nodes|node,...> # PMIX_ALLOC_NEW     + NUM_NODES/NODE_LIST
 *   elastic release    <num-nodes>          # PMIX_ALLOC_RELEASE + NUM_NODES
 *   elastic release-id <alloc-id>           # PMIX_ALLOC_RELEASE + ALLOC_ID
 *   elastic cancel     <req-id>             # PMIX_ALLOC_REQ_CANCEL + ALLOC_REQ_ID
 *   elastic cancel-id  <alloc-id>           # PMIX_ALLOC_REQ_CANCEL + ALLOC_ID
 *   elastic activate   <host-spec>          # PMIX_ALLOC_ACTIVATE + HOST
 *   elastic spawnalloc <node[:slots],...> -- <cmd>
 *                                          # PMIx_Spawn carrying PMIX_SPAWN_ALLOC
 *
 *   --req-id <id>   request id to send (default "elastic-test"); "cancel"
 *                   names the request to cancel this way too
 *   --hostfile <f>  hostfile to send as PMIX_HOSTFILE (activate only; may be
 *                   given with or instead of the host spec, which is then "")
 *   --leave         once the spawned job is running, leave at once rather
 *                   than waiting for it to end (spawnalloc only): what a
 *                   launcher that detaches does. The allocation the spawn
 *                   obtained is the job's, so it must outlive this tool
 *   --alloc-dir <d> directive for the spawn-carried request (spawnalloc only):
 *                   new (default), extend, release, reaquire, or "none" to
 *                   leave the directive out and see the request refused
 *   --wait          wait for the phase-two completion event
 *   --no-wait       do not
 *   --wait-secs <n> how long to wait for it (default 60, or
 *                   $ELASTIC_WAIT_SECS). Under ras/slurm an extend answers
 *                   phase one as soon as Slurm has QUEUED the job, so the
 *                   wait includes however long it stays queued - which is
 *                   why contrib/slurmswarm sets the variable
 *   --alloc-id <id> the allocation an extend extends (extend only), beside
 *                   what it asks for. A scheduler reads an extend naming no
 *                   allocation as one of the requester's own session
 *   --time <spec>   PMIX_ALLOC_TIME: how long the allocation may run, as
 *                   [[[[months:]days:]hours:]minutes:]seconds (new and
 *                   extend). For extend, "-" as the nodes asks for no more
 *                   of them - more time alone
 *   --time-limit <spec>
 *                   PMIX_ALLOC_TIME_LIMIT: the limit an existing allocation
 *                   is to have from now on (extend and release-id), where
 *                   the PMIx defines it. With release-id, --time gives time
 *                   back instead, taken off the limit
 *   --nodes <list>  release only these nodes of the allocation (release-id
 *                   only): PMIX_ALLOC_NODE_LIST beside the PMIX_ALLOC_ID
 *   --hold <n>      stay connected n seconds once done before finalizing.
 *                   Without a scheduler an allocation lives as long as the
 *                   namespace it was made for, which is this tool's, so a
 *                   grant to be released in part later has to be held open
 *                   by its requester, unless --child-sep true says
 *                   otherwise. One a scheduler grants stands on its own
 *                   unless --child-sep false is given
 *   --child-sep <true|false>
 *                   PMIX_ALLOC_CHILD_SEP (new only): whether the allocation
 *                   outlives this tool
 *   --inherit <none|child|default|child-default>
 *                   PMIX_ALLOC_INHERITANCE (new only): what becomes of the
 *                   allocation's nodes when it ends. "none" and "child"
 *                   give them back to whoever granted them - under a
 *                   scheduler, the DVM shrinks off them - where the
 *                   default leaves them in the DVM's general pool
 *   --pull-output   with --with-job: once granted, ask for the job's
 *                   output and print each line as "IOF <line>" on stdout,
 *                   as a launcher that stays to watch its job would. A
 *                   tool can do that only if it is connected to the DVM
 *                   that runs the job
 *   --with-job      the command after "--" is a job for the allocation
 *                   itself (new only): it goes on the request as
 *                   PMIX_SESSION_APP, one proc, rather than being spawned
 *                   into the allocation once it is granted. The allocation
 *                   then lasts as long as that job. It runs in this
 *                   tool's working directory
 *   --cancel-after-grant
 *                   once phase two reports the grow done, cancel the request
 *                   by its own req-id from this same job. There is nothing
 *                   left to cancel, and the answer says so: PMIX_ERR_EXISTS
 *                   with the PMIX_ALLOC_ID to release instead
 *
 * A req_id names a request only to the job that made it, and every run of
 * this tool is a job of its own - so "cancel <req-id>" from a second run
 * finds nothing. "cancel-id" names the request by the PMIX_ALLOC_ID its
 * phase one returned (">>> ALLOC_ID <id>"), which any process allowed to
 * may use.
 *
 * The last five forms exist for the resource managers that serve a size
 * change by talking to a scheduler -- ras/slurm is the one in tree.  A grow
 * it serves may name a count, and then which nodes it lands on is the
 * scheduler's choice, or the nodes themselves, and then the scheduler queues
 * until they are free.  The two grow directives may or may not differ to an
 * RM; ras/slurm treats them as synonyms.
 *
 * Phase two is waited for by default, but not for "cancel", which is answered
 * in full by phase one.
 *
 * An extend is waited for like the rest.  It did not used to be: its nodes
 * join the general pool rather than a reservation (ras/slurm deliberately
 * leaves node->session NULL), and the directed event is addressed to the
 * requestor recorded on a *session*, so there was nothing to wait for.
 * ras/slurm now records the requestor on the session that tracks the
 * allocation and answers phase one with PMIX_OPERATION_IN_PROGRESS, because
 * a grant is not usable nodes until daemons are up on them -- so the
 * PMIX_DVM_IS_READY is the answer, exactly as it is for a grow.  Outside
 * elastic mode no campaign is recorded and phase one stays terminal; use
 * --no-wait there rather than burning the timeout.
 *
 * "activate" is the odd one out: it asks for nothing new at all, only that a
 * daemon be started on nodes the DVM's allocation ALREADY holds but is not
 * spanning (a --prtemca prte_max_vm_size cap leaves such nodes behind, and so
 * does a shrink).  It is therefore the one size change permitted where a
 * scheduler owns the allocation.  Its nodes are named with PMIX_HOST -- the
 * same syntax "--activate" takes on a command line, including "+all", "+n<K>"
 * and "file=<path>" -- and/or with PMIX_HOSTFILE.  Like an extend it answers
 * phase one as soon as the request is granted and reports the daemons through
 * the phase-two event, so it is waited for the same way.
 *
 * A grow may be followed by "-- <cmd> [args...]", in which case the tool
 * spawns that command INTO THE RESERVATION the grow just created, using the
 * PMIX_ALLOC_ID the request handed back and PMIX_SPAWN_TARGET to name it.
 * That is the only way to place a job on a freshly grown node: grown nodes
 * join the new reservation rather than the default pool, so a plain
 * "prun --host <grown-node>" has no allocation to map onto and fails.
 *
 * "spawnalloc" does that whole sequence as ONE call: the spawn carries the
 * allocation request in PMIX_SPAWN_ALLOC, and the host obtains the
 * allocation, waits for it, points the job at it and launches - or, if the
 * allocation is refused, fails the spawn with PMIX_ERR_JOB_ALLOC_FAILED
 * having launched nothing.  It is the "grow, read the id, spawn into it"
 * dance above with the caller taken out of the middle, so the two are worth
 * comparing: this one has no window in which the resources are held by
 * nobody's job.
 *
 * ELASTIC_TOOL_NSPACE in the environment names the tool, with rank 0, for a
 * server that accepts only tools that name themselves - a scheduler, asked
 * directly rather than through the DVM.
 *
 * Build: gcc -o elastic elastic.c -lpmix
 */

#include <pmix.h>
#include <pmix_tool.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

/* tiny lock so the main thread can block on async callbacks */
typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    volatile int active;
    pmix_status_t status;
} lock_t;

static void lock_init(lock_t *l) {
    pthread_mutex_init(&l->mtx, NULL);
    pthread_cond_init(&l->cond, NULL);
    l->active = 1;
    l->status = PMIX_SUCCESS;
}
static void lock_wait(lock_t *l) {
    pthread_mutex_lock(&l->mtx);
    while (l->active) {
        pthread_cond_wait(&l->cond, &l->mtx);
    }
    pthread_mutex_unlock(&l->mtx);
}
static void lock_wake(lock_t *l, pmix_status_t st) {
    pthread_mutex_lock(&l->mtx);
    l->status = st;
    l->active = 0;
    pthread_cond_signal(&l->cond);
    pthread_mutex_unlock(&l->mtx);
}

static lock_t complete_lock;     /* fired by the DVM_IS_READY / ERR_DVM_MOD handler */
static lock_t jobend_lock;       /* fired by the PMIX_EVENT_JOB_END handler */
static pmix_proc_t myproc;
/* PMIX_ALLOC_ID of the reservation the grow created - the handle a later
 * spawn needs in order to target those nodes */
static char alloc_id[PMIX_MAX_KEYLEN + 1];
/* the namespace of the job a new allocation was asked for with, from the
 * answer - what --pull-output asks for the output of */
static char job_nspace[PMIX_MAX_NSLEN + 1];

/* this host's clock at a step; comparable to PMIX_ALLOC_GRANT_TIME and
 * PMIX_ALLOC_SUBMIT_TIME where the nodes share a clock */
static void print_clock(const char *what) {
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(stderr, ">>> %s AT %ld.%06ld\n", what, (long) ts.tv_sec, ts.tv_nsec / 1000);
}

/* handler registration callback */
static void reg_cb(pmix_status_t status, size_t evref, void *cbdata) {
    lock_t *l = (lock_t *) cbdata;
    (void) evref;
    lock_wake(l, status);
}

/* allocation-request response (phase one: acceptance) */
static void alloc_cb(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                     void *cbdata, pmix_release_cbfunc_t release_fn, void *release_cbdata) {
    lock_t *l = (lock_t *) cbdata;
    size_t n;
    fprintf(stderr, ">>> PHASE 1 (acceptance): allocation request returned %s\n",
            PMIx_Error_string(status));
    print_clock("PHASE 1");
    for (n = 0; n < ninfo; n++) {
        if (PMIX_STRING == info[n].value.type) {
            fprintf(stderr, "      info[%zu] %s = %s\n", n, info[n].key,
                    info[n].value.data.string);
            /* remember the reservation handle so we can spawn into it */
            if (PMIX_CHECK_KEY(&info[n], PMIX_ALLOC_ID) &&
                NULL != info[n].value.data.string) {
                snprintf(alloc_id, sizeof(alloc_id), "%s",
                         info[n].value.data.string);
                /* the info keys print as their PMIx attribute strings
                 * ("pmix.alloc.id"), so name it once in a stable form a
                 * caller can grep for */
                fprintf(stderr, ">>> ALLOC_ID %s\n", alloc_id);
            }
            if (PMIX_CHECK_KEY(&info[n], PMIX_NSPACE) &&
                NULL != info[n].value.data.string) {
                snprintf(job_nspace, sizeof(job_nspace), "%s",
                         info[n].value.data.string);
            }
        } else {
            fprintf(stderr, "      info[%zu] key=%s\n", n, info[n].key);
        }
    }
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    lock_wake(l, status);
}

/* --pull-output: a line of the job's output */
static void iof_cb(size_t iofhdlr, pmix_iof_channel_t channel,
                   pmix_proc_t *source, pmix_byte_object_t *payload,
                   pmix_info_t info[], size_t ninfo)
{
    (void) iofhdlr; (void) channel; (void) source; (void) info; (void) ninfo;

    if (NULL != payload && NULL != payload->bytes && 0 < payload->size) {
        fprintf(stdout, "IOF %.*s", (int) payload->size, payload->bytes);
        fflush(stdout);
    }
}

/* phase two: the directed completion event */
static void completion_evh(size_t evhdlr_id, pmix_status_t status,
                           const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                           pmix_info_t results[], size_t nresults,
                           pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata) {
    size_t n;
    (void) evhdlr_id; (void) source; (void) results; (void) nresults;

    fprintf(stderr, "\n>>> PHASE 2 (completion): received event %s (%d)\n",
            PMIx_Error_string(status), status);
    print_clock("PHASE 2");
    for (n = 0; n < ninfo; n++) {
        fprintf(stderr, "      payload[%zu] key=%s\n", n, info[n].key);
        if (PMIX_CHECK_KEY(&info[n], PMIX_ALLOC_GRANT_TIME) &&
            PMIX_TIMEVAL == info[n].value.type) {
            fprintf(stderr, ">>> GRANT_TIME %ld.%06ld\n", (long) info[n].value.data.tv.tv_sec,
                    (long) info[n].value.data.tv.tv_usec);
        }
        if (PMIX_CHECK_KEY(&info[n], PMIX_ALLOC_SUBMIT_TIME) &&
            PMIX_TIMEVAL == info[n].value.type) {
            fprintf(stderr, ">>> SUBMIT_TIME %ld.%06ld\n", (long) info[n].value.data.tv.tv_sec,
                    (long) info[n].value.data.tv.tv_usec);
        }
    }
    if (PMIX_DVM_IS_READY == status) {
        fprintf(stderr, ">>> SUCCESS: the DVM now reflects the requested size\n");
    } else if (PMIX_ERR_DVM_MOD == status) {
        fprintf(stderr, ">>> FAILURE: the DVM modification did not happen\n");
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
    lock_wake(&complete_lock, status);
}

/* the spawned job finished */
static void jobend_evh(size_t evhdlr_id, pmix_status_t status,
                       const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                       pmix_info_t results[], size_t nresults,
                       pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata) {
    (void) evhdlr_id; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    fprintf(stderr, ">>> spawned job ended: %s\n", PMIx_Error_string(status));
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
    lock_wake(&jobend_lock, status);
}

/* Spawn a job onto the nodes of the reservation this tool just created.
 * Returns 0 on success. The reservation is named by PMIX_SPAWN_TARGET; the
 * HNP validates that we own it, resolves it to the session, and maps only
 * onto its nodes - so a proc landing at all proves those nodes are usable
 * (in particular, that they have a topology). */
static int spawn_into_reservation(char **cmd) {
    pmix_app_t app;
    pmix_info_t jinfo[2];
    pmix_nspace_t nspace;
    pmix_status_t rc, code = PMIX_EVENT_JOB_END;
    lock_t reglock;
    bool flag = true;
    int n;

    if ('\0' == alloc_id[0]) {
        fprintf(stderr, ">>> FAILURE: the grow returned no PMIX_ALLOC_ID to spawn into\n");
        return 1;
    }

    lock_init(&jobend_lock);
    lock_init(&reglock);
    PMIx_Register_event_handler(&code, 1, NULL, 0, jobend_evh, reg_cb, &reglock);
    lock_wait(&reglock);

    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup(cmd[0]);
    for (n = 0; NULL != cmd[n]; n++) {
        PMIx_Argv_append_nosize(&app.argv, cmd[n]);
    }
    app.maxprocs = 1;

    PMIX_INFO_LOAD(&jinfo[0], PMIX_SPAWN_TARGET, alloc_id, PMIX_STRING);
    PMIX_INFO_LOAD(&jinfo[1], PMIX_NOTIFY_COMPLETION, &flag, PMIX_BOOL);

    fprintf(stderr, "spawning [%s] into reservation %s ...\n", cmd[0], alloc_id);
    rc = PMIx_Spawn(jinfo, 2, &app, 1, nspace);
    PMIX_APP_DESTRUCT(&app);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, ">>> FAILURE: spawn into %s returned %s\n",
                alloc_id, PMIx_Error_string(rc));
        return 1;
    }
    fprintf(stderr, ">>> SPAWNED %s into reservation %s\n", nspace, alloc_id);

    /* bounded wait for the job to finish so a caller can inspect its work */
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 60;
        pthread_mutex_lock(&jobend_lock.mtx);
        while (jobend_lock.active) {
            if (ETIMEDOUT == pthread_cond_timedwait(&jobend_lock.cond,
                                                    &jobend_lock.mtx, &ts)) {
                fprintf(stderr, ">>> TIMEOUT: spawned job did not end within 60s\n");
                break;
            }
        }
        pthread_mutex_unlock(&jobend_lock.mtx);
    }
    return 0;
}

/* Spawn a job whose allocation request rides along on the spawn itself.
 *
 * The whole request goes into PMIX_SPAWN_ALLOC as an array of pmix_info_t:
 * the directive first (PMIX_ALLOC_REQ_DIRECTIVE - the allocation API takes
 * it as a parameter, and there is no parameter here), then exactly the info
 * a standalone request would have carried.  The host does the rest, and
 * either the spawn succeeds on resources it obtained, or it fails with
 * PMIX_ERR_JOB_ALLOC_FAILED having allocated nothing.
 *
 * Returns 0 on success.
 */
static int spawn_with_alloc(const char *nodes, const char *req_id,
                            const char *dirname, bool leave, char **cmd) {
    pmix_app_t app;
    pmix_info_t jinfo[2], *areq;
    pmix_data_array_t darray;
    pmix_nspace_t nspace;
    pmix_alloc_directive_t directive = PMIX_ALLOC_NEW;
    pmix_status_t rc, code = PMIX_EVENT_JOB_END;
    lock_t reglock;
    bool flag = true;
    size_t nareq = 3;
    int n;

    lock_init(&jobend_lock);
    lock_init(&reglock);
    PMIx_Register_event_handler(&code, 1, NULL, 0, jobend_evh, reg_cb, &reglock);
    lock_wait(&reglock);

    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup(cmd[0]);
    for (n = 0; NULL != cmd[n]; n++) {
        PMIx_Argv_append_nosize(&app.argv, cmd[n]);
    }
    app.maxprocs = 1;

    /* --alloc-dir names the directive, so the two ways a request can be
     * refused are reachable: one no module will serve, and one that names no
     * directive at all (which is not an allocation failure but a malformed
     * request, and answers differently) */
    if (NULL != dirname) {
        if (0 == strcmp(dirname, "extend")) {
            directive = PMIX_ALLOC_EXTEND;
        } else if (0 == strcmp(dirname, "release")) {
            directive = PMIX_ALLOC_RELEASE;
        } else if (0 == strcmp(dirname, "reaquire")) {
            directive = PMIX_ALLOC_REAQUIRE;
        } else if (0 == strcmp(dirname, "none")) {
            nareq = 2;      /* omit the directive element entirely */
        } else if (0 != strcmp(dirname, "new")) {
            fprintf(stderr, "unknown --alloc-dir '%s'\n", dirname);
            return 1;
        }
    }

    PMIX_INFO_CREATE(areq, nareq);
    n = 0;
    if (3 == nareq) {
        PMIX_INFO_LOAD(&areq[n++], PMIX_ALLOC_REQ_DIRECTIVE, &directive, PMIX_ALLOC_DIRECTIVE);
    }
    PMIX_INFO_LOAD(&areq[n++], PMIX_ALLOC_NODE_LIST, nodes, PMIX_STRING);
    PMIX_INFO_LOAD(&areq[n], PMIX_ALLOC_REQ_ID, req_id, PMIX_STRING);
    darray.type = PMIX_INFO;
    darray.size = nareq;
    darray.array = areq;
    PMIX_INFO_LOAD(&jinfo[0], PMIX_SPAWN_ALLOC, &darray, PMIX_DATA_ARRAY);
    PMIX_INFO_FREE(areq, nareq);
    PMIX_INFO_LOAD(&jinfo[1], PMIX_NOTIFY_COMPLETION, &flag, PMIX_BOOL);

    fprintf(stderr, "spawning [%s] with an allocation request for [%s] ...\n",
            cmd[0], nodes);
    rc = PMIx_Spawn(jinfo, 2, &app, 1, nspace);
    PMIX_APP_DESTRUCT(&app);
    PMIX_INFO_DESTRUCT(&jinfo[0]);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, ">>> SPAWN FAILED: %s\n", PMIx_Error_string(rc));
        if (PMIX_ERR_JOB_ALLOC_FAILED == rc) {
            /* the outcome this attribute exists to make tellable apart: the
             * allocation was refused, so nothing was launched */
            fprintf(stderr, ">>> ALLOCATION REFUSED\n");
        } else if (PMIX_ERR_BAD_PARAM == rc) {
            /* the request itself was malformed - nothing was asked of any
             * allocator, which is a different thing from being refused */
            fprintf(stderr, ">>> REQUEST REJECTED\n");
        }
        return 1;
    }
    fprintf(stderr, ">>> SPAWNED %s on its own allocation\n", nspace);
    if (leave) {
        /* detach: the job carries on without us, and so must its allocation */
        fprintf(stderr, ">>> LEAVING while the job runs\n");
        return 0;
    }

    /* bounded wait for the job to finish so a caller can inspect its work */
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 60;
        pthread_mutex_lock(&jobend_lock.mtx);
        while (jobend_lock.active) {
            if (ETIMEDOUT == pthread_cond_timedwait(&jobend_lock.cond,
                                                    &jobend_lock.mtx, &ts)) {
                fprintf(stderr, ">>> TIMEOUT: spawned job did not end within 60s\n");
                break;
            }
        }
        pthread_mutex_unlock(&jobend_lock.mtx);
    }
    return 0;
}

static void usage(const char *me) {
    fprintf(stderr,
            "usage: %s <op> <arg> [--req-id <id>] [--wait|--no-wait] [-- <cmd> ...]\n"
            "  grow       <node[:slots],...>   PMIX_ALLOC_NEW     + NODE_LIST\n"
            "  shrink     <node,...>           PMIX_ALLOC_RELEASE + NODE_LIST\n"
            "  extend     <num-nodes|node,...> PMIX_ALLOC_EXTEND  + NUM_NODES/NODE_LIST\n"
            "  new        <num-nodes|node,...> PMIX_ALLOC_NEW     + NUM_NODES/NODE_LIST\n"
            "  release    <num-nodes>          PMIX_ALLOC_RELEASE + NUM_NODES\n"
            "  release-id <alloc-id>           PMIX_ALLOC_RELEASE + ALLOC_ID\n"
            "  cancel     <req-id>             PMIX_ALLOC_REQ_CANCEL + ALLOC_REQ_ID\n"
            "  cancel-id  <alloc-id>           PMIX_ALLOC_REQ_CANCEL + ALLOC_ID\n"
            "  activate   <host-spec>          PMIX_ALLOC_ACTIVATE + HOST\n"
            "  spawnalloc <node[:slots],...>   PMIx_Spawn + PMIX_SPAWN_ALLOC\n"
            "                                  (needs \"-- <cmd>\")\n"
            "\n"
            "Every op but the cancels waits for the phase-two completion event,\n"
            "for --wait-secs <n> (default 60); --no-wait is what a DVM outside\n"
            "elastic mode needs. --cancel-after-grant then cancels the request\n"
            "by its own req-id. --nodes <list> makes release-id release only\n"
            "those nodes; --hold <n> stays connected n seconds once done.\n"
            "--alloc-id <id> names the allocation an extend extends, and\n"
            "--time <spec> how long a new or extended allocation may run;\n"
            "\"-\" as an extend's nodes asks for none. --leave makes spawnalloc\n"
            "leave as soon as its job is running. --child-sep <true|false> says\n"
            "whether a new allocation outlives this tool, and --inherit <none|\n"
            "child|default|child-default> what becomes of its nodes when it\n"
            "ends. --with-job puts the\n"
            "command after \"--\" on a new request, as the job it is for;\n"
            "--pull-output then prints that job's output, as \"IOF <line>\".\n", me);
}

int main(int argc, char **argv) {
    pmix_status_t rc;
    pmix_info_t *info;
    size_t ninfo = 2;
    pmix_alloc_directive_t directive;
    pmix_status_t codes[2];
    lock_t reglock;
    lock_t alloclock;
    const char *op, *arg, *req_id = "elastic-test";
    const char *hostfile = NULL;
    const char *alloc_dir = NULL;
    char **spawn_cmd = NULL;
    uint64_t num_nodes = 0;
    bool by_count = false;
    bool wait_phase2 = true;
    int wait_opt = -1;          /* an explicit --wait/--no-wait, if given */
    long wait_secs = 60;
    bool send_req_id = true;
    bool cancel_after_grant = false;
    const char *rel_nodes = NULL;
    const char *ext_alloc_id = NULL;
    const char *alloc_time = NULL;
    int child_sep = -1;         /* new: PMIX_ALLOC_CHILD_SEP, if given */
    int inherit = -1;           /* new: PMIX_ALLOC_INHERITANCE, if given */
    const char *time_limit = NULL;
    long hold_secs = 0;
    bool leave = false;         /* spawnalloc: do not wait for the job */
    bool with_job = false;      /* new: the command is the request's job */
    bool pull_output = false;   /* ...and print its output once granted */
    pmix_app_t *japp = NULL;
    const char *wait_env = getenv("ELASTIC_WAIT_SECS");
    int rcexit = 0, i;

    if (argc < 3) {
        usage(argv[0]);
        return 1;
    }
    op = argv[1];
    arg = argv[2];
    if (NULL != wait_env) {
        char *end;
        long w = strtol(wait_env, &end, 10);
        if ('\0' != *end || 0 >= w) {
            fprintf(stderr, "ELASTIC_WAIT_SECS must be a positive number of seconds\n");
            return 1;
        }
        wait_secs = w;
    }
    for (i = 3; i < argc; i++) {
        /* anything after "--" is a command to run on the grown nodes */
        if (0 == strcmp(argv[i], "--")) {
            if (i + 1 < argc) {
                spawn_cmd = &argv[i + 1];
            }
            break;
        }
        if (0 == strcmp(argv[i], "--req-id") && i + 1 < argc) {
            req_id = argv[++i];
        } else if (0 == strcmp(argv[i], "--hostfile") && i + 1 < argc) {
            hostfile = argv[++i];
        } else if (0 == strcmp(argv[i], "--child-sep") && i + 1 < argc) {
            ++i;
            if (0 == strcmp(argv[i], "true")) {
                child_sep = 1;
            } else if (0 == strcmp(argv[i], "false")) {
                child_sep = 0;
            } else {
                fprintf(stderr, "--child-sep takes true or false\n");
                return 1;
            }
        } else if (0 == strcmp(argv[i], "--inherit") && i + 1 < argc) {
            ++i;
#if defined(PMIX_ALLOC_INHERITANCE)
            if (0 == strcmp(argv[i], "none")) {
                inherit = PMIX_ALLOC_INHERIT_NONE;
            } else if (0 == strcmp(argv[i], "child")) {
                inherit = PMIX_ALLOC_INHERIT_CHILD;
            } else if (0 == strcmp(argv[i], "default")) {
                inherit = PMIX_ALLOC_INHERIT_DEFAULT;
            } else if (0 == strcmp(argv[i], "child-default")) {
                inherit = PMIX_ALLOC_INHERIT_CHILD_DEFAULT;
            } else {
                fprintf(stderr, "--inherit takes none, child, default or child-default\n");
                return 1;
            }
#else
            fprintf(stderr, "--inherit: this PMIx has no PMIX_ALLOC_INHERITANCE\n");
            return 1;
#endif
        } else if (0 == strcmp(argv[i], "--with-job")) {
            with_job = true;
        } else if (0 == strcmp(argv[i], "--pull-output")) {
            pull_output = true;
        } else if (0 == strcmp(argv[i], "--leave")) {
            leave = true;
        } else if (0 == strcmp(argv[i], "--alloc-dir") && i + 1 < argc) {
            alloc_dir = argv[++i];
        } else if (0 == strcmp(argv[i], "--wait")) {
            wait_opt = 1;
        } else if (0 == strcmp(argv[i], "--no-wait")) {
            wait_opt = 0;
        } else if (0 == strcmp(argv[i], "--cancel-after-grant")) {
            cancel_after_grant = true;
        } else if (0 == strcmp(argv[i], "--nodes") && i + 1 < argc) {
            rel_nodes = argv[++i];
        } else if (0 == strcmp(argv[i], "--alloc-id") && i + 1 < argc) {
            ext_alloc_id = argv[++i];
        } else if (0 == strcmp(argv[i], "--time") && i + 1 < argc) {
            alloc_time = argv[++i];
        } else if (0 == strcmp(argv[i], "--time-limit") && i + 1 < argc) {
            time_limit = argv[++i];
        } else if (0 == strcmp(argv[i], "--hold") && i + 1 < argc) {
            char *end;
            hold_secs = strtol(argv[++i], &end, 10);
            if ('\0' != *end || 0 > hold_secs) {
                fprintf(stderr, "--hold takes a number of seconds\n");
                return 1;
            }
        } else if (0 == strcmp(argv[i], "--wait-secs") && i + 1 < argc) {
            char *end;
            wait_secs = strtol(argv[++i], &end, 10);
            if ('\0' != *end || 0 >= wait_secs) {
                fprintf(stderr, "--wait-secs takes a positive number of seconds\n");
                return 1;
            }
        } else {
            fprintf(stderr, "unknown option '%s'\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    /* A grow is a NEW reservation that names the nodes to add: PRRTE adds them
     * to the pool and extends the DVM.  "extend" and "new" name either a count
     * for the resource manager to fill or the nodes themselves, whichever the
     * argument looks like. */
    if (0 == strcmp(op, "grow")) {
        directive = PMIX_ALLOC_NEW;
    } else if (0 == strcmp(op, "shrink")) {
        directive = PMIX_ALLOC_RELEASE;
    } else if (0 == strcmp(op, "extend") || 0 == strcmp(op, "new")) {
        directive = (0 == strcmp(op, "new")) ? PMIX_ALLOC_NEW : PMIX_ALLOC_EXTEND;
        by_count = (strspn(arg, "0123456789") == strlen(arg));
        if (by_count) {
            num_nodes = strtoull(arg, NULL, 10);
        }
    } else if (0 == strcmp(op, "release")) {
        directive = PMIX_ALLOC_RELEASE;
        by_count = true;
        num_nodes = strtoull(arg, NULL, 10);
    } else if (0 == strcmp(op, "release-id")) {
        directive = PMIX_ALLOC_RELEASE;
    } else if (0 == strcmp(op, "cancel")) {
        directive = PMIX_ALLOC_REQ_CANCEL;
        req_id = arg;
        wait_phase2 = false;
    } else if (0 == strcmp(op, "cancel-id")) {
        /* the allocation id alone: a req_id beside it would name a request
         * of this run's own job, which has none */
        directive = PMIX_ALLOC_REQ_CANCEL;
        send_req_id = false;
        wait_phase2 = false;
    } else if (0 == strcmp(op, "activate")) {
        directive = PMIX_ALLOC_ACTIVATE;
    } else if (0 == strcmp(op, "spawnalloc")) {
        /* no allocation request is issued from here at all - the request
         * rides on the spawn, which is the point */
        directive = PMIX_ALLOC_NEW;
        wait_phase2 = false;
        if (NULL == spawn_cmd) {
            fprintf(stderr, "spawnalloc needs a command: %s spawnalloc <nodes> -- <cmd>\n",
                    argv[0]);
            return 1;
        }
    } else {
        fprintf(stderr, "unknown op '%s'\n", op);
        usage(argv[0]);
        return 1;
    }
    /* an explicit --wait/--no-wait wins over the per-op default */
    if (0 <= wait_opt) {
        wait_phase2 = (1 == wait_opt);
    }
    if (0 <= child_sep && 0 != strcmp(op, "new")) {
        fprintf(stderr, "--child-sep goes only with new\n");
        return 1;
    }
    if (0 <= inherit && 0 != strcmp(op, "new")) {
        fprintf(stderr, "--inherit goes only with new\n");
        return 1;
    }
    if (with_job && (0 != strcmp(op, "new") || NULL == spawn_cmd)) {
        fprintf(stderr, "--with-job goes only with new, and needs \"-- <cmd>\"\n");
        return 1;
    }
    if (pull_output && !with_job) {
        fprintf(stderr, "--pull-output goes only with --with-job\n");
        return 1;
    }
    if (leave && 0 != strcmp(op, "spawnalloc")) {
        fprintf(stderr, "--leave goes only with spawnalloc\n");
        return 1;
    }
    if (NULL != rel_nodes && 0 != strcmp(op, "release-id")) {
        fprintf(stderr, "--nodes goes only with release-id\n");
        return 1;
    }
    if (NULL != ext_alloc_id && 0 != strcmp(op, "extend")) {
        fprintf(stderr, "--alloc-id goes only with extend\n");
        return 1;
    }
    if (NULL != alloc_time && 0 != strcmp(op, "extend") && 0 != strcmp(op, "new") &&
        0 != strcmp(op, "release-id")) {
        fprintf(stderr, "--time goes only with new, extend and release-id\n");
        return 1;
    }
    if (NULL != time_limit && 0 != strcmp(op, "extend") && 0 != strcmp(op, "release-id")) {
        fprintf(stderr, "--time-limit goes only with extend and release-id\n");
        return 1;
    }
#if !defined(PMIX_ALLOC_TIME_LIMIT)
    if (NULL != time_limit) {
        fprintf(stderr, "--time-limit: this PMIx has no PMIX_ALLOC_TIME_LIMIT\n");
        return 1;
    }
#endif

    /* Name the server explicitly when told to.  Rendezvous discovery finds
     * every tool's handle as well as the DVM's, so a case that leaves a prun
     * running while it grows or shrinks cannot connect at all - PMIx sees
     * two candidates and refuses to guess.  PRTE_DVM_URI is this harness's
     * spelling of what --dvm-uri does for a PRRTE tool; leave it unset and
     * discovery works exactly as before. */
    {
        char *duri = getenv("PRTE_DVM_URI");
        char *tns = getenv("ELASTIC_TOOL_NSPACE");
        pmix_rank_t trank = 0;
        pmix_info_t tinfo[3];
        size_t ntinfo = 0, t;

        if (NULL != duri) {
            PMIX_INFO_LOAD(&tinfo[ntinfo++], PMIX_SERVER_URI, duri, PMIX_STRING);
        }
        if (NULL != tns) {
            PMIX_INFO_LOAD(&tinfo[ntinfo++], PMIX_TOOL_NSPACE, tns, PMIX_STRING);
            PMIX_INFO_LOAD(&tinfo[ntinfo++], PMIX_TOOL_RANK, &trank, PMIX_PROC_RANK);
        }
        rc = PMIx_tool_init(&myproc, (0 < ntinfo) ? tinfo : NULL, ntinfo);
        for (t = 0; t < ntinfo; t++) {
            PMIX_INFO_DESTRUCT(&tinfo[t]);
        }
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    fprintf(stderr, "tool %s:%d connected to the DVM\n", myproc.nspace, myproc.rank);

    /* register for BOTH completion codes in one handler */
    lock_init(&complete_lock);
    lock_init(&reglock);
    codes[0] = PMIX_DVM_IS_READY;
    codes[1] = PMIX_ERR_DVM_MOD;
    PMIx_Register_event_handler(codes, 2, NULL, 0, completion_evh, reg_cb, &reglock);
    lock_wait(&reglock);
    /* Do not name the codes here.  Every case in run-tests.sh decides a
     * resize succeeded by finding PMIX_DVM_IS_READY in this tool's output,
     * and naming it on a line every run prints made that true of every run -
     * a failed grow included.  The only line that may name it is the one
     * reporting the event that actually arrived. */
    fprintf(stderr, "registered for the DVM size-change completion events\n");

    /* the spawn-carried form never issues a request of its own */
    if (0 == strcmp(op, "spawnalloc")) {
        rcexit = spawn_with_alloc(arg, req_id, alloc_dir, leave, spawn_cmd);
        goto done;
    }

    /* issue the size-change request.  Exactly one selector goes with the
     * request id: the node list, the node count, or the allocation id -- the
     * RM modules reject a request that carries more than one. */
    lock_init(&alloclock);
    if (0 == strcmp(op, "activate")) {
        /* the nodes are named as hosts, not as an allocation request: they
         * are already allocated, and nothing is being asked of a scheduler */
        ninfo = (NULL != hostfile) ? 3 : 2;
        PMIX_INFO_CREATE(info, ninfo);
        PMIX_INFO_LOAD(&info[0], PMIX_HOST, arg, PMIX_STRING);
        if (NULL != hostfile) {
            PMIX_INFO_LOAD(&info[1], PMIX_HOSTFILE, hostfile, PMIX_STRING);
        }
    } else if (0 == strcmp(op, "cancel")) {
        ninfo = 1;
        PMIX_INFO_CREATE(info, ninfo);
    } else if (0 == strcmp(op, "cancel-id")) {
        ninfo = 1;
        PMIX_INFO_CREATE(info, ninfo);
        PMIX_INFO_LOAD(&info[0], PMIX_ALLOC_ID, arg, PMIX_STRING);
    } else {
        /* the selector - unless an extend asks for no nodes ("-") - what
         * else was given, and the request id last */
        bool none = (0 == strcmp(op, "extend") && 0 == strcmp(arg, "-"));
        size_t k = 0;

        ninfo = (none ? 0 : 1) + (NULL != rel_nodes ? 1 : 0) + (NULL != ext_alloc_id ? 1 : 0) +
                (NULL != alloc_time ? 1 : 0) + (NULL != time_limit ? 1 : 0) +
                (0 <= child_sep ? 1 : 0) + (0 <= inherit ? 1 : 0) + (with_job ? 1 : 0) + 1;
        PMIX_INFO_CREATE(info, ninfo);
        if (0 == strcmp(op, "release-id")) {
            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_ID, arg, PMIX_STRING);
            if (NULL != rel_nodes) {
                PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_NODE_LIST, rel_nodes, PMIX_STRING);
            }
        } else if (none) {
            /* nothing but what the options say */
        } else if (by_count) {
            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_NUM_NODES, &num_nodes, PMIX_UINT64);
        } else {
            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_NODE_LIST, arg, PMIX_STRING);
        }
        if (NULL != ext_alloc_id) {
            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_ID, ext_alloc_id, PMIX_STRING);
        }
        if (NULL != alloc_time) {
            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_TIME, alloc_time, PMIX_STRING);
        }
        if (0 <= child_sep) {
            bool sep = (1 == child_sep);

            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_CHILD_SEP, &sep, PMIX_BOOL);
        }
#if defined(PMIX_ALLOC_INHERITANCE)
        if (0 <= inherit) {
            pmix_alloc_inheritance_t ih = (pmix_alloc_inheritance_t) inherit;

            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_INHERITANCE, &ih, PMIX_ALLOC_INHERIT);
        }
#endif
        if (with_job) {
            pmix_data_array_t jarray;
            int j;

            PMIX_APP_CREATE(japp, 1);
            japp->cmd = strdup(spawn_cmd[0]);
            for (j = 0; NULL != spawn_cmd[j]; j++) {
                PMIx_Argv_append_nosize(&japp->argv, spawn_cmd[j]);
            }
            japp->maxprocs = 1;
            /* where it runs, as prun says: the job may not be run by
             * anything that knows this tool's directory */
            {
                char cwd[4096];

                if (NULL != getcwd(cwd, sizeof(cwd))) {
                    japp->cwd = strdup(cwd);
                }
            }
            jarray.type = PMIX_APP;
            jarray.size = 1;
            jarray.array = japp;
            PMIX_INFO_LOAD(&info[k++], PMIX_SESSION_APP, &jarray, PMIX_DATA_ARRAY);
        }
#if defined(PMIX_ALLOC_TIME_LIMIT)
        if (NULL != time_limit) {
            PMIX_INFO_LOAD(&info[k++], PMIX_ALLOC_TIME_LIMIT, time_limit, PMIX_STRING);
        }
#endif
    }
    if (send_req_id) {
        PMIX_INFO_LOAD(&info[ninfo - 1], PMIX_ALLOC_REQ_ID, req_id, PMIX_STRING);
        fprintf(stderr, "requesting %s [%s] (req-id %s) ...\n", op, arg, req_id);
    } else {
        fprintf(stderr, "requesting %s [%s] ...\n", op, arg);
    }
    print_clock("REQUEST");
    rc = PMIx_Allocation_request_nb(directive, info, ninfo, alloc_cb, &alloclock);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(stderr, "PMIx_Allocation_request_nb failed immediately: %s\n",
                PMIx_Error_string(rc));
        rcexit = 1;
        goto done;
    }
    lock_wait(&alloclock);
    PMIX_INFO_FREE(info, ninfo);

    /* A phase one that failed is the end of it: nothing was started, so no
     * completion event is coming and waiting would just burn the timeout. */
    if (PMIX_SUCCESS != alloclock.status &&
        PMIX_OPERATION_SUCCEEDED != alloclock.status &&
        PMIX_OPERATION_IN_PROGRESS != alloclock.status) {
        fprintf(stderr, ">>> REJECTED: %s\n", PMIx_Error_string(alloclock.status));
        rcexit = 1;
        wait_phase2 = false;
    }

    if (wait_phase2) {
        fprintf(stderr, "waiting for phase-two completion event (%lds) ...\n", wait_secs);
        /* crude bounded wait so the tool can't hang forever in a test */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += wait_secs;
        pthread_mutex_lock(&complete_lock.mtx);
        while (complete_lock.active) {
            if (ETIMEDOUT == pthread_cond_timedwait(&complete_lock.cond,
                                                    &complete_lock.mtx, &ts)) {
                fprintf(stderr, ">>> TIMEOUT: no completion event within %lds\n", wait_secs);
                break;
            }
        }
        pthread_mutex_unlock(&complete_lock.mtx);
    }

    /* cancel by req-id after the grant, from the requesting job */
    if (cancel_after_grant && PMIX_DVM_IS_READY == complete_lock.status) {
        pmix_info_t cinfo;

        PMIX_INFO_LOAD(&cinfo, PMIX_ALLOC_REQ_ID, req_id, PMIX_STRING);
        fprintf(stderr, "requesting cancel-after-grant (req-id %s) ...\n", req_id);
        lock_init(&alloclock);
        rc = PMIx_Allocation_request_nb(PMIX_ALLOC_REQ_CANCEL, &cinfo, 1, alloc_cb, &alloclock);
        /* PMIX_OPERATION_SUCCEEDED: done already, and no callback follows */
        if (PMIX_SUCCESS == rc) {
            lock_wait(&alloclock);
            rc = alloclock.status;
        }
        PMIX_INFO_DESTRUCT(&cinfo);
        if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
            fprintf(stderr, ">>> CANCEL AFTER GRANT ACCEPTED\n");
        } else {
            fprintf(stderr, ">>> CANCEL AFTER GRANT REJECTED: %s\n", PMIx_Error_string(rc));
        }
    }

    if (NULL != japp) {
        PMIX_APP_FREE(japp, 1);
    }

    /* only meaningful once the DVM actually reflects the new nodes */
    if (NULL != spawn_cmd && !with_job) {
        if (PMIX_DVM_IS_READY == complete_lock.status) {
            rcexit = spawn_into_reservation(spawn_cmd);
        } else {
            fprintf(stderr, ">>> skipping spawn: the grow did not complete\n");
            rcexit = 1;
        }
    }

    if (pull_output && '\0' != job_nspace[0]) {
        pmix_proc_t jproc;

        PMIX_LOAD_PROCID(&jproc, job_nspace, PMIX_RANK_WILDCARD);
        rc = PMIx_IOF_pull(&jproc, 1, NULL, 0,
                           PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL,
                           iof_cb, NULL, NULL);
        fprintf(stderr, ">>> PULL %s: %s\n", job_nspace, PMIx_Error_string(rc));
    }

    if (0 < hold_secs) {
        fprintf(stderr, ">>> HOLDING for %lds\n", hold_secs);
        sleep((unsigned int) hold_secs);
    }

done:
    PMIx_tool_finalize();
    return rcexit;
}
