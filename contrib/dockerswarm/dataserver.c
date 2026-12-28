/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * dataserver -- a minimal PMIx client for exercising PRRTE's publish/lookup
 * data server (src/runtime/data_server/) across nodes.
 *
 *   dataserver publish <key> <value> [range] [seconds] [access]
 *       PMIx_Publish the key, print "PUBLISHED <key>", then stay alive for
 *       <seconds> (the data lives as long as the publisher does, and a
 *       lookup has to find it while it is there).
 *
 *       <access> names an access-permission list to publish with:
 *         self-uid / other-uid   PMIX_ACCESS_USERIDS holding our own
 *                                effective uid, or one that is not ours,
 *                                inside a PMIX_ACCESS_PERMISSIONS array
 *         self-gid / other-gid   PMIX_ACCESS_GRPIDS at the top level,
 *                                holding our own effective gid or another
 *       A v5.0 DVM keeps no access lists and refuses a publish naming one
 *       with PMIX_ERR_NOT_SUPPORTED, which this prints as an ERROR line.
 *       Absent a list, published data is readable only by its publisher's
 *       own uid and gid, which is the default the data server applies.
 *
 *   dataserver lookup <key> [seconds] [range]
 *       PMIx_Lookup with no wait.  Prints one "FOUND <key> <value>" line per
 *       key returned, then "STATUS <status>".
 *
 *   dataserver lookupwait <key> [seconds] [range]
 *       PMIx_Lookup with PMIX_WAIT, which parks the request in the data
 *       server until somebody publishes the key.  Prints "WAITING" first so
 *       the harness can tell it got that far.  It also carries PMIX_TIMEOUT
 *       = <seconds>, so a key nobody ever publishes ends in
 *       "STATUS PMIX_ERR_TIMEOUT" rather than hanging.
 *
 *   dataserver lookup2 <key1> <key2> [seconds]
 *       Look both keys up in one call.  With only one of them published
 *       this is the PARTIAL_SUCCESS path.
 *
 *   dataserver pubtimeout <key1> <key2> [seconds]
 *       Publish two keys in two calls, each carrying PMIX_TIMEOUT, then
 *       look up "pmix.timeout".  Prints "STATUS1", "STATUS2" and "TIMEOUTKEY"
 *       with each status: the timeout is a directive, so both publishes
 *       must succeed and nothing may be stored under its name.
 *
 *   dataserver lookup2wait <key1> <key2> [seconds]
 *       The same with PMIX_WAIT: with one key already published and the
 *       other not, the request parks, and the answer that finally comes
 *       back must carry BOTH values.
 *
 * The lookup range matters and defaults to whatever PMIx picks.  A
 * PMIX_RANGE_LOCAL publish is routed by the daemon to its OWN data server
 * instance rather than to the HNP (see pmix_server_pub.c), so it is only
 * reachable by a lookup carrying the same range.
 *
 *   dataserver dup <key> <value> [seconds] [range] [replace]
 *       Publish and print "STATUS <status>" whatever happens, without
 *       failing the process.  For the duplicate-key case, where the
 *       expected outcome IS an error: a key already published on the same
 *       range by ANOTHER USER must come back PMIX_ERR_DUPLICATE_KEY.
 *
 *       A trailing "replace" adds prte.pub.replace, which takes back a
 *       prior publication of the key instead of failing.  It is scoped to
 *       the publishing USER, so this is how a successor job publishes over
 *       a name its predecessor left behind.
 *
 *   dataserver unpubonly <key> [seconds] [range]
 *       Unpublish a key this process did not publish, then look it up.
 *       Prints "UNPUBLISHED <key> <status>".  Removal is owned by the
 *       publishing USER, so a later job of the same user may take back a
 *       name whose publisher has exited - which nothing else can do, and
 *       without which such a name is wedged for the life of the DVM.
 *
 *   dataserver republish <key> [seconds] [range]
 *       One process, three publishes of the same key on the same range.
 *       Prints "PUBLISH <status>" (and "PUBLISHED <key>" when that
 *       succeeded), then "REPUBLISH <status>" for a bare second publish
 *       (which must be refused), then "REPLACE <status>" for one carrying
 *       "prte.pub.replace" (which must succeed), with a lookup after each.
 *       This is the self-republish path: the first value must survive the
 *       refusal, and the third must displace it.
 *
 *       Pointed at a key ANOTHER process already holds, the first publish
 *       is the one that gets refused - which is the case that says the
 *       replace directive grants no reach over somebody else's name.  That
 *       is a result, not a failure, so it stops there and exits 0 rather
 *       than having PRRTE tear the job down over it.
 *
 *   dataserver persist <key> <value> <persistence> [seconds] [range]
 *       Publish with an explicit PMIX_PERSISTENCE and exit, so the JOB
 *       ends.  <persistence> is one of first-read, proc, app, nspace,
 *       session, indef.  What a later job can still look up is what the
 *       data server kept: "app" must be gone once this job terminates,
 *       "session" must not be.  "app" and "nspace" are different lifetimes
 *       in an MPMD job - every app shares the job's namespace, and they
 *       need not terminate together - so an app that exits early takes its
 *       own "app" data with it and leaves its "nspace" data standing.
 *       Persistence means nothing until something removes data on
 *       a lifetime boundary, so this is the test that it does.
 *
 *   dataserver unpublish <key> [seconds] [pubrange] [unpubrange]
 *       Publish, then unpublish, then look up - all from one process, since
 *       only the publisher may unpublish its own data.  Prints
 *       "UNPUBLISHED" and then the lookup outcome.
 *
 *       The two ranges are separate on purpose.  Removal is decided by
 *       ownership, not by the range the unpublish names, so an owner takes
 *       back what it published whatever the second argument says - give the
 *       two different values and the item must still go.
 *
 *   dataserver manywait <key> <count> [seconds]
 *       Issue <count> PMIx_Lookup_nb calls for <key>, each with PMIX_WAIT
 *       and PMIX_TIMEOUT = <seconds>, all at once.  A process may have only
 *       prte_data_server_max_waiting lookups parked, so the ones beyond it
 *       are answered PMIX_ERR_OUT_OF_RESOURCE straight away.  Prints
 *       "WAITING", then "REFUSED <n>" five seconds later, then - once every
 *       lookup is answered or <seconds> pass - "ANSWERED <n> REFUSED <n>
 *       OTHER <n>", where ANSWERED counts the lookups a publish of <key>
 *       satisfied.
 *
 *   dataserver unpuball <key> [seconds]
 *       Publish "<key>.local" on PMIX_RANGE_LOCAL and "<key>.session" on
 *       PMIX_RANGE_SESSION, take back everything this process published by
 *       naming no key at all, and look for each.  Prints "UNPUBLISHEDALL
 *       <status>" and the outcome of the two lookups, neither of which may
 *       find anything: the first item is in the store of this node's daemon
 *       and the second in the master's.
 *
 * <range> is one of session (default), namespace, local, proc-local, global.
 *
 * Why this exists: the store is a SINGLE array on the HNP, and every client
 * reaches it over the RML through its own daemon.  So the publisher's
 * "proxy" (the daemon that relayed its request) and the requestor's proxy
 * are only different objects when the two processes are on different nodes -
 * which is exactly what PMIX_RANGE_LOCAL discriminates on, and what a
 * single-host run can never distinguish.  Same for the parked-request path:
 * the publish that satisfies a waiting lookup arrives from one daemon and
 * the reply goes back out through another.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pmix.h>

static pmix_proc_t myproc;

static pmix_data_range_t parse_range(const char *s)
{
    if (NULL == s) {
        return PMIX_RANGE_SESSION;
    }
    if (0 == strcmp(s, "namespace")) {
        return PMIX_RANGE_NAMESPACE;
    }
    if (0 == strcmp(s, "local")) {
        return PMIX_RANGE_LOCAL;
    }
    if (0 == strcmp(s, "proc-local")) {
        return PMIX_RANGE_PROC_LOCAL;
    }
    if (0 == strcmp(s, "global")) {
        return PMIX_RANGE_GLOBAL;
    }
    return PMIX_RANGE_SESSION;
}

/* Load the access-permission directive named by <access> into *info.
 * Returns the number of directives loaded (0 or 1).  The uid form is
 * nested inside PMIX_ACCESS_PERMISSIONS and the gid form is given at the
 * top level, so the two spellings the data server accepts both get
 * exercised. */
static size_t load_access(const char *access, pmix_info_t *info)
{
    pmix_data_array_t *ids, *perms;
    uint32_t *idp;
    pmix_info_t *ip;

    if (NULL == access) {
        return 0;
    }

    PMIX_DATA_ARRAY_CREATE(ids, 1, PMIX_UINT32);
    idp = (uint32_t *) ids->array;

    if (0 == strcmp(access, "self-uid") || 0 == strcmp(access, "other-uid")) {
        idp[0] = (uint32_t) geteuid();
        if ('o' == access[0]) {
            idp[0] += 1;
        }
        /* wrap it in a PMIX_ACCESS_PERMISSIONS array */
        PMIX_DATA_ARRAY_CREATE(perms, 1, PMIX_INFO);
        ip = (pmix_info_t *) perms->array;
        PMIX_INFO_LOAD(&ip[0], PMIX_ACCESS_USERIDS, ids, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_FREE(ids);
        PMIX_INFO_LOAD(info, PMIX_ACCESS_PERMISSIONS, perms, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_FREE(perms);
        return 1;
    }

    if (0 == strcmp(access, "self-gid") || 0 == strcmp(access, "other-gid")) {
        idp[0] = (uint32_t) getegid();
        if ('o' == access[0]) {
            idp[0] += 1;
        }
        PMIX_INFO_LOAD(info, PMIX_ACCESS_GRPIDS, ids, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_FREE(ids);
        return 1;
    }

    PMIX_DATA_ARRAY_FREE(ids);
    fprintf(stderr, "ERROR unknown access spec: %s\n", access);
    return 0;
}

static int do_publish(const char *key, const char *value,
                      const char *rangestr, int seconds, const char *access)
{
    pmix_status_t rc;
    pmix_info_t info[3];
    size_t n, ninfo = 2;
    pmix_data_range_t range = parse_range(rangestr);

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    printf("NSPACE %s\n", myproc.nspace);
    fflush(stdout);

    PMIX_INFO_LOAD(&info[0], key, value, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    ninfo += load_access(access, &info[2]);

    rc = PMIx_Publish(info, ninfo);
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Publish(%s): %s\n", key, PMIx_Error_string(rc));
        PMIx_Finalize(NULL, 0);
        return 1;
    }
    printf("PUBLISHED %s\n", key);
    fflush(stdout);

    sleep(seconds);

    PMIx_Finalize(NULL, 0);
    return 0;
}

/* Look up 1..2 keys and report what came back. Returns 0 if the lookup
 * itself succeeded (fully or partially). */
static int lookup_keys(char **keys, size_t nkeys, int seconds, bool wait,
                       const char *rangestr)
{
    pmix_status_t rc;
    pmix_pdata_t *pdata;
    pmix_info_t info[3];
    pmix_data_range_t range;
    size_t n, ninfo = 1;

    PMIX_PDATA_CREATE(pdata, nkeys);
    for (n = 0; n < nkeys; n++) {
        PMIX_LOAD_KEY(pdata[n].key, keys[n]);
    }

    PMIX_INFO_LOAD(&info[0], PMIX_TIMEOUT, &seconds, PMIX_INT);
    if (wait) {
        PMIX_INFO_LOAD(&info[ninfo++], PMIX_WAIT, NULL, PMIX_BOOL);
        printf("WAITING\n");
        fflush(stdout);
    }
    if (NULL != rangestr) {
        range = parse_range(rangestr);
        PMIX_INFO_LOAD(&info[ninfo++], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    }

    rc = PMIx_Lookup(pdata, nkeys, info, ninfo);

    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }

    for (n = 0; n < nkeys; n++) {
        if (0 == strlen(pdata[n].key) || PMIX_UNDEF == pdata[n].value.type) {
            continue;
        }
        printf("FOUND %s %s (from %s:%u)\n", pdata[n].key,
               (PMIX_STRING == pdata[n].value.type && NULL != pdata[n].value.data.string)
                   ? pdata[n].value.data.string : "<non-string>",
               pdata[n].proc.nspace, (unsigned) pdata[n].proc.rank);
    }
    printf("STATUS %s\n", PMIx_Error_string(rc));
    fflush(stdout);

    PMIX_PDATA_FREE(pdata, nkeys);
    /* A partial result is a legitimate outcome we are deliberately probing,
     * not a failure of this process.  Exiting non-zero would make PRRTE tear
     * the job down and bury the FOUND lines under an abort banner. */
    return (PMIX_SUCCESS == rc || PMIX_ERR_PARTIAL_SUCCESS == rc
            || PMIX_ERR_NOT_FOUND == rc) ? 0 : 1;
}

static int do_lookup(char **keys, size_t nkeys, int seconds, bool wait,
                     const char *rangestr)
{
    pmix_status_t rc;
    int ret;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    ret = lookup_keys(keys, nkeys, seconds, wait, rangestr);
    PMIx_Finalize(NULL, 0);
    return ret;
}

static int do_unpublish(const char *key, int seconds, const char *pubrange,
                        const char *unpubrange)
{
    pmix_status_t rc;
    pmix_info_t info[2];
    pmix_data_range_t range = parse_range(pubrange);
    pmix_data_range_t urange = parse_range(unpubrange);
    /* PMIx_Unpublish takes a NULL-terminated key array */
    char *keys[2] = {NULL, NULL};

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    PMIX_INFO_LOAD(&info[0], key, "unpublish-me", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    rc = PMIx_Publish(info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Publish: %s\n", PMIx_Error_string(rc));
        PMIx_Finalize(NULL, 0);
        return 1;
    }
    printf("PUBLISHED %s\n", key);
    fflush(stdout);

    /* confirm it is really there before we take it away, so a later
     * NOTFOUND cannot be blamed on the publish */
    keys[0] = (char *) key;
    (void) lookup_keys(keys, 1, seconds, false, pubrange);

    keys[0] = (char *) key;
    keys[1] = NULL;
    if (NULL == unpubrange) {
        /* say nothing about the range, which is the common case and the
         * one that leans on the default matching the publish default */
        rc = PMIx_Unpublish(keys, NULL, 0);
    } else {
        PMIX_INFO_LOAD(&info[0], PMIX_RANGE, &urange, PMIX_DATA_RANGE);
        rc = PMIx_Unpublish(keys, info, 1);
        PMIX_INFO_DESTRUCT(&info[0]);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Unpublish: %s\n", PMIx_Error_string(rc));
        PMIx_Finalize(NULL, 0);
        return 1;
    }
    printf("UNPUBLISHED %s\n", key);
    fflush(stdout);

    keys[0] = (char *) key;
    (void) lookup_keys(keys, 1, seconds, false, pubrange);

    PMIx_Finalize(NULL, 0);
    return 0;
}

/* Unpublish a key this process did NOT publish, then look it up.
 *
 * Published data is owned by the USER that published it, so a later job of
 * the same user - a different namespace entirely - may take back a name its
 * predecessor left behind.  Nothing else can: the publishing process has
 * exited, and until this was so the name was wedged for the life of the
 * DVM, readable and unremovable.
 *
 * Prints "UNPUBLISHED <key> <status>" and then whatever the lookup finds,
 * and exits 0 either way, since a refusal is a result to report rather
 * than a reason to tear the job down. */
static int do_unpubonly(const char *key, int seconds, const char *rangestr)
{
    pmix_status_t rc;
    pmix_info_t info[1];
    pmix_data_range_t range = parse_range(rangestr);
    char *keys[2] = {NULL, NULL};

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    keys[0] = (char *) key;
    if (NULL == rangestr) {
        rc = PMIx_Unpublish(keys, NULL, 0);
    } else {
        PMIX_INFO_LOAD(&info[0], PMIX_RANGE, &range, PMIX_DATA_RANGE);
        rc = PMIx_Unpublish(keys, info, 1);
        PMIX_INFO_DESTRUCT(&info[0]);
    }
    printf("UNPUBLISHED %s %s\n", key, PMIx_Error_string(rc));
    fflush(stdout);

    keys[0] = (char *) key;
    (void) lookup_keys(keys, 1, seconds, false, rangestr);

    PMIx_Finalize(NULL, 0);
    return 0;
}

static pmix_persistence_t parse_persist(const char *s)
{
    if (NULL == s) {
        return PMIX_PERSIST_APP;
    }
    if (0 == strcmp(s, "first-read")) {
        return PMIX_PERSIST_FIRST_READ;
    }
    if (0 == strcmp(s, "proc")) {
        return PMIX_PERSIST_PROC;
    }
    if (0 == strcmp(s, "session")) {
        return PMIX_PERSIST_SESSION;
    }
    if (0 == strcmp(s, "nspace")) {
        return PMIX_PERSIST_NSPACE;
    }
    if (0 == strcmp(s, "indef")) {
        return PMIX_PERSIST_INDEF;
    }
    return PMIX_PERSIST_APP;
}

/* Publish and report the status whatever it is.  Returns 0 even on failure:
 * the duplicate-key case EXPECTS an error, and exiting non-zero would have
 * PRRTE tear the job down and bury the STATUS line under an abort banner. */
static int do_pubtimeout(const char *key1, const char *key2, int seconds)
{
    pmix_status_t rc;
    pmix_info_t info[2];
    pmix_pdata_t pdata;
    int tmo = 10;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_INFO_LOAD(&info[0], key1, "first", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_TIMEOUT, &tmo, PMIX_INT);
    rc = PMIx_Publish(info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    printf("STATUS1 %s\n", PMIx_Error_string(rc));

    PMIX_INFO_LOAD(&info[0], key2, "second", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_TIMEOUT, &tmo, PMIX_INT);
    rc = PMIx_Publish(info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    printf("STATUS2 %s\n", PMIx_Error_string(rc));

    PMIX_PDATA_CONSTRUCT(&pdata);
    PMIX_LOAD_KEY(pdata.key, PMIX_TIMEOUT);
    rc = PMIx_Lookup(&pdata, 1, NULL, 0);
    printf("TIMEOUTKEY %s\n", PMIx_Error_string(rc));
    PMIX_PDATA_DESTRUCT(&pdata);
    fflush(stdout);

    sleep(seconds);
    PMIx_Finalize(NULL, 0);
    return 0;
}

static int do_dup(const char *key, const char *value, int seconds,
                  const char *rangestr, bool replace)
{
    pmix_status_t rc;
    pmix_info_t info[3];
    pmix_data_range_t range = parse_range(rangestr);
    size_t ninfo = 2;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_INFO_LOAD(&info[0], key, value, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    if (replace) {
        /* take back a prior publication of this key rather than being
         * refused as a duplicate.  Owner-scoped, where the owner is the
         * publishing USER - so this is the cross-JOB case: the predecessor
         * has exited and its successor is publishing over the name. */
        PMIX_INFO_LOAD(&info[2], "prte.pub.replace", NULL, PMIX_BOOL);
        ninfo = 3;
    }
    rc = PMIx_Publish(info, ninfo);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    if (replace) {
        PMIX_INFO_DESTRUCT(&info[2]);
    }
    printf("STATUS %s\n", PMIx_Error_string(rc));
    fflush(stdout);
    sleep(seconds);
    PMIx_Finalize(NULL, 0);
    return 0;
}

/* Publish the same key three times from one process: bare, bare again, then
 * with the replace directive.  A lookup after each says which value the
 * store is actually serving, which is the whole point - the failure this
 * covers was a republish that reported success and could not be read back. */
static int do_republish(const char *key, int seconds, const char *rangestr)
{
    pmix_status_t rc;
    pmix_info_t info[3];
    pmix_data_range_t range = parse_range(rangestr);
    char *keys[2] = {NULL, NULL};

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    keys[0] = (char *) key;

    PMIX_INFO_LOAD(&info[0], key, "first", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    rc = PMIx_Publish(info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    printf("PUBLISH %s\n", PMIx_Error_string(rc));
    fflush(stdout);
    if (PMIX_SUCCESS != rc) {
        /* somebody else holds this key, which is one of the outcomes this
         * mode exists to report.  There is no "own prior publication" to
         * replace, so there is nothing further to do - and exiting non-zero
         * would have PRRTE tear the job down and bury the line above under
         * an abort banner. */
        PMIx_Finalize(NULL, 0);
        return 0;
    }
    printf("PUBLISHED %s\n", key);
    fflush(stdout);

    /* a bare republish must be refused, and must not disturb what is there */
    PMIX_INFO_LOAD(&info[0], key, "second", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    rc = PMIx_Publish(info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    printf("REPUBLISH %s\n", PMIx_Error_string(rc));
    fflush(stdout);
    (void) lookup_keys(keys, 1, seconds, false, rangestr);

    /* ...and one that asks to replace must take it over */
    PMIX_INFO_LOAD(&info[0], key, "third", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    PMIX_INFO_LOAD(&info[2], "prte.pub.replace", NULL, PMIX_BOOL);
    rc = PMIx_Publish(info, 3);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    printf("REPLACE %s\n", PMIx_Error_string(rc));
    fflush(stdout);
    keys[0] = (char *) key;
    (void) lookup_keys(keys, 1, seconds, false, rangestr);

    PMIx_Finalize(NULL, 0);
    return 0;
}

static int do_persist(const char *key, const char *value, const char *pstr,
                      int seconds, const char *rangestr)
{
    pmix_status_t rc;
    pmix_info_t info[3];
    pmix_data_range_t range = parse_range(rangestr);
    pmix_persistence_t persist = parse_persist(pstr);

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_INFO_LOAD(&info[0], key, value, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    PMIX_INFO_LOAD(&info[2], PMIX_PERSISTENCE, &persist, PMIX_PERSIST);
    rc = PMIx_Publish(info, 3);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Publish(%s): %s\n", key, PMIx_Error_string(rc));
        PMIx_Finalize(NULL, 0);
        return 1;
    }
    printf("PUBLISHED %s\n", key);
    fflush(stdout);
    sleep(seconds);
    PMIx_Finalize(NULL, 0);
    return 0;
}

static int do_unpuball(const char *key, int seconds)
{
    const char *ranges[2] = {"local", "session"};
    char *names[2] = {NULL, NULL}, *keys[2] = {NULL, NULL};
    pmix_data_range_t range = PMIX_RANGE_UNDEF;
    pmix_info_t info[2];
    pmix_status_t rc;
    int n, ret = 0;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    for (n = 0; n < 2; n++) {
        if (0 > asprintf(&names[n], "%s.%s", key, ranges[n])) {
            names[n] = NULL;
            ret = 1;
            goto done;
        }
        range = parse_range(ranges[n]);
        PMIX_INFO_LOAD(&info[0], names[n], "taken-back", PMIX_STRING);
        PMIX_INFO_LOAD(&info[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
        rc = PMIx_Publish(info, 2);
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_DESTRUCT(&info[1]);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "ERROR PMIx_Publish(%s): %s\n", names[n], PMIx_Error_string(rc));
            ret = 1;
            goto done;
        }
        printf("PUBLISHED %s\n", names[n]);
    }
    rc = PMIx_Unpublish(NULL, NULL, 0);
    printf("UNPUBLISHEDALL %s\n", PMIx_Error_string(rc));
    fflush(stdout);
    for (n = 0; n < 2; n++) {
        keys[0] = names[n];
        (void) lookup_keys(keys, 1, seconds, false, ranges[n]);
    }

done:
    free(names[0]);
    free(names[1]);
    PMIx_Finalize(NULL, 0);
    return ret;
}

/* manywait: the outcome of each non-blocking lookup */
static pthread_mutex_t mw_lock = PTHREAD_MUTEX_INITIALIZER;
static int mw_answered = 0, mw_refused = 0, mw_other = 0;

static void mw_cb(pmix_status_t status, pmix_pdata_t data[], size_t ndata, void *cbdata)
{
    (void) data;
    (void) ndata;
    (void) cbdata;
    pthread_mutex_lock(&mw_lock);
    if (PMIX_SUCCESS == status) {
        mw_answered++;
    } else if (PMIX_ERR_OUT_OF_RESOURCE == status) {
        mw_refused++;
    } else {
        mw_other++;
    }
    pthread_mutex_unlock(&mw_lock);
}

static int do_manywait(const char *key, int count, int seconds)
{
    pmix_status_t rc;
    pmix_info_t info[2];
    char *keys[2] = {(char *) key, NULL};
    int i, done, waited;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "ERROR PMIx_Init: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_INFO_LOAD(&info[0], PMIX_WAIT, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_TIMEOUT, &seconds, PMIX_INT);
    for (i = 0; i < count; i++) {
        rc = PMIx_Lookup_nb(keys, info, 2, mw_cb, NULL);
        if (PMIX_SUCCESS != rc) {
            /* answered without a callback */
            pthread_mutex_lock(&mw_lock);
            if (PMIX_ERR_OUT_OF_RESOURCE == rc) {
                mw_refused++;
            } else {
                mw_other++;
            }
            pthread_mutex_unlock(&mw_lock);
        }
    }
    printf("WAITING\n");
    fflush(stdout);
    sleep(5);
    pthread_mutex_lock(&mw_lock);
    printf("REFUSED %d\n", mw_refused);
    pthread_mutex_unlock(&mw_lock);
    fflush(stdout);
    for (waited = 5; waited < seconds; waited++) {
        pthread_mutex_lock(&mw_lock);
        done = mw_answered + mw_refused + mw_other;
        pthread_mutex_unlock(&mw_lock);
        if (count <= done) {
            break;
        }
        sleep(1);
    }
    pthread_mutex_lock(&mw_lock);
    printf("ANSWERED %d REFUSED %d OTHER %d\n", mw_answered, mw_refused, mw_other);
    pthread_mutex_unlock(&mw_lock);
    fflush(stdout);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIx_Finalize(NULL, 0);
    return 0;
}

int main(int argc, char **argv)
{
    char *keys[2];

    if (2 > argc) {
        fprintf(stderr,
                "usage: %s publish <key> <value> [range] [secs] [access]\n"
                "       %s lookup <key> [secs] [range]\n"
                "       %s lookupwait <key> [secs] [range]\n"
                "       %s lookup2 <key1> <key2> [secs]\n"
                "       %s lookup2wait <key1> <key2> [secs]\n"
                "       %s pubtimeout <key1> <key2> [secs]\n"
                "       %s unpublish <key> [secs] [pubrange] [unpubrange]\n"
                "       %s dup <key> <value> [secs] [range] [replace]\n"
                "       %s unpubonly <key> [secs] [range]\n"
                "       %s republish <key> [secs] [range]\n"
                "       %s persist <key> <value> <persistence> [secs] [range]\n"
                "       %s unpuball <key> [secs]\n",
                argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0],
                argv[0], argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }

    if (0 == strcmp(argv[1], "publish")) {
        if (4 > argc) {
            fprintf(stderr, "publish needs <key> <value>\n");
            return 2;
        }
        return do_publish(argv[2], argv[3], (5 > argc) ? NULL : argv[4],
                          (6 > argc) ? 120 : atoi(argv[5]),
                          (7 > argc) ? NULL : argv[6]);
    }
    if (0 == strcmp(argv[1], "lookup") || 0 == strcmp(argv[1], "lookupwait")) {
        if (3 > argc) {
            fprintf(stderr, "%s needs a key\n", argv[1]);
            return 2;
        }
        keys[0] = argv[2];
        return do_lookup(keys, 1, (4 > argc) ? 20 : atoi(argv[3]),
                         (0 == strcmp(argv[1], "lookupwait")),
                         (5 > argc) ? NULL : argv[4]);
    }
    if (0 == strcmp(argv[1], "lookup2") || 0 == strcmp(argv[1], "lookup2wait")) {
        if (4 > argc) {
            fprintf(stderr, "%s needs two keys\n", argv[1]);
            return 2;
        }
        keys[0] = argv[2];
        keys[1] = argv[3];
        return do_lookup(keys, 2, (5 > argc) ? 20 : atoi(argv[4]),
                         (0 == strcmp(argv[1], "lookup2wait")), NULL);
    }
    if (0 == strcmp(argv[1], "manywait")) {
        if (4 > argc) {
            fprintf(stderr, "manywait needs <key> <count>\n");
            return 2;
        }
        return do_manywait(argv[2], atoi(argv[3]), (5 > argc) ? 60 : atoi(argv[4]));
    }
    if (0 == strcmp(argv[1], "pubtimeout")) {
        if (4 > argc) {
            fprintf(stderr, "pubtimeout needs two keys\n");
            return 2;
        }
        return do_pubtimeout(argv[2], argv[3], (5 > argc) ? 0 : atoi(argv[4]));
    }
    if (0 == strcmp(argv[1], "unpublish")) {
        if (3 > argc) {
            fprintf(stderr, "unpublish needs a key\n");
            return 2;
        }
        return do_unpublish(argv[2], (4 > argc) ? 20 : atoi(argv[3]),
                            (5 > argc) ? NULL : argv[4],
                            (6 > argc) ? NULL : argv[5]);
    }

    if (0 == strcmp(argv[1], "dup")) {
        if (4 > argc) {
            fprintf(stderr, "dup needs <key> <value>\n");
            return 2;
        }
        return do_dup(argv[2], argv[3], (5 > argc) ? 0 : atoi(argv[4]),
                      (6 > argc) ? NULL : argv[5],
                      (7 > argc) ? false : (0 == strcmp(argv[6], "replace")));
    }
    if (0 == strcmp(argv[1], "unpubonly")) {
        if (3 > argc) {
            fprintf(stderr, "unpubonly needs a key\n");
            return 2;
        }
        return do_unpubonly(argv[2], (4 > argc) ? 20 : atoi(argv[3]),
                            (5 > argc) ? NULL : argv[4]);
    }
    if (0 == strcmp(argv[1], "republish")) {
        if (3 > argc) {
            fprintf(stderr, "republish needs a key\n");
            return 2;
        }
        return do_republish(argv[2], (4 > argc) ? 20 : atoi(argv[3]),
                            (5 > argc) ? NULL : argv[4]);
    }
    if (0 == strcmp(argv[1], "unpuball")) {
        if (3 > argc) {
            fprintf(stderr, "unpuball needs a key\n");
            return 2;
        }
        return do_unpuball(argv[2], (4 > argc) ? 15 : atoi(argv[3]));
    }
    if (0 == strcmp(argv[1], "persist")) {
        if (5 > argc) {
            fprintf(stderr, "persist needs <key> <value> <persistence>\n");
            return 2;
        }
        return do_persist(argv[2], argv[3], argv[4],
                          (6 > argc) ? 0 : atoi(argv[5]),
                          (7 > argc) ? NULL : argv[6]);
    }

    fprintf(stderr, "unknown mode: %s\n", argv[1]);
    return 2;
}
