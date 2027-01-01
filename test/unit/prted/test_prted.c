/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 * Copyright (c) 2026      SiPearl.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for src/prted -- the daemon/HNP body and the PMIx server
 * upcalls that sit under it.
 *
 * Most of src/prted only makes sense with a live DVM: the command dispatcher
 * needs peers to talk to, the spawn path needs a PLM, and the dmodex machinery
 * needs a second daemon that actually holds the data.  Those belong to the
 * integration and dockerswarm harnesses.  What is testable here in isolation
 * is the pure decision-making that the daemon does *before* it touches the
 * network -- and that is exactly where this review found defects:
 *
 *  - prte_strip_trailing_pathsep(), the --prefix/--pmix-prefix normalizer.
 *    Four copies of this loop used "strncpy(param, PRTE_PATH_SEP,
 *    sizeof(param) - 1)" on a char*, so sizeof gave the size of the pointer
 *    and strncpy NUL-padded eight bytes into whatever the prefix had been
 *    allocated as.  "--prefix /" is a two-byte allocation.  The loop also
 *    indexed param[len-1] before checking len, so an empty prefix read off
 *    the front of the allocation.
 *
 *  - prte_parse_singleton_id(), the "--singleton <nspace>.<rank>" splitter.
 *    It did strrchr(ptr, '.') and dereferenced the result unconditionally,
 *    so any value without a '.' was a null dereference.  The value is also
 *    handed down to PMIx_server_init as PMIX_SINGLETON, which faults on a
 *    malformed value, so it has to be rejected at the CLI.
 *
 *  - prte_pmix_xfer_job_info(), the spawn-directive translator.  This is the
 *    one substantial piece of src/prted that runs on plain data structures,
 *    so its policy handling (map-by/rank-by/bind-to conflict rejection, the
 *    boolean directives, the "cache anything unrecognized" default) is
 *    pinned down here rather than being exercised only through a spawn.
 *
 *  - prte_pmix_xfer_app(), which must not release the job object its caller
 *    owns on an error return -- it used to PMIX_RELEASE(jdata) on a getcwd
 *    failure, leaving the caller with a dangling pointer.
 *
 *  - access to a job by user and group (pmix_server_access.c): the rule
 *    PRRTE applies to what it does for clients and tools, a request we
 *    make of our own PMIx server, the job's access list from "--rtos
 *    users=,groups=" and from a spawn's PMIX_ACCESS_PERMISSIONS, what the
 *    registration names to PMIx, and a tool reaching a session through
 *    the access list of the job that owns it.
 *
 *  - "--membind", end to end on the HNP side: held on the app by
 *    create_app(), handed out by distribute_directive() under the same
 *    first-app-means-the-job rule as --bindto, refused at the front door when
 *    it is not one, and turned by the spawn translators into the job or app
 *    attribute the odls reads - parsed, so no daemon parses it again.
 *
 *  - create_app()'s environment directives, reached through
 *    prte_parse_locals().  --set-env/--prepend-env/--append-env/--unset-env/-x
 *    edit each other, so the order the user gave them in is the value the
 *    process ends up with; these check that a command line comes back out in
 *    the order it went in, case by case and then over every ordering of a
 *    pool of directives.
 *
 * The tests run without a DVM: prte_init_util() plus the rmaps/schizo/state
 * frameworks is enough for the translation paths.
 */

#include "prte_config.h"
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "constants.h"
#include "src/event/event-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/pmix/pmix-internal.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/util/proc_info.h"
#include "src/util/nidmap.h"
#include "src/util/pmix_environ.h"

#include "src/mca/plm/plm.h"
#include "src/mca/rmaps/base/base.h"
#include "src/mca/rmaps/rmaps_types.h"
#include "src/mca/schizo/base/base.h"
#include "src/mca/state/base/base.h"
#include "src/prted/prted.h"
#include "src/mca/filem/filem.h"
#include "src/mca/odls/odls_types.h"
#include "src/util/prte_cmd_line.h"
#include "src/hwloc/hwloc-internal.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/ras/base/base.h"
#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"
#    include "src/server/pmix_server_ops.h"

#define CHECK(label, cond)                                    \
    do {                                                      \
        if (!(cond)) {                                        \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond); \
            failures++;                                       \
        }                                                     \
    } while (0)

/* the identity PMIx came up with in test_access(), which brings it up */
static pmix_proc_t pmix_me;

/*
 * --prefix normalization.
 *
 * Every case here is run on a heap allocation of exactly strlen+1 bytes, so
 * that any write past the end of the string is a genuine heap overflow that
 * a debug allocator or ASAN will catch -- which is the whole point: the bug
 * this replaces was silent on a large stack buffer and fatal on a short heap
 * one.
 */
static int check_strip(const char *in, const char *expected, int *failures)
{
    char *buf = strdup(in);
    int bad = 0;

    prte_strip_trailing_pathsep(buf);
    if (0 != strcmp(buf, expected)) {
        fprintf(stderr, "FAIL [strip]: \"%s\" -> \"%s\", expected \"%s\"\n",
                in, buf, expected);
        ++(*failures);
        bad = 1;
    }
    free(buf);
    return bad;
}

static int test_prefix_normalization(void)
{
    int failures = 0;

    /* the ordinary cases */
    check_strip("/opt/prrte", "/opt/prrte", &failures);
    check_strip("/opt/prrte/", "/opt/prrte", &failures);
    check_strip("/opt/prrte///", "/opt/prrte", &failures);
    check_strip("relative/path/", "relative/path", &failures);

    /* nothing but separators normalizes to a single separator.  "/" is the
     * two-byte allocation that the old strncpy(..., sizeof(char*) - 1)
     * overran */
    check_strip(PRTE_PATH_SEP, PRTE_PATH_SEP, &failures);
    check_strip(PRTE_PATH_SEP PRTE_PATH_SEP, PRTE_PATH_SEP, &failures);
    check_strip(PRTE_PATH_SEP PRTE_PATH_SEP PRTE_PATH_SEP, PRTE_PATH_SEP, &failures);

    /* an empty prefix has no separator to strip and, critically, no room to
     * write one into - the old loop indexed param[-1] here */
    check_strip("", "", &failures);

    /* must tolerate a NULL rather than faulting */
    prte_strip_trailing_pathsep(NULL);

    return failures;
}

/*
 * --singleton <nspace>.<rank> parsing.
 */
static int test_singleton_id(void)
{
    int failures = 0;
    pmix_nspace_t nspace;
    pmix_rank_t rank;

    /* the normal form */
    memset(nspace, 0, sizeof(nspace));
    rank = PMIX_RANK_INVALID;
    CHECK("singleton/ok", PRTE_SUCCESS == prte_parse_singleton_id("myapp.0", nspace, &rank));
    CHECK("singleton/ok-nspace", 0 == strcmp(nspace, "myapp"));
    CHECK("singleton/ok-rank", 0 == rank);

    /* a namespace may itself contain dots - the LAST one is the separator */
    memset(nspace, 0, sizeof(nspace));
    rank = PMIX_RANK_INVALID;
    CHECK("singleton/dotted",
          PRTE_SUCCESS == prte_parse_singleton_id("my.app.name.17", nspace, &rank));
    CHECK("singleton/dotted-nspace", 0 == strcmp(nspace, "my.app.name"));
    CHECK("singleton/dotted-rank", 17 == rank);

    /* no separator at all - this is the value that used to dereference the
     * NULL returned by strrchr */
    CHECK("singleton/no-dot",
          PRTE_SUCCESS != prte_parse_singleton_id("foo", nspace, &rank));

    /* empty rank, empty nspace, non-numeric rank, trailing garbage */
    CHECK("singleton/empty-rank",
          PRTE_SUCCESS != prte_parse_singleton_id("myapp.", nspace, &rank));
    CHECK("singleton/empty-nspace",
          PRTE_SUCCESS != prte_parse_singleton_id(".0", nspace, &rank));
    CHECK("singleton/non-numeric",
          PRTE_SUCCESS != prte_parse_singleton_id("myapp.abc", nspace, &rank));
    CHECK("singleton/trailing",
          PRTE_SUCCESS != prte_parse_singleton_id("myapp.0x", nspace, &rank));

    /* degenerate inputs */
    CHECK("singleton/null-name",
          PRTE_SUCCESS != prte_parse_singleton_id(NULL, nspace, &rank));
    CHECK("singleton/null-rank",
          PRTE_SUCCESS != prte_parse_singleton_id("myapp.0", nspace, NULL));
    CHECK("singleton/empty",
          PRTE_SUCCESS != prte_parse_singleton_id("", nspace, &rank));

    return failures;
}

/*
 * prte_load_appfile() -- the "--app <file>" reader, as prterun uses it
 * (prun shares the same reader; test/unit/tools covers it from there).
 *
 * Each line of the file becomes one app context, and the lines are joined
 * with the ":" delimiter the command-line parser expects.  A blank line
 * splits to no tokens at all, which PMIx_Argv_split reports by returning
 * NULL rather than an empty array; indexing that unconditionally segfaulted
 * the tool, and a blank line in an appfile is entirely ordinary.  A comment
 * line - first non-blank character '#' - contributes nothing either: prun
 * used to have a reader of its own that split it into an app context whose
 * "executable" was the '#'.
 */
static int write_appfile(const char *path, const char *contents)
{
    FILE *fp = fopen(path, "w");

    if (NULL == fp) {
        return -1;
    }
    fputs(contents, fp);
    fclose(fp);
    return 0;
}

static int test_appfile(void)
{
    int failures = 0;
    char path[PRTE_PATH_MAX];
    char **argv;

    snprintf(path, sizeof(path), "%s/prte_test_appfile.%lu",
             pmix_tmp_directory(), (unsigned long) getpid());

    /* two app contexts become two segments joined by ":" */
    if (0 != write_appfile(path, "-n 2 ./alpha\n-n 4 ./beta\n")) {
        fprintf(stderr, "appfile: could not write %s\n", path);
        return 1;
    }
    argv = NULL;
    CHECK("appfile/rc", PRTE_SUCCESS == prte_load_appfile(path, &argv));
    CHECK("appfile/count", 7 == PMIx_Argv_count(argv));
    CHECK("appfile/first", NULL != argv && 0 == strcmp(argv[0], "-n"));
    CHECK("appfile/exec1", NULL != argv && 0 == strcmp(argv[2], "./alpha"));
    CHECK("appfile/delim", NULL != argv && 0 == strcmp(argv[3], ":"));
    CHECK("appfile/exec2", NULL != argv && 0 == strcmp(argv[6], "./beta"));
    PMIx_Argv_free(argv);

    /* Blank lines - leading, interior, trailing - and whitespace-only lines
     * are skipped entirely.  They must not crash, and must not contribute a
     * delimiter either, which would produce an empty app context. */
    if (0 != write_appfile(path, "\n-n 2 ./alpha\n\n   \n-n 4 ./beta\n\n")) {
        fprintf(stderr, "appfile: could not write %s\n", path);
        return 1;
    }
    argv = NULL;
    CHECK("appfile/blank-rc", PRTE_SUCCESS == prte_load_appfile(path, &argv));
    CHECK("appfile/blank-count", 7 == PMIx_Argv_count(argv));
    CHECK("appfile/blank-exec1", NULL != argv && 0 == strcmp(argv[2], "./alpha"));
    CHECK("appfile/blank-delim", NULL != argv && 0 == strcmp(argv[3], ":"));
    CHECK("appfile/blank-exec2", NULL != argv && 0 == strcmp(argv[6], "./beta"));
    PMIx_Argv_free(argv);

    /* comment lines, indented or not, are skipped the same way */
    if (0 != write_appfile(path, "# two apps\n-n 2 ./alpha\n\t  # the second\n-n 4 ./beta\n#\n")) {
        fprintf(stderr, "appfile: could not write %s\n", path);
        return 1;
    }
    argv = NULL;
    CHECK("appfile/comment-rc", PRTE_SUCCESS == prte_load_appfile(path, &argv));
    CHECK("appfile/comment-count", 7 == PMIx_Argv_count(argv));
    CHECK("appfile/comment-exec1", NULL != argv && 0 == strcmp(argv[2], "./alpha"));
    CHECK("appfile/comment-delim", NULL != argv && 0 == strcmp(argv[3], ":"));
    CHECK("appfile/comment-exec2", NULL != argv && 0 == strcmp(argv[6], "./beta"));
    PMIx_Argv_free(argv);

    /* a file of nothing but blank and comment lines yields nothing at all */
    if (0 != write_appfile(path, "\n\n  \n# nothing here\n\n")) {
        fprintf(stderr, "appfile: could not write %s\n", path);
        return 1;
    }
    argv = NULL;
    CHECK("appfile/allblank-rc", PRTE_SUCCESS == prte_load_appfile(path, &argv));
    CHECK("appfile/allblank-argv", NULL == argv);

    /* the caller's existing argv is appended to, not replaced */
    if (0 != write_appfile(path, "./gamma\n")) {
        fprintf(stderr, "appfile: could not write %s\n", path);
        return 1;
    }
    argv = NULL;
    PMIx_Argv_append_nosize(&argv, "prterun");
    CHECK("appfile/append-rc", PRTE_SUCCESS == prte_load_appfile(path, &argv));
    CHECK("appfile/append-count", 2 == PMIx_Argv_count(argv));
    CHECK("appfile/append-kept", NULL != argv && 0 == strcmp(argv[0], "prterun"));
    CHECK("appfile/append-added", NULL != argv && 0 == strcmp(argv[1], "./gamma"));
    PMIx_Argv_free(argv);

    unlink(path);

    /* degenerate inputs */
    argv = NULL;
    CHECK("appfile/missing",
          PRTE_SUCCESS != prte_load_appfile(path, &argv));
    CHECK("appfile/null-path",
          PRTE_SUCCESS != prte_load_appfile(NULL, &argv));
    CHECK("appfile/null-argv",
          PRTE_SUCCESS != prte_load_appfile("/dev/null", NULL));

    return failures;
}

static prte_job_t *fresh_job(void)
{
    prte_job_t *jdata = PMIX_NEW(prte_job_t);
    jdata->map = PMIX_NEW(prte_job_map_t);
    return jdata;
}

/*
 * prte_pmix_xfer_job_info() -- the spawn directive translator.
 */
/*
 * prte_pmix_server_connect_endpt_check() -- a connect's endpoint entries.
 * PMIx files a process entry under a PMIX_RANK anywhere in it ahead of its
 * PMIX_PROCID, so the first element, which is what is judged, must be the
 * only identifier that says anything.
 */
static bool endpt(const char *key, pmix_info_t *els, size_t nels,
                  const pmix_proc_t *procs, size_t nprocs)
{
    pmix_info_t entry;
    pmix_data_array_t darray;
    const pmix_proc_t *proc;
    const char *ns;

    darray.type = PMIX_INFO;
    darray.size = nels;
    darray.array = els;
    PMIX_INFO_CONSTRUCT(&entry);
    PMIX_LOAD_KEY(entry.key, key);
    entry.value.type = PMIX_DATA_ARRAY;
    entry.value.data.darray = &darray;
    return prte_pmix_server_connect_endpt_check(&entry, procs, nprocs, &proc, &ns);
}

static int test_connect_endpt(void)
{
    int failures = 0;
    pmix_proc_t parts[2], me, other;
    pmix_info_t els[3];
    pmix_rank_t r;
    pmix_nspace_t ns;

    PMIX_LOAD_PROCID(&parts[0], "unit-test-cx@1", 0);
    PMIX_LOAD_PROCID(&parts[1], "unit-test-cy@2", 0);
    PMIX_LOAD_PROCID(&me, "unit-test-cx@1", 0);
    PMIX_LOAD_PROCID(&other, "unit-test-cy@2", 5);

    PMIX_INFO_LOAD(&els[0], PMIX_PROCID, &me, PMIX_PROC);
    PMIX_INFO_LOAD(&els[1], "unit.test.key", "value", PMIX_STRING);
    CHECK("endpt/participant", endpt(PMIX_PROC_INFO_ARRAY, els, 2, parts, 2));
    PMIX_INFO_DESTRUCT(&els[1]);

    r = 0;
    PMIX_INFO_LOAD(&els[1], PMIX_RANK, &r, PMIX_PROC_RANK);
    CHECK("endpt/agreeing-rank", endpt(PMIX_PROC_INFO_ARRAY, els, 2, parts, 2));
    PMIX_INFO_DESTRUCT(&els[1]);
    r = 5;
    PMIX_INFO_LOAD(&els[1], PMIX_RANK, &r, PMIX_PROC_RANK);
    CHECK("endpt/other-rank-refused", !endpt(PMIX_PROC_INFO_ARRAY, els, 2, parts, 2));
    PMIX_INFO_DESTRUCT(&els[1]);
    PMIX_INFO_LOAD(&els[1], PMIX_PROCID, &other, PMIX_PROC);
    CHECK("endpt/second-procid-refused", !endpt(PMIX_PROC_INFO_ARRAY, els, 2, parts, 2));
    PMIX_INFO_DESTRUCT(&els[1]);
    PMIX_LOAD_NSPACE(ns, "unit-test-cy@2");
    PMIX_INFO_LOAD(&els[1], PMIX_NSPACE, ns, PMIX_PROC_NSPACE);
    CHECK("endpt/other-nspace-refused", !endpt(PMIX_PROC_INFO_ARRAY, els, 2, parts, 2));
    PMIX_INFO_DESTRUCT(&els[1]);
    PMIX_INFO_DESTRUCT(&els[0]);

    /* a job entry names its namespace, and only it */
    PMIX_LOAD_NSPACE(ns, "unit-test-cx@1");
    PMIX_INFO_LOAD(&els[0], PMIX_NSPACE, ns, PMIX_PROC_NSPACE);
    CHECK("endpt/job", endpt(PMIX_JOB_INFO_ARRAY, els, 1, parts, 2));
    r = 0;
    PMIX_INFO_LOAD(&els[1], PMIX_RANK, &r, PMIX_PROC_RANK);
    CHECK("endpt/job-with-rank-refused", !endpt(PMIX_JOB_INFO_ARRAY, els, 2, parts, 2));
    PMIX_INFO_DESTRUCT(&els[1]);
    PMIX_INFO_LOAD(&els[1], PMIX_NSPACE, "unit-test-cy@2", PMIX_STRING);
    CHECK("endpt/job-second-nspace-refused", !endpt(PMIX_JOB_INFO_ARRAY, els, 2, parts, 2));
    PMIX_INFO_DESTRUCT(&els[1]);
    PMIX_INFO_DESTRUCT(&els[0]);

    /* still: a non-participant is refused */
    PMIX_INFO_LOAD(&els[0], PMIX_PROCID, &other, PMIX_PROC);
    CHECK("endpt/non-participant-refused", !endpt(PMIX_PROC_INFO_ARRAY, els, 1, parts, 2));
    PMIX_INFO_DESTRUCT(&els[0]);

    if (0 == failures) {
        fprintf(stderr, "test_connect_endpt: PASS\n");
    }
    return failures;
}

static int test_xfer_job_info(void)
{
    int failures = 0;
    prte_job_t *jdata;
    pmix_info_t info[3];
    char *str;
    uint32_t u32, *u32ptr;
    pmix_envar_t envt;
    prte_attribute_t *attr;
    size_t nenvars, k;
    bool found_app, flag;
    struct {
        const char *what;
        const char *key;
        const char *value;
        bool good;
    } readable[] = {
        {"xfer/stdin-all", PMIX_STDIN_TGT, "all", true},
        {"xfer/stdin-none", PMIX_STDIN_TGT, "none", true},
        {"xfer/stdin-rank", PMIX_STDIN_TGT, "3", true},
        {"xfer/stdin-word", PMIX_STDIN_TGT, "rank0", false},
        {"xfer/stdin-trailing", PMIX_STDIN_TGT, "3x", false},
        {"xfer/stdin-negative", PMIX_STDIN_TGT, "-1", false},
        {"xfer/stdin-empty", PMIX_STDIN_TGT, "", false},
        {"xfer/stdin-too-big", PMIX_STDIN_TGT, "4294967296", false},
        {"xfer/time-seconds", PMIX_JOB_TIMEOUT, "90", true},
        {"xfer/time-fields", PMIX_JOB_TIMEOUT, "1:30:00", true},
        {"xfer/time-unit", PMIX_JOB_TIMEOUT, "5s", true},
        {"xfer/time-word", PMIX_JOB_TIMEOUT, "soon", false},
        {"xfer/time-bad-field", PMIX_JOB_TIMEOUT, "1:x", false},
        {"xfer/time-empty", PMIX_JOB_TIMEOUT, "", false},
        {"xfer/spawn-time-word", PMIX_SPAWN_TIMEOUT, "soon", false},
    };

    /* a boolean directive lands as a job attribute */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR_IS_TOOL, NULL, PMIX_BOOL);
    CHECK("xfer/bool-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("xfer/bool-set",
          PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DVM_JOB));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* PMIX_NOTIFY_COMPLETION is recorded as its NEGATION, by presence.
     *
     * Notifying is the default, so what has to be written down is the
     * request NOT to - which is what PRTE_JOB_SILENT_TERMINATION is. Asking
     * for notification therefore leaves nothing set, and declining it is
     * what records something. This was the half-wired directive that the
     * attribute-pairing checker exists to catch: it used to be written to a
     * key nothing read, while the reader asked for a key nothing wrote, so
     * a tool declining notification was notified anyway. */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_NOTIFY_COMPLETION, NULL, PMIX_BOOL);
    CHECK("xfer/notify-true-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("xfer/notify-true-records-nothing",
          PRTE_ATTR_NOT_SET == prte_get_bool_attribute(&jdata->attributes,
                                                       PRTE_JOB_SILENT_TERMINATION));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    flag = false;
    PMIX_INFO_LOAD(&info[0], PMIX_NOTIFY_COMPLETION, &flag, PMIX_BOOL);
    CHECK("xfer/notify-false-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("xfer/notify-false-silences",
          PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_SILENT_TERMINATION));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* resource limits are checked at the spawn and kept for the daemons;
     * a list that cannot be read refuses the job */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_SPAWN_RLIMITS, "core=0:unlimited,nofile=64:128", PMIX_STRING);
    CHECK("xfer/rlimits-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    str = NULL;
    CHECK("xfer/rlimits-set",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_RLIMITS, (void **) &str, PMIX_STRING));
    CHECK("xfer/rlimits-value",
          NULL != str && 0 == strcmp(str, "core=0:unlimited,nofile=64:128"));
    free(str);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_SPAWN_RLIMITS, "core=4:2", PMIX_STRING);
    CHECK("xfer/rlimits-bad-refused",
          PRTE_ERR_BAD_PARAM == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("xfer/rlimits-bad-not-kept",
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_RLIMITS, NULL, PMIX_STRING));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    u32 = 7;
    PMIX_INFO_LOAD(&info[0], PMIX_SPAWN_RLIMITS, &u32, PMIX_UINT32);
    CHECK("xfer/rlimits-wrong-type-refused",
          PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* the group to run under: a number or a name, kept for the master */
    jdata = fresh_job();
    u32 = 4242;
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTED_GRPID, &u32, PMIX_UINT32);
    CHECK("xfer/group-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    u32 = 0;
    {
        uint32_t *u32p = &u32;

        CHECK("xfer/group-kept",
              prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, (void **) &u32p,
                                 PMIX_UINT32) && 4242 == u32);
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTED_GRPID, "prte-no-such-group", PMIX_STRING);
    CHECK("xfer/group-unknown-refused",
          PRTE_ERR_BAD_PARAM == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("xfer/group-unknown-not-kept",
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, NULL, PMIX_UINT32));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* a string directive is copied, not aliased */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_CPU_LIST, "0-3", PMIX_STRING);
    CHECK("xfer/str-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    str = NULL;
    CHECK("xfer/str-set",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_CPUSET, (void **) &str, PMIX_STRING));
    CHECK("xfer/str-value", NULL != str && 0 == strcmp(str, "0-3"));
    if (NULL != str) {
        free(str);
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* a numeric directive that goes through PMIX_VALUE_GET_NUMBER.  Note
     * the get-side convention: prte_get_attribute hands back a freshly
     * allocated value through a pointer-to-pointer, it does not fill a
     * caller-supplied scalar */
    jdata = fresh_job();
    u32 = 42;
    PMIX_INFO_LOAD(&info[0], PMIX_SESSION_ID, &u32, PMIX_UINT32);
    CHECK("xfer/u32-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    u32 = 0;
    u32ptr = &u32;   /* unload copies into caller-supplied storage for scalars */
    CHECK("xfer/u32-set",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_SESSION_ID, (void **) &u32ptr,
                             PMIX_UINT32));
    CHECK("xfer/u32-value", 42 == u32);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* cpus per proc is the divisor in the mapper's "how many procs fit on
     * this object", so zero must be refused here even though it is a valid
     * uint16. A real count still goes through. */
    {
        uint16_t pes = 0, *pesptr = &pes;

        jdata = fresh_job();
        PMIX_INFO_LOAD(&info[0], PMIX_CPUS_PER_PROC, &pes, PMIX_UINT16);
        CHECK("xfer/cpus-per-proc-zero-refused",
              PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
        CHECK("xfer/cpus-per-proc-zero-not-recorded",
              !prte_get_attribute(&jdata->attributes, PRTE_JOB_PES_PER_PROC, NULL, PMIX_UINT16));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);

        jdata = fresh_job();
        pes = 2;
        PMIX_INFO_LOAD(&info[0], PMIX_CPUS_PER_PROC, &pes, PMIX_UINT16);
        CHECK("xfer/cpus-per-proc-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
        pes = 0;
        CHECK("xfer/cpus-per-proc-set",
              prte_get_attribute(&jdata->attributes, PRTE_JOB_PES_PER_PROC, (void **) &pesptr,
                                 PMIX_UINT16));
        CHECK("xfer/cpus-per-proc-value", 2 == pes);
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);
    }

    /* map-by is accepted and records the policy on the map */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_MAPBY, "node", PMIX_STRING);
    CHECK("xfer/mapby-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("xfer/mapby-set", PRTE_MAPPING_POLICY_IS_SET(jdata->map->mapping));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* ...and a second, conflicting mapping policy is refused rather than
     * silently overwriting the first.  PPR and MAPBY are two spellings of
     * the same policy, so giving both must be an error */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_MAPBY, "node", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_PPR, "2:node", PMIX_STRING);
    CHECK("xfer/conflict", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 2));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_RELEASE(jdata);

    /* a bad policy string is rejected, not accepted-and-ignored */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_MAPBY, "notapolicy", PMIX_STRING);
    CHECK("xfer/bad-mapby", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* an unrecognized key is not an error - it is cached for delivery to
     * the job at nspace registration */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], "prte.test.unknown.key", "value", PMIX_STRING);
    CHECK("xfer/unknown-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("xfer/unknown-cached",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE, NULL, PMIX_POINTER));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* envar directives are multi-valued: each must land on the list, and none
     * may displace one already there under the same key - prte_pmix_xfer_app()
     * runs first and puts app_idx 0's directives on this same list */
    jdata = fresh_job();
    PMIX_ENVAR_CONSTRUCT(&envt);
    envt.envar = (char *) "APP_LEVEL";
    envt.value = (char *) "1";
    prte_append_attribute(&jdata->attributes, PRTE_JOB_SET_ENVAR, PRTE_ATTR_GLOBAL,
                          &envt, PMIX_ENVAR);
    envt.envar = (char *) "JOB_LEVEL";
    envt.value = (char *) "2";
    PMIX_INFO_LOAD(&info[0], PMIX_SET_ENVAR, &envt, PMIX_ENVAR);
    envt.envar = (char *) "JOB_LEVEL_2";
    envt.value = (char *) "3";
    PMIX_INFO_LOAD(&info[1], PMIX_SET_ENVAR, &envt, PMIX_ENVAR);
    CHECK("xfer/envar-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 2));
    nenvars = 0;
    found_app = false;
    PMIX_LIST_FOREACH(attr, &jdata->attributes, prte_attribute_t) {
        if (PRTE_JOB_SET_ENVAR == attr->key) {
            ++nenvars;
            if (0 == strcmp(attr->data.data.envar.envar, "APP_LEVEL")) {
                found_app = true;
            }
        }
    }
    CHECK("xfer/envar-count", 3 == nenvars);
    CHECK("xfer/envar-preexisting-kept", found_app);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_RELEASE(jdata);

    /* an empty directive array is a no-op, not a fault */
    jdata = fresh_job();
    CHECK("xfer/empty", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, NULL, 0));
    PMIX_RELEASE(jdata);

    /* A directive whose value is a PMIX_STRING carrying no string is what
     * PMIX_INFO_LOAD produces from a NULL - an ordinary thing for an
     * application to hand PMIx_Spawn, and something PMIx itself treats as
     * legal.  The branches that parse such a value rather than pass it on
     * to a NULL-tolerant callee used to dereference it, and the daemon
     * faulted.  Each of these must come back as a refusal, and must come
     * back at all. */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_STDIN_TGT, NULL, PMIX_STRING);
    CHECK("xfer/null-stdin-tgt", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_SPAWN_TIMEOUT, NULL, PMIX_STRING);
    CHECK("xfer/null-spawn-timeout", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_TIMEOUT, NULL, PMIX_STRING);
    CHECK("xfer/null-job-timeout", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* a value that cannot be read is refused, and never taken for another
     * one: "rank0" was rank 0, and a time that is no number was no limit */
    {
        for (k = 0; k < sizeof(readable) / sizeof(readable[0]); k++) {
            jdata = fresh_job();
            PMIX_INFO_LOAD(&info[0], readable[k].key, readable[k].value, PMIX_STRING);
            CHECK(readable[k].what,
                  readable[k].good == (PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1)));
            PMIX_INFO_DESTRUCT(&info[0]);
            PMIX_RELEASE(jdata);
        }
    }

    jdata = fresh_job();
    /* from the DVM itself, so that it is the value that is judged */
    PMIX_XFER_PROCID(&jdata->originator, PRTE_PROC_MY_NAME);
    PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, NULL, PMIX_PROC);
    CHECK("xfer/null-parent-id", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* A job's parent is the process that asked for it, which the DVM records
     * as its originator: a requester may not name one, whoever it names. Only
     * the DVM's own process does, for prterun's proxy. */
    {
        pmix_proc_t parent, save_me;

        memcpy(&save_me, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));
        PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "unit-test-dvm@0", 0);
        PMIX_LOAD_PROCID(&parent, "unit-test-parent@1", 3);

        jdata = fresh_job();
        PMIX_LOAD_PROCID(&jdata->originator, "unit-test-requester@2", 0);
        PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, &parent, PMIX_PROC);
        CHECK("xfer/parent-from-requester-refused",
              PRTE_ERR_BAD_PARAM == prte_pmix_xfer_job_info(jdata, info, 1));
        CHECK("...and the requester stays the originator",
              PMIX_CHECK_NSPACE(jdata->originator.nspace, "unit-test-requester@2"));
        PMIX_RELEASE(jdata);

        jdata = fresh_job();
        PMIX_LOAD_PROCID(&jdata->originator, "unit-test-requester@2", 0);
        PMIX_LOAD_PROCID(&parent, "unit-test-requester@2", 0);
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, &parent, PMIX_PROC);
        CHECK("xfer/parent-naming-itself-refused",
              PRTE_ERR_BAD_PARAM == prte_pmix_xfer_job_info(jdata, info, 1));
        PMIX_RELEASE(jdata);

        jdata = fresh_job();
        PMIX_LOAD_PROCID(&jdata->originator, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
        PMIX_LOAD_PROCID(&parent, "unit-test-parent@1", 3);
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, &parent, PMIX_PROC);
        CHECK("xfer/parent-from-dvm-accepted",
              PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
        CHECK("...and becomes the originator",
              PMIX_CHECK_PROCID_STRICT(&jdata->originator, &parent));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);
        memcpy(PRTE_PROC_MY_NAME, &save_me, sizeof(pmix_proc_t));
    }

    /* ...and a key whose value we only ever hand onward stays a no-op: the
     * guard above must not have turned every empty value into a refusal */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_ALLOC_ID, NULL, PMIX_STRING);
    CHECK("xfer/null-passthrough", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* A value of the wrong type for its key is refused before anything
     * reads it: PMIx does not check a value's type against its key, and
     * read through the member its key implies, an integer becomes an
     * address. */
    {
        uint64_t big = 0x4141414141414141ULL;
        int32_t ints[2] = {1, 2};
        pmix_data_array_t darray;
        pmix_proc_t procs[1];

        jdata = fresh_job();
        PMIX_INFO_LOAD(&info[0], PMIX_MAPBY, &big, PMIX_UINT64);
        CHECK("xfer/mapby-not-string", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);

        jdata = fresh_job();
        /* from the DVM itself, so that it is the value that is judged */
        PMIX_XFER_PROCID(&jdata->originator, PRTE_PROC_MY_NAME);
        PMIX_INFO_LOAD(&info[0], PMIX_PARENT_ID, "not-a-proc", PMIX_STRING);
        CHECK("xfer/parent-not-proc", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);

        jdata = fresh_job();
        PMIX_INFO_LOAD(&info[0], PMIX_SET_ENVAR, "FOO=bar", PMIX_STRING);
        CHECK("xfer/envar-not-envar", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);

        /* an array is read by its element type as well */
        jdata = fresh_job();
        darray.type = PMIX_INT32;
        darray.size = 2;
        darray.array = ints;
        PMIX_INFO_LOAD(&info[0], PMIX_COLOCATE_PROCS, &darray, PMIX_DATA_ARRAY);
        CHECK("xfer/colocate-not-procs", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);

        /* ...and the right types still go through */
        jdata = fresh_job();
        PMIX_LOAD_PROCID(&procs[0], "prte-test-other@1", 0);
        darray.type = PMIX_PROC;
        darray.size = 1;
        darray.array = procs;
        PMIX_INFO_LOAD(&info[0], PMIX_COLOCATE_PROCS, &darray, PMIX_DATA_ARRAY);
        CHECK("xfer/colocate-procs", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(jdata);
    }

    return failures;
}

/*
 * prte_pmix_xfer_app() -- app translation, and the ownership contract that
 * goes with it.
 */
static int test_xfer_app(void)
{
    uint32_t u32 = 0;
    int failures = 0;
    prte_job_t *jdata;
    prte_app_context_t *app;
    pmix_app_t papp;
    const char *spelled[] = {"2:node", "ppr:2:node", "2:node:pe=4"};
    const char *unread[] = {"2", "ppr:2", "node:2", "ppr:node:2", ""};
    char *pattern = NULL;

    /* the ordinary case: cmd, argv and maxprocs come across */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("/bin/hostname");
    PMIx_Argv_append_nosize(&papp.argv, "hostname");
    papp.maxprocs = 3;
    CHECK("app/rc", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
    CHECK("app/count", 1 == jdata->num_apps);
    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
    CHECK("app/present", NULL != app);
    if (NULL != app) {
        CHECK("app/cmd", NULL != app->app && 0 == strcmp(app->app, "/bin/hostname"));
        CHECK("app/argv", NULL != app->argv && 0 == strcmp(app->argv[0], "hostname"));
        CHECK("app/nprocs", 3 == app->num_procs);
        CHECK("app/idx", 0 == app->idx);
        /* the app must point back at the job it was added to */
        CHECK("app/backptr", (struct prte_job_t *) jdata == app->job);
    }
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    /* with no cmd, argv[0] becomes the executable */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    PMIx_Argv_append_nosize(&papp.argv, "uptime");
    papp.maxprocs = 1;
    CHECK("app/argv0-rc", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
    CHECK("app/argv0", NULL != app && NULL != app->app && 0 == strcmp(app->app, "uptime"));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    /* neither cmd nor argv is a bad-param error */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    CHECK("app/no-cmd", PRTE_SUCCESS != prte_pmix_xfer_app(jdata, &papp));
    /* ...and, critically, the caller's job object must still be alive and
     * usable.  This used to PMIX_RELEASE(jdata) on an error path, handing
     * the caller back a dangling pointer it went on to use and release
     * again.  Touching jdata here is the assertion. */
    CHECK("app/job-alive", NULL != jdata->map);
    jdata->num_procs = 7;
    CHECK("app/job-usable", 7 == jdata->num_procs);
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    /* two apps land at successive indices, and num_apps tracks them */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("a");
    papp.maxprocs = 1;
    CHECK("app/multi-1", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("b");
    papp.maxprocs = 2;
    CHECK("app/multi-2", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
    CHECK("app/multi-count", 2 == jdata->num_apps);
    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 1);
    CHECK("app/multi-idx", NULL != app && 1 == app->idx);
    CHECK("app/multi-cmd", NULL != app && 0 == strcmp(app->app, "b"));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    /* PMIX_WDIR overrides whatever pmix_app_t.cwd already gave us, so the
     * earlier value has to be let go rather than stranded - and a WDIR
     * carrying no string at all must be refused rather than dereferenced */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("c");
    papp.cwd = strdup("/tmp");
    papp.maxprocs = 1;
    PMIX_INFO_CREATE(papp.info, 1);
    papp.ninfo = 1;
    PMIX_INFO_LOAD(&papp.info[0], PMIX_WDIR, "/usr", PMIX_STRING);
    CHECK("app/wdir-rc", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
    CHECK("app/wdir-override", NULL != app && NULL != app->cwd
                               && 0 == strcmp(app->cwd, "/usr"));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("d");
    papp.maxprocs = 1;
    PMIX_INFO_CREATE(papp.info, 1);
    papp.ninfo = 1;
    PMIX_INFO_LOAD(&papp.info[0], PMIX_WDIR, NULL, PMIX_STRING);
    CHECK("app/wdir-null", PRTE_SUCCESS != prte_pmix_xfer_app(jdata, &papp));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    /* every environment entry has to be a NAME=value assignment */
    {
        const char *bad[] = {"NOT_AN_ASSIGNMENT", "=value"};
        size_t b;

        for (b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
            jdata = fresh_job();
            PMIX_APP_CONSTRUCT(&papp);
            papp.cmd = strdup("hostname");
            papp.maxprocs = 1;
            PMIx_Argv_append_nosize(&papp.env, "GOOD=1");
            PMIx_Argv_append_nosize(&papp.env, bad[b]);
            CHECK("app/env-not-assignment", PRTE_SUCCESS != prte_pmix_xfer_app(jdata, &papp));
            PMIX_APP_DESTRUCT(&papp);
            PMIX_RELEASE(jdata);
        }
        jdata = fresh_job();
        PMIX_APP_CONSTRUCT(&papp);
        papp.cmd = strdup("hostname");
        papp.maxprocs = 1;
        PMIx_Argv_append_nosize(&papp.env, "GOOD=1");
        PMIx_Argv_append_nosize(&papp.env, "EMPTY=");
        CHECK("app/env-assignments", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
        CHECK("app/env-copied", NULL != app && 2 == PMIx_Argv_count(app->env));
        PMIX_APP_DESTRUCT(&papp);
        PMIX_RELEASE(jdata);
    }

    /* an app-level directive of the wrong type is refused too */
    {
        int32_t i32 = 7;
        jdata = fresh_job();
        PMIX_APP_CONSTRUCT(&papp);
        papp.cmd = strdup("hostname");
        papp.maxprocs = 1;
        PMIX_INFO_CREATE(papp.info, 1);
        papp.ninfo = 1;
        PMIX_INFO_LOAD(&papp.info[0], PMIX_WDIR, &i32, PMIX_INT32);
        CHECK("app/wdir-not-string", PRTE_SUCCESS != prte_pmix_xfer_app(jdata, &papp));
        PMIX_APP_DESTRUCT(&papp);
        PMIX_RELEASE(jdata);
    }

    /* a job has one group, so one app cannot be given its own */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("hostname");
    papp.maxprocs = 1;
    PMIX_INFO_CREATE(papp.info, 1);
    papp.ninfo = 1;
    u32 = 4242;
    PMIX_INFO_LOAD(&papp.info[0], PMIX_REQUESTED_GRPID, &u32, PMIX_UINT32);
    CHECK("app/group-refused", PRTE_ERR_BAD_PARAM == prte_pmix_xfer_app(jdata, &papp));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    /* zero processes asks the mapper for the count; a negative count is
     * refused, because the mappers that do not compute one added it to the
     * job's unsigned total */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("hostname");
    papp.maxprocs = -1;
    CHECK("app/maxprocs-negative", PRTE_SUCCESS != prte_pmix_xfer_app(jdata, &papp));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("hostname");
    papp.maxprocs = 0;
    CHECK("app/maxprocs-zero", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
    CHECK("app/maxprocs-zero-kept", NULL != app && 0 == app->num_procs);
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    /* a ppr pattern's pe= is a count of cpus held in a uint16: it must be a
     * whole number from 1 to 65535, as PE= on a mapping policy must */
    {
        const char *bad[] = {"ppr:2:node:pe=-1", "ppr:2:node:pe=0", "ppr:2:node:pe=65536",
                             "ppr:2:node:pe=abc", "ppr:2:node:pe=", "ppr:2:node:pe=3x"};
        uint16_t pes = 0, *pesptr = &pes;
        size_t b;

        for (b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
            jdata = fresh_job();
            PMIX_APP_CONSTRUCT(&papp);
            papp.cmd = strdup("hostname");
            papp.maxprocs = 1;
            PMIX_INFO_CREATE(papp.info, 1);
            papp.ninfo = 1;
            PMIX_INFO_LOAD(&papp.info[0], PMIX_PPR, bad[b], PMIX_STRING);
            CHECK("app/ppr-pe-refused", PRTE_SUCCESS != prte_pmix_xfer_app(jdata, &papp));
            PMIX_APP_DESTRUCT(&papp);
            PMIX_RELEASE(jdata);
        }

        jdata = fresh_job();
        PMIX_APP_CONSTRUCT(&papp);
        papp.cmd = strdup("hostname");
        papp.maxprocs = 1;
        PMIX_INFO_CREATE(papp.info, 1);
        papp.ninfo = 1;
        PMIX_INFO_LOAD(&papp.info[0], PMIX_PPR, "ppr:2:node:pe=4", PMIX_STRING);
        CHECK("app/ppr-pe-rc", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
        CHECK("app/ppr-pe-set",
              NULL != app &&
              prte_get_attribute(&app->attributes, PRTE_APP_PES_PER_PROC, (void **) &pesptr,
                                 PMIX_UINT16));
        CHECK("app/ppr-pe-value", 4 == pes);
        PMIX_APP_DESTRUCT(&papp);
        PMIX_RELEASE(jdata);

        /* the whole job's pattern is spelled without the leading "ppr", and
         * an app's may be too */
        for (b = 0; b < sizeof(spelled) / sizeof(spelled[0]); b++) {
            pattern = NULL;
            jdata = fresh_job();
            PMIX_APP_CONSTRUCT(&papp);
            papp.cmd = strdup("hostname");
            papp.maxprocs = 1;
            PMIX_INFO_CREATE(papp.info, 1);
            papp.ninfo = 1;
            PMIX_INFO_LOAD(&papp.info[0], PMIX_PPR, spelled[b], PMIX_STRING);
            CHECK(spelled[b], PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
            app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
            CHECK("app/ppr-pattern",
                  NULL != app &&
                  prte_get_attribute(&app->attributes, PRTE_APP_PPR, (void **) &pattern,
                                     PMIX_STRING) &&
                  0 == strcmp(pattern, "2:node"));
            free(pattern);
            PMIX_APP_DESTRUCT(&papp);
            PMIX_RELEASE(jdata);
        }
        for (b = 0; b < sizeof(unread) / sizeof(unread[0]); b++) {
            jdata = fresh_job();
            PMIX_APP_CONSTRUCT(&papp);
            papp.cmd = strdup("hostname");
            papp.maxprocs = 1;
            PMIX_INFO_CREATE(papp.info, 1);
            papp.ninfo = 1;
            PMIX_INFO_LOAD(&papp.info[0], PMIX_PPR, unread[b], PMIX_STRING);
            CHECK("app/ppr-unreadable-refused",
                  PRTE_SUCCESS != prte_pmix_xfer_app(jdata, &papp));
            PMIX_APP_DESTRUCT(&papp);
            PMIX_RELEASE(jdata);
        }
    }

    return failures;
}

/*
 * pmix_server_cache_job_info() -- the "I don't recognize this key, hold it
 * for nspace registration" path that prte_pmix_xfer_job_info falls back to.
 * It creates the cache list lazily on first use and appends thereafter; a
 * regression that recreated the list would silently drop every earlier key.
 */
static int test_job_info_cache(void)
{
    int failures = 0;
    prte_job_t *jdata;
    pmix_info_t info;
    pmix_list_t *cache = NULL;

    jdata = fresh_job();
    CHECK("cache/absent",
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE, NULL, PMIX_POINTER));

    PMIX_INFO_LOAD(&info, "prte.test.first", "1", PMIX_STRING);
    pmix_server_cache_job_info(jdata, &info);
    PMIX_INFO_DESTRUCT(&info);

    PMIX_INFO_LOAD(&info, "prte.test.second", "2", PMIX_STRING);
    pmix_server_cache_job_info(jdata, &info);
    PMIX_INFO_DESTRUCT(&info);

    CHECK("cache/present",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE, (void **) &cache,
                             PMIX_POINTER));
    /* the cache is a borrowed pointer - the job owns the list */
    CHECK("cache/both-kept", NULL != cache && 2 == pmix_list_get_size(cache));

    PMIX_RELEASE(jdata);
    return failures;
}

/*
 * Environment directives, and the order they are applied in.
 *
 * --set-env replaces a variable's value outright; --prepend-env and
 * --append-env edit the value already there; --unset-env removes it; -x
 * forwards one.  So the order the user gave them in IS the result:
 *
 *   --prepend-env "FOO[:]" x --set-env FOO=1     must leave  FOO=1
 *   --set-env FOO=1 --prepend-env "FOO[:]" x     must leave  FOO=x:1
 *
 * Both are what the user asked for; neither is a merge policy the runtime
 * gets to choose.  create_app() therefore has to emit the directives onto
 * the app's info list in command-line order, because that list is applied
 * in order (see the PRTE_JOB_*_ENVAR loop in odls_base_default_fns.c).
 *
 * The hard case is an option repeated after another has intervened:
 *
 *   --set-env FOO=1 --prepend-env "FOO[:]" x --set-env FOO=2
 *
 * The parse result groups every occurrence of an option onto that option's
 * single instance, so walking those instances applies BOTH sets and then
 * the prepend, arriving at FOO=x:2 where the user asked for FOO=2.  The
 * ordering has to come from the position each value was given at, which is
 * what pmix_cmd_line_get_ordered() reports.
 *
 * Each case below is checked twice: the sequence of directives emitted,
 * and the value a process would actually end up with after they are
 * applied the way the odls applies them.  The second is the one that
 * matters to a user; the first says where it went wrong when it does.
 *
 * Built against a PMIx that predates PMIX_CAP_CLI_ORDER there are no
 * position stamps to take the order from, and create_app() falls back to
 * walking the parse result's instances -- which emits every occurrence of
 * an option at the position of that option's FIRST occurrence.  That is
 * the documented, correct-as-far-as-it-goes fallback, so the cases it
 * cannot place are skipped there rather than failed: a build against an
 * older PMIx still checks everything the fallback does claim to get
 * right.  What went unchecked is counted and reported, so the reduced
 * coverage is visible rather than passing silently.
 */

/* The environment directive options, and how many tokens of value each
 * one carries after it. */
static const struct {
    const char *opt;
    int nvals;
} envar_opts[] = {
    {"--set-env", 1},
    {"--unset-env", 1},
    {"-x", 1},
    {"--prepend-env", 2},   /* the variable name, then the value */
    {"--append-env", 2},
    {NULL, 0}
};

/*
 * Collect the directive options of one app segment -- argv from "start"
 * up to a ':' or the end -- and return the index the scan stopped at, so
 * an MPMD command line can be walked segment by segment.  An option's
 * values are consumed with it: they are values, not options, even when
 * one happens to be spelled like one.
 */
static size_t envar_segment_opts(const char *const *argv, size_t start,
                                 const char **opts, size_t maxopts,
                                 size_t *nopts)
{
    size_t n, i;
    int v;

    *nopts = 0;
    for (n = start; NULL != argv[n];) {
        if (0 == strcmp(":", argv[n])) {
            return n + 1;
        }
        for (i = 0; NULL != envar_opts[i].opt; i++) {
            if (0 == strcmp(envar_opts[i].opt, argv[n])) {
                break;
            }
        }
        if (NULL == envar_opts[i].opt) {
            /* not a directive - nothing to place */
            ++n;
            continue;
        }
        if (*nopts < maxopts) {
            opts[(*nopts)++] = envar_opts[i].opt;
        }
        for (v = 0, ++n; v < envar_opts[i].nvals && NULL != argv[n]; v++, n++) {
            continue;
        }
    }
    return n;
}

/* Do the occurrences of each option in this sequence already sit
 * together?  If they do, grouping them onto each option's first
 * occurrence changes nothing and the instances walk reproduces the
 * command line; if they do not, only the stamps can place them. */
static bool envar_opts_contiguous(const char *const *opts, size_t nopts)
{
    size_t n, i;

    for (n = 1; n < nopts; n++) {
        if (0 == strcmp(opts[n], opts[n - 1])) {
            continue;
        }
        /* a different option than the one before it - so this is the
         * start of a run, and it must be this option's FIRST run */
        for (i = 0; i < n; i++) {
            if (0 == strcmp(opts[n], opts[i])) {
                return false;
            }
        }
    }
    return true;
}

/* True when this command line can only be ordered from the stamps: some
 * directive option recurs after a different one intervened.  Checked per
 * app segment, because each segment is parsed on its own. */
static bool envar_needs_cli_order(const char *const *argv)
{
    const char *opts[32];
    size_t nopts, n = 0;

    while (NULL != argv[n]) {
        n = envar_segment_opts(argv, n, opts, 32, &nopts);
        if (!envar_opts_contiguous(opts, nopts)) {
            return true;
        }
    }
    return false;
}

/* Find "name" in an env array and return a pointer to its value, or NULL.
 * Mirrors envar_value() in odls_base_default_fns.c. */
static char *test_envar_value(char *envstr, const char *name)
{
    size_t len = strlen(name);

    if (0 != strncmp(envstr, name, len) || '=' != envstr[len]) {
        return NULL;
    }
    return envstr + len + 1;
}

/* Apply one directive to an environment exactly as the odls does. */
static void test_apply_envar(pmix_info_t *info, char ***env)
{
    pmix_envar_t *envar;
    char *ptr, *tmp;
    bool found;
    int n, m;

    if (PMIX_CHECK_KEY(info, PMIX_UNSET_ENVAR)) {
        for (n = 0; NULL != (*env) && NULL != (*env)[n]; n++) {
            if (NULL != test_envar_value((*env)[n], info->value.data.string)) {
                free((*env)[n]);
                for (m = n; NULL != (*env)[m + 1]; m++) {
                    (*env)[m] = (*env)[m + 1];
                }
                (*env)[m] = NULL;
                break;
            }
        }
        return;
    }
    if (PMIX_ENVAR != info->value.type) {
        return;
    }
    envar = &info->value.data.envar;

    if (PMIX_CHECK_KEY(info, PMIX_SET_ENVAR) ||
        PMIX_CHECK_KEY(info, PMIX_ADD_ENVAR)) {
        PMIx_Setenv(envar->envar, envar->value, true, env);
        return;
    }

    found = false;
    for (n = 0; NULL != (*env) && NULL != (*env)[n]; n++) {
        ptr = test_envar_value((*env)[n], envar->envar);
        if (NULL == ptr) {
            continue;
        }
        if (PMIX_CHECK_KEY(info, PMIX_PREPEND_ENVAR)) {
            pmix_asprintf(&tmp, "%s=%s%c%s", envar->envar, envar->value,
                          envar->separator, ptr);
        } else {
            pmix_asprintf(&tmp, "%s=%s%c%s", envar->envar, ptr,
                          envar->separator, envar->value);
        }
        free((*env)[n]);
        (*env)[n] = tmp;
        found = true;
        break;
    }
    if (!found) {
        // nothing to edit - the directive sets the variable
        PMIx_Setenv(envar->envar, envar->value, true, env);
    }
    return;
}

/* Render one directive as "KEY NAME[sep]=value", so a mismatch reports
 * what was emitted rather than just that something was. */
static char *test_render_envar(pmix_info_t *info)
{
    pmix_envar_t *envar;
    char *out = NULL;

    if (PMIX_CHECK_KEY(info, PMIX_UNSET_ENVAR)) {
        pmix_asprintf(&out, "unset %s", info->value.data.string);
        return out;
    }
    if (PMIX_ENVAR != info->value.type) {
        return NULL;
    }
    envar = &info->value.data.envar;
    if (PMIX_CHECK_KEY(info, PMIX_SET_ENVAR)) {
        pmix_asprintf(&out, "set %s=%s", envar->envar, envar->value);
    } else if (PMIX_CHECK_KEY(info, PMIX_PREPEND_ENVAR)) {
        pmix_asprintf(&out, "prepend %s[%c]=%s", envar->envar,
                      envar->separator, envar->value);
    } else if (PMIX_CHECK_KEY(info, PMIX_APPEND_ENVAR)) {
        pmix_asprintf(&out, "append %s[%c]=%s", envar->envar,
                      envar->separator, envar->value);
    }
    return out;
}

/* Reach the "prte" personality through the framework: its module belongs
 * to a component that may be a DSO, and is not visible outside libprrte in
 * a hidden-visibility build. */
static prte_schizo_base_module_t *envar_test_schizo(void)
{
    prte_schizo_base_active_module_t *mod;

    PMIX_LIST_FOREACH(mod, &prte_schizo_base.active_modules,
                      prte_schizo_base_active_module_t)
    {
        if (NULL != mod->module->name &&
            0 == strcmp("prte", mod->module->name)) {
            return mod->module;
        }
    }
    fprintf(stderr, "FAIL [envar]: no prte schizo module\n");
    return NULL;
}

typedef struct {
    const char *desc;
    const char *argv[24];
    const char *seq;    /* '|'-joined directives, in the order emitted */
    const char *foo;    /* value of FOO afterwards, NULL if it is not set */
    const char *bar;    /* value of BAR afterwards, NULL if it is not set */
} envar_case_t;

static envar_case_t envar_cases[] = {

    /* ---- the two orderings that must not be confused ---------------- */
    {"set then prepend",
     {"prterun", "--set-env", "FOO=1", "--prepend-env", "FOO[:]", "x",
      "myapp", NULL},
     "set FOO=1|prepend FOO[:]=x", "x:1", NULL},

    {"prepend then set",
     {"prterun", "--prepend-env", "FOO[:]", "x", "--set-env", "FOO=1",
      "myapp", NULL},
     "prepend FOO[:]=x|set FOO=1", "1", NULL},

    /* ---- THE case: an option repeated after another intervened ------ */
    {"set, prepend, set",
     {"prterun", "--set-env", "FOO=1", "--prepend-env", "FOO[:]", "x",
      "--set-env", "FOO=2", "myapp", NULL},
     "set FOO=1|prepend FOO[:]=x|set FOO=2", "2", NULL},

    {"prepend, set, prepend",
     {"prterun", "--prepend-env", "FOO[:]", "a", "--set-env", "FOO=1",
      "--prepend-env", "FOO[:]", "b", "myapp", NULL},
     "prepend FOO[:]=a|set FOO=1|prepend FOO[:]=b", "b:1", NULL},

    /* ---- all four directives interleaved ---------------------------- */
    {"set, append, set, prepend",
     {"prterun", "--set-env", "FOO=1", "--append-env", "FOO[:]", "z",
      "--set-env", "FOO=2", "--prepend-env", "FOO[:]", "y", "myapp", NULL},
     "set FOO=1|append FOO[:]=z|set FOO=2|prepend FOO[:]=y", "y:2", NULL},

    {"append, prepend, append",
     {"prterun", "--append-env", "FOO[,]", "a", "--prepend-env", "FOO[,]",
      "b", "--append-env", "FOO[,]", "c", "myapp", NULL},
     "append FOO[,]=a|prepend FOO[,]=b|append FOO[,]=c", "b,a,c", NULL},

    /* ---- unset in the middle ---------------------------------------- */
    {"set, unset, set",
     {"prterun", "--set-env", "FOO=1", "--unset-env", "FOO",
      "--set-env", "FOO=2", "myapp", NULL},
     "set FOO=1|unset FOO|set FOO=2", "2", NULL},

    {"set, unset",
     {"prterun", "--set-env", "FOO=1", "--unset-env", "FOO", "myapp", NULL},
     "set FOO=1|unset FOO", NULL, NULL},

    /* a prepend onto a variable that was just unset has nothing to edit,
     * so it sets it - the ordering has to survive to get that right */
    {"set, unset, prepend",
     {"prterun", "--set-env", "FOO=1", "--unset-env", "FOO",
      "--prepend-env", "FOO[:]", "x", "myapp", NULL},
     "set FOO=1|unset FOO|prepend FOO[:]=x", "x", NULL},

    /* ---- -x, which forwards a variable and can also set one --------- */
    {"-x, prepend, -x",
     {"prterun", "-x", "FOO=1", "--prepend-env", "FOO[:]", "x",
      "-x", "FOO=2", "myapp", NULL},
     "set FOO=1|prepend FOO[:]=x|set FOO=2", "2", NULL},

    /* ---- two variables interleaved: no cross-talk -------------------- */
    {"two variables interleaved",
     {"prterun", "--set-env", "FOO=1", "--set-env", "BAR=1",
      "--prepend-env", "FOO[:]", "x", "--append-env", "BAR[:]", "y",
      "myapp", NULL},
     "set FOO=1|set BAR=1|prepend FOO[:]=x|append BAR[:]=y", "x:1", "1:y"},

    /* ---- the plain repeats, which the grouped walk got right and must
     * still get right --------------------------------------------------*/
    {"set repeated with nothing between",
     {"prterun", "--set-env", "FOO=1", "--set-env", "FOO=2", "myapp", NULL},
     "set FOO=1|set FOO=2", "2", NULL},

    {"prepend repeated with nothing between",
     {"prterun", "--prepend-env", "FOO[:]", "a", "--prepend-env", "FOO[:]",
      "b", "myapp", NULL},
     "prepend FOO[:]=a|prepend FOO[:]=b", "b:a", NULL},

    /* ---- a long alternation, to be sure nothing drifts --------------- */
    {"six alternating directives",
     {"prterun", "--set-env", "FOO=1", "--prepend-env", "FOO[:]", "a",
      "--set-env", "FOO=2", "--prepend-env", "FOO[:]", "b",
      "--set-env", "FOO=3", "--prepend-env", "FOO[:]", "c",
      "myapp", NULL},
     "set FOO=1|prepend FOO[:]=a|set FOO=2|prepend FOO[:]=b|"
     "set FOO=3|prepend FOO[:]=c", "c:3", NULL},

    /* ---- an unrelated option in between must not disturb the order --- */
    {"an unrelated option between the two sets",
     {"prterun", "--set-env", "FOO=1", "--prepend-env", "FOO[:]", "x",
      "--np", "2", "--set-env", "FOO=2", "myapp", NULL},
     "set FOO=1|prepend FOO[:]=x|set FOO=2", "2", NULL},

    {NULL, {NULL}, NULL, NULL, NULL}
};

/* Collect the envar directives an app carries, in list order, and the
 * environment they produce. */
static int check_envar_app(const char *desc, prte_pmix_app_t *app,
                           const envar_case_t *c)
{
    pmix_data_array_t darray;
    pmix_info_t *infos;
    char **rendered = NULL, **env = NULL;
    char *got = NULL, *entry, *val;
    int failures = 0, rc;
    size_t n;

    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 0, PMIX_INFO);
    rc = PMIx_Info_list_convert(app->info, &darray);
    if (PMIX_SUCCESS != rc && PMIX_ERR_EMPTY != rc) {
        fprintf(stderr, "FAIL [%s]: info list convert: %s\n", desc,
                PMIx_Error_string(rc));
        return 1;
    }
    infos = (pmix_info_t *) darray.array;
    for (n = 0; n < darray.size; n++) {
        entry = test_render_envar(&infos[n]);
        if (NULL == entry) {
            continue;
        }
        PMIx_Argv_append_nosize(&rendered, entry);
        free(entry);
        test_apply_envar(&infos[n], &env);
    }
    got = (NULL == rendered) ? strdup("") : PMIx_Argv_join(rendered, '|');

    if (0 != strcmp(got, c->seq)) {
        fprintf(stderr, "FAIL [%s]: directives\n   wanted %s\n   got    %s\n",
                desc, c->seq, got);
        ++failures;
    }

    val = NULL;
    for (n = 0; NULL != env && NULL != env[n]; n++) {
        if (NULL != (entry = test_envar_value(env[n], "FOO"))) {
            val = entry;
            break;
        }
    }
    if ((NULL == c->foo) != (NULL == val) ||
        (NULL != c->foo && NULL != val && 0 != strcmp(c->foo, val))) {
        fprintf(stderr, "FAIL [%s]: FOO wanted \"%s\", got \"%s\"\n", desc,
                (NULL == c->foo) ? "(unset)" : c->foo,
                (NULL == val) ? "(unset)" : val);
        ++failures;
    }

    if (NULL != c->bar) {
        val = NULL;
        for (n = 0; NULL != env && NULL != env[n]; n++) {
            if (NULL != (entry = test_envar_value(env[n], "BAR"))) {
                val = entry;
                break;
            }
        }
        if (NULL == val || 0 != strcmp(c->bar, val)) {
            fprintf(stderr, "FAIL [%s]: BAR wanted \"%s\", got \"%s\"\n", desc,
                    c->bar, (NULL == val) ? "(unset)" : val);
            ++failures;
        }
    }

    free(got);
    PMIx_Argv_free(rendered);
    PMIx_Argv_free(env);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
    return failures;
}

/*
 * The --prefix / --pmix-prefix / --app-prefix conflict checks in
 * create_app(), driven through prte_parse_locals().
 *
 * The pmix-prefix check counted instances of PRTE_CLI_PREFIX while walking
 * PRTE_CLI_PMIX_PREFIX's values.  That both skipped the check whenever no
 * --prefix was given - so conflicting --pmix-prefix values were silently
 * accepted and the first one used - and walked the value array past its
 * NULL terminator whenever more --prefix values were given than
 * --pmix-prefix ones, which segfaulted the tool.
 */
typedef struct {
    const char *desc;
    const char *argv[12];
    bool accept;
    const char *prte_prefix;  /* expected PRTE_PREFIX in jobdata, or NULL */
    const char *pmix_prefix;  /* expected PMIX_PREFIX in jobdata, or NULL */
} prefix_case_t;

static prefix_case_t prefix_cases[] = {
    {"prefix/two-prte-one-pmix",
     {"prterun", "--prefix", "/opt/x", "--prefix", "/opt/x",
      "--pmix-prefix", "/opt/y", "hostname", NULL},
     true, "/opt/x", "/opt/y"},
    {"prefix/pmix-conflict",
     {"prterun", "--pmix-prefix", "/opt/a", "--pmix-prefix", "/opt/b",
      "hostname", NULL},
     false, NULL, NULL},
    {"prefix/pmix-repeat-agrees",
     {"prterun", "--pmix-prefix", "/opt/a", "--pmix-prefix", "/opt/a",
      "hostname", NULL},
     true, NULL, "/opt/a"},
    {"prefix/prte-conflict",
     {"prterun", "--prefix", "/opt/a", "--prefix", "/opt/b",
      "hostname", NULL},
     false, NULL, NULL},
    {"prefix/prte-repeat-agrees",
     {"prterun", "--prefix", "/opt/a", "--prefix", "/opt/a",
      "hostname", NULL},
     true, "/opt/a", NULL},
    {NULL, {NULL}, false, NULL, NULL}
};

static const char *find_jobdata(pmix_list_t *jobdata, const char *key)
{
    prte_info_item_t *item;

    PMIX_LIST_FOREACH(item, jobdata, prte_info_item_t) {
        if (PMIx_Check_key(item->info.key, key)) {
            return item->info.value.data.string;
        }
    }
    return NULL;
}

static int test_prefix_conflicts(void)
{
    prte_schizo_base_module_t *schizo;
    prefix_case_t *c;
    pmix_list_t apps, jobdata;
    const char *got;
    int failures = 0, rc;
    char buf[128];

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }

    for (c = prefix_cases; NULL != c->desc; c++) {
        PMIX_CONSTRUCT(&apps, pmix_list_t);
        PMIX_CONSTRUCT(&jobdata, pmix_list_t);
        rc = prte_parse_locals(schizo, &apps, (char **) c->argv,
                               NULL, NULL, &jobdata, NULL);
        snprintf(buf, sizeof(buf), "%s/rc", c->desc);
        CHECK(buf, c->accept == (PRTE_SUCCESS == rc));
        if (c->accept && PRTE_SUCCESS == rc) {
            got = find_jobdata(&jobdata, "PRTE_PREFIX");
            snprintf(buf, sizeof(buf), "%s/prte-prefix", c->desc);
            CHECK(buf, (NULL == c->prte_prefix)
                           ? (NULL == got)
                           : (NULL != got && 0 == strcmp(got, c->prte_prefix)));
            got = find_jobdata(&jobdata, PMIX_PREFIX);
            snprintf(buf, sizeof(buf), "%s/pmix-prefix", c->desc);
            CHECK(buf, (NULL == c->pmix_prefix)
                           ? (NULL == got)
                           : (NULL != got && 0 == strcmp(got, c->pmix_prefix)));
        }
        PMIX_LIST_DESTRUCT(&jobdata);
        PMIX_LIST_DESTRUCT(&apps);
    }

    return failures;
}

/*
 * "-n <value>" has to be a number that fits an int.  Anything else read as
 * 0 through strtol, which is the spelling of "let the mapping policy decide"
 * - so a misspelled count silently launched some other number of processes.
 */
static int test_nprocs(void)
{
    prte_schizo_base_module_t *schizo;
    pmix_list_t apps;
    prte_pmix_app_t *app;
    int failures = 0, rc;
    size_t n;
    const char *bad[] = {"four", "", "2x", " 2", "-1", "4294967297", NULL};
    const char *good_argv[] = {"prterun", "-n", "6", "hostname", NULL};

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }

    for (n = 0; NULL != bad[n]; n++) {
        const char *argv[] = {"prterun", "-n", bad[n], "hostname", NULL};
        char buf[96];

        PMIX_CONSTRUCT(&apps, pmix_list_t);
        rc = prte_parse_locals(schizo, &apps, (char **) argv,
                               NULL, NULL, NULL, NULL);
        snprintf(buf, sizeof(buf), "nprocs/reject-\"%s\"", bad[n]);
        CHECK(buf, PRTE_SUCCESS != rc);
        PMIX_LIST_DESTRUCT(&apps);
    }

    PMIX_CONSTRUCT(&apps, pmix_list_t);
    rc = prte_parse_locals(schizo, &apps, (char **) good_argv,
                           NULL, NULL, NULL, NULL);
    CHECK("nprocs/accept-rc", PRTE_SUCCESS == rc);
    CHECK("nprocs/accept-count", 1 == pmix_list_get_size(&apps));
    if (1 == pmix_list_get_size(&apps)) {
        app = (prte_pmix_app_t *) pmix_list_get_first(&apps);
        CHECK("nprocs/accept-value", 6 == app->app.maxprocs);
    }
    PMIX_LIST_DESTRUCT(&apps);

    return failures;
}

/* An option that describes the job counts wherever on the line it is given:
 * the tool's own parse stops at the first application. */
typedef struct {
    const char *desc;
    const char *argv[14];
    bool accept;
    const char *timeout;   /* the --timeout the tool sees, or NULL */
    const char *stdin_tgt; /* the same for --stdin */
} job_wide_case_t;

static job_wide_case_t job_wide_cases[] = {
    {"jobwide/first-app",
     {"prterun", "--timeout", "5", "-n", "1", "a", ":", "-n", "1", "b", NULL}, true, "5", NULL},
    {"jobwide/later-app",
     {"prterun", "-n", "1", "a", ":", "--timeout", "5", "--stdin", "all", "b", NULL},
     true, "5", "all"},
    {"jobwide/no-options-first",
     {"prterun", "a", "--timeout", "7", ":", "--timeout", "5", "b", NULL}, true, "5", NULL},
    {"jobwide/agree",
     {"prterun", "--timeout", "5", "a", ":", "--timeout", "5", "b", NULL}, true, "5", NULL},
    {"jobwide/differ",
     {"prterun", "--timeout", "5", "a", ":", "--timeout", "6", "b", NULL}, false, NULL, NULL},
    {"jobwide/app-argument",
     {"prterun", "-n", "1", "a", "--timeout", "7", NULL}, true, NULL, NULL},
    {NULL, {NULL}, false, NULL, NULL}
};

static bool job_wide_is(pmix_cli_result_t *results, const char *key, const char *want)
{
    pmix_cli_item_t *opt = pmix_cmd_line_get_param(results, key);

    if (NULL == want || NULL == opt) {
        return NULL == want && NULL == opt;
    }
    return NULL != opt->values && 0 == strcmp(opt->values[0], want) && NULL == opt->values[1];
}

static int test_job_wide_options(void)
{
    prte_schizo_base_module_t *schizo;
    job_wide_case_t *c;
    pmix_cli_result_t results;
    int failures = 0, rc;

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }
    for (c = job_wide_cases; NULL != c->desc; c++) {
        PMIX_CONSTRUCT(&results, pmix_cli_result_t);
        rc = PRTE_SUCCESS;
        if ('-' == c->argv[1][0]) {
            rc = schizo->parse_cli((char **) c->argv, &results, PMIX_CLI_SILENT);
        }
        CHECK(c->desc, PRTE_SUCCESS == rc);
        rc = prte_collect_job_options(schizo, (char **) c->argv, &results);
        CHECK(c->desc, c->accept == (PRTE_SUCCESS == rc));
        if (c->accept) {
            CHECK(c->desc, job_wide_is(&results, PRTE_CLI_TIMEOUT, c->timeout));
            CHECK(c->desc, job_wide_is(&results, PRTE_CLI_STDIN, c->stdin_tgt));
        }
        PMIX_DESTRUCT(&results);
    }
    return failures;
}

static int test_envar_order(int *nskipped)
{
    prte_schizo_base_module_t *schizo;
    envar_case_t *c;
    pmix_list_t apps;
    prte_pmix_app_t *app;
    int failures = 0, rc;

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }

    for (c = envar_cases; NULL != c->desc; c++) {
        if (!PRTE_PMIX_CLI_ORDER && envar_needs_cli_order(c->argv)) {
            ++(*nskipped);
            continue;
        }
        PMIX_CONSTRUCT(&apps, pmix_list_t);
        rc = prte_parse_locals(schizo, &apps, (char **) c->argv,
                               NULL, NULL, NULL, NULL);
        if (PRTE_SUCCESS != rc) {
            fprintf(stderr, "FAIL [%s]: parse failed: %s\n", c->desc,
                    prte_strerror(rc));
            ++failures;
            PMIX_LIST_DESTRUCT(&apps);
            continue;
        }
        if (1 != pmix_list_get_size(&apps)) {
            fprintf(stderr, "FAIL [%s]: %d apps, wanted 1\n", c->desc,
                    (int) pmix_list_get_size(&apps));
            ++failures;
            PMIX_LIST_DESTRUCT(&apps);
            continue;
        }
        app = (prte_pmix_app_t *) pmix_list_get_first(&apps);
        failures += check_envar_app(c->desc, app, c);
        PMIX_LIST_DESTRUCT(&apps);
    }

    return failures;
}

/*
 * The same claim, made mechanically instead of case by case.
 *
 * Every ordering of a pool of directives is generated, run through the
 * parser, and checked against the order it was given in - an expectation
 * derived from the input rather than written out by hand, so it cannot be
 * quietly fitted to whatever the code happens to do.  The pool mixes all
 * five spellings, and repeats one of them, because a repeat is what the
 * grouped view cannot place: with six entries, 720 orderings.
 */
typedef struct {
    const char *tok1;     /* the option */
    const char *tok2;     /* its first value */
    const char *tok3;     /* its second value, or NULL */
    const char *rendered; /* the directive it must produce */
} envar_directive_t;

static envar_directive_t envar_pool[] = {
    {"--set-env", "FOO=1", NULL, "set FOO=1"},
    {"--set-env", "FOO=2", NULL, "set FOO=2"},
    {"--prepend-env", "FOO[:]", "a", "prepend FOO[:]=a"},
    {"--append-env", "FOO[:]", "b", "append FOO[:]=b"},
    {"--unset-env", "FOO", NULL, "unset FOO"},
    {"-x", "FOO=3", NULL, "set FOO=3"},
};
#define ENVAR_POOL_SIZE ((int) (sizeof(envar_pool) / sizeof(envar_pool[0])))

static int check_envar_permutation(prte_schizo_base_module_t *schizo,
                                   const int *order, int *nskipped)
{
    char **argv = NULL, **wanted = NULL, **rendered = NULL;
    char *want = NULL, *got = NULL, *desc = NULL, *entry;
    const char *opts[ENVAR_POOL_SIZE];
    pmix_data_array_t darray;
    pmix_info_t *infos;
    pmix_list_t apps;
    prte_pmix_app_t *app;
    int failures = 0, rc, i;
    size_t n;

    for (i = 0; i < ENVAR_POOL_SIZE; i++) {
        opts[i] = envar_pool[order[i]].tok1;
    }
    if (!PRTE_PMIX_CLI_ORDER && !envar_opts_contiguous(opts, ENVAR_POOL_SIZE)) {
        ++(*nskipped);
        return 0;
    }

    PMIx_Argv_append_nosize(&argv, "prterun");
    for (i = 0; i < ENVAR_POOL_SIZE; i++) {
        PMIx_Argv_append_nosize(&argv, envar_pool[order[i]].tok1);
        PMIx_Argv_append_nosize(&argv, envar_pool[order[i]].tok2);
        if (NULL != envar_pool[order[i]].tok3) {
            PMIx_Argv_append_nosize(&argv, envar_pool[order[i]].tok3);
        }
        PMIx_Argv_append_nosize(&wanted, envar_pool[order[i]].rendered);
    }
    PMIx_Argv_append_nosize(&argv, "myapp");
    want = PMIx_Argv_join(wanted, '|');
    desc = PMIx_Argv_join(argv, ' ');

    PMIX_CONSTRUCT(&apps, pmix_list_t);
    rc = prte_parse_locals(schizo, &apps, argv, NULL, NULL, NULL, NULL);
    if (PRTE_SUCCESS != rc || 1 != pmix_list_get_size(&apps)) {
        fprintf(stderr, "FAIL [permute]: %s: parse failed (%s)\n", desc,
                prte_strerror(rc));
        ++failures;
        goto cleanup;
    }
    app = (prte_pmix_app_t *) pmix_list_get_first(&apps);

    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 0, PMIX_INFO);
    rc = PMIx_Info_list_convert(app->info, &darray);
    if (PMIX_SUCCESS != rc && PMIX_ERR_EMPTY != rc) {
        fprintf(stderr, "FAIL [permute]: %s: convert failed\n", desc);
        ++failures;
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        goto cleanup;
    }
    infos = (pmix_info_t *) darray.array;
    for (n = 0; n < darray.size; n++) {
        entry = test_render_envar(&infos[n]);
        if (NULL == entry) {
            continue;
        }
        PMIx_Argv_append_nosize(&rendered, entry);
        free(entry);
    }
    got = (NULL == rendered) ? strdup("") : PMIx_Argv_join(rendered, '|');
    if (0 != strcmp(want, got)) {
        fprintf(stderr, "FAIL [permute]: %s\n   wanted %s\n   got    %s\n",
                desc, want, got);
        ++failures;
    }
    PMIX_DATA_ARRAY_DESTRUCT(&darray);

cleanup:
    PMIX_LIST_DESTRUCT(&apps);
    PMIx_Argv_free(argv);
    PMIx_Argv_free(wanted);
    PMIx_Argv_free(rendered);
    free(want);
    free(got);
    free(desc);
    return failures;
}

/* Heap's algorithm - every ordering of the pool, each exactly once */
static int permute_envar(prte_schizo_base_module_t *schizo, int *order,
                         int k, int *ncases, int *nskipped)
{
    int failures = 0, i, tmp;

    if (1 == k) {
        ++(*ncases);
        return check_envar_permutation(schizo, order, nskipped);
    }
    for (i = 0; i < k; i++) {
        failures += permute_envar(schizo, order, k - 1, ncases, nskipped);
        if (0 == (k % 2)) {
            tmp = order[i];
            order[i] = order[k - 1];
            order[k - 1] = tmp;
        } else {
            tmp = order[0];
            order[0] = order[k - 1];
            order[k - 1] = tmp;
        }
    }
    return failures;
}

static int test_envar_order_permutations(int *nskipped)
{
    prte_schizo_base_module_t *schizo;
    int order[ENVAR_POOL_SIZE];
    int failures, ncases = 0, skipped = 0, i;

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }
    for (i = 0; i < ENVAR_POOL_SIZE; i++) {
        order[i] = i;
    }
    failures = permute_envar(schizo, order, ENVAR_POOL_SIZE, &ncases, &skipped);
    fprintf(stdout, "envar order: %d orderings generated, %d checked, %d skipped, %d failed\n",
            ncases, ncases - skipped, skipped, failures);
    *nskipped += skipped;
    return failures;
}

/*
 * Each app segment of an MPMD command line carries its own directives, and
 * they are parsed into separate results - so the ordering has to hold
 * per segment, not just for the first one.
 */
static int test_envar_order_mpmd(int *nskipped)
{
    static envar_case_t first = {
        "mpmd/app1", {NULL},
        "set FOO=1|prepend FOO[:]=x|set FOO=2", "2", NULL};
    static envar_case_t second = {
        "mpmd/app2", {NULL},
        "prepend FOO[:]=y|set FOO=9|prepend FOO[:]=z", "z:9", NULL};
    char *argv[] = {"prterun",
                    "--set-env", "FOO=1", "--prepend-env", "FOO[:]", "x",
                    "--set-env", "FOO=2", "myapp",
                    ":",
                    "--prepend-env", "FOO[:]", "y", "--set-env", "FOO=9",
                    "--prepend-env", "FOO[:]", "z", "myotherapp", NULL};
    prte_schizo_base_module_t *schizo;
    pmix_list_t apps;
    prte_pmix_app_t *app;
    int failures = 0, rc;

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }
    /* both segments repeat an option after another intervened */
    if (!PRTE_PMIX_CLI_ORDER && envar_needs_cli_order((const char *const *) argv)) {
        ++(*nskipped);
        return 0;
    }

    PMIX_CONSTRUCT(&apps, pmix_list_t);
    rc = prte_parse_locals(schizo, &apps, argv, NULL, NULL, NULL, NULL);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "FAIL [mpmd]: parse failed: %s\n", prte_strerror(rc));
        PMIX_LIST_DESTRUCT(&apps);
        return 1;
    }
    if (2 != pmix_list_get_size(&apps)) {
        fprintf(stderr, "FAIL [mpmd]: %d apps, wanted 2\n",
                (int) pmix_list_get_size(&apps));
        PMIX_LIST_DESTRUCT(&apps);
        return 1;
    }
    app = (prte_pmix_app_t *) pmix_list_get_first(&apps);
    failures += check_envar_app(first.desc, app, &first);
    app = (prte_pmix_app_t *) pmix_list_get_next(&app->super);
    failures += check_envar_app(second.desc, app, &second);

    PMIX_LIST_DESTRUCT(&apps);
    return failures;
}

/*
 * Where a placement directive lands: on the job, or on the app that carried
 * it.
 *
 * The first app segment is where a command line speaks for the job, so a
 * directive written there and nowhere else is the job's, however many apps
 * follow.  Written on any later app it is that app's alone, and its silent
 * siblings fall back to the defaults - they said nothing, which is not the
 * same as agreeing.  Reading a lone directive on a later app as the job's
 * meant asking for one app to be placed differently placed them all that
 * way, with no way to say what was plainly meant.
 */
static bool app_has_key(prte_pmix_app_t *app, const char *key)
{
    pmix_data_array_t darray;
    pmix_info_t *infos;
    bool found = false;
    size_t n;
    int rc;

    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 0, PMIX_INFO);
    rc = PMIx_Info_list_convert(app->info, &darray);
    if (PMIX_SUCCESS != rc) {
        /* PMIX_ERR_EMPTY: the app carried no directives at all */
        return false;
    }
    infos = (pmix_info_t *) darray.array;
    for (n = 0; n < darray.size; n++) {
        if (PMIx_Check_key(infos[n].key, key)) {
            found = true;
            break;
        }
    }
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
    return found;
}

static bool list_has_key(pmix_list_t *list, const char *key)
{
    prte_info_item_t *item;

    PMIX_LIST_FOREACH(item, list, prte_info_item_t) {
        if (PMIx_Check_key(item->info.key, key)) {
            return true;
        }
    }
    return false;
}

/* The spelling here is "--mapby", the canonical one the option tables
 * carry: a real command line reaches create_app() only after
 * prte_schizo_base_normalize_argv() has rewritten the deprecated hyphenated
 * "--map-by" into it. */
typedef struct {
    const char *desc;
    const char *argv[20];
    bool on_job;        /* the directive belongs to the whole job */
    bool on_app0;       /* app 0 carries one of its own */
    bool on_app1;       /* app 1 carries one of its own */
} distrib_case_t;

static distrib_case_t distrib_cases[] = {
    {"first app only -> the job",
     {"prterun", "--mapby", "core", "-n", "2", "app1", ":", "-n", "2", "app2", NULL},
     true, false, false},
    {"second app only -> that app alone",
     {"prterun", "-n", "2", "app1", ":", "--mapby", "core", "-n", "2", "app2", NULL},
     false, false, true},
    {"both apps -> each its own",
     {"prterun", "--mapby", "slot", "-n", "2", "app1", ":",
      "--mapby", "core", "-n", "2", "app2", NULL},
     false, true, true},
    {"no directive at all",
     {"prterun", "-n", "2", "app1", ":", "-n", "2", "app2", NULL},
     false, false, false},
    {NULL, {NULL}, false, false, false},
};

static int test_directive_distribution(void)
{
    prte_schizo_base_module_t *schizo;
    distrib_case_t *c;
    pmix_list_t apps, jobdata;
    prte_pmix_app_t *app0, *app1;
    int failures = 0, rc;

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }

    for (c = distrib_cases; NULL != c->desc; c++) {
        PMIX_CONSTRUCT(&apps, pmix_list_t);
        PMIX_CONSTRUCT(&jobdata, pmix_list_t);
        rc = prte_parse_locals(schizo, &apps, (char **) c->argv, NULL, NULL,
                               &jobdata, NULL);
        if (PRTE_SUCCESS != rc) {
            fprintf(stderr, "FAIL [%s]: parse failed: %s\n", c->desc, prte_strerror(rc));
            ++failures;
            goto next;
        }
        if (2 != pmix_list_get_size(&apps)) {
            fprintf(stderr, "FAIL [%s]: %d apps, wanted 2\n", c->desc,
                    (int) pmix_list_get_size(&apps));
            ++failures;
            goto next;
        }
        app0 = (prte_pmix_app_t *) pmix_list_get_first(&apps);
        app1 = (prte_pmix_app_t *) pmix_list_get_next(&app0->super);
        CHECK(c->desc, c->on_job == list_has_key(&jobdata, PMIX_MAPBY));
        CHECK(c->desc, c->on_app0 == app_has_key(app0, PMIX_MAPBY));
        CHECK(c->desc, c->on_app1 == app_has_key(app1, PMIX_MAPBY));

    next:
        PMIX_LIST_DESTRUCT(&apps);
        PMIX_LIST_DESTRUCT(&jobdata);
    }

    if (0 == failures) {
        fprintf(stdout, "  PASS directive distribution\n");
    }
    return failures;
}

/*
 * --membind follows --bindto's rule exactly: written on the first app and
 * nowhere else it is the job's; written anywhere else it belongs to the apps
 * that carry it, and the others get the default rather than a neighbour's.
 */
static distrib_case_t membind_cases[] = {
    {"membind on the first app only -> the job",
     {"prterun", "--membind", "bandwidth", "-n", "2", "app1", ":", "-n", "2", "app2", NULL},
     true, false, false},
    {"membind on the second app only -> that app alone",
     {"prterun", "-n", "2", "app1", ":", "--membind", "capacity", "-n", "2", "app2", NULL},
     false, false, true},
    {"membind on both apps -> each its own",
     {"prterun", "--membind", "bandwidth", "-n", "2", "app1", ":",
      "--membind", "capacity", "-n", "2", "app2", NULL},
     false, true, true},
    {"no membind at all",
     {"prterun", "--bindto", "core", "-n", "2", "app1", ":", "-n", "2", "app2", NULL},
     false, false, false},
    {NULL, {NULL}, false, false, false},
};

/* refused before anything is sent: the front door uses the parser the
 * server does, so it cannot pass what the server would refuse */
static const struct {
    const char *desc;
    const char *argv[12];
} membind_refusals[] = {
    {"an unknown directive", {"prterun", "--membind", "fastest", "-n", "1", "app1", NULL}},
    {"an ambiguous directive", {"prterun", "--membind", "l", "-n", "1", "app1", NULL}},
    {"a qualifier on a directive", {"prterun", "--membind", "bandwidth:latency", "-n", "1", "app1", NULL}},
    {"the old attr: prefix", {"prterun", "--membind", "attr:bandwidth", "-n", "1", "app1", NULL}},
    {"two --membind in one segment",
     {"prterun", "--membind", "bandwidth", "--membind", "capacity", "-n", "1", "app1", NULL}},
    {NULL, {NULL}},
};

static int test_membind_distribution(void)
{
    prte_schizo_base_module_t *schizo;
    distrib_case_t *c;
    pmix_list_t apps, jobdata;
    prte_pmix_app_t *app0, *app1;
    int failures = 0, rc, n;

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }

    for (c = membind_cases; NULL != c->desc; c++) {
        PMIX_CONSTRUCT(&apps, pmix_list_t);
        PMIX_CONSTRUCT(&jobdata, pmix_list_t);
        rc = prte_parse_locals(schizo, &apps, (char **) c->argv, NULL, NULL,
                               &jobdata, NULL);
        if (PRTE_SUCCESS != rc) {
            fprintf(stderr, "FAIL [%s]: parse failed: %s\n", c->desc, prte_strerror(rc));
            ++failures;
            goto next;
        }
        if (2 != pmix_list_get_size(&apps)) {
            fprintf(stderr, "FAIL [%s]: %d apps, wanted 2\n", c->desc,
                    (int) pmix_list_get_size(&apps));
            ++failures;
            goto next;
        }
        app0 = (prte_pmix_app_t *) pmix_list_get_first(&apps);
        app1 = (prte_pmix_app_t *) pmix_list_get_next(&app0->super);
        CHECK(c->desc, c->on_job == list_has_key(&jobdata, PMIX_MEMBIND));
        CHECK(c->desc, c->on_app0 == app_has_key(app0, PMIX_MEMBIND));
        CHECK(c->desc, c->on_app1 == app_has_key(app1, PMIX_MEMBIND));

    next:
        PMIX_LIST_DESTRUCT(&apps);
        PMIX_LIST_DESTRUCT(&jobdata);
    }

    for (n = 0; NULL != membind_refusals[n].desc; n++) {
        PMIX_CONSTRUCT(&apps, pmix_list_t);
        PMIX_CONSTRUCT(&jobdata, pmix_list_t);
        rc = prte_parse_locals(schizo, &apps, (char **) membind_refusals[n].argv, NULL, NULL,
                               &jobdata, NULL);
        CHECK(membind_refusals[n].desc, PRTE_SUCCESS != rc);
        PMIX_LIST_DESTRUCT(&apps);
        PMIX_LIST_DESTRUCT(&jobdata);
    }

    if (0 == failures) {
        fprintf(stdout, "  PASS membind distribution\n");
    }
    return failures;
}

/*
 * The spawn translators turn PMIX_MEMBIND into the attribute the odls reads:
 * a job's into PRTE_JOB_MEMBIND, an app's into PRTE_APP_MEMBIND, either way
 * already parsed.  Any tool can send it, so a bad value or a wrong type is
 * refused with the request, not carried to a daemon.
 */
static int test_xfer_membind(void)
{
    int failures = 0;
    prte_job_t *jdata;
    prte_app_context_t *app;
    pmix_app_t papp;
    pmix_info_t info[1];
    uint16_t u16 = UINT16_MAX, *u16ptr = &u16;
    uint32_t u32 = 1;

    /* job level */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_MEMBIND, "BANDWIDTH", PMIX_STRING);
    CHECK("membind/job-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("membind/job-set",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_MEMBIND, (void **) &u16ptr, PMIX_UINT16));
    CHECK("membind/job-value", PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH == u16);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* "none" is a real answer, recorded as such: it overrides an MCA default */
    jdata = fresh_job();
    u16 = UINT16_MAX;
    PMIX_INFO_LOAD(&info[0], PMIX_MEMBIND, "none", PMIX_STRING);
    CHECK("membind/none-rc", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("membind/none-set",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_MEMBIND, (void **) &u16ptr, PMIX_UINT16));
    CHECK("membind/none-value", PRTE_HWLOC_BASE_MEMATTR_DISABLED == u16);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* a value the parser refuses is refused with the request */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_MEMBIND, "fastest", PMIX_STRING);
    CHECK("membind/bad-value-refused", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("membind/bad-value-records-nothing",
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_MEMBIND, (void **) &u16ptr, PMIX_UINT16));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* a second one for the same job is a conflict, not an overwrite */
    jdata = fresh_job();
    {
        pmix_info_t two[2];

        PMIX_INFO_LOAD(&two[0], PMIX_MEMBIND, "bandwidth", PMIX_STRING);
        PMIX_INFO_LOAD(&two[1], PMIX_MEMBIND, "capacity", PMIX_STRING);
        CHECK("membind/redefined-refused", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, two, 2));
        PMIX_INFO_DESTRUCT(&two[0]);
        PMIX_INFO_DESTRUCT(&two[1]);
    }
    PMIX_RELEASE(jdata);

    /* so is a value of the wrong type, rather than read as a string */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_MEMBIND, &u32, PMIX_UINT32);
    CHECK("membind/bad-type-refused", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* and a string loaded with nothing, which arrives as a NULL string */
    jdata = fresh_job();
    PMIX_INFO_LOAD(&info[0], PMIX_MEMBIND, NULL, PMIX_STRING);
    CHECK("membind/null-value-refused", PRTE_SUCCESS != prte_pmix_xfer_job_info(jdata, info, 1));
    CHECK("membind/null-value-records-nothing",
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_MEMBIND, (void **) &u16ptr, PMIX_UINT16));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_RELEASE(jdata);

    /* app level: lands on the app, and not on the job */
    jdata = fresh_job();
    PMIX_APP_CONSTRUCT(&papp);
    papp.cmd = strdup("/bin/hostname");
    PMIx_Argv_append_nosize(&papp.argv, "hostname");
    papp.maxprocs = 1;
    PMIX_INFO_CREATE(papp.info, 1);
    papp.ninfo = 1;
    PMIX_INFO_LOAD(&papp.info[0], PMIX_MEMBIND, "cap", PMIX_STRING);
    CHECK("membind/app-rc", PRTE_SUCCESS == prte_pmix_xfer_app(jdata, &papp));
    app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
    CHECK("membind/app-present", NULL != app);
    if (NULL != app) {
        u16 = UINT16_MAX;
        CHECK("membind/app-set",
              prte_get_attribute(&app->attributes, PRTE_APP_MEMBIND, (void **) &u16ptr, PMIX_UINT16));
        CHECK("membind/app-value", PRTE_HWLOC_BASE_MEMATTR_CAPACITY == u16);
    }
    CHECK("membind/app-not-on-job",
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_MEMBIND, (void **) &u16ptr, PMIX_UINT16));
    PMIX_APP_DESTRUCT(&papp);
    PMIX_RELEASE(jdata);

    if (0 == failures) {
        fprintf(stdout, "  PASS membind transfer\n");
    }
    return failures;
}


/*
 * A memory binding by attribute hangs off the cpuset the mapper gave each
 * process, explicit or derived. prte_hwloc_base_membind_resolve() picks the
 * request (app, then job, then MCA default) and
 * prte_hwloc_base_membind_count_unbound() counts the procs of an app that
 * have no cpuset: the HNP warns on that count, and the daemons skip the
 * binding on the very same test.
 */
static prte_proc_t *add_proc(prte_job_t *jdata, int app_idx, const char *cpuset)
{
    prte_proc_t *proc = PMIX_NEW(prte_proc_t);

    proc->app_idx = app_idx;
    proc->cpuset = (NULL == cpuset) ? NULL : strdup(cpuset);
    pmix_pointer_array_add(jdata->procs, proc);
    return proc;
}

static int test_membind_unbound(void)
{
    int failures = 0;
    prte_job_t *jdata;
    prte_app_context_t *app;
    uint16_t u16;
    prte_hwloc_base_memattr_t saved = prte_hwloc_base_memattr;

    jdata = fresh_job();
    app = PMIX_NEW(prte_app_context_t);

    /* resolution order: app, else job, else the MCA default */
    prte_hwloc_base_memattr = PRTE_HWLOC_BASE_MEMATTR_LATENCY;
    CHECK("membind-resolve/mca", PRTE_HWLOC_BASE_MEMATTR_LATENCY ==
                                 prte_hwloc_base_membind_resolve(jdata, app));
    u16 = PRTE_HWLOC_BASE_MEMATTR_CAPACITY;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_MEMBIND, PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);
    CHECK("membind-resolve/job", PRTE_HWLOC_BASE_MEMATTR_CAPACITY ==
                                 prte_hwloc_base_membind_resolve(jdata, app));
    u16 = PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH;
    prte_set_attribute(&app->attributes, PRTE_APP_MEMBIND, PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);
    CHECK("membind-resolve/app", PRTE_HWLOC_BASE_MEMATTR_BANDWIDTH ==
                                 prte_hwloc_base_membind_resolve(jdata, app));
    CHECK("membind-resolve/no-app", PRTE_HWLOC_BASE_MEMATTR_CAPACITY ==
                                    prte_hwloc_base_membind_resolve(jdata, NULL));
    prte_hwloc_base_memattr = saved;

    /* no procs mapped: nothing unbound */
    CHECK("membind-unbound/empty", 0 == prte_hwloc_base_membind_count_unbound(jdata, 0));

    /* app 0: bound - by --bind-to core, or by the binding --map-by or the
     * default derives; the binding word does not matter, the cpuset does */
    add_proc(jdata, 0, "0");
    add_proc(jdata, 0, "1");
    CHECK("membind-unbound/all-bound", 0 == prte_hwloc_base_membind_count_unbound(jdata, 0));

    /* app 1: --bind-to none, or the default dropped on oversubscription,
     * leaves the cpuset NULL or empty */
    add_proc(jdata, 1, NULL);
    add_proc(jdata, 1, "");
    add_proc(jdata, 1, "2-3");
    CHECK("membind-unbound/some-unbound", 2 == prte_hwloc_base_membind_count_unbound(jdata, 1));
    CHECK("membind-unbound/other-app-untouched",
          0 == prte_hwloc_base_membind_count_unbound(jdata, 0));
    CHECK("membind-unbound/no-such-app", 0 == prte_hwloc_base_membind_count_unbound(jdata, 7));
    CHECK("membind-unbound/null-job", 0 == prte_hwloc_base_membind_count_unbound(NULL, 0));

    PMIX_RELEASE(app);
    PMIX_RELEASE(jdata);
    if (0 == failures) {
        fprintf(stdout, "  PASS membind and unbound procs\n");
    }
    return failures;
}

/*
 * A scheduler's session time limit (PMIX_ALLOC_TIME) is the one directive
 * whose whole meaning is a string parse, and getting it wrong terminates a
 * user's session early or never. The format is scanned from the RIGHT, so a
 * bare "2" is two seconds - not two months.
 */
static const struct {
    const char *spec;
    long expected;      /* -1 == must be rejected */
} session_time_cases[] = {
    /* right-to-left: seconds, minutes, hours, days, months */
    {"0",                       0},
    {"2",                       2},
    {"90",                     90},
    {"1:30",                   90},
    {"0:01",                    1},
    {"2:00:00",              7200},
    {"1:00:00:00",          86400},
    {"1:00:00:00:00",     2592000},
    {"1:2:3:4:5",         2592000 + 2*86400 + 3*3600 + 4*60 + 5},
    /* malformed */
    {NULL,                     -1},
    {"",                       -1},
    {"abc",                    -1},
    {"1:",                     -1},
    {":1",                     -1},
    {"1::2",                   -1},
    {"-5",                     -1},
    {"5s",                     -1},
    {"1:2:3:4:5:6",            -1},   /* one field too many */
    /* Inside strtol's range and outside the accumulator's.  strtol reports
     * only its own overflow, so a month count this large used to be
     * multiplied by 2592000 and summed as signed - undefined, and in
     * practice a plausible-looking duration for a session that would then
     * be reclaimed at the wrong moment. */
    {"3558399705577:0:0:0:0",  -1},
    {"3558399705576:0:0:0:0",  3558399705576L * 2592000L},  /* the largest that fits */
    {"9223372036854775807",    9223372036854775807L},  /* LONG_MAX: seconds, x1 */
    {"9223372036854775808",    -1},   /* past LONG_MAX: strtol's own overflow */
};

/*
 * The rendezvous ID a DVM controller computes, which names its
 * session-level rendezvous file: OMPI's job-family hash of "prte-<host>",
 * with the pid folded in, kept to 32 bits.  What matters is that it is that hash - so
 * two DVMs differ by host or pid - and that it is never a value taken to
 * mean "no session".
 */
static uint32_t ompi_hash(const char *s)
{
    uint32_t h = 0;

    while (*s) {
        h += (uint32_t) (unsigned char) *s++;
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    return h + (h << 15);
}

static int test_rndz_id(void)
{
    int failures = 0;
    uint32_t a, b, c;

    a = prte_pmix_server_compute_rndz_id("prte-node1-1234", 1234);
    CHECK("rndzid/is OMPI's hash of prte-<host>, xor the pid",
          a == (ompi_hash("prte-node1") ^ 1234u));
    CHECK("rndzid/the same DVM, the same ID",
          a == prte_pmix_server_compute_rndz_id("prte-node1-1234", 1234));
    b = prte_pmix_server_compute_rndz_id("prte-node1-1235", 1235);
    CHECK("rndzid/another pid on the host, another ID", a != b);
    c = prte_pmix_server_compute_rndz_id("prte-node2-1234", 1234);
    CHECK("rndzid/the same pid on another host, another ID", a != c);
    CHECK("rndzid/a namespace with no pid is hashed whole",
          prte_pmix_server_compute_rndz_id("prte", 7) == (ompi_hash("prte") ^ 7u));
    CHECK("rndzid/never the default session",
          UINT32_MAX != a && UINT32_MAX != b && UINT32_MAX != c);
    /* a pid that cancels the hash exactly would give 0 */
    CHECK("rndzid/never zero",
          0 != prte_pmix_server_compute_rndz_id("prte-node1-1234",
                                                   (pid_t) ompi_hash("prte-node1")));
    return failures;
}

static int test_session_time(void)
{
    size_t n;
    long got;
    int failures = 0;
    char desc[128];

    for (n = 0; n < sizeof(session_time_cases) / sizeof(session_time_cases[0]); n++) {
        got = prte_pmix_server_parse_session_time(session_time_cases[n].spec);
        snprintf(desc, sizeof(desc), "sessiontime/%s",
                 (NULL == session_time_cases[n].spec) ? "NULL"
                                                      : session_time_cases[n].spec);
        CHECK(desc, got == session_time_cases[n].expected);
    }
    return failures;
}

/*
 * The departed-job registry.  A lookup that cannot find a job has to tell
 * "we have not heard of it YET" from "it has been and gone": the first is a
 * race worth waiting out, the second is a request that would wait forever,
 * because nothing drains those on a timer.  This list is the only thing that
 * can tell them apart, so the two properties that matter are that it
 * remembers what it was told and that it stays bounded - a persistent DVM
 * runs jobs without end.
 */
/*
 * prte_pmix_server_req_t's constructor.
 *
 * PMIX_NEW mallocs and does not zero, so a field the constructor forgets
 * holds whatever the previous occupant of that memory left behind.  The
 * field that matters most is tproc: the loops that decide which request an
 * arriving answer belongs to match on it, and an operation that names no
 * target proc at all - monitor, publish/lookup, spawn, tool connection -
 * never writes it.  Those loops screen such a request by testing its
 * nspace for PMIx's "invalid", which only works because the constructor
 * puts the sentinel there.
 *
 * The recycling half of this test is the part that catches the bug: it
 * releases a request that DID name a target before allocating another,
 * which the allocator satisfies from the same block - so a constructor
 * that leaves tproc alone hands the new request the dead one's identity.
 */
static int test_request_tracker(void)
{
    int failures = 0;
    prte_pmix_server_req_t *req;
    pmix_proc_t real, wild;

    PMIX_LOAD_PROCID(&real, "unit-test-tracker", 3);
    PMIX_LOAD_PROCID(&wild, "unit-test-tracker", PMIX_RANK_WILDCARD);

    req = PMIX_NEW(prte_pmix_server_req_t);
    CHECK("a new request names no target proc", PMIX_NSPACE_INVALID(req->tproc.nspace));
    CHECK("...with an invalid rank", PMIX_RANK_INVALID == req->tproc.rank);
    CHECK("...so it matches no real proc", !PMIX_CHECK_PROCID(&req->tproc, &real));
    CHECK("...it is on neither request array",
          -1 == req->local_index && -1 == req->remote_index);
    CHECK("...and it owns no info array", !req->copy && NULL == req->info);
    /* the sentinel is not sufficient on its own, which is why the matching
     * loops screen for it: an empty nspace matches every namespace, so a
     * job-level fetch (rank=WILDCARD) does pair with an untargeted request */
    CHECK("a job-level fetch would match it", PMIX_CHECK_PROCID(&req->tproc, &wild));

    /* mdxcbfunc is the other field the matching loops key on, and it carries
     * more weight than tproc does: pmix_server_dmdx_resp() uses it to tell a
     * direct-modex request from everything else sharing local_reqs - the
     * scheduler relays record a REAL requestor in tproc, so the sentinel
     * check above does not screen them - and having decided, it CALLS it.
     * A stale one left in a recycled block is therefore not a mismatch but a
     * jump through a dangling function pointer. */
    CHECK("a new request carries no modex callback", NULL == req->mdxcbfunc);

    /* leave a real identity in the allocator, then take the block back */
    PMIX_XFER_PROCID(&req->tproc, &real);
    req->mdxcbfunc = (pmix_modex_cbfunc_t) 0x1;
    PMIX_RELEASE(req);
    req = PMIX_NEW(prte_pmix_server_req_t);
    CHECK("a recycled request does not inherit the last one's target",
          PMIX_NSPACE_INVALID(req->tproc.nspace) && PMIX_RANK_INVALID == req->tproc.rank);
    CHECK("...nor the last one's modex callback", NULL == req->mdxcbfunc);
    PMIX_RELEASE(req);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_request_tracker\n");
    }
    return failures;
}

/* The monitor collective's accounting for a daemon that dies mid-flight.
 *
 * The request fans out with an xcast and then counts direct replies, so
 * nothing in it is keyed on the routing tree and nothing repairs it when the
 * tree changes - a daemon that dies simply never answers.  What closes that
 * is prte_pmix_server_fault_handler(), and the two things it has to get right
 * are both invisible in a single-shot test: the routing tree calls it TWICE
 * for one death (LOCAL scope, then GLOBAL), and it must not account a rank
 * this particular request was never waiting on.
 *
 * The recovery status is filled in by hand rather than constructed, because
 * its constructor reads the live routing tree, which no unit test has. */
static pmix_status_t mon_status;
static int mon_calls;

static void mon_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                       void *cbdata, pmix_release_cbfunc_t release_fn,
                       void *release_cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(info, ninfo, cbdata, release_fn, release_cbdata);
    /* deliberately does NOT invoke release_fn: that thread-shifts onto an
     * event base nothing is driving here.  The test owns the request. */
    mon_status = status;
    ++mon_calls;
}

static prte_pmix_server_req_t *mon_req(pmix_info_t *monitor, pmix_rank_t nexpect)
{
    prte_pmix_server_req_t *req;
    pmix_rank_t r;

    req = PMIX_NEW(prte_pmix_server_req_t);
    req->monitor = monitor;      /* moncopy stays false - we own it */
    req->infocbfunc = mon_cbfunc;
    for (r = 1; r <= nexpect; r++) {
        pmix_bitmap_set_bit(&req->expected_dmns, (int) r);
    }
    req->ndaemons = nexpect;
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_MONITOR);
    return req;
}

static void mon_reported(prte_pmix_server_req_t *req, pmix_rank_t r, bool ok)
{
    pmix_bitmap_set_bit(&req->reported_dmns, (int) r);
    ++req->nreported;
    if (ok) {
        ++req->nsuccess;
    }
}

static void mon_drop(prte_pmix_server_req_t *req)
{
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                req->local_index, NULL);
    PMIX_RELEASE(req);
}

static int test_monitor_accounting(void)
{
    int failures = 0;
    prte_pmix_server_req_t *req;
    prte_rml_recovery_status_t st;
    pmix_rank_t failed[2];
    pmix_info_t monitor;
    uint32_t nrep;

    PMIX_CONSTRUCT(&prte_pmix_server_globals.local_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.local_reqs, 8, INT32_MAX, 8);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.monitors, pmix_list_t);
    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_HEARTBEAT, NULL, PMIX_BOOL);

    memset(&st, 0, sizeof(st));
    st.failed_ranks.array = failed;
    st.failed_ranks.type = PMIX_PROC_RANK;

    /* one of three answered, the other two died: the caller is holding a
     * sample of part of the DVM and has to be told so */
    req = mon_req(&monitor, 3);
    mon_reported(req, 1, true);
    mon_calls = 0;
    mon_status = PMIX_SUCCESS;
    failed[0] = 2;
    failed[1] = 3;
    st.failed_ranks.size = 2;
    prte_pmix_server_fault_handler(&st);
    CHECK("losing the last outstanding daemons completes the request", 1 == mon_calls);
    CHECK("...with partial success", PMIX_ERR_PARTIAL_SUCCESS == mon_status);

    /* the tree reports every death twice - LOCAL scope then GLOBAL - and the
     * request is still on the array when the second call arrives, because the
     * release it was handed thread-shifts.  A second completion here would
     * answer the client twice and release the request under it. */
    nrep = req->nreported;
    prte_pmix_server_fault_handler(&st);
    CHECK("the second notice for the same death is a no-op", 1 == mon_calls);
    /* assert the accounting directly, not just that it did not complete
     * twice: an over-count sails past the equality test in the completion
     * check and would leave this looking clean while the request could
     * never again be completed by anything */
    CHECK("...and does not count the same death twice", nrep == req->nreported);
    mon_drop(req);

    /* nobody answered at all - "partial" would be a lie, so the status says
     * why instead */
    req = mon_req(&monitor, 2);
    mon_calls = 0;
    failed[0] = 1;
    failed[1] = 2;
    st.failed_ranks.size = 2;
    prte_pmix_server_fault_handler(&st);
    CHECK("losing every daemon completes the request", 1 == mon_calls);
    CHECK("...and does not call that a partial success",
          PMIX_SUCCESS != mon_status && PMIX_ERR_PARTIAL_SUCCESS != mon_status);
    mon_drop(req);

    /* a death this request was never waiting on must not be counted: doing so
     * completes it early, before the daemons it IS waiting on have answered */
    req = mon_req(&monitor, 1);
    mon_calls = 0;
    failed[0] = 7;
    st.failed_ranks.size = 1;
    prte_pmix_server_fault_handler(&st);
    CHECK("an unrelated daemon's death is not accounted", 0 == mon_calls);
    CHECK("...and leaves the request waiting", 0 == req->nreported);
    mon_drop(req);

    /* a request that never fanned out has no expected set to consult */
    req = mon_req(&monitor, 0);
    mon_calls = 0;
    failed[0] = 1;
    st.failed_ranks.size = 1;
    prte_pmix_server_fault_handler(&st);
    CHECK("a request that never fanned out is left alone", 0 == mon_calls);
    mon_drop(req);
    PMIX_INFO_DESTRUCT(&monitor);

    /* what a cancel was to end on a daemon ended with the daemon */
    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_CANCEL, "unit-test-mon", PMIX_STRING);
    req = mon_req(&monitor, 1);
    mon_calls = 0;
    mon_status = PMIX_ERROR;
    failed[0] = 1;
    st.failed_ranks.size = 1;
    prte_pmix_server_fault_handler(&st);
    CHECK("a cancel succeeds on a daemon that dies", 1 == mon_calls && PMIX_SUCCESS == mon_status);
    mon_drop(req);

    PMIX_INFO_DESTRUCT(&monitor);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.monitors);
    PMIX_DESTRUCT(&prte_pmix_server_globals.local_reqs);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_monitor_accounting\n");
    }
    return failures;
}

/* Which daemons a monitor request goes to, and which of them a cancel does.
 *
 * Five nodes, each with the daemon of its own index but the last, which has
 * none: ours is the first and daemon 3 has failed. A job has a proc on each
 * of the first three. */
#define MT_NNODES 5
#define MT_JOB    "unit-test-mon@1"

/* do the daemons in expected_dmns come to these? */
static bool mt_only(prte_pmix_server_req_t *req, uint32_t mask)
{
    int r;

    for (r = 0; r < 32; r++) {
        if (pmix_bitmap_is_set_bit(&req->expected_dmns, r) != (0 != (mask & (1u << r)))) {
            return false;
        }
    }
    return true;
}

static prte_pmix_server_req_t *mt_req(pmix_info_t *monitor, pmix_info_t *dirs, size_t ndirs,
                                      pmix_rank_t asker)
{
    prte_pmix_server_req_t *req = PMIX_NEW(prte_pmix_server_req_t);

    PMIX_LOAD_PROCID(&req->target, MT_JOB, asker);
    req->monitor = monitor;
    req->directives = dirs;
    req->ndirs = ndirs;
    return req;
}

/* the answer to a request with this one target directive */
static bool mt_ask(const char *key, pmix_data_type_t type, void *array, size_t n,
                   pmix_status_t expect, bool everyone, uint32_t mask)
{
    prte_pmix_server_req_t *req;
    pmix_data_array_t da = {.type = type, .size = n, .array = array};
    pmix_info_t dir;
    pmix_status_t rc;
    bool ok;

    PMIX_INFO_CONSTRUCT(&dir);
    PMIX_LOAD_KEY(dir.key, key);
    dir.value.type = PMIX_DATA_ARRAY;
    dir.value.data.darray = (NULL == array) ? NULL : &da;
    req = mt_req(NULL, &dir, 1, 0);
    rc = prte_pmix_server_monitor_targets(req);
    ok = expect == rc && everyone == req->everyone && mt_only(req, mask);
    if (!ok) {
        fprintf(stderr, "    %s: %s, %s\n", key, PMIx_Error_string(rc),
                req->everyone ? "everyone" : "some");
    }
    PMIX_RELEASE(req);
    return ok;
}

/* start a repeating monitor on daemons 1 and up, one for each bit of mask */
static void mt_start(pmix_rank_t asker, char *id, uint32_t mask)
{
    prte_pmix_server_req_t *req;
    pmix_info_t dirs[3];
    uint32_t rate = 5, uid = 1234;
    int r;

    PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_RESOURCE_RATE, &rate, PMIX_UINT32);
    PMIX_INFO_LOAD(&dirs[1], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&dirs[2], PMIX_MONITOR_ID, id, PMIX_STRING);
    req = mt_req(NULL, dirs, (NULL == id) ? 2 : 3, asker);
    for (r = 0; r < 32; r++) {
        if (0 != (mask & (1u << r))) {
            pmix_bitmap_set_bit(&req->expected_dmns, r);
        }
    }
    prte_pmix_server_monitor_record(req);
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&dirs[0]);
    PMIX_INFO_DESTRUCT(&dirs[1]);
    PMIX_INFO_DESTRUCT(&dirs[2]);
}

/* cancel, and see that it goes to these daemons and leaves so many */
static bool mt_cancel(pmix_rank_t asker, char *id, uint32_t mask, size_t left)
{
    prte_pmix_server_req_t *req;
    pmix_info_t monitor;
    bool ok;

    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_CANCEL, id, PMIX_STRING);
    req = mt_req(&monitor, NULL, 0, asker);
    prte_pmix_server_monitor_forget(req);
    ok = !req->everyone && mt_only(req, mask) &&
         left == pmix_list_get_size(&prte_pmix_server_globals.monitors);
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&monitor);
    return ok;
}

/* user 4242 asks for these daemons' nodes: is it let, and for which? */
static bool mt_screen(uint32_t mask, bool all, pmix_status_t expect, uint32_t left)
{
    prte_pmix_server_req_t *req = mt_req(NULL, NULL, 0, 0);
    pmix_info_t info;
    uint32_t uid = 4242;
    pmix_status_t rc;
    bool ok;
    int r;

    for (r = 0; r < 32; r++) {
        if (0 != (mask & (1u << r))) {
            pmix_bitmap_set_bit(&req->expected_dmns, r);
        }
    }
    req->everyone = all;
    PMIX_INFO_LOAD(&info, PMIX_USERID, &uid, PMIX_UINT32);
    rc = prte_pmix_server_monitor_screen(&req->expected_dmns, &req->everyone, &req->target,
                                         &info, 1);
    /* a request that lost any must no longer go to everyone */
    ok = expect == rc && mt_only(req, left) && req->everyone == (all && mask == left);
    PMIX_INFO_DESTRUCT(&info);
    PMIX_RELEASE(req);
    return ok;
}

static int test_monitor_targets(void)
{
    static char *names[MT_NNODES] = {"mt-ours", "mt-one", "mt-two", "mt-failed", "mt-none"};
    int failures = 0, i;
    pmix_pointer_array_t *saved_pool = prte_node_pool, *saved_jobs = prte_job_data;
    pmix_rank_t saved_ndmns = prte_rml_base.n_dmns;
    pmix_bitmap_t saved_failed = prte_rml_base.failed_dmns;
    char *saved_name = prte_process_info.nodename;
    pmix_proc_t saved_me = *PRTE_PROC_MY_NAME;
    prte_proc_type_t saved_type = prte_process_info.proc_type;
    prte_node_t *nodes[MT_NNODES];
    prte_session_t *sessions[2];
    prte_job_t *jdata, *daemons;
    prte_proc_t *proc;
    pmix_proc_t procs[2];
    pmix_node_pid_t pids[2];
    uint32_t ids[2];
    char *hosts[3];

    prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_pool, 8, INT32_MAX, 8);
    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 3);
    prte_rml_base.n_dmns = 4;
    prte_process_info.nodename = names[0];
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "unit-test-mon@0", 0);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.monitors, pmix_list_t);

    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, MT_JOB);
    prte_set_job_data_object(jdata);
    daemons = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(daemons->nspace, PRTE_PROC_MY_NAME->nspace);
    prte_set_job_data_object(daemons);
    for (i = 0; i < MT_NNODES; i++) {
        nodes[i] = PMIX_NEW(prte_node_t);
        nodes[i]->name = strdup(names[i]);
        nodes[i]->index = pmix_pointer_array_add(prte_node_pool, nodes[i]);
        if (i < MT_NNODES - 1) {
            nodes[i]->daemon = PMIX_NEW(prte_proc_t);
            PMIX_LOAD_PROCID(&nodes[i]->daemon->name, PRTE_PROC_MY_NAME->nspace, i);
            nodes[i]->daemon->node = nodes[i];
            PMIX_RETAIN(nodes[i]->daemon);
            pmix_pointer_array_set_item(daemons->procs, i, nodes[i]->daemon);
        }
        if (i < 3) {
            proc = PMIX_NEW(prte_proc_t);
            PMIX_LOAD_PROCID(&proc->name, MT_JOB, i);
            proc->node = nodes[i];
            pmix_pointer_array_set_item(jdata->procs, i, proc);
        }
    }
    PMIx_Argv_append_nosize(&nodes[0]->aliases, "mt-alias");

    /* by node */
    hosts[0] = names[1];
    CHECK("targets: a named node's daemon, and no other",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, hosts, 1, PMIX_SUCCESS, false, 0x2));
    hosts[1] = names[0];
    CHECK("targets: PMIx has sampled our own node",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, hosts, 2, PMIX_SUCCESS, false, 0x2));
    hosts[0] = "mt-alias";
    CHECK("targets: unless it was named in a way PMIx does not know",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, hosts, 1, PMIX_SUCCESS, false, 0x1));
    CHECK("targets: named both ways, it is not sampled twice",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, hosts, 2, PMIX_SUCCESS, false, 0));
    hosts[0] = "mt-unknown";
    hosts[1] = names[2];
    CHECK("targets: an unknown node is reported, and the others asked",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, hosts, 2, PMIX_ERR_NOT_FOUND, false, 0x4));
    hosts[0] = names[3];
    CHECK("targets: so is one whose daemon has failed",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, hosts, 1, PMIX_ERR_UNREACH, false, 0));
    hosts[0] = names[4];
    CHECK("targets: or that has none",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, hosts, 1, PMIX_ERR_UNREACH, false, 0));
    CHECK("targets: naming none is every live daemon",
          mt_ask(PMIX_MONITOR_TARGET_NODES, PMIX_STRING, NULL, 0, PMIX_SUCCESS, true, 0x6));
    ids[0] = 2;
    ids[1] = 0;
    CHECK("targets: nodeids, which PMIx does not know ours by",
          mt_ask(PMIX_MONITOR_TARGET_NODEIDS, PMIX_UINT32, ids, 2, PMIX_SUCCESS, false, 0x5));

    /* by process */
    PMIX_LOAD_PROCID(&procs[0], MT_JOB, 2);
    PMIX_LOAD_PROCID(&procs[1], MT_JOB, 0);
    CHECK("targets: a named process's daemon, and no other",
          mt_ask(PMIX_MONITOR_TARGET_PROCS, PMIX_PROC, procs, 1, PMIX_SUCCESS, false, 0x4));
    CHECK("targets: PMIx has sampled those of our own node",
          mt_ask(PMIX_MONITOR_TARGET_PROCS, PMIX_PROC, procs, 2, PMIX_SUCCESS, false, 0x4));
    procs[0].rank = PMIX_RANK_WILDCARD;
    CHECK("targets: every daemon with a process of the job",
          mt_ask(PMIX_MONITOR_TARGET_PROCS, PMIX_PROC, procs, 1, PMIX_SUCCESS, false, 0x6));
    procs[0].rank = 7;
    CHECK("targets: a rank the job does not have is not found",
          mt_ask(PMIX_MONITOR_TARGET_PROCS, PMIX_PROC, procs, 1, PMIX_ERR_NOT_FOUND, false, 0));
    PMIX_LOAD_PROCID(&procs[0], "unit-test-mon@9", 0);
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    CHECK("targets: a job a daemon has not heard of is asked of everyone",
          mt_ask(PMIX_MONITOR_TARGET_PROCS, PMIX_PROC, procs, 1, PMIX_SUCCESS, true, 0x6));
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    CHECK("targets: the master, which has them all, does not find it",
          mt_ask(PMIX_MONITOR_TARGET_PROCS, PMIX_PROC, procs, 1, PMIX_ERR_NOT_FOUND, false, 0));
    prte_process_info.proc_type = saved_type;

    /* by pid */
    memset(pids, 0, sizeof(pids));
    pids[0].hostname = names[1];
    pids[0].nodeid = UINT32_MAX;
    pids[1].nodeid = 2;
    CHECK("targets: pids by either name or nodeid of their node",
          mt_ask(PMIX_MONITOR_TARGET_PIDS, PMIX_NODE_PID, pids, 2, PMIX_SUCCESS, false, 0x6));

    /* whose nodes the master lets a request cover: one is reserved for a
     * user, another for somebody else, and ours is anybody's */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);
    for (i = 0; i < 2; i++) {
        sessions[i] = PMIX_NEW(prte_session_t);
        sessions[i]->owner_uid = (0 == i) ? 4242 : 7777;
        nodes[i + 1]->session = sessions[i];
    }
    CHECK("screen: a node reserved for the asker", mt_screen(0x3, false, PMIX_SUCCESS, 0x3));
    CHECK("screen: naming one reserved for another is refused",
          mt_screen(0x7, false, PMIX_ERR_NO_PERMISSIONS, 0x7));
    CHECK("screen: asking for all leaves that one out", mt_screen(0x7, true, PMIX_SUCCESS, 0x3));
    CHECK("screen: and only that", mt_screen(0x3, true, PMIX_SUCCESS, 0x3));
    for (i = 0; i < 2; i++) {
        nodes[i + 1]->session = NULL;
        PMIX_RELEASE(sessions[i]);
    }
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);

    /* what a cancel is to reach. Rank 0 has three monitors, one of them
     * without an ID, and rank 1 has one of the same ID */
    mt_start(0, "a", 0x2);
    mt_start(0, "b", 0x4);
    mt_start(0, NULL, 0x4);
    mt_start(1, "a", 0x4);
    CHECK("cancel: repeating monitors are remembered",
          4 == pmix_list_get_size(&prte_pmix_server_globals.monitors));
    CHECK("cancel: an unknown ID ends nothing", mt_cancel(0, "z", 0, 4));
    CHECK("cancel: goes where the monitor of that ID and asker is", mt_cancel(0, "a", 0x2, 3));
    CHECK("cancel: once", mt_cancel(0, "a", 0, 3));
    CHECK("cancel: no ID ends all of the asker's", mt_cancel(0, NULL, 0x4, 1));
    CHECK("cancel: and nobody else's", mt_cancel(1, "a", 0x4, 0));
    mt_start(0, "a", 0xa);
    CHECK("cancel: a daemon that has failed is not asked", mt_cancel(0, "a", 0x2, 0));

    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.monitors);
    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    for (i = 0; i < 3; i++) {
        proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, i);
        proc->node = NULL;
    }
    PMIX_RELEASE(jdata);
    for (i = 0; i < MT_NNODES - 1; i++) {
        nodes[i]->daemon->node = NULL;
    }
    pmix_pointer_array_set_item(prte_job_data, daemons->index, NULL);
    PMIX_RELEASE(daemons);
    for (i = 0; i < MT_NNODES; i++) {
        pmix_pointer_array_set_item(prte_node_pool, nodes[i]->index, NULL);
        PMIX_RELEASE(nodes[i]);
    }
    PMIX_RELEASE(prte_node_pool);
    PMIX_RELEASE(prte_job_data);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    prte_node_pool = saved_pool;
    prte_job_data = saved_jobs;
    prte_rml_base.n_dmns = saved_ndmns;
    prte_rml_base.failed_dmns = saved_failed;
    prte_process_info.nodename = saved_name;
    *PRTE_PROC_MY_NAME = saved_me;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_monitor_targets\n");
    }
    return failures;
}

/* A direct-modex request for a namespace this daemon has not heard of.
 *
 * Nothing answers such a request when its job arrives - PMIx has handed us
 * the target and will not ask again - so it used to wait for the life of
 * the daemon, and any later request for the same proc was parked behind it
 * and waited too.  It now rechecks once a second, is answered NOT_FOUND
 * after prte_pmix_dmodex_job_wait seconds, and no more than
 * prte_dmodex_wait_max wait at once for any one namespace - so requests for
 * one namespace do not turn away a request for another. */
#define DMDX_NREQ 4
static int dmdx_calls[DMDX_NREQ];
static pmix_status_t dmdx_status[DMDX_NREQ];

static void dmdx_cbfunc(pmix_status_t status, const char *data, size_t ndata, void *cbdata,
                        pmix_release_cbfunc_t relfn, void *relcbdata)
{
    int i = (int) (intptr_t) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(data, ndata);

    dmdx_status[i] = status;
    ++dmdx_calls[i];
    if (NULL != relfn) {
        relfn(relcbdata);
    }
}

/* turn the event base until request i has been answered or limit seconds
 * have passed; the retry timer is all there is to wake it */
static bool dmdx_wait(int i, int limit)
{
    time_t start = time(NULL);

    while (0 == dmdx_calls[i] && time(NULL) - start <= limit) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE);
    }
    return 0 != dmdx_calls[i];
}

static void dmdx_spin(void)
{
    int n;

    for (n = 0; n < 50; n++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
    }
}

/* how many wait for a namespace, as the daemon's own table says */
static unsigned int dmdx_count(const char *nspace)
{
    void *val = NULL;

    if (PMIX_SUCCESS != pmix_hash_table_get_value_ptr(&prte_pmix_server_globals.dmdx_waiting,
                                                      nspace, strnlen(nspace, PMIX_MAX_NSLEN),
                                                      &val)) {
        return 0;
    }
    return (unsigned int) (uintptr_t) val;
}
#define DMDX_COUNT(n) dmdx_count(n)

/* how many requests local_reqs holds */
static int dmdx_tracked(void)
{
    int i, n = 0;

    for (i = 0; i < prte_pmix_server_globals.local_reqs.size; i++) {
        if (NULL != pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, i)) {
            ++n;
        }
    }
    return n;
}

/* stand-ins in the daemon's table for namespaces with a request waiting */
static int dmdx_nfill = 0;

static void dmdx_fill(int n)
{
    char ns[PMIX_MAX_NSLEN + 1];
    int i;

    for (i = 0; i < n; i++) {
        snprintf(ns, sizeof(ns), "unit-test-dmdx-fill@%d", i);
        (void) pmix_hash_table_set_value_ptr(&prte_pmix_server_globals.dmdx_waiting, ns,
                                             strnlen(ns, PMIX_MAX_NSLEN),
                                             (void *) (uintptr_t) 1);
    }
    dmdx_nfill = n;
}

static void dmdx_unfill(void)
{
    char ns[PMIX_MAX_NSLEN + 1];
    int i;

    for (i = 0; i < dmdx_nfill; i++) {
        snprintf(ns, sizeof(ns), "unit-test-dmdx-fill@%d", i);
        (void) pmix_hash_table_remove_value_ptr(&prte_pmix_server_globals.dmdx_waiting, ns,
                                                strnlen(ns, PMIX_MAX_NSLEN));
    }
    dmdx_nfill = 0;
}

/* Requests our own PMIx server makes for a proc we host. It makes one only
 * when the proc is not connected to it, so if the proc has left, the request is
 * answered; and one that had to wait, for a proc that had not left yet, is not
 * in the way of a later one. */
static int dmdx_own_proc(const pmix_proc_t *target)
{
    int failures = 0, i;
    prte_job_t *jdata;
    prte_node_t *node;
    prte_proc_t *proc, *dmn;
    prte_pmix_server_req_t *req;

    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, target->nspace);
    dmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dmn->name, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    node = PMIX_NEW(prte_node_t);
    node->daemon = dmn;
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, target->nspace, target->rank);
    proc->parent = PRTE_PROC_MY_NAME->rank;
    proc->node = node;
    proc->state = PRTE_PROC_STATE_RUNNING;
    pmix_pointer_array_set_item(jdata->procs, target->rank, proc);
    if (PRTE_SUCCESS != prte_set_job_data_object(jdata)) {
        fprintf(stderr, "FAIL [dmdx_own_proc]: could not register a job\n");
        ++failures;
        goto done;
    }

    (void) pmix_server_dmodex_req_fn(target, NULL, 0, dmdx_cbfunc, (void *) 0);
    dmdx_spin();
    CHECK("a request for a local proc that has not left waits",
          0 == dmdx_calls[0] && 1 == dmdx_tracked());
    PRTE_FLAG_SET(proc, PRTE_PROC_FLAG_HAS_DEREG);
    (void) pmix_server_dmodex_req_fn(target, NULL, 0, dmdx_cbfunc, (void *) 1);
    dmdx_spin();
    CHECK("one for a local proc that has finalized is not found, though another waits",
          1 == dmdx_calls[1] && PMIX_ERR_NOT_FOUND == dmdx_status[1]);
    PRTE_FLAG_UNSET(proc, PRTE_PROC_FLAG_HAS_DEREG);
    proc->state = PRTE_PROC_STATE_TERMINATED;
    (void) pmix_server_dmodex_req_fn(target, NULL, 0, dmdx_cbfunc, (void *) 2);
    dmdx_spin();
    CHECK("...nor is one for a local proc that has terminated",
          1 == dmdx_calls[2] && PMIX_ERR_NOT_FOUND == dmdx_status[2]);
    CHECK("...and neither is kept", 1 == dmdx_tracked());

    /* drop the one that waits */
    for (i = 0; i < prte_pmix_server_globals.local_reqs.size; i++) {
        req = (prte_pmix_server_req_t *)
            pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, i);
        if (NULL != req) {
            pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, i, NULL);
            PMIX_RELEASE(req);
        }
    }
    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);

done:
    proc->node = NULL;
    PMIX_RELEASE(jdata);
    /* releases the daemon too */
    PMIX_RELEASE(node);
    return failures;
}

/* A scheduler request records the process that made it as its target, and is
 * tracked beside the requests for data. One for the job of that process, or for
 * the process itself, is not on its way because of it. */
static int dmdx_beside_sched(const pmix_proc_t *client)
{
    int failures = 0, room;
    prte_job_t *jdata;
    prte_pmix_server_req_t *sched;
    pmix_proc_t target;

    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, client->nspace);
    prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_NSPACE_REGISTERED, PRTE_ATTR_LOCAL,
                            true);
    if (PRTE_SUCCESS != prte_set_job_data_object(jdata)) {
        fprintf(stderr, "FAIL [dmdx_beside_sched]: could not register a job\n");
        PMIX_RELEASE(jdata);
        return 1;
    }
    sched = PMIX_NEW(prte_pmix_server_req_t);
    PMIX_XFER_PROCID(&sched->tproc, client);
    prte_pmix_server_req_track(sched, PRTE_PMIX_SERVER_REQ_SCHED);
    room = sched->local_index;

    PMIX_LOAD_PROCID(&target, client->nspace, PMIX_RANK_WILDCARD);
    (void) pmix_server_dmodex_req_fn(&target, NULL, 0, dmdx_cbfunc, (void *) 0);
    dmdx_spin();
    CHECK("a job-level request does not wait behind a scheduler request",
          1 == dmdx_calls[0] && PMIX_ERR_NOT_FOUND == dmdx_status[0]);
    /* the job has no such process, which is answered at once too */
    (void) pmix_server_dmodex_req_fn(client, NULL, 0, dmdx_cbfunc, (void *) 1);
    dmdx_spin();
    CHECK("...nor does one for the process that made it",
          1 == dmdx_calls[1] && PMIX_ERR_NOT_FOUND == dmdx_status[1]);
    CHECK("...and the scheduler request is still there",
          1 == dmdx_tracked() &&
          sched == prte_pmix_server_req_find(room, PRTE_PMIX_SERVER_REQ_SCHED));

    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, room, NULL);
    PMIX_RELEASE(sched);
    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);
    return failures;
}

static int test_dmodex_job_wait(void)
{
    int failures = 0;
    unsigned int saved_wait = prte_pmix_server_globals.dmdx_job_wait;
    unsigned int saved_max = prte_pmix_server_globals.dmdx_wait_max;
    bool made_array = false;
    pmix_proc_t ghost, ghost1, other, own, client;
    prte_job_t *jdata;
    time_t start;

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }
    /* an answered request passes through local_reqs, which nothing has set
     * up here: zero storage has a block size of 0, and growing it divides
     * by that */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.local_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.local_reqs, 8, INT32_MAX, 8);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.dmdx_waiting, pmix_hash_table_t);
    pmix_hash_table_init(&prte_pmix_server_globals.dmdx_waiting, 8);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.dmdx_wait_list, pmix_list_t);
    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    PMIX_LOAD_PROCID(&ghost, "unit-test-dmdx-ghost@1", 0);
    PMIX_LOAD_PROCID(&other, "unit-test-dmdx-ghost@2", 0);
    PMIX_LOAD_PROCID(&ghost1, "unit-test-dmdx-ghost@1", 1);
    PMIX_LOAD_PROCID(&own, "unit-test-dmdx-own@1", 0);
    PMIX_LOAD_PROCID(&client, "unit-test-dmdx-client@1", 0);

    /* one may wait for each namespace, for one second */
    prte_pmix_server_globals.dmdx_job_wait = 1;
    prte_pmix_server_globals.dmdx_wait_max = 1;
    CHECK("dmdx/upcall",
          PMIX_SUCCESS == pmix_server_dmodex_req_fn(&ghost, NULL, 0, dmdx_cbfunc, (void *) 0));
    dmdx_spin();
    CHECK("a request for an unknown job waits", 0 == dmdx_calls[0]);
    CHECK("...and is counted against its namespace", 1 == DMDX_COUNT(ghost.nspace));
    (void) pmix_server_dmodex_req_fn(&other, NULL, 0, dmdx_cbfunc, (void *) 1);
    dmdx_spin();
    CHECK("one for another namespace waits too", 0 == dmdx_calls[1]);
    CHECK("...counted against that namespace", 1 == DMDX_COUNT(other.nspace) &&
                                                1 == DMDX_COUNT(ghost.nspace));
    CHECK("waiting requests are on the wait list",
          2 == pmix_list_get_size(&prte_pmix_server_globals.dmdx_wait_list));
    CHECK("...and not in local_reqs", 0 == dmdx_tracked());
    (void) pmix_server_dmodex_req_fn(&ghost1, NULL, 0, dmdx_cbfunc, (void *) 2);
    dmdx_spin();
    CHECK("one past the cap of its namespace is answered at once", 1 == dmdx_calls[2]);
    CHECK("...as not found", PMIX_ERR_NOT_FOUND == dmdx_status[2]);
    CHECK("the waiting ones are answered when their wait runs out",
          dmdx_wait(0, 5) && dmdx_wait(1, 5));
    CHECK("...as not found",
          PMIX_ERR_NOT_FOUND == dmdx_status[0] && PMIX_ERR_NOT_FOUND == dmdx_status[1]);
    CHECK("...exactly once", 1 == dmdx_calls[0] && 1 == dmdx_calls[1]);
    CHECK("...and are no longer counted",
          0 == DMDX_COUNT(ghost.nspace) && 0 == DMDX_COUNT(other.nspace));
    CHECK("...nor on the wait list",
          0 == pmix_list_get_size(&prte_pmix_server_globals.dmdx_wait_list));

    /* no more than PRTE_PMIX_DMDX_MAX_NSPACES namespaces are waited for at
     * once.  Fill the table to one short of that - entries stand for
     * namespaces with a request waiting - and one more may wait; past it, a
     * request for a new namespace is answered at once, while one for a
     * namespace already waited for may still wait */
    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    prte_pmix_server_globals.dmdx_job_wait = 3;
    prte_pmix_server_globals.dmdx_wait_max = 8;
    dmdx_fill(PRTE_PMIX_DMDX_MAX_NSPACES - 1);
    (void) pmix_server_dmodex_req_fn(&ghost, NULL, 0, dmdx_cbfunc, (void *) 0);
    dmdx_spin();
    CHECK("the last namespace that fits waits",
          0 == dmdx_calls[0] && 1 == DMDX_COUNT(ghost.nspace));
    (void) pmix_server_dmodex_req_fn(&other, NULL, 0, dmdx_cbfunc, (void *) 1);
    dmdx_spin();
    CHECK("a namespace past the limit is answered at once",
          1 == dmdx_calls[1] && PMIX_ERR_NOT_FOUND == dmdx_status[1]);
    CHECK("...and not counted", 0 == DMDX_COUNT(other.nspace));
    (void) pmix_server_dmodex_req_fn(&ghost1, NULL, 0, dmdx_cbfunc, (void *) 2);
    dmdx_spin();
    CHECK("a namespace already waited for may still wait",
          0 == dmdx_calls[2] && 2 == DMDX_COUNT(ghost.nspace));
    CHECK("both run out their wait", dmdx_wait(0, 5) && dmdx_wait(2, 5));
    CHECK("...as not found",
          PMIX_ERR_NOT_FOUND == dmdx_status[0] && PMIX_ERR_NOT_FOUND == dmdx_status[2]);
    dmdx_unfill();

    /* a waiting request coming back round its recheck is not refused when
     * the table has filled since it began: it was counted then.  One
     * request waits alone for its namespace, so the recheck takes that
     * namespace out of the table, and the table holds the limit without
     * it */
    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    (void) pmix_server_dmodex_req_fn(&other, NULL, 0, dmdx_cbfunc, (void *) 1);
    dmdx_spin();
    CHECK("a request waits alone for its namespace",
          0 == dmdx_calls[1] && 1 == DMDX_COUNT(other.nspace));
    dmdx_fill(PRTE_PMIX_DMDX_MAX_NSPACES);
    start = time(NULL);
    while (time(NULL) - start < 2) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
    }
    CHECK("...is not refused at its recheck though the table is full", 0 == dmdx_calls[1]);
    CHECK("...and runs out its wait",
          dmdx_wait(1, 5) && PMIX_ERR_NOT_FOUND == dmdx_status[1]);
    dmdx_unfill();
    CHECK("the limit test leaves nothing behind",
          0 == pmix_hash_table_get_size(&prte_pmix_server_globals.dmdx_waiting) &&
          0 == pmix_list_get_size(&prte_pmix_server_globals.dmdx_wait_list));

    /* two requests for the same proc of a job that turns up: neither may be
     * parked behind the other, and both are answered once it is known */
    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    prte_pmix_server_globals.dmdx_job_wait = 30;
    prte_pmix_server_globals.dmdx_wait_max = 8;
    (void) pmix_server_dmodex_req_fn(&ghost, NULL, 0, dmdx_cbfunc, (void *) 2);
    (void) pmix_server_dmodex_req_fn(&ghost, NULL, 0, dmdx_cbfunc, (void *) 3);
    dmdx_spin();
    CHECK("both requests for the same unknown proc wait",
          0 == dmdx_calls[2] && 0 == dmdx_calls[3] && 2 == DMDX_COUNT(ghost.nspace));
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, ghost.nspace);
    if (PRTE_SUCCESS != prte_set_job_data_object(jdata)) {
        fprintf(stderr, "FAIL [test_dmodex_job_wait]: could not register a job\n");
        ++failures;
    } else {
        start = time(NULL);
        CHECK("the first is answered once the job arrives", dmdx_wait(2, 5));
        CHECK("...and so is the second", dmdx_wait(3, 5));
        CHECK("...well before the wait would have run out", time(NULL) - start < 10);
        CHECK("...and neither is counted any more", 0 == DMDX_COUNT(ghost.nspace));
        pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    }
    PMIX_RELEASE(jdata);

    failures += dmdx_own_proc(&own);
    failures += dmdx_beside_sched(&client);

    prte_pmix_server_globals.dmdx_job_wait = saved_wait;
    prte_pmix_server_globals.dmdx_wait_max = saved_max;
    PMIX_DESTRUCT(&prte_pmix_server_globals.local_reqs);
    PMIX_DESTRUCT(&prte_pmix_server_globals.dmdx_waiting);
    PMIX_DESTRUCT(&prte_pmix_server_globals.dmdx_wait_list);
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED test_dmodex_job_wait\n");
    }
    return failures;
}

static int test_departed_jobs(void)
{
    int failures = 0;
    /* the helpers take a pmix_nspace_t - a fixed-size array - so hand them
     * one rather than a string literal the compiler can see is shorter */
    pmix_nspace_t ns, first, last;
    int i;

    /* the registry lives in the server globals, which a full
     * pmix_server_init() would have constructed for us */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);

    PMIX_LOAD_NSPACE(ns, "unit-test-never-existed");
    CHECK("an unknown job has not departed", !prte_pmix_server_job_has_departed(ns));

    PMIX_LOAD_NSPACE(first, "unit-test-dep@1");
    prte_pmix_server_job_departed(first);
    CHECK("a departed job is remembered", prte_pmix_server_job_has_departed(first));
    PMIX_LOAD_NSPACE(ns, "unit-test-dep@2");
    CHECK("...and its neighbours are not", !prte_pmix_server_job_has_departed(ns));

    /* recording the same one twice must not consume a second slot, or a job
     * whose departure is reported more than once would push out the history
     * of jobs that really did depart */
    prte_pmix_server_job_departed(first);
    CHECK("a repeat does not grow the list",
          1 == pmix_list_get_size(&prte_pmix_server_globals.departed_jobs));

    /* the bound holds, and it is the OLDEST that is dropped */
    for (i = 2; i <= 300; i++) {
        snprintf(ns, sizeof(ns), "unit-test-dep@%d", i);
        prte_pmix_server_job_departed(ns);
    }
    CHECK("the list stays bounded",
          256 >= pmix_list_get_size(&prte_pmix_server_globals.departed_jobs));
    PMIX_LOAD_NSPACE(last, "unit-test-dep@300");
    CHECK("the most recent departure is still known",
          prte_pmix_server_job_has_departed(last));
    CHECK("the oldest has aged out", !prte_pmix_server_job_has_departed(first));

    /* LIST_DESTRUCT, not DESTRUCT: the latter only re-initializes the list
     * and would leak every entry still on it */
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_departed_jobs\n");
    }
    return failures;
}

/* The registry of connected assemblages.
 *
 * PMIx_Connect asks the host to treat a set of processes as one application
 * for fault purposes, and the one obligation that creates is narrow: a member
 * that terminates without first calling PMIx_Disconnect owes the rest of the
 * assemblage a PMIX_ERR_PROC_TERM_WO_SYNC event.  Nothing recorded the
 * membership, so there was nothing to consult when a member died.
 *
 * The membership is held on the DVM master, and what is testable without a
 * DVM is the bookkeeping itself: that the same set is recognized however it
 * is ordered, that a set is matched literally rather than loosely, who a
 * wildcard member covers, and that a record is neither leaked nor dropped
 * while somebody named in it still exists.  Sending the event needs daemons.
 */
/*
 * PMIX_GROUP_LEFT arrives as an ordinary event notification, which means its
 * info array is whatever the generating client passed to PMIx_Notify_event:
 * PMIx forwards it to the host without inspecting what any entry holds, and
 * the host then xcasts it to every daemon in the DVM.  So every value has to
 * have its type checked before the matching member of its union is read, and
 * the departing proc has to name a concrete identity - PMIX_CHECK_PROCID
 * counts an empty nspace and a wildcard rank as matching anything, so a
 * departure that names neither would drop whichever member sits first.
 *
 * Both mistakes were live, and both are reachable by any process attached to
 * any daemon: a PMIX_GROUP_ID carrying a PMIX_SIZE handed strcmp() eight
 * bytes of the caller's choosing, on every daemon at once.
 */
static int test_group_left(void)
{
    int failures = 0;
    prte_pmix_server_pset_t *grp;
    pmix_info_t info[2];
    pmix_proc_t source, affected;
    size_t bogus = 0x41;    /* a value that is a fatal pointer and a fine size */

    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    grp = PMIX_NEW(prte_pmix_server_pset_t);
    grp->name = strdup("unit-test-group");
    grp->num_members = 3;
    PMIX_PROC_CREATE(grp->members, grp->num_members);
    PMIX_LOAD_PROCID(&grp->members[0], "unit-test-grp@1", 0);
    PMIX_LOAD_PROCID(&grp->members[1], "unit-test-grp@1", 1);
    PMIX_LOAD_PROCID(&grp->members[2], "unit-test-grp@1", 2);
    pmix_list_append(&prte_pmix_server_globals.groups, &grp->super);

    /* a proc that is in no group, so a fall back to the event source cannot
     * itself remove anything and confuse the cases below */
    PMIX_LOAD_PROCID(&source, "unit-test-grp@9", 0);

    /* a group id of the wrong type is not a group id */
    PMIX_INFO_LOAD(&info[0], PMIX_GROUP_ID, &bogus, PMIX_SIZE);
    PMIX_LOAD_PROCID(&affected, "unit-test-grp@1", 1);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &affected, PMIX_PROC);
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("a mistyped group id is ignored", 3 == grp->num_members);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* ...and neither is a PMIX_STRING that carries no string, which is what
     * a string packed with a zero length comes back as */
    PMIX_INFO_LOAD(&info[0], PMIX_GROUP_ID, NULL, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &affected, PMIX_PROC);
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("a group id with no string is ignored", 3 == grp->num_members);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* an affected proc of the wrong type is not a proc: the departure falls
     * back to the event source, which belongs to no group here */
    PMIX_INFO_LOAD(&info[0], PMIX_GROUP_ID, "unit-test-group", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &bogus, PMIX_SIZE);
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("a mistyped affected proc is ignored", 3 == grp->num_members);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* a departure that names no concrete identity must not stand for the
     * first member it is compared against - whether it is named or is the
     * event's source */
    PMIX_LOAD_PROCID(&affected, NULL, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &affected, PMIX_PROC);
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("a wildcard departure drops nobody", 3 == grp->num_members);
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &affected, info, 1);
    CHECK("a wildcard source drops nobody", 3 == grp->num_members);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* a process leaves a group only for itself: a departure naming a
     * member other than the event's source is not one */
    PMIX_LOAD_PROCID(&affected, "unit-test-grp@1", 1);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &affected, PMIX_PROC);
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("a departure for another proc is ignored", 3 == grp->num_members);

    /* from here on the departing member is the source itself */
    PMIX_XFER_PROCID(&source, &affected);

    /* an event that is not a departure leaves the registry alone */
    prte_pmix_server_group_member_left(PMIX_ERR_LOST_CONNECTION, &source, info, 2);
    CHECK("only PMIX_GROUP_LEFT is acted on", 3 == grp->num_members);

    /* and the case all of that guards: rank 1 leaves, rank 2 slides down,
     * and the members that stay keep their order */
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("a departing member is dropped", 2 == grp->num_members);
    CHECK("the members that stay keep their order",
          0 == grp->members[0].rank && 2 == grp->members[1].rank);

    /* a second notice for a member already gone is a no-op, not an underflow */
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("a repeated departure is harmless", 2 == grp->num_members);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* a departure from a group we do not hold */
    PMIX_INFO_LOAD(&info[0], PMIX_GROUP_ID, "unit-test-other", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &affected, PMIX_PROC);
    prte_pmix_server_group_member_left(PMIX_GROUP_LEFT, &source, info, 2);
    CHECK("an unknown group is left alone", 2 == grp->num_members);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_group_left\n");
    }
    return failures;
}

/*
 * A PMIx_Query_info's qualifiers reach the host exactly as the requesting
 * process wrote them: PMIx forwards the array without inspecting what any
 * entry holds.  Six of the ones _query() acts on are strings it goes on to
 * hand to strlen(), strcmp() or PMIx_Check_nspace(), so a qualifier carrying
 * a value of some other type gave those functions whatever eight bytes the
 * caller chose as a pointer - which any process or tool attached to any
 * daemon could send.
 *
 * The query is driven through the real upcall rather than through the shifted
 * handler, because the upcall is what a client reaches and because the answer
 * this pins is the one the client is given: a malformed qualifier is
 * PMIX_ERR_BAD_PARAM, not a fault and not the PMIX_ERR_NOT_FOUND that the
 * status decision at the end of the handler used to overwrite it with.
 */
static pmix_status_t qstatus;
static bool qdone;

static void query_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                         void *cbdata, pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(info, ninfo, cbdata);
    qstatus = status;
    qdone = true;
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

static pmix_status_t run_query(pmix_query_t *q)
{
    pmix_proc_t requestor;
    pmix_status_t rc;
    int spins = 0;

    PMIX_LOAD_PROCID(&requestor, "unit-test-query", 0);
    qstatus = PMIX_SUCCESS;
    qdone = false;
    rc = pmix_server_query_fn(&requestor, q, 1, query_cbfunc, NULL);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* the upcall posts to the event base and this thread is the one that
     * drives it, so turn it until the handler has answered */
    while (!qdone && spins < 1000) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
        ++spins;
    }
    if (!qdone) {
        return PMIX_ERR_TIMEOUT;
    }
    return qstatus;
}

/*
 * A query tells its caller only about the nodes it may use: those of the
 * DVM's general pool, and those of the reservations it may operate on.
 * Every node came either with the DVM's own allocation or with a
 * reservation granted to a user, and the second kind is no one else's to
 * use - so another user's reservation, and the nodes in it, were reported
 * by PMIX_QUERY_ALLOCATION, PMIX_NUM_SLOTS and PMIX_QUERY_AVAILABLE_SLOTS to
 * anyone who asked, named or not. Naming one is now PMIX_ERR_NO_PERMISSIONS.
 */
static pmix_status_t vq_status;
static bool vq_done;
static uint32_t vq_count;
static int vq_nodes;
static bool vq_seen[3];
static const char *vq_names[3] = {"unit-test-vq-general", "unit-test-vq-mine",
                                  "unit-test-vq-theirs"};

static void vq_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                      void *cbdata, pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    size_t n, k, j;
    pmix_info_t *list, *ninfo_arr;
    PRTE_HIDE_UNUSED_PARAMS(cbdata);

    vq_status = status;
    for (n = 0; n < ninfo; n++) {
        if ((PMIx_Check_key(info[n].key, PMIX_NUM_SLOTS) ||
             PMIx_Check_key(info[n].key, PMIX_QUERY_AVAILABLE_SLOTS)) &&
            PMIX_UINT32 == info[n].value.type) {
            vq_count = info[n].value.data.uint32;
        } else if (PMIx_Check_key(info[n].key, PMIX_QUERY_ALLOCATION) &&
                   PMIX_DATA_ARRAY == info[n].value.type &&
                   NULL != info[n].value.data.darray &&
                   PMIX_INFO == info[n].value.data.darray->type) {
            list = (pmix_info_t *) info[n].value.data.darray->array;
            for (k = 0; k < info[n].value.data.darray->size; k++) {
                if (!PMIx_Check_key(list[k].key, PMIX_NODE_INFO) ||
                    PMIX_DATA_ARRAY != list[k].value.type ||
                    NULL == list[k].value.data.darray ||
                    0 == list[k].value.data.darray->size) {
                    continue;
                }
                ++vq_nodes;
                ninfo_arr = (pmix_info_t *) list[k].value.data.darray->array;
                for (j = 0; j < 3; j++) {
                    if (PMIX_STRING == ninfo_arr[0].value.type &&
                        0 == strcmp(vq_names[j], ninfo_arr[0].value.data.string)) {
                        vq_seen[j] = true;
                    }
                }
            }
        }
    }
    vq_done = true;
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

/* key, asked by a process of user uid, naming allocid and hostname where
 * they are not NULL */
static pmix_status_t vq_run(const char *key, uint32_t uid, const char *allocid,
                            const char *hostname)
{
    pmix_query_t q;
    pmix_proc_t requestor;
    pmix_status_t rc;
    size_t nq = 1;
    int spins = 0;

    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, key);
    nq += (NULL != allocid) ? 1 : 0;
    nq += (NULL != hostname) ? 1 : 0;
    PMIX_INFO_CREATE(q.qualifiers, nq);
    q.nqual = nq;
    nq = 0;
    PMIX_INFO_LOAD(&q.qualifiers[nq++], PMIX_USERID, &uid, PMIX_UINT32);
    if (NULL != allocid) {
        PMIX_INFO_LOAD(&q.qualifiers[nq++], PMIX_ALLOC_ID, allocid, PMIX_STRING);
    }
    if (NULL != hostname) {
        PMIX_INFO_LOAD(&q.qualifiers[nq++], PMIX_HOSTNAME, hostname, PMIX_STRING);
    }
    PMIX_LOAD_PROCID(&requestor, "unit-test-vq", 0);
    vq_status = PMIX_SUCCESS;
    vq_done = false;
    vq_count = UINT32_MAX;
    vq_nodes = 0;
    memset(vq_seen, 0, sizeof(vq_seen));
    rc = pmix_server_query_fn(&requestor, &q, 1, vq_cbfunc, NULL);
    while (PMIX_SUCCESS == rc && !vq_done && spins < 1000) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
        ++spins;
    }
    PMIX_QUERY_DESTRUCT(&q);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    return vq_done ? vq_status : PMIX_ERR_TIMEOUT;
}

static int test_query_visible_nodes(void)
{
    int failures = 0, i;
    bool made = false, saved_hnp = prte_hnp_is_allocated, saved_started = prte_dvm_started;
    prte_node_t *nodes[3];
    prte_session_t *mine, *theirs;
    const uint32_t me = 4242, them = 7777;
    uint32_t dvm = (uint32_t) prte_process_info.euid;
    int32_t slots[3] = {2, 3, 5};

    if (me == dvm || them == dvm) {
        fprintf(stdout, "SKIP test_query_visible_nodes: needs to run as a user other than "
                        "%u and %u\n", me, them);
        return 0;
    }
    if (NULL == prte_node_pool) {
        /* what prte_init() would have made, and test_prted does not run */
        prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_node_pool, 8, INT32_MAX, 8);
        prte_sessions = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_sessions, 8, INT32_MAX, 8);
        prte_default_session = PMIX_NEW(prte_session_t);
        PMIX_RELEASE(prte_default_session->nodes);
        prte_default_session->nodes = prte_node_pool;
        prte_set_session_object(prte_default_session);
        prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_node_topologies, 8, INT32_MAX, 8);
        made = true;
    }
    /* the head node's slot is the first; count it */
    prte_hnp_is_allocated = true;
    /* a DVM that has started: one that has not holds allocation queries */
    prte_dvm_started = true;

    mine = PMIX_NEW(prte_session_t);
    mine->session_id = 4601;
    mine->alloc_refid = strdup("unit-test-vq-mine");
    mine->flags |= PRTE_SESSION_FLAG_RESERVED;
    mine->owner_uid = (uid_t) me;
    mine->owner_gid = (gid_t) me;
    prte_set_session_object(mine);
    theirs = PMIX_NEW(prte_session_t);
    theirs->session_id = 4602;
    theirs->alloc_refid = strdup("unit-test-vq-theirs");
    theirs->flags |= PRTE_SESSION_FLAG_RESERVED;
    theirs->owner_uid = (uid_t) them;
    theirs->owner_gid = (gid_t) them;
    prte_set_session_object(theirs);
    for (i = 0; i < 3; i++) {
        nodes[i] = PMIX_NEW(prte_node_t);
        nodes[i]->name = strdup(vq_names[i]);
        nodes[i]->slots = slots[i];
        nodes[i]->state = PRTE_NODE_STATE_UP;
        nodes[i]->index = pmix_pointer_array_add(prte_node_pool, nodes[i]);
    }
    nodes[1]->session = mine;
    PMIX_RETAIN(nodes[1]);
    pmix_pointer_array_add(mine->nodes, nodes[1]);
    nodes[2]->session = theirs;
    PMIX_RETAIN(nodes[2]);
    pmix_pointer_array_add(theirs->nodes, nodes[2]);

    /* a user: the general pool and its own reservation, and nothing else */
    CHECK("visible: the whole allocation, as a user",
          PMIX_SUCCESS == vq_run(PMIX_QUERY_ALLOCATION, me, NULL, NULL) &&
              2 == vq_nodes && vq_seen[0] && vq_seen[1] && !vq_seen[2]);
    CHECK("visible: its own reservation",
          PMIX_SUCCESS == vq_run(PMIX_QUERY_ALLOCATION, me, "unit-test-vq-mine", NULL) &&
              1 == vq_nodes && vq_seen[1]);
    CHECK("visible: another user's reservation is refused",
          PMIX_ERR_NO_PERMISSIONS == vq_run(PMIX_QUERY_ALLOCATION, me, "unit-test-vq-theirs",
                                            NULL) && 0 == vq_nodes);
    CHECK("visible: slots, as a user",
          PMIX_SUCCESS == vq_run(PMIX_NUM_SLOTS, me, NULL, NULL) && 5 == vq_count);
    CHECK("visible: slots of another user's reservation are refused",
          PMIX_ERR_NO_PERMISSIONS == vq_run(PMIX_NUM_SLOTS, me, "unit-test-vq-theirs", NULL));
    CHECK("visible: slots of a node in it are refused",
          PMIX_ERR_NO_PERMISSIONS == vq_run(PMIX_NUM_SLOTS, me, NULL, "unit-test-vq-theirs"));
    CHECK("visible: the usage of a node in it is refused",
          PMIX_ERR_NO_PERMISSIONS == vq_run(PMIX_QUERY_NODE_RESOURCE_USAGE, me, NULL,
                                            "unit-test-vq-theirs"));
    CHECK("visible: the usage of a node nobody has is not found",
          PMIX_ERR_NOT_FOUND == vq_run(PMIX_QUERY_NODE_RESOURCE_USAGE, me, NULL,
                                       "unit-test-vq-nobodys"));
    CHECK("visible: slots of a general node are told",
          PMIX_SUCCESS == vq_run(PMIX_NUM_SLOTS, me, NULL, "unit-test-vq-general") &&
              2 == vq_count);
    CHECK("visible: available slots, as a user",
          PMIX_SUCCESS == vq_run(PMIX_QUERY_AVAILABLE_SLOTS, me, NULL, NULL) && 5 == vq_count);

    /* the other user sees its own instead */
    CHECK("visible: the whole allocation, as the other user",
          PMIX_SUCCESS == vq_run(PMIX_QUERY_ALLOCATION, them, NULL, NULL) &&
              2 == vq_nodes && vq_seen[0] && !vq_seen[1] && vq_seen[2]);
    CHECK("visible: available slots, as the other user",
          PMIX_SUCCESS == vq_run(PMIX_QUERY_AVAILABLE_SLOTS, them, NULL, NULL) && 7 == vq_count);

    /* the DVM's own user - root, run as root - is told about everything */
    CHECK("visible: the whole allocation, as our own user",
          PMIX_SUCCESS == vq_run(PMIX_QUERY_ALLOCATION, dvm, NULL, NULL) && 3 == vq_nodes);
    CHECK("visible: slots, as our own user",
          PMIX_SUCCESS == vq_run(PMIX_NUM_SLOTS, dvm, NULL, NULL) && 10 == vq_count);

    pmix_pointer_array_set_item(prte_sessions, mine->index, NULL);
    PMIX_RELEASE(mine);
    pmix_pointer_array_set_item(prte_sessions, theirs->index, NULL);
    PMIX_RELEASE(theirs);
    for (i = 0; i < 3; i++) {
        pmix_pointer_array_set_item(prte_node_pool, nodes[i]->index, NULL);
        PMIX_RELEASE(nodes[i]);
    }
    if (made) {
        /* this releases the pool with it */
        pmix_pointer_array_set_item(prte_sessions, prte_default_session->index, NULL);
        PMIX_RELEASE(prte_default_session);
        prte_default_session = NULL;
        prte_node_pool = NULL;
        PMIX_RELEASE(prte_sessions);
        prte_sessions = NULL;
        PMIX_RELEASE(prte_node_topologies);
        prte_node_topologies = NULL;
    }
    prte_hnp_is_allocated = saved_hnp;
    prte_dvm_started = saved_started;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_query_visible_nodes\n");
    }
    return failures;
}

/* Ask for the allocation as the DVM's own user, and run the event loop a
 * while: the query is the caller's to keep until it is answered, which
 * a held one is not */
static pmix_status_t held_query_ask(pmix_query_t *q)
{
    pmix_proc_t requestor;
    uint32_t uid = (uint32_t) prte_process_info.euid;
    int spins;
    pmix_status_t rc;

    PMIX_QUERY_CONSTRUCT(q);
    PMIx_Argv_append_nosize(&q->keys, PMIX_QUERY_ALLOCATION);
    PMIX_INFO_CREATE(q->qualifiers, 1);
    q->nqual = 1;
    PMIX_INFO_LOAD(&q->qualifiers[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_LOAD_PROCID(&requestor, "unit-test-held", 0);
    vq_status = PMIX_SUCCESS;
    vq_done = false;
    vq_nodes = 0;
    memset(vq_seen, 0, sizeof(vq_seen));
    rc = pmix_server_query_fn(&requestor, q, 1, vq_cbfunc, NULL);
    for (spins = 0; PMIX_SUCCESS == rc && !vq_done && spins < 100; spins++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
    }
    return rc;
}

static void held_query_spin(void)
{
    int spins;

    for (spins = 0; !vq_done && spins < 1000; spins++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
    }
}

/* A query for the allocation that reaches the master before the DVM has
 * first started is held until it has - the nodes are not all known until
 * then - and refused if the server finalizes before it does. */
static int test_query_held_until_ready(void)
{
    int failures = 0;
    bool made = false, saved_hnp = prte_hnp_is_allocated, saved_started = prte_dvm_started;
    prte_node_t *node;
    pmix_query_t q;

    if (NULL == prte_node_pool) {
        prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_node_pool, 8, INT32_MAX, 8);
        prte_sessions = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_sessions, 8, INT32_MAX, 8);
        prte_default_session = PMIX_NEW(prte_session_t);
        PMIX_RELEASE(prte_default_session->nodes);
        prte_default_session->nodes = prte_node_pool;
        prte_set_session_object(prte_default_session);
        prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_node_topologies, 8, INT32_MAX, 8);
        made = true;
    }
    prte_hnp_is_allocated = true;
    node = PMIX_NEW(prte_node_t);
    node->name = strdup(vq_names[0]);
    node->slots = 4;
    node->state = PRTE_NODE_STATE_UP;
    node->index = pmix_pointer_array_add(prte_node_pool, node);

    /* not yet started: held, then answered once the DVM is ready */
    prte_dvm_started = false;
    CHECK("held: no answer before the DVM has started",
          PMIX_SUCCESS == held_query_ask(&q) && !vq_done);
    prte_dvm_started = true;
    prte_pmix_server_release_early_queries();
    held_query_spin();
    CHECK("held: answered once the DVM is ready",
          vq_done && PMIX_SUCCESS == vq_status && 1 == vq_nodes && vq_seen[0]);
    PMIX_QUERY_DESTRUCT(&q);

    /* not yet started, and the server goes: refused */
    prte_dvm_started = false;
    CHECK("held: no answer before the DVM has started, again",
          PMIX_SUCCESS == held_query_ask(&q) && !vq_done);
    prte_pmix_server_drop_early_queries();
    CHECK("held: refused when the server goes first",
          vq_done && PMIX_ERR_UNREACH == vq_status);
    PMIX_QUERY_DESTRUCT(&q);

    /* started: answered at once, nothing held */
    prte_dvm_started = true;
    CHECK("held: answered at once after the DVM has started",
          PMIX_SUCCESS == held_query_ask(&q) && vq_done && 1 == vq_nodes);
    PMIX_QUERY_DESTRUCT(&q);

    pmix_pointer_array_set_item(prte_node_pool, node->index, NULL);
    PMIX_RELEASE(node);
    if (made) {
        pmix_pointer_array_set_item(prte_sessions, prte_default_session->index, NULL);
        PMIX_RELEASE(prte_default_session);
        prte_default_session = NULL;
        prte_node_pool = NULL;
        PMIX_RELEASE(prte_sessions);
        prte_sessions = NULL;
        PMIX_RELEASE(prte_node_topologies);
        prte_node_topologies = NULL;
    }
    prte_hnp_is_allocated = saved_hnp;
    prte_dvm_started = saved_started;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_query_held_until_ready\n");
    }
    return failures;
}

/*
 * What PMIX_QUERY_ALLOCATION says about each node beyond its name and
 * slots: the PUs it offers (PMIX_AVAIL_CPUSET), how it differs from the
 * topology it shares (PMIX_TOPOLOGY_DIFF), and the topologies themselves,
 * each with the index nodes name it by (PMIX_TOPOLOGY_INFO). The
 * topologies used to go as bare PMIX_HWLOC_XML_V2 strings matched to their
 * nodes by position, and nothing said what a node could use or how it
 * differed from the first node of the same hardware.
 */
static int inv_ntopo, inv_ntopo_ok, inv_nxml;
static int inv_topo_index[4];
static char *inv_avail[3];
static bool inv_diff[3];

static void inv_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                       void *cbdata, pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    size_t n, k, j, t;
    pmix_info_t *list, *ni, *ti;
    bool idx, topo;
    PRTE_HIDE_UNUSED_PARAMS(cbdata);

    vq_status = status;
    for (n = 0; n < ninfo; n++) {
        if (!PMIx_Check_key(info[n].key, PMIX_QUERY_ALLOCATION) ||
            PMIX_DATA_ARRAY != info[n].value.type || NULL == info[n].value.data.darray) {
            continue;
        }
        list = (pmix_info_t *) info[n].value.data.darray->array;
        for (k = 0; k < info[n].value.data.darray->size; k++) {
            if (PMIx_Check_key(list[k].key, PMIX_HWLOC_XML_V2)) {
                ++inv_nxml;
            } else if (PMIx_Check_key(list[k].key, PMIX_TOPOLOGY_INFO) &&
                       PMIX_DATA_ARRAY == list[k].value.type) {
                ti = (pmix_info_t *) list[k].value.data.darray->array;
                idx = topo = false;
                for (t = 0; t < list[k].value.data.darray->size; t++) {
                    if (PMIx_Check_key(ti[t].key, PMIX_TOPOLOGY_INDEX) &&
                        PMIX_INT == ti[t].value.type && inv_ntopo < 4) {
                        inv_topo_index[inv_ntopo] = ti[t].value.data.integer;
                        idx = true;
                    } else if (PMIx_Check_key(ti[t].key, PMIX_TOPOLOGY2) &&
                               PMIX_TOPO == ti[t].value.type &&
                               NULL != ti[t].value.data.topo &&
                               NULL != ti[t].value.data.topo->topology) {
                        topo = true;
                    }
                }
                ++inv_ntopo;
                if (idx && topo) {
                    ++inv_ntopo_ok;
                }
            } else if (PMIx_Check_key(list[k].key, PMIX_NODE_INFO) &&
                       PMIX_DATA_ARRAY == list[k].value.type) {
                ni = (pmix_info_t *) list[k].value.data.darray->array;
                for (j = 0; j < 3; j++) {
                    if (PMIX_STRING != ni[0].value.type ||
                        0 != strcmp(vq_names[j], ni[0].value.data.string)) {
                        continue;
                    }
                    for (t = 1; t < list[k].value.data.darray->size; t++) {
                        if (PMIx_Check_key(ni[t].key, PMIX_AVAIL_CPUSET) &&
                            PMIX_STRING == ni[t].value.type) {
                            inv_avail[j] = strdup(ni[t].value.data.string);
                        } else if (PMIx_Check_key(ni[t].key, PMIX_TOPOLOGY_DIFF) &&
                                   PMIX_STRING == ni[t].value.type &&
                                   NULL != strstr(ni[t].value.data.string, "topologydiff")) {
                            inv_diff[j] = true;
                        }
                    }
                }
            }
        }
    }
    vq_done = true;
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

static prte_topology_t *inv_topology(const char *synthetic, int index)
{
    prte_topology_t *t = PMIX_NEW(prte_topology_t);

    t->index = index;
    if (0 != hwloc_topology_init(&t->topo) ||
        0 != hwloc_topology_set_synthetic(t->topo, synthetic) ||
        0 != hwloc_topology_load(t->topo)) {
        PMIX_RELEASE(t);
        return NULL;
    }
    pmix_pointer_array_set_item(prte_node_topologies, index, t);
    return t;
}

static int test_query_inventory(void)
{
    int failures = 0, i, spins = 0;
    bool made = false, saved_hnp = prte_hnp_is_allocated, saved_started = prte_dvm_started;
    prte_node_t *nodes[3];
    prte_topology_t *wide, *narrow, *unused;
    hwloc_topology_t other;
    pmix_query_t q;
    pmix_proc_t requestor;
    uint32_t dvm = (uint32_t) prte_process_info.euid;
    pmix_status_t rc;

    if (NULL == prte_node_pool) {
        prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_node_pool, 8, INT32_MAX, 8);
        prte_sessions = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_sessions, 8, INT32_MAX, 8);
        prte_default_session = PMIX_NEW(prte_session_t);
        PMIX_RELEASE(prte_default_session->nodes);
        prte_default_session->nodes = prte_node_pool;
        prte_set_session_object(prte_default_session);
        prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_node_topologies, 8, INT32_MAX, 8);
        made = true;
    }
    prte_hnp_is_allocated = true;
    prte_dvm_started = true;

    /* two kinds of node, and a topology no node has */
    wide = inv_topology("pack:2 [numa(memory=1073741824)] core:4 pu:1", 0);
    narrow = inv_topology("pack:1 core:2 pu:1", 1);
    unused = inv_topology("pack:1 core:1 pu:1", 2);
    if (NULL == wide || NULL == narrow || NULL == unused) {
        fprintf(stderr, "FAIL [inventory]: could not build the synthetic topologies\n");
        return 1;
    }
    for (i = 0; i < 3; i++) {
        nodes[i] = PMIX_NEW(prte_node_t);
        nodes[i]->name = strdup(vq_names[i]);
        nodes[i]->slots = 2;
        nodes[i]->state = PRTE_NODE_STATE_UP;
        nodes[i]->topology = (2 == i) ? narrow : wide;
        PMIX_RETAIN(nodes[i]->topology);
        nodes[i]->index = pmix_pointer_array_add(prte_node_pool, nodes[i]);
    }
    /* the second node has the first's structure but twice its memory - the
     * difference PRRTE keeps as the node's diff */
    if (0 == hwloc_topology_init(&other) &&
        0 == hwloc_topology_set_synthetic(other, "pack:2 [numa(memory=2147483648)] core:4 pu:1") &&
        0 == hwloc_topology_load(other)) {
        CHECK("inventory: the memory difference is a simple diff",
              0 == hwloc_topology_diff_build(wide->topo, other, 0, &nodes[1]->topodiff) &&
                  NULL != nodes[1]->topodiff);
        hwloc_topology_destroy(other);
    }

    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, PMIX_QUERY_ALLOCATION);
    PMIX_INFO_CREATE(q.qualifiers, 1);
    q.nqual = 1;
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_USERID, &dvm, PMIX_UINT32);
    PMIX_LOAD_PROCID(&requestor, "unit-test-inv", 0);
    vq_done = false;
    inv_ntopo = inv_ntopo_ok = inv_nxml = 0;
    memset(inv_avail, 0, sizeof(inv_avail));
    memset(inv_diff, 0, sizeof(inv_diff));
    rc = pmix_server_query_fn(&requestor, &q, 1, inv_cbfunc, NULL);
    while (PMIX_SUCCESS == rc && !vq_done && spins < 1000) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
        ++spins;
    }
    PMIX_QUERY_DESTRUCT(&q);

    CHECK("inventory: answered", PMIX_SUCCESS == rc && vq_done && PMIX_SUCCESS == vq_status);
    CHECK("inventory: the PUs of each node",
          NULL != inv_avail[0] && 0 == strcmp("0-7", inv_avail[0]) &&
              NULL != inv_avail[1] && 0 == strcmp("0-7", inv_avail[1]) &&
              NULL != inv_avail[2] && 0 == strcmp("0-1", inv_avail[2]));
    CHECK("inventory: the node that differs carries its diff, the others none",
          !inv_diff[0] && inv_diff[1] && !inv_diff[2]);
    CHECK("inventory: the topologies the nodes have, and no other",
          2 == inv_ntopo && 2 == inv_ntopo_ok);
    CHECK("inventory: each topology carries its own index",
          2 == inv_ntopo &&
              ((0 == inv_topo_index[0] && 1 == inv_topo_index[1]) ||
               (1 == inv_topo_index[0] && 0 == inv_topo_index[1])));
    CHECK("inventory: no bare topology strings", 0 == inv_nxml);
    for (i = 0; i < 3; i++) {
        free(inv_avail[i]);
    }

    for (i = 0; i < 3; i++) {
        pmix_pointer_array_set_item(prte_node_pool, nodes[i]->index, NULL);
        PMIX_RELEASE(nodes[i]);
    }
    for (i = 0; i < 3; i++) {
        prte_topology_t *t = pmix_pointer_array_get_item(prte_node_topologies, i);
        pmix_pointer_array_set_item(prte_node_topologies, i, NULL);
        if (NULL != t) {
            PMIX_RELEASE(t);
        }
    }
    if (made) {
        pmix_pointer_array_set_item(prte_sessions, prte_default_session->index, NULL);
        PMIX_RELEASE(prte_default_session);
        prte_default_session = NULL;
        prte_node_pool = NULL;
        PMIX_RELEASE(prte_sessions);
        prte_sessions = NULL;
        PMIX_RELEASE(prte_node_topologies);
        prte_node_topologies = NULL;
    }
    prte_hnp_is_allocated = saved_hnp;
    prte_dvm_started = saved_started;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_query_inventory\n");
    }
    return failures;
}

/*
 * A scheduler says what it granted on each node in PMIX_ALLOC_NODE_RESOURCES.
 * A PRRTE session holds whole nodes, so a description that grants each node
 * whole is accepted and one that grants part of a node is refused, naming
 * the node - never widened to the whole node.
 */
static void nr_node(pmix_info_t *dst, const char *host, const char *cpus, const char *devs)
{
    void *list;
    pmix_data_array_t darray;
    pmix_status_t rc;

    PMIX_INFO_LIST_START(list);
    if (NULL != host) {
        PMIX_INFO_LIST_ADD(rc, list, PMIX_HOSTNAME, host, PMIX_STRING);
    }
    if (NULL != cpus) {
        PMIX_INFO_LIST_ADD(rc, list, PMIX_ALLOC_CPUSET, cpus, PMIX_STRING);
    }
    if (NULL != devs) {
        PMIX_INFO_LIST_ADD(rc, list, PMIX_ALLOC_DEVICES, devs, PMIX_STRING);
    }
    PMIX_INFO_LIST_CONVERT(rc, list, &darray);
    PMIX_INFO_LIST_RELEASE(list);
    (void) rc;
    PMIX_INFO_LOAD(dst, PMIX_NODE_INFO_ARRAY, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
}

static pmix_status_t nr_check(pmix_info_t *nodes, size_t nnodes, char **partial)
{
    pmix_info_t grant;
    pmix_data_array_t darray;
    pmix_status_t rc;

    PMIX_DATA_ARRAY_CONSTRUCT(&darray, nnodes, PMIX_INFO);
    if (0 < nnodes) {
        memcpy(darray.array, nodes, nnodes * sizeof(pmix_info_t));
    }
    PMIX_INFO_LOAD(&grant, PMIX_ALLOC_NODE_RESOURCES, &darray, PMIX_DATA_ARRAY);
    /* the load copied the entries - drop the shallow copies without
     * destructing what they point at, which nodes[] still owns */
    if (0 < nnodes) {
        memset(darray.array, 0, nnodes * sizeof(pmix_info_t));
    }
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
    rc = prte_ras_base_check_node_resources(&grant, partial);
    PMIX_INFO_DESTRUCT(&grant);
    return rc;
}

static int test_node_resources_check(void)
{
    int failures = 0;
    pmix_info_t nodes[2], bad;
    char *partial = NULL;
    size_t n;

    nr_node(&nodes[0], "unit-test-nr-a", NULL, NULL);
    nr_node(&nodes[1], "unit-test-nr-b", NULL, NULL);
    CHECK("node resources: whole nodes are accepted",
          PMIX_SUCCESS == nr_check(nodes, 2, &partial) && NULL == partial);
    CHECK("node resources: an empty description is accepted",
          PMIX_SUCCESS == nr_check(nodes, 0, &partial) && NULL == partial);

    PMIX_INFO_DESTRUCT(&nodes[1]);
    nr_node(&nodes[1], "unit-test-nr-b", "0-3", NULL);
    CHECK("node resources: part of a node's cpus is refused, naming it",
          PMIX_ERR_NOT_SUPPORTED == nr_check(nodes, 2, &partial) && NULL != partial &&
              0 == strcmp("unit-test-nr-b", partial));
    free(partial);
    partial = NULL;

    PMIX_INFO_DESTRUCT(&nodes[1]);
    nr_node(&nodes[1], "unit-test-nr-b", NULL, "0000:06:00.0");
    CHECK("node resources: part of a node's devices is refused",
          PMIX_ERR_NOT_SUPPORTED == nr_check(nodes, 2, &partial) && NULL != partial);
    free(partial);
    partial = NULL;

    PMIX_INFO_DESTRUCT(&nodes[1]);
    nr_node(&nodes[1], NULL, NULL, NULL);
    CHECK("node resources: an entry naming no node is malformed",
          PMIX_ERR_BAD_PARAM == nr_check(nodes, 2, &partial) && NULL == partial);

    PMIX_INFO_LOAD(&bad, PMIX_ALLOC_NODE_RESOURCES, "node01", PMIX_STRING);
    CHECK("node resources: a value of the wrong type is malformed",
          PMIX_ERR_BAD_PARAM == prte_ras_base_check_node_resources(&bad, &partial));
    PMIX_INFO_DESTRUCT(&bad);

    for (n = 0; n < 2; n++) {
        PMIX_INFO_DESTRUCT(&nodes[n]);
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED test_node_resources_check\n");
    }
    return failures;
}

/*
 * A resource block is the scheduler's to keep. A DVM with no scheduler has
 * nothing to keep it, and says so - the call must not be handed back to
 * PMIx, which would only bring it here again.
 */
static pmix_status_t rb_status;
static bool rb_done;

static void rb_opcb(pmix_status_t status, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(cbdata);
    rb_status = status;
    rb_done = true;
}

static int test_resource_block_no_scheduler(void)
{
    int failures = 0, spins = 0;
    bool saved_done = prte_pmix_server_globals.scheduler_lookup_done;
    bool saved_conn = prte_pmix_server_globals.scheduler_connected;
    pmix_resource_unit_t unit = {.type = PMIX_DEVTYPE_CORE, .count = 4};
    pmix_proc_t requestor;
    pmix_status_t rc;

    /* the request is tracked in local_reqs, which nothing has set up here */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.local_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.local_reqs, 8, INT32_MAX, 8);
    /* the one look for a scheduler has been made, and found none */
    prte_pmix_server_globals.scheduler_lookup_done = true;
    prte_pmix_server_globals.scheduler_connected = false;
    PMIX_LOAD_PROCID(&requestor, "unit-test-rb", 0);
    rb_done = false;
    rb_status = PMIX_SUCCESS;
    rc = pmix_server_resource_block_fn(&requestor, PMIX_RESOURCE_BLOCK_DEFINE, "unit-test-block",
                                       &unit, 1, NULL, 0, rb_opcb, NULL);
    while (PMIX_SUCCESS == rc && !rb_done && spins < 1000) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
        ++spins;
    }
    CHECK("resource block: refused without a scheduler",
          PMIX_SUCCESS == rc && rb_done && PMIX_ERR_NOT_SUPPORTED == rb_status);
    CHECK("resource block: a block with no name is refused at once",
          PMIX_ERR_BAD_PARAM == pmix_server_resource_block_fn(&requestor, PMIX_RESOURCE_BLOCK_DEFINE,
                                                              NULL, &unit, 1, NULL, 0,
                                                              rb_opcb, NULL));

    CHECK("resource block: the request is not left tracked",
          NULL == pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, 0));
    PMIX_DESTRUCT(&prte_pmix_server_globals.local_reqs);
    prte_pmix_server_globals.scheduler_lookup_done = saved_done;
    prte_pmix_server_globals.scheduler_connected = saved_conn;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_resource_block_no_scheduler\n");
    }
    return failures;
}

static int test_query_qualifiers(void)
{
    int failures = 0;
    pmix_query_t q;
    size_t bogus = 0x41;    /* a fatal pointer and a perfectly good size */
    bool made_array = false;
    prte_job_t *jdata = NULL;

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }
    /* the namespace qualifier is checked against the jobs we know about */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-query@1");
    if (PRTE_SUCCESS != prte_set_job_data_object(jdata)) {
        fprintf(stderr, "FAIL [test_query_qualifiers]: could not register a job\n");
        PMIX_RELEASE(jdata);
        return 1;
    }

    /* a mistyped qualifier is refused, not read */
    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, PMIX_QUERY_NAMESPACES);
    PMIX_INFO_CREATE(q.qualifiers, 1);
    q.nqual = 1;
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_HOSTNAME, &bogus, PMIX_SIZE);
    CHECK("a mistyped hostname qualifier is refused", PMIX_ERR_BAD_PARAM == run_query(&q));
    PMIX_QUERY_DESTRUCT(&q);

    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, PMIX_QUERY_NAMESPACES);
    PMIX_INFO_CREATE(q.qualifiers, 1);
    q.nqual = 1;
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_NSPACE, &bogus, PMIX_SIZE);
    CHECK("a mistyped nspace qualifier is refused", PMIX_ERR_BAD_PARAM == run_query(&q));
    PMIX_QUERY_DESTRUCT(&q);

    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, PMIX_QUERY_NAMESPACES);
    PMIX_INFO_CREATE(q.qualifiers, 1);
    q.nqual = 1;
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_ALLOC_ID, &bogus, PMIX_SIZE);
    CHECK("a mistyped allocation id qualifier is refused", PMIX_ERR_BAD_PARAM == run_query(&q));
    PMIX_QUERY_DESTRUCT(&q);

    /* a numeric qualifier that is not a number is refused too - it used to
     * leave the id at its "not given" sentinel and be silently ignored */
    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, PMIX_QUERY_NAMESPACES);
    PMIX_INFO_CREATE(q.qualifiers, 1);
    q.nqual = 1;
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_NODEID, "not-a-number", PMIX_STRING);
    CHECK("a non-numeric nodeid qualifier is refused", PMIX_ERR_BAD_PARAM == run_query(&q));
    PMIX_QUERY_DESTRUCT(&q);

    /* an unknown namespace is a bad parameter and stays one: the status
     * decision at the end used to replace any error but NOT_SUPPORTED with
     * NOT_FOUND, because a failed arm leaves an empty result list behind */
    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, PMIX_QUERY_NAMESPACES);
    PMIX_INFO_CREATE(q.qualifiers, 1);
    q.nqual = 1;
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_NSPACE, "unit-test-query@nope", PMIX_STRING);
    CHECK("an unknown namespace is reported as such", PMIX_ERR_BAD_PARAM == run_query(&q));
    PMIX_QUERY_DESTRUCT(&q);

    /* the topology keys are defined as the local topology: another node's
     * is refused rather than answered with this one's */
    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, PMIX_HWLOC_XML_V2);
    PMIX_INFO_CREATE(q.qualifiers, 1);
    q.nqual = 1;
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_HOSTNAME, "unit-test-elsewhere", PMIX_STRING);
    CHECK("another node's topology is not supported", PMIX_ERR_NOT_SUPPORTED == run_query(&q));
    PMIX_QUERY_DESTRUCT(&q);

    /* ...and a key this DVM does not implement still says so */
    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, "prte.unit.test.no.such.key");
    CHECK("an unrecognized key is not supported", PMIX_ERR_NOT_SUPPORTED == run_query(&q));
    PMIX_QUERY_DESTRUCT(&q);

    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_query_qualifiers\n");
    }
    return failures;
}

/* prte_pmix_server_register_tool() builds the daemon's job object for a
 * connecting tool out of what that tool sent, which arrives unchecked off
 * the wire.  It registers nothing with PMIx, so all of it can be reached
 * here, given the daemon's own job and node. */
static int test_tool_registration(void)
{
    int failures = 0;
    prte_pmix_server_req_t *req;
    prte_job_t *jdata;
    prte_proc_t *proc;
    prte_proc_t *hdmn;
    prte_node_t *hnode;
    bool made_array = false;
    unsigned int saved_limit = prte_pmix_server_globals.tool_rank_limit;
    int rc;

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }
    /* the MCA default, which nothing registers here */
    prte_pmix_server_globals.tool_rank_limit = 1048576;

    /* A rank above INT_MAX but below the sentinels is not a subscript
     * either: pmix_pointer_array_set_item() takes an int, refused it, and
     * nobody looked, so the proc was never filed and the job never retired.
     * In a tool's own namespace the rank is also how far the array grows,
     * so it is held below prte_pmix_tool_rank_limit. */
    CHECK("a rank above INT_MAX is refused",
          PRTE_ERR_BAD_PARAM == prte_pmix_server_tool_may_join(NULL, NULL, (pmix_rank_t) INT_MAX + 1,
                                                                 prte_process_info.euid, 0));
    prte_pmix_server_globals.tool_rank_limit = 16;
    CHECK("a tool rank at the limit is refused",
          PRTE_ERR_BAD_PARAM == prte_pmix_server_tool_may_join(NULL, NULL, 16, prte_process_info.euid, 0));
    CHECK("...and one below it accepted",
          PRTE_SUCCESS == prte_pmix_server_tool_may_join(NULL, NULL, 15, prte_process_info.euid, 0));
    req = PMIX_NEW(prte_pmix_server_req_t);
    PMIX_LOAD_PROCID(&req->target, "unit-test-tool@9", (pmix_rank_t) INT_MAX - 1);
    rc = prte_pmix_server_register_tool(req);
    CHECK("a tool naming itself with a huge rank is refused", PRTE_ERR_BAD_PARAM == rc);
    CHECK("...before any job object is built",
          NULL == prte_get_job_data_object(req->target.nspace));
    PMIX_RELEASE(req);
    prte_pmix_server_globals.tool_rank_limit = 1048576;

    /* A tool chooses its own rank, and the sentinel ranks are not
     * subscripts: the proc object is filed in jdata->procs at the tool's
     * rank, so PMIX_RANK_UNDEF would ask the pointer array to grow to four
     * billion entries.  Refused before anything is built. */
    req = PMIX_NEW(prte_pmix_server_req_t);
    PMIX_LOAD_PROCID(&req->target, "unit-test-tool@1", PMIX_RANK_UNDEF);
    req->cmdline = strdup("a-tool --with args");
    rc = prte_pmix_server_register_tool(req);
    CHECK("a sentinel rank is refused", PRTE_ERR_BAD_PARAM == rc);
    CHECK("...and no job object was left behind",
          NULL == prte_get_job_data_object(req->target.nspace));
    PMIX_RELEASE(req);

    /* A tool that sent PMIX_NSPACE carrying no string leaves an empty
     * namespace here, which PRRTE will not file.  That return used to be
     * ignored, so the job object was neither in the array nor released and
     * the namespace registered was one no lookup could reach. */
    req = PMIX_NEW(prte_pmix_server_req_t);
    PMIX_LOAD_NSPACE(req->target.nspace, NULL);
    req->target.rank = 0;
    rc = prte_pmix_server_register_tool(req);
    CHECK("an empty namespace is refused", PRTE_SUCCESS != rc);
    PMIX_RELEASE(req);

    /* A tool namespace we already hold is answered at once */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-tool@2");
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
    if (PRTE_SUCCESS != prte_set_job_data_object(jdata)) {
        fprintf(stderr, "FAIL [test_tool_registration]: could not register a job\n");
        PMIX_RELEASE(jdata);
        if (made_array) {
            PMIX_RELEASE(prte_job_data);
            prte_job_data = NULL;
        }
        return failures + 1;
    }
    req = PMIX_NEW(prte_pmix_server_req_t);
    PMIX_LOAD_PROCID(&req->target, "unit-test-tool@2", 0);
    req->uid = prte_process_info.euid;
    rc = prte_pmix_server_register_tool(req);
    CHECK("a namespace already known is accepted without rebuilding it",
          PRTE_SUCCESS == rc);
    CHECK("...and the job object we had is the one still there",
          jdata == prte_get_job_data_object(req->target.nspace));
    PMIX_RELEASE(req);

    /* ...but only from a user permitted on the job that holds it: a tool
     * taking a namespace is taken for that job by whatever later asks by
     * namespace. A tool the PMIx server named no user for, and one of a
     * user the job does not admit, are told the name exists */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);
    req = PMIX_NEW(prte_pmix_server_req_t);
    PMIX_LOAD_PROCID(&req->target, "unit-test-tool@2", 0);
    CHECK("a tool naming no user may not join a namespace we hold",
          PRTE_EXISTS == prte_pmix_server_register_tool(req));
    req->uid = (uid_t) 4343;
    CHECK("a tool of a user the job does not admit may not join it",
          PRTE_EXISTS == prte_pmix_server_register_tool(req));
    CHECK("...and the relay on the master asks the same question",
          PRTE_EXISTS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0, (uid_t) 4343, 0));
    jdata->uid = (uid_t) 4343;
    CHECK("a tool of the job's own user may join it",
          PRTE_SUCCESS == prte_pmix_server_register_tool(req));
    jdata->uid = PRTE_INVALID_UID;
    PMIX_RELEASE(req);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);

    /* An application job: a tool may take a rank the job has, as one started
     * from a job script does, but may not add one - the rank would never
     * retire and the job could never complete.  The relay on the master asks
     * the same question, through prte_pmix_server_tool_may_join(). */
    PRTE_FLAG_UNSET(jdata, PRTE_JOB_FLAG_TOOL);
    proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, 0);
    CHECK("the tools that joined it were recorded, once",
          NULL != proc && 1 == jdata->num_procs);
    if (NULL != proc) {
        /* an application job without that rank */
        pmix_pointer_array_set_item(jdata->procs, 0, NULL);
        PMIX_RELEASE(proc);
        jdata->num_procs = 0;
    }
    req = PMIX_NEW(prte_pmix_server_req_t);
    PMIX_LOAD_PROCID(&req->target, "unit-test-tool@2", 0);
    req->uid = prte_process_info.euid;
    CHECK("a tool may not add a rank to an application job",
          PRTE_EXISTS == prte_pmix_server_register_tool(req));
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, "unit-test-tool@2", 0);
    pmix_pointer_array_set_item(jdata->procs, 0, proc);
    /* ...but may take the rank of the job script that started it: one hosted
     * by the daemon it connected to, as the user that process runs as */
    CHECK("...nor take one that is not on a node yet",
          PRTE_EXISTS == prte_pmix_server_register_tool(req));
    hnode = PMIX_NEW(prte_node_t);
    hdmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&hdmn->name, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    hnode->daemon = hdmn;
    proc->node = hnode;
    CHECK("...but may take one it already has",
          PRTE_SUCCESS == prte_pmix_server_register_tool(req));
    CHECK("...which does not add to the job", 0 == jdata->num_procs);
    CHECK("...only through the daemon that hosts it",
          PRTE_EXISTS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0,
                                                        prte_process_info.euid,
                                                        PRTE_PROC_MY_NAME->rank + 1));
    {
        uid_t saveuid = prte_process_info.euid;

        /* a DVM run by root starts the job as its owner, and only that user's
         * tool can be the script's: not root's */
        jdata->uid = (uid_t) 4343;
        jdata->gid = (gid_t) 4343;
        prte_process_info.euid = 0;
        CHECK("the owner's tool may take a rank of a job run as its owner",
              PRTE_SUCCESS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0,
                                                             (uid_t) 4343,
                                                             PRTE_PROC_MY_NAME->rank));
        CHECK("...but not one of root, whose DVM it is",
              PRTE_EXISTS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0, 0,
                                                            PRTE_PROC_MY_NAME->rank));
        /* root's job on another user's DVM runs as that user, and so does
         * whatever its script starts */
        jdata->uid = 0;
        prte_process_info.euid = (uid_t) 4343;
        CHECK("a tool of the user root's job runs as may take its rank",
              PRTE_SUCCESS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0,
                                                             (uid_t) 4343,
                                                             PRTE_PROC_MY_NAME->rank));
        CHECK("...but not one of root",
              PRTE_EXISTS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0, 0,
                                                            PRTE_PROC_MY_NAME->rank));
        prte_process_info.euid = saveuid;
        jdata->uid = PRTE_INVALID_UID;
        jdata->gid = PRTE_INVALID_GID;
    }
    req->target.rank = PMIX_RANK_UNDEF;
    CHECK("...and a sentinel rank is refused for a known namespace too",
          PRTE_ERR_BAD_PARAM == prte_pmix_server_register_tool(req));
    CHECK("the may-join check refuses the same sentinel on the relay's behalf",
          PRTE_ERR_BAD_PARAM == prte_pmix_server_tool_may_join(NULL, NULL, PMIX_RANK_WILDCARD,
                                                                 prte_process_info.euid, 0));
    PMIX_RELEASE(req);
    proc->node = NULL;
    hnode->daemon = NULL;
    PMIX_RELEASE(hdmn);
    PMIX_RELEASE(hnode);

    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);

    /* A new tool, sent with no command line - PMIx sends PMIX_CMD_LINE only
     * when it could read its own argv.  Its job is built at the rank it
     * chose, on the node our own daemon proc is on, with no argv */
    {
        pmix_proc_t saved = *PRTE_PROC_MY_NAME;
        prte_job_t *dmns = PMIX_NEW(prte_job_t);
        prte_proc_t *dproc = PMIX_NEW(prte_proc_t);
        prte_node_t *node = PMIX_NEW(prte_node_t);
        prte_app_context_t *app;

        PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "unit-test-tool-dvm", 0);
        PMIX_LOAD_NSPACE(dmns->nspace, PRTE_PROC_MY_NAME->nspace);
        PMIX_LOAD_PROCID(&dproc->name, PRTE_PROC_MY_NAME->nspace, 0);
        dproc->node = node;
        pmix_pointer_array_set_item(dmns->procs, 0, dproc);
        if (PRTE_SUCCESS != prte_set_job_data_object(dmns)) {
            fprintf(stderr, "FAIL [test_tool_registration]: could not file the daemons\n");
            failures++;
        } else {
            req = PMIX_NEW(prte_pmix_server_req_t);
            PMIX_LOAD_PROCID(&req->target, "unit-test-tool@3", 2);
            CHECK("a new tool with no command line is recorded",
                  PRTE_SUCCESS == prte_pmix_server_register_tool(req));
            jdata = prte_get_job_data_object(req->target.nspace);
            CHECK("...as a tool job", NULL != jdata && PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL));
            if (NULL != jdata) {
                proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, 2);
                app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, 0);
                CHECK("...with its proc at the rank it chose, on our node",
                      NULL != proc && 2 == proc->name.rank && node == proc->node);
                CHECK("...and an app with no argv",
                      NULL != app && NULL == app->argv && NULL == app->app);

                /* A second tool of the same name, under a rank of its own.
                 * The job ends when as many have departed as it counts, so
                 * one it does not count is one it does not wait for */
                PMIX_LOAD_PROCID(&req->target, "unit-test-tool@3", 1);
                req->uid = prte_process_info.euid;
                req->pid = 4321;
                CHECK("a second tool may join under its own rank",
                      PRTE_SUCCESS == prte_pmix_server_register_tool(req));
                proc = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, 1);
                CHECK("...and is recorded with its pid and node",
                      NULL != proc && 1 == proc->name.rank && 4321 == proc->pid &&
                      node == proc->node && PRTE_PROC_STATE_RUNNING == proc->state);
                CHECK("...and counted by the job and its app",
                      2 == jdata->num_procs && NULL != app && 2 == app->num_procs &&
                      1 == app->first_rank);
                CHECK("the same rank again is not counted twice",
                      PRTE_SUCCESS == prte_pmix_server_register_tool(req) &&
                      2 == jdata->num_procs);
                if (NULL != proc && NULL != app) {
                    /* it departs, as prte_state_base_track_procs() counts
                     * it, and comes back while the first is still here */
                    PRTE_FLAG_SET(proc, PRTE_PROC_FLAG_RECORDED);
                    proc->state = PRTE_PROC_STATE_TERMINATED;
                    jdata->num_terminated = 1;
                    app->num_terminated = 1;
                    req->pid = 4322;
                    CHECK("one that left may come back",
                          PRTE_SUCCESS == prte_pmix_server_register_tool(req));
                    CHECK("...and is counted as present",
                          2 == jdata->num_procs && 0 == jdata->num_terminated &&
                          0 == app->num_terminated && 4322 == proc->pid &&
                          PRTE_PROC_STATE_RUNNING == proc->state &&
                          !PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_RECORDED));
                    /* once all have gone the job is ending */
                    PRTE_FLAG_SET(proc, PRTE_PROC_FLAG_RECORDED);
                    jdata->num_terminated = 2;
                    app->num_terminated = 2;
                    CHECK("a job that is ending keeps its counts",
                          PRTE_SUCCESS == prte_pmix_server_register_tool(req) &&
                          2 == jdata->num_terminated && 2 == jdata->num_procs);
                }
                pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
                PMIX_RELEASE(jdata);
            }
            PMIX_RELEASE(req);
            pmix_pointer_array_set_item(prte_job_data, dmns->index, NULL);
        }
        PMIX_RELEASE(dmns);
        PMIX_RELEASE(node);
        *PRTE_PROC_MY_NAME = saved;
    }

    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }
    prte_pmix_server_globals.tool_rank_limit = saved_limit;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_tool_registration\n");
    }
    return failures;
}

static bool client_answered;
static pmix_status_t client_status;
static int client_registered;

/* stands in for the state machine, which is not running here */
static void client_state(pmix_proc_t *proc, prte_proc_state_t state)
{
    PRTE_HIDE_UNUSED_PARAMS(proc);
    if (PRTE_PROC_STATE_REGISTERED == state) {
        client_registered++;
    }
}

static void client_answer(pmix_status_t status, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(cbdata);
    client_status = status;
    client_answered = true;
}

/* Announce the client proc, connected from pid, as the PMIx server does, and
 * return what it is told */
static pmix_status_t connect_client(const pmix_proc_t *proc, void *object, pid_t pid)
{
    pmix_info_t info[3];
    uint32_t uid = (uint32_t) prte_process_info.euid;
    uint32_t gid = (uint32_t) prte_process_info.egid;
    pmix_status_t rc;
    int spins;

    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &gid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_PID, &pid, PMIX_PID);
    client_answered = false;
    rc = pmix_server_client_connected2_fn(proc, object, info, 3, client_answer, NULL);
    for (spins = 0; PMIX_SUCCESS == rc && !client_answered && spins < 1000; spins++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
    }
    return (PMIX_SUCCESS != rc) ? rc : (client_answered ? client_status : PMIX_ERR_TIMEOUT);
}

static void tool_answer(pmix_status_t status, pmix_proc_t *proc, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(proc, cbdata);
    client_status = status;
    client_answered = true;
}

/* ...and the tool proc the same way. A pid of 0 is one PMIx could not give */
static pmix_status_t connect_tool(const pmix_proc_t *proc, pid_t pid)
{
    pmix_info_t info[5];
    uint32_t uid = (uint32_t) prte_process_info.euid;
    uint32_t gid = (uint32_t) prte_process_info.egid;
    int spins;

    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &gid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_NSPACE, proc->nspace, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_RANK, &proc->rank, PMIX_PROC_RANK);
    PMIX_INFO_LOAD(&info[4], PMIX_PROC_PID, &pid, PMIX_PID);
    client_answered = false;
    pmix_tool_connected_fn(info, (0 == pid) ? 4 : 5, tool_answer, NULL);
    for (spins = 0; !client_answered && spins < 1000; spins++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
    }
    PMIX_INFO_DESTRUCT(&info[2]);
    return client_answered ? client_status : PMIX_ERR_TIMEOUT;
}

/* A client or tool on a rank comes from the process started for that rank:
 * the process itself, or a descendant of it, as when a script runs it. A
 * singleton started itself, so its connection is the only thing that says
 * what its pid is, and is where it is recorded. And the first of a job's
 * processes to connect makes it a job of clients or of tools for good. */
static int test_client_pid(void)
{
    int failures = 0;
    bool made_array = false;
    char *saved_singleton = prte_pmix_server_globals.singleton;
    prte_state_base_module_t saved_state = prte_state;
    prte_job_t *jdata;
    prte_proc_t *proc, *hdmn;
    prte_node_t *hnode;
    pmix_list_t saved_users = prte_pmix_server_globals.users;
    prte_proc_type_t saved_type = prte_process_info.proc_type;
    pid_t parent = getppid(), self = getpid();
    int n;

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-client-pid");
    if (PRTE_SUCCESS != prte_set_job_data_object(jdata)) {
        fprintf(stderr, "FAIL [test_client_pid]: could not file the job\n");
        PMIX_RELEASE(jdata);
        if (made_array) {
            PMIX_RELEASE(prte_job_data);
            prte_job_data = NULL;
        }
        return 1;
    }
    proc = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&proc->name, jdata->nspace, 0);
    pmix_pointer_array_set_item(jdata->procs, 0, proc);

    prte_pmix_server_globals.singleton = "unit-test-client-pid.0";
    for (n = 0; n < 2; n++) {
        proc->pid = 0;
        CHECK("client-pid/singleton-accepted",
              PMIX_SUCCESS == connect_client(&proc->name, NULL, 4321 + n));
        CHECK("client-pid/singleton-recorded", 4321 + n == proc->pid);
    }

    /* one we started, passed back as the object it was registered with. A
     * refused one is not marked as registered: that would hold it to
     * finalizing, and count it toward the job's having registered */
    prte_state.activate_proc_state = client_state;
    client_registered = 0;
    prte_pmix_server_globals.singleton = NULL;
    proc->pid = self;
    CHECK("client-pid/another-refused",
          PMIX_ERR_NOT_SUPPORTED == connect_client(&proc->name, proc, parent));
    CHECK("client-pid/not-registered",
          0 == client_registered && !PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_REG));
    CHECK("client-pid/same-accepted", PMIX_SUCCESS == connect_client(&proc->name, proc, self));
    CHECK("client-pid/registered",
          1 == client_registered && PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_REG));
    proc->pid = parent;
    CHECK("client-pid/child-accepted", PMIX_SUCCESS == connect_client(&proc->name, proc, self));
    CHECK("client-pid/ours-kept", parent == proc->pid);
    /* that was a second connection, as from a proc that finalized and then
     * initialized again */
    CHECK("client-pid/registered-once", 1 == client_registered);

    /* the job is now one of clients */
    CHECK("conn-type/client", PRTE_CONN_CLIENT == jdata->conn_type &&
                                  PRTE_CONN_CLIENT == proc->conn_type);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    hnode = PMIX_NEW(prte_node_t);
    hdmn = PMIX_NEW(prte_proc_t);
    PMIX_XFER_PROCID(&hdmn->name, PRTE_PROC_MY_NAME);
    hnode->daemon = hdmn;
    proc->node = hnode;
    CHECK("conn-type/tool-refused", PMIX_ERR_EXISTS == connect_tool(&proc->name, self));
    CHECK("conn-type/tool-refused-by-master",
          PRTE_EXISTS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0,
                                                        prte_process_info.euid,
                                                        PRTE_PROC_MY_NAME->rank));

    /* ...and here one of tools */
    jdata->conn_type = PRTE_CONN_NONE;
    proc->conn_type = PRTE_CONN_NONE;
    proc->pid = self;
    CHECK("tool-pid/another-refused", PMIX_ERR_EXISTS == connect_tool(&proc->name, parent));
    CHECK("tool-pid/refused-sets-no-type", PRTE_CONN_NONE == jdata->conn_type);
    CHECK("tool-pid/same-accepted", PMIX_SUCCESS == connect_tool(&proc->name, self));
    proc->pid = parent;
    CHECK("tool-pid/child-accepted", PMIX_SUCCESS == connect_tool(&proc->name, self));
    CHECK("tool-pid/unknown-accepted", PMIX_SUCCESS == connect_tool(&proc->name, 0));
    CHECK("conn-type/tool", PRTE_CONN_TOOL == jdata->conn_type &&
                                PRTE_CONN_TOOL == proc->conn_type);
    client_registered = 0;
    CHECK("conn-type/client-refused",
          PMIX_ERR_NOT_SUPPORTED == connect_client(&proc->name, proc, self));
    CHECK("conn-type/client-not-registered", 0 == client_registered);
    proc->node = NULL;
    hnode->daemon = NULL;
    PMIX_RELEASE(hdmn);
    PMIX_RELEASE(hnode);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);
    prte_pmix_server_globals.users = saved_users;
    prte_process_info.proc_type = saved_type;

    prte_state = saved_state;
    prte_pmix_server_globals.singleton = saved_singleton;
    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED test_client_pid\n");
    }
    return failures;
}

/* give a job a proc at every rank below n it does not have yet */
static void add_procs(prte_job_t *jdata, int n)
{
    prte_proc_t *pptr;
    int r;

    for (r = 0; r < n; r++) {
        if (NULL != pmix_pointer_array_get_item(jdata->procs, r)) {
            continue;
        }
        pptr = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&pptr->name, jdata->nspace, r);
        pmix_pointer_array_set_item(jdata->procs, r, pptr);
    }
    jdata->num_procs = n;
}

static int test_connections(void)
{
    int failures = 0;
    pmix_proc_t members[2], other[2], trio[3], proc, listed[4];
    prte_proc_t pdata, *pptr;
    prte_job_t *jdata, *third;
    prte_pmix_server_connection_t *cptr;
    bool made_array = false;

    /* the registry lives in the server globals, which a full
     * pmix_server_init() would have constructed - and it declines to record
     * anything until that has happened, which is what keeps every other test
     * in this binary out of it */
    prte_pmix_server_connection_init();
    prte_pmix_server_globals.initialized = true;
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }

    PMIX_LOAD_PROCID(&members[0], "unit-test-conn@1", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&members[1], "unit-test-conn@2", PMIX_RANK_WILDCARD);

    prte_pmix_server_connection_record(members, 2);
    CHECK("a connect is recorded",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* the PMIx definition says the order of the participants carries no
     * meaning, so the same set given the other way round is the same set */
    other[0] = members[1];
    other[1] = members[0];
    prte_pmix_server_connection_record(other, 2);
    CHECK("the same set in another order is the same connection",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));
    /* ...made a second time, though, and each disconnect ends one of them:
     * two connect/accept pairs between the same jobs are two
     * intercommunicators, and disconnecting one leaves the other connected */
    prte_pmix_server_connection_drop(members, 2);
    CHECK("one disconnect ends one of two connects",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));
    prte_pmix_server_connection_record(members, 2);

    /* a wildcard member stands for every proc of that namespace - which is
     * how a connect between two jobs is nearly always expressed, so getting
     * this wrong means never notifying anybody */
    PMIX_LOAD_PROCID(&proc, "unit-test-conn@1", 3);
    CHECK("a wildcard member covers a rank of that job",
          prte_pmix_server_is_connected(&proc));
    PMIX_LOAD_PROCID(&proc, "unit-test-conn@9", 0);
    CHECK("and covers nothing outside it", !prte_pmix_server_is_connected(&proc));

    /* Matching a set is literal.  PMIx will not pair a connect expressed with
     * wildcards with one that named the ranks, so a disconnect naming a set
     * we never recorded must leave the record we do hold alone rather than
     * drop it in somebody else's name. */
    PMIX_LOAD_PROCID(&other[0], "unit-test-conn@1", 0);
    PMIX_LOAD_PROCID(&other[1], "unit-test-conn@2", 0);
    prte_pmix_server_connection_drop(other, 2);
    CHECK("a different set does not drop this one",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* a job of a two-job assemblage ends while the other runs on: the
     * connection between them is over, and the survivor is not connected to
     * itself - kept, the record would broadcast each of its procs' exits to
     * the rest of its own job */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-conn@2");
    CHECK("the surviving job registers", PRTE_SUCCESS == prte_set_job_data_object(jdata));
    prte_pmix_server_connection_purge(members[0].nspace);
    CHECK("a connection between two jobs ends with one of them",
          0 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* with three, the two that remain are still connected to each other and
     * still owed an event apiece */
    PMIX_LOAD_PROCID(&trio[0], "unit-test-conn@1", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&trio[1], "unit-test-conn@2", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&trio[2], "unit-test-conn@3", PMIX_RANK_WILDCARD);
    third = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(third->nspace, "unit-test-conn@3");
    CHECK("the third job registers", PRTE_SUCCESS == prte_set_job_data_object(third));
    prte_pmix_server_connection_record(trio, 3);
    prte_pmix_server_connection_purge(trio[0].nspace);
    CHECK("a connection outlives one member's job while two remain",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));
    pmix_pointer_array_set_item(prte_job_data, third->index, NULL);
    PMIX_RELEASE(third);
    prte_pmix_server_connection_purge(trio[2].nspace);
    CHECK("and ends when only one does",
          0 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* a connection within one job never had another job in it: it lasts
     * while that job does, and the end of an unrelated job leaves it alone */
    PMIX_LOAD_PROCID(&other[0], "unit-test-conn@2", 0);
    PMIX_LOAD_PROCID(&other[1], "unit-test-conn@2", 1);
    prte_pmix_server_connection_record(other, 2);
    PMIX_LOAD_PROCID(&proc, "unit-test-conn@9", 0);
    prte_pmix_server_connection_purge(proc.nspace);
    CHECK("a connection within one job outlives another job's end",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* ...and once nothing named in it is left, it has nobody to serve */
    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);
    prte_pmix_server_connection_purge(members[1].nspace);
    CHECK("and is forgotten when nothing named in it is left",
          0 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* the second disconnect of a twice-made connection ends it */
    prte_pmix_server_connection_record(members, 2);
    prte_pmix_server_connection_record(members, 2);
    prte_pmix_server_connection_drop(members, 2);
    prte_pmix_server_connection_drop(members, 2);
    CHECK("two disconnects end two connects",
          0 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* a disconnect of the set that was recorded does drop it */
    prte_pmix_server_connection_record(members, 2);
    prte_pmix_server_connection_drop(members, 2);
    CHECK("a disconnect drops the connection",
          0 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /*
     * Dissolving is deliberately more generous than recording: a request
     * that names every member of an assemblage dissolves it, whether or not
     * it names them the same way.  The case that needs it is the one the
     * runtime creates itself - a spawn connects the child to the parent
     * PROCESS, while an application that wants out disconnects the two JOBS,
     * which is the shape MPI_Comm_disconnect has.  Under an exact-set rule
     * that request matches nothing and the implicit assemblage can never be
     * left, so a child's later failure would take a parent with it that had
     * said in as many words that it was done.
     */
    PMIX_LOAD_PROCID(&other[0], "unit-test-conn@1", 0);
    other[1] = members[1];
    prte_pmix_server_connection_record(other, 2);
    prte_pmix_server_connection_drop(members, 2);
    CHECK("a disconnect of the jobs dissolves a connection to one rank of one",
          0 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* ...and the generosity only goes that way: naming one rank does not
     * dissolve an assemblage that named the whole job */
    prte_pmix_server_connection_record(members, 2);
    prte_pmix_server_connection_drop(other, 2);
    CHECK("a disconnect of one rank leaves a whole-job connection alone",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));
    prte_pmix_server_connection_drop(members, 2);

    /* A connect that lists every rank of a job keeps its members as named,
     * and is addressed as the job: a departure reads one entry per job, not
     * one per rank.  Matching still reads the members as named, so the same
     * jobs connected by wildcard are a second assemblage, and a disconnect
     * listing the same ranks dissolves only the first. */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-conn@3");
    add_procs(jdata, 3);
    CHECK("the listed job registers", PRTE_SUCCESS == prte_set_job_data_object(jdata));
    PMIX_LOAD_PROCID(&listed[0], "unit-test-conn@3", 2);
    PMIX_LOAD_PROCID(&listed[1], "unit-test-conn@3", 0);
    PMIX_LOAD_PROCID(&listed[2], "unit-test-conn@3", 1);
    listed[3] = members[1];
    prte_pmix_server_connection_record(listed, 4);
    cptr = (prte_pmix_server_connection_t *)
        pmix_list_get_first(&prte_pmix_server_globals.connections);
    CHECK("a wholly listed job keeps its members as named",
          NULL != cptr && 4 == cptr->nmembers);
    CHECK("...and is addressed as the job",
          NULL != cptr && 2 == cptr->ncollapsed &&
          PMIX_RANK_WILDCARD == cptr->collapsed[0].rank &&
          PMIX_CHECK_NSPACE_STRICT(cptr->collapsed[0].nspace, "unit-test-conn@3"));
    PMIX_LOAD_PROCID(&proc, "unit-test-conn@3", 1);
    CHECK("...which still covers each of its ranks", prte_pmix_server_is_connected(&proc));
    PMIX_LOAD_PROCID(&other[0], "unit-test-conn@3", PMIX_RANK_WILDCARD);
    other[1] = members[1];
    prte_pmix_server_connection_record(other, 2);
    CHECK("the same jobs connected by wildcard are another assemblage",
          2 == pmix_list_get_size(&prte_pmix_server_globals.connections));
    prte_pmix_server_connection_drop(listed, 4);
    CHECK("a disconnect listing the ranks dissolves only the listed one",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));
    prte_pmix_server_connection_drop(other, 2);

    /* ...and a job not wholly listed is addressed as listed */
    prte_pmix_server_connection_record(&listed[1], 3);
    cptr = (prte_pmix_server_connection_t *)
        pmix_list_get_first(&prte_pmix_server_globals.connections);
    CHECK("a job not wholly listed is addressed rank by rank",
          NULL != cptr && 3 == cptr->ncollapsed);
    prte_pmix_server_connection_drop(&listed[1], 3);

    /* A proc that has terminated never comes back, so the survivors of a job
     * some procs have left are the whole job: a list naming them all is
     * addressed as the job, and a listed proc that has gone does not count
     * towards naming them all. */
    add_procs(jdata, 4);
    pptr = (prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, 3);
    pptr->state = PRTE_PROC_STATE_TERMINATED;
    PRTE_FLAG_SET(pptr, PRTE_PROC_FLAG_RECORDED);
    prte_pmix_server_connection_record(listed, 4);
    cptr = (prte_pmix_server_connection_t *)
        pmix_list_get_first(&prte_pmix_server_globals.connections);
    CHECK("a job's survivors listed in full are addressed as the job",
          NULL != cptr && 2 == cptr->ncollapsed);
    prte_pmix_server_connection_drop(listed, 4);
    PMIX_LOAD_PROCID(&other[0], "unit-test-conn@3", 3);
    other[1] = listed[1];
    prte_pmix_server_connection_record(other, 2);
    cptr = (prte_pmix_server_connection_t *)
        pmix_list_get_first(&prte_pmix_server_globals.connections);
    CHECK("...but naming a proc that has gone does not name the survivors",
          NULL != cptr && 2 == cptr->ncollapsed &&
          PMIX_RANK_WILDCARD != cptr->collapsed[0].rank &&
          PMIX_RANK_WILDCARD != cptr->collapsed[1].rank);
    prte_pmix_server_connection_drop(other, 2);

    /* A proc that has failed but whose termination is not yet recorded has
     * not left: its departure is still to be reported, and a wildcard would
     * cover it. */
    ((prte_proc_t *) pmix_pointer_array_get_item(jdata->procs, 2))->state =
        PRTE_PROC_STATE_ABORTED_BY_SIG;
    prte_pmix_server_connection_record(&listed[1], 3);
    cptr = (prte_pmix_server_connection_t *)
        pmix_list_get_first(&prte_pmix_server_globals.connections);
    CHECK("...nor does leaving out a proc that is still on its way out",
          NULL != cptr && 3 == cptr->ncollapsed);
    prte_pmix_server_connection_drop(&listed[1], 3);
    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);

    /* A tool's namespace gains a rank whenever another of its processes
     * attaches, so it is addressed as listed even when the list names every
     * rank it has today: its wildcard would also reach the ranks that attach
     * later. */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-conn@3");
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
    add_procs(jdata, 3);
    CHECK("the tool job registers", PRTE_SUCCESS == prte_set_job_data_object(jdata));
    prte_pmix_server_connection_record(listed, 4);
    cptr = (prte_pmix_server_connection_t *)
        pmix_list_get_first(&prte_pmix_server_globals.connections);
    CHECK("a tool job is addressed rank by rank",
          NULL != cptr && 4 == cptr->ncollapsed);
    add_procs(jdata, 4);
    PMIX_LOAD_PROCID(&proc, "unit-test-conn@3", 3);
    CHECK("...so a rank it gains later is not covered",
          !prte_pmix_server_is_connected(&proc));
    prte_pmix_server_connection_drop(listed, 4);
    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);

    /* ...and so is the daemons' namespace, which a grow adds to */
    {
        pmix_proc_t saved = *PRTE_PROC_MY_NAME;

        PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "unit-test-conn@3", 0);
        jdata = PMIX_NEW(prte_job_t);
        PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-conn@3");
        add_procs(jdata, 3);
        CHECK("the daemon job registers", PRTE_SUCCESS == prte_set_job_data_object(jdata));
        prte_pmix_server_connection_record(listed, 4);
        cptr = (prte_pmix_server_connection_t *)
            pmix_list_get_first(&prte_pmix_server_globals.connections);
        CHECK("the daemon job is addressed rank by rank",
              NULL != cptr && 4 == cptr->ncollapsed);
        prte_pmix_server_connection_drop(listed, 4);
        pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
        PMIX_RELEASE(jdata);
        *PRTE_PROC_MY_NAME = saved;
    }

    /* a proc that belongs to nothing is not connected, and reporting its
     * termination is a no-op rather than a walk off the end of an empty list */
    PMIX_CONSTRUCT(&pdata, prte_proc_t);
    PMIX_LOAD_PROCID(&pdata.name, "unit-test-conn@1", 0);
    pdata.exit_code = 0;
    CHECK("an unconnected proc is not connected", !prte_pmix_server_is_connected(&pdata.name));
    prte_pmix_server_connection_terminated(&pdata);
    PMIX_DESTRUCT(&pdata);

    prte_pmix_server_globals.initialized = false;
    prte_pmix_server_connection_finalize();
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_connections\n");
    }
    return failures;
}

/*
 * Fate sharing is transitive.
 *
 * A spawn connects the child to the parent PROCESS, so a parent that spawns
 * two children sits in two assemblages that do not name each other.  When one
 * child fails, terminating the parent is only the first step: the parent is
 * now gone too, so the assemblage it shares with its OTHER child has lost a
 * member as well, and that child - which by then has nothing left to talk to -
 * has to come down with it.  Stopping after one step leaves it running, and
 * the DVM never exits because it is still waiting on a job that is alive.
 */
static char **fate_killed = NULL;

static int fate_terminate_procs(pmix_pointer_array_t *procs)
{
    prte_proc_t *pobj;
    int i;

    for (i = 0; i < procs->size; i++) {
        pobj = (prte_proc_t *) pmix_pointer_array_get_item(procs, i);
        if (NULL != pobj) {
            PMIx_Argv_append_nosize(&fate_killed, pobj->name.nspace);
        }
    }
    return PRTE_SUCCESS;
}

static bool fate_was_killed(const char *nspace)
{
    int i;

    for (i = 0; NULL != fate_killed && NULL != fate_killed[i]; i++) {
        if (0 == strcmp(fate_killed[i], nspace)) {
            return true;
        }
    }
    return false;
}

static prte_job_t *fate_job(const char *nspace)
{
    prte_job_t *jdata;

    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, nspace);
    if (PRTE_SUCCESS != prte_set_job_data_object(jdata)) {
        PMIX_RELEASE(jdata);
        return NULL;
    }
    return jdata;
}

static int test_connection_fate_sharing(void)
{
    int failures = 0;
    pmix_proc_t members[2];
    prte_job_t *parent, *victim, *middle, *grandchild;
    prte_pmix_server_connection_t *cptr;
    prte_plm_base_module_t saved_plm;
    bool made_array = false;
    int nterminating = 0;

    prte_pmix_server_connection_init();
    prte_pmix_server_globals.initialized = true;
    prte_pmix_server_globals.terminate_connected = true;
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }

    /* the kills are what this is about, so catch them rather than sending
     * them - the real module would put them on the wire */
    saved_plm = prte_plm;
    memset(&prte_plm, 0, sizeof(prte_plm));
    prte_plm.terminate_procs = fate_terminate_procs;

    parent = fate_job("unit-test-fate@1");
    victim = fate_job("unit-test-fate@2");
    middle = fate_job("unit-test-fate@3");
    grandchild = fate_job("unit-test-fate@4");
    CHECK("the fate-sharing jobs register",
          NULL != parent && NULL != victim && NULL != middle && NULL != grandchild);
    if (NULL == parent || NULL == victim || NULL == middle || NULL == grandchild) {
        goto cleanup;
    }

    /* parent rank 0 spawned the victim, parent rank 1 spawned the middle
     * job, and the middle job spawned a child of its own.  No two of these
     * three assemblages name each other's far end. */
    PMIX_LOAD_PROCID(&members[0], parent->nspace, 0);
    PMIX_LOAD_PROCID(&members[1], victim->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);

    PMIX_LOAD_PROCID(&members[0], parent->nspace, 1);
    PMIX_LOAD_PROCID(&members[1], middle->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);

    PMIX_LOAD_PROCID(&members[0], middle->nspace, 0);
    PMIX_LOAD_PROCID(&members[1], grandchild->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);

    CHECK("three assemblages recorded",
          3 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    prte_pmix_server_connection_job_failed(victim->nspace);

    CHECK("the parent of the failed job is terminated",
          fate_was_killed(parent->nspace));
    CHECK("so is the parent's other child",
          fate_was_killed(middle->nspace));
    CHECK("and so is that child's own child",
          fate_was_killed(grandchild->nspace));
    CHECK("the job that failed is not killed again",
          !fate_was_killed(victim->nspace));

    PMIX_LIST_FOREACH(cptr, &prte_pmix_server_globals.connections,
                      prte_pmix_server_connection_t) {
        if (cptr->terminating) {
            nterminating++;
        }
    }
    CHECK("every assemblage in the closure is marked terminating",
          3 == nterminating);

cleanup:
    prte_plm = saved_plm;
    PMIx_Argv_free(fate_killed);
    fate_killed = NULL;
    if (NULL != parent) {
        pmix_pointer_array_set_item(prte_job_data, parent->index, NULL);
        PMIX_RELEASE(parent);
    }
    if (NULL != victim) {
        pmix_pointer_array_set_item(prte_job_data, victim->index, NULL);
        PMIX_RELEASE(victim);
    }
    if (NULL != middle) {
        pmix_pointer_array_set_item(prte_job_data, middle->index, NULL);
        PMIX_RELEASE(middle);
    }
    if (NULL != grandchild) {
        pmix_pointer_array_set_item(prte_job_data, grandchild->index, NULL);
        PMIX_RELEASE(grandchild);
    }
    prte_pmix_server_globals.initialized = false;
    prte_pmix_server_connection_finalize();
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_connection_fate_sharing\n");
    }
    return failures;
}

/*
 * A departure is announced to its assemblage as one event per set - one job,
 * one audience - rather than one per proc.
 *
 * The events are read off the wire the way pmix_server_notify() reads them on
 * every daemon, through the registry's xcast pointer, so what is counted here
 * is what would have been broadcast.
 */
typedef struct {
    pmix_status_t status;
    pmix_proc_t source;
    pmix_proc_t affected[8];
    size_t naffected;
    size_t ntargets;
    bool have_exit;
    int exit_code;
    int nkilled; /* kills already ordered when it was sent */
} dep_event_t;

static dep_event_t dep_events[16];
static int dep_nevents = 0;

static int dep_xcast(prte_rml_tag_t tag, pmix_data_buffer_t *msg)
{
    pmix_data_buffer_t copy;
    dep_event_t *ev;
    pmix_rank_t vpid;
    pmix_data_range_t range;
    pmix_info_t *info = NULL;
    pmix_data_array_t *darray;
    size_t ninfo = 0, n, m;
    int32_t cnt;
    pmix_status_t rc;
    PRTE_HIDE_UNUSED_PARAMS(tag);

    if (16 <= dep_nevents) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    ev = &dep_events[dep_nevents++];
    memset(ev, 0, sizeof(*ev));
    ev->nkilled = PMIx_Argv_count(fate_killed);

    /* the caller destructs its buffer, so read a copy */
    PMIX_DATA_BUFFER_CONSTRUCT(&copy);
    rc = PMIx_Data_copy_payload(&copy, msg);
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &copy, &vpid, &cnt, PMIX_PROC_RANK);
    }
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &copy, &ev->status, &cnt, PMIX_STATUS);
    }
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &copy, &ev->source, &cnt, PMIX_PROC);
    }
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &copy, &range, &cnt, PMIX_DATA_RANGE);
    }
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &copy, &ninfo, &cnt, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < ninfo) {
        PMIX_INFO_CREATE(info, ninfo);
        cnt = ninfo;
        rc = PMIx_Data_unpack(NULL, &copy, info, &cnt, PMIX_INFO);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&copy);
    if (PMIX_SUCCESS != rc) {
        ev->status = rc;
        if (NULL != info) {
            PMIX_INFO_FREE(info, ninfo);
        }
        return PRTE_SUCCESS;
    }
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC)) {
            memcpy(&ev->affected[ev->naffected++], info[n].value.data.proc,
                   sizeof(pmix_proc_t));
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROCS)) {
            darray = info[n].value.data.darray;
            for (m = 0; m < darray->size && ev->naffected < 8; m++) {
                memcpy(&ev->affected[ev->naffected++], &((pmix_proc_t *) darray->array)[m],
                       sizeof(pmix_proc_t));
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_CUSTOM_RANGE)) {
            ev->ntargets = info[n].value.data.darray->size;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_EXIT_CODE)) {
            ev->have_exit = true;
            ev->exit_code = info[n].value.data.integer;
        }
    }
    PMIX_INFO_FREE(info, ninfo);
    return PRTE_SUCCESS;
}

/* turn the event loop until nothing is left to run - the pass-end flush is an
 * event of its own */
static void dep_drain(void)
{
    int spins;

    for (spins = 0; spins < 10; spins++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
    }
}

static void dep_depart(prte_job_t *jdata, pmix_rank_t rank, int exit_code)
{
    prte_proc_t pdata;

    PMIX_CONSTRUCT(&pdata, prte_proc_t);
    PMIX_LOAD_PROCID(&pdata.name, jdata->nspace, rank);
    pdata.exit_code = exit_code;
    prte_pmix_server_connection_terminated(&pdata);
    PMIX_DESTRUCT(&pdata);
}

static prte_job_t *dep_job(const char *nspace, int nprocs)
{
    prte_job_t *jdata = fate_job(nspace);

    if (NULL != jdata) {
        jdata->num_procs = nprocs;
    }
    return jdata;
}

static void dep_drop_job(prte_job_t *jdata)
{
    if (NULL != jdata) {
        pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
        PMIX_RELEASE(jdata);
    }
}

/*
 * An answer finds its request by the room number it echoes back, and that
 * number comes off the wire into a table every kind of request shares.  A
 * room is reused as soon as its occupant retires, so an answer that crossed a
 * retirement - or a wrong one - can name a live request of another kind, and
 * completing it calls a callback that request never set up and empties a room
 * somebody else is waiting on.  Each answer must find only its own kind.
 *
 * The foreign request below has every callback these answers could call; it is filed
 * as a monitor request, which none of them answers.  Each answer is then sent
 * once more to a request of its own kind, so the test cannot pass by finding
 * nothing at all.
 */
static int kind_calls;
static void kind_opcb(pmix_status_t status, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(status, cbdata);
    ++kind_calls;
}
static void kind_spcb(pmix_status_t status, char nspace[], void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(status, nspace, cbdata);
    ++kind_calls;
}
static void kind_infocb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                        pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(status, info, ninfo, cbdata, release_fn, release_cbdata);
    ++kind_calls;
}
static void kind_lkcb(pmix_status_t status, pmix_pdata_t data[], size_t ndata, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(status, data, ndata, cbdata);
    ++kind_calls;
}

static prte_pmix_server_req_t *kind_req(prte_pmix_server_req_kind_t kind)
{
    prte_pmix_server_req_t *req = PMIX_NEW(prte_pmix_server_req_t);

    req->opcbfunc = kind_opcb;
    req->spcbfunc = kind_spcb;
    req->infocbfunc = kind_infocb;
    req->lkcbfunc = kind_lkcb;
    prte_pmix_server_req_track(req, kind);
    return req;
}

/* send each of the four answers to a room */
static void answer_log(pmix_proc_t *hnp, int room)
{
    pmix_data_buffer_t *buf;
    pmix_status_t st = PMIX_ERROR;

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &room, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
    pmix_server_logging_resp(PRTE_SUCCESS, hnp, buf, PRTE_RML_TAG_LOGGING_RESP, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}
static void answer_data(pmix_proc_t *hnp, int room)
{
    pmix_data_buffer_t *buf;

    /* the room alone: the command cannot be read, which is answered as a
     * failure to whoever is in the room */
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &room, 1, PMIX_INT);
    pmix_server_keyval_client(PRTE_SUCCESS, hnp, buf, PRTE_RML_TAG_DATA_CLIENT, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}
static void answer_sched(pmix_proc_t *hnp, int room)
{
    pmix_data_buffer_t *buf;
    pmix_status_t st = PMIX_ERROR;

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
    (void) PMIx_Data_pack(NULL, buf, &room, 1, PMIX_INT);
    pmix_server_alloc_request_resp(PRTE_SUCCESS, hnp, buf, PRTE_RML_TAG_SCHED_RESP, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}
static void answer_spawn(pmix_proc_t *hnp, int room)
{
    pmix_nspace_t none;

    PRTE_HIDE_UNUSED_PARAMS(hnp);
    PMIX_LOAD_NSPACE(none, NULL);
    pmix_server_notify_spawn(none, room, PMIX_ERROR);
}

static int test_request_kinds(void)
{
    int failures = 0;
    prte_pmix_server_req_t *foreign, *own;
    pmix_proc_t hnp;
    struct {
        const char *what;
        prte_pmix_server_req_kind_t kind;
        void (*answer)(pmix_proc_t *, int);
    } a[] = {
        {"a log answer", PRTE_PMIX_SERVER_REQ_LOG, answer_log},
        {"a data-server answer", PRTE_PMIX_SERVER_REQ_DATA, answer_data},
        {"a scheduler answer", PRTE_PMIX_SERVER_REQ_SCHED, answer_sched},
        {"a spawn answer", PRTE_PMIX_SERVER_REQ_SPAWN, answer_spawn},
    };
    char label[160];
    int room;

    PMIX_CONSTRUCT(&prte_pmix_server_globals.local_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.local_reqs, 8, INT32_MAX, 8);
    PMIX_LOAD_PROCID(&hnp, PRTE_PROC_MY_NAME->nspace, 0);

    CHECK("an unfiled request has no kind",
          NULL == prte_pmix_server_req_find(-1, PRTE_PMIX_SERVER_REQ_LOG));

    foreign = kind_req(PRTE_PMIX_SERVER_REQ_MONITOR);
    room = foreign->local_index;
    CHECK("the foreign request is filed", 0 <= room);
    CHECK("...and found under its own kind",
          foreign == prte_pmix_server_req_find(room, PRTE_PMIX_SERVER_REQ_MONITOR));

    for (size_t n = 0; n < sizeof(a) / sizeof(a[0]); n++) {
        kind_calls = 0;
        a[n].answer(&hnp, room);
        snprintf(label, sizeof(label), "%s does not complete another kind of request", a[n].what);
        CHECK(label, 0 == kind_calls);
        snprintf(label, sizeof(label), "%s leaves another kind's room occupied", a[n].what);
        CHECK(label, foreign == pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs,
                                                           room));

        own = kind_req(a[n].kind);
        PMIX_RETAIN(own);   // so it can be inspected after an answer releases it
        kind_calls = 0;
        a[n].answer(&hnp, own->local_index);
        snprintf(label, sizeof(label), "%s completes its own kind of request", a[n].what);
        CHECK(label, 1 == kind_calls);
        /* an answer that empties the room has released the request with it;
         * the scheduler's leaves both to the release callback it passes on */
        if (own == pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs,
                                               own->local_index)) {
            pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs,
                                        own->local_index, NULL);
            PMIX_RELEASE(own);
        }
        PMIX_RELEASE(own);
    }

    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, room, NULL);
    PMIX_RELEASE(foreign);
    PMIX_DESTRUCT(&prte_pmix_server_globals.local_reqs);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_request_kinds\n");
    }
    return failures;
}

/*
 * A session control request another daemon relays to the master goes on to the
 * scheduler with one PMIX_REQUESTOR, naming the process the daemon said made it,
 * and with no requester type. Either one in the request itself is the
 * requester's own word. The user PMIx gave, and the rest, go on as they are.
 *
 * A scheduler that is connected and already the primary server is taken without
 * going near PMIx. The send then fails, as we are connected to nothing, but what
 * was to be sent is on the request until the failure is answered.
 */
static int test_relayed_session_ctrl(void)
{
    int failures = 0, refid = 17, i;
    bool save_connected = prte_pmix_server_globals.scheduler_connected;
    bool save_primary_set = prte_pmix_server_globals.primary_server_set;
    pmix_proc_t save_sched, save_primary, client, claimed;
    prte_pmix_server_req_t *req = NULL;
    pmix_data_buffer_t *buf;
    pmix_info_t info[4];
    uint8_t cmd = PRTE_PMIX_SESSION_CTRL;
    uint32_t session = 5, uid = 4242;
    size_t n, ninfo = 4, nreqr = 0, ntype = 0, nuid = 0, nother = 0;
    bool right = false;

    PMIX_CONSTRUCT(&prte_pmix_server_globals.local_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.local_reqs, 8, INT32_MAX, 8);
    PMIX_XFER_PROCID(&save_sched, &prte_pmix_server_globals.scheduler);
    PMIX_XFER_PROCID(&save_primary, &prte_pmix_server_globals.primary_server);
    PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, "unit-test-relay-sched", 0);
    PMIX_XFER_PROCID(&prte_pmix_server_globals.primary_server,
                     &prte_pmix_server_globals.scheduler);
    prte_pmix_server_globals.scheduler_connected = true;
    prte_pmix_server_globals.primary_server_set = true;

    PMIX_LOAD_PROCID(&client, "unit-test-relay-client@1", 2);
    PMIX_LOAD_PROCID(&claimed, "unit-test-relay-other@1", 3);
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR, &claimed, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_REQUESTOR_IS_TOOL, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_SESSION_CTRL_ID, "unit-test", PMIX_STRING);
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &cmd, 1, PMIX_UINT8);
    (void) PMIx_Data_pack(NULL, buf, &refid, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &client, 1, PMIX_PROC);
    (void) PMIx_Data_pack(NULL, buf, &session, 1, PMIX_UINT32);
    (void) PMIx_Data_pack(NULL, buf, &ninfo, 1, PMIX_SIZE);
    (void) PMIx_Data_pack(NULL, buf, info, 4, PMIX_INFO);
    pmix_server_sched(PRTE_SUCCESS, PRTE_PROC_MY_NAME, buf, PRTE_RML_TAG_SCHED, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);

    for (i = 0; NULL == req && i < prte_pmix_server_globals.local_reqs.size; i++) {
        req = (prte_pmix_server_req_t *)
            pmix_pointer_array_get_item(&prte_pmix_server_globals.local_reqs, i);
    }
    CHECK("relayed session: the request is tracked", NULL != req && refid == req->remote_index);
    for (n = 0; NULL != req && n < req->ninfo; n++) {
        if (PMIX_CHECK_KEY(&req->info[n], PMIX_REQUESTOR)) {
            ++nreqr;
            right = PMIX_PROC == req->info[n].value.type &&
                    PMIX_CHECK_PROCID_STRICT(req->info[n].value.data.proc, &client);
        } else if (prte_pmix_server_is_requester_type_key(req->info[n].key)) {
            ++ntype;
        } else if (PMIX_CHECK_KEY(&req->info[n], PMIX_USERID)) {
            nuid += (uid == req->info[n].value.data.uint32) ? 1 : 0;
        } else if (PMIX_CHECK_KEY(&req->info[n], PMIX_SESSION_CTRL_ID)) {
            ++nother;
        }
    }
    CHECK("relayed session: one requestor goes on", 1 == nreqr);
    CHECK("...the process the daemon named", right);
    CHECK("...and no requester type", 0 == ntype);
    CHECK("...with the user PMIx gave", 1 == nuid);
    CHECK("...and what was asked", 1 == nother);

    /* the failure comes back by way of PMIx's thread, and is answered to the
     * daemon that relayed the request - which is this one */
    for (i = 0; i < 500 && 0 < dmdx_tracked(); i++) {
        dmdx_spin();
        usleep(10000);
    }
    CHECK("relayed session: a failed send is answered", 0 == dmdx_tracked());
    dmdx_spin();

    for (n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    prte_pmix_server_globals.scheduler_connected = save_connected;
    prte_pmix_server_globals.primary_server_set = save_primary_set;
    PMIX_XFER_PROCID(&prte_pmix_server_globals.scheduler, &save_sched);
    PMIX_XFER_PROCID(&prte_pmix_server_globals.primary_server, &save_primary);
    PMIX_DESTRUCT(&prte_pmix_server_globals.local_reqs);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_relayed_session_ctrl\n");
    }
    return failures;
}

/*
 * A daemon's map of the DVM arrives from its parent as a nidmap: node names,
 * aliases, a daemon vpid per node, and each node's slot in the node pool.
 * The vpids size the daemon job's proc table, the slots size the node pool,
 * and the vpid span sizes the failure bitmaps - and the message says nothing
 * else that bounds them.  A slot the pool could not grow to was written past
 * the end of the "seen" array anyway; an uncompressed name list that was not
 * NUL-terminated was split past its end; and a list of names was split into a
 * string per entry before anything checked it against the number of nodes.
 */
static void nidmap_bo(pmix_data_buffer_t *buf, const void *data, size_t len)
{
    pmix_byte_object_t bo;
    bool compressed = false;

    bo.bytes = (char *) data;
    bo.size = len;
    (void) PMIx_Data_pack(NULL, buf, &compressed, 1, PMIX_BOOL);
    (void) PMIx_Data_pack(NULL, buf, &bo, 1, PMIX_BYTE_OBJECT);
}

static pmix_data_buffer_t *nidmap_msg(pmix_rank_t ndmns, const char *names, size_t nameslen,
                                      const char *aliases, const pmix_rank_t *vpids,
                                      const int32_t *ndidx, size_t nnodes)
{
    pmix_data_buffer_t *buf;
    uint8_t u8 = 0;

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &u8, 1, PMIX_UINT8);
    (void) PMIx_Data_pack(NULL, buf, &ndmns, 1, PMIX_PROC_RANK);
    nidmap_bo(buf, names, nameslen);
    nidmap_bo(buf, aliases, strlen(aliases) + 1);
    nidmap_bo(buf, vpids, nnodes * sizeof(pmix_rank_t));
    nidmap_bo(buf, ndidx, nnodes * sizeof(int32_t));
    return buf;
}

static int test_nidmap_decode(void)
{
    int failures = 0, rc, poolsize;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    pmix_rank_t save_ndmns = prte_process_info.num_daemons;
    pmix_pointer_array_t *save_pool = prte_node_pool, *save_topos = prte_node_topologies;
    pmix_pointer_array_t *save_jobs = prte_job_data;
    prte_job_t *daemons;
    prte_topology_t *t;
    pmix_data_buffer_t *buf;
    const char names[] = "nid-a,nid-b";
    const char aliases[] = "PRTENONE;PRTENONE";
    pmix_rank_t vp[2] = {0, 1};
    int32_t ix[2] = {0, 1};
    char *many;
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;

    /* the decoder unpacks as this process, which PMIx finds by nspace */
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, pmix_me.nspace, 1);
    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 2, INT_MAX, 2);
    prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_pool, 2, INT_MAX, 2);
    prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_topologies, 2, INT_MAX, 2);
    t = PMIX_NEW(prte_topology_t);
    pmix_pointer_array_set_item(prte_node_topologies, 0, t);
    daemons = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(daemons->nspace, PRTE_PROC_MY_NAME->nspace);
    prte_set_job_data_object(daemons);
    /* decode as a daemon, one that already knows the span - so a good map
     * changes nothing the routing tree would be rebuilt for */
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    prte_process_info.num_daemons = 2;

    /* a map that is fine, so the refusals below are refusals */
    buf = nidmap_msg(2, names, sizeof(names), aliases, vp, ix, 2);
    rc = prte_util_decode_nidmap(buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("nidmap: a well-formed map decodes", PRTE_SUCCESS == rc);
    CHECK("...and places both nodes",
          NULL != pmix_pointer_array_get_item(prte_node_pool, 0) &&
          NULL != pmix_pointer_array_get_item(prte_node_pool, 1));
    poolsize = prte_node_pool->size;

    /* an uncompressed name list without its terminator */
    buf = nidmap_msg(2, names, sizeof(names) - 1, aliases, vp, ix, 2);
    rc = prte_util_decode_nidmap(buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("nidmap: an unterminated name list is refused", PRTE_SUCCESS != rc);

    /* a pool slot no DVM has */
    ix[1] = (1 << 22) + 8;
    buf = nidmap_msg(2, names, sizeof(names), aliases, vp, ix, 2);
    rc = prte_util_decode_nidmap(buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    ix[1] = 1;
    CHECK("nidmap: a pool slot past any DVM is refused", PRTE_SUCCESS != rc);
    CHECK("...without growing the pool to it", poolsize == prte_node_pool->size);

    /* a vpid outside the span the message itself declares */
    vp[1] = 7;
    buf = nidmap_msg(2, names, sizeof(names), aliases, vp, ix, 2);
    rc = prte_util_decode_nidmap(buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    vp[1] = 1;
    CHECK("nidmap: a vpid outside the span is refused", PRTE_SUCCESS != rc);
    CHECK("...and adds no daemon", NULL == pmix_pointer_array_get_item(daemons->procs, 7));

    /* a vpid span no DVM has */
    buf = nidmap_msg((pmix_rank_t) (1 << 22) + 8, names, sizeof(names), aliases, vp, ix, 2);
    rc = prte_util_decode_nidmap(buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    CHECK("nidmap: a vpid span past any DVM is refused", PRTE_SUCCESS != rc);
    CHECK("...and leaves the daemon count alone", 2 == prte_process_info.num_daemons);

    /* far more names than nodes */
    many = (char *) malloc(2 * 4096);
    for (int i = 0; i < 4096; i++) {
        many[2 * i] = 'a';
        many[2 * i + 1] = ',';
    }
    many[2 * 4096 - 1] = '\0';
    buf = nidmap_msg(2, many, 2 * 4096, aliases, vp, ix, 2);
    rc = prte_util_decode_nidmap(buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    free(many);
    CHECK("nidmap: a name list longer than the vpid list is refused", PRTE_SUCCESS != rc);

    prte_process_info.proc_type = save_type;
    prte_process_info.num_daemons = save_ndmns;
    *PRTE_PROC_MY_NAME = save_name;
    PMIX_RELEASE(prte_job_data);
    PMIX_RELEASE(prte_node_pool);
    PMIX_RELEASE(prte_node_topologies);
    prte_job_data = save_jobs;
    prte_node_pool = save_pool;
    prte_node_topologies = save_topos;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_nidmap_decode\n");
    }
    return failures;
}

static int test_connection_departures(void)
{
    int failures = 0;
    pmix_proc_t members[2];
    prte_job_t *a = NULL, *b = NULL, *p = NULL, *c = NULL, *x = NULL, *y = NULL;
    prte_job_t *s = NULL, *k = NULL;
    prte_proc_t *culprit;
    prte_plm_base_module_t saved_plm;
    bool made_array = false;
    pmix_rank_t r;
    int nkilled;

    prte_pmix_server_connection_init();
    prte_pmix_server_globals.initialized = true;
    prte_pmix_server_globals.terminate_connected = true;
    prte_pmix_server_connection_xcast = dep_xcast;
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }
    saved_plm = prte_plm;
    memset(&prte_plm, 0, sizeof(prte_plm));
    prte_plm.terminate_procs = fate_terminate_procs;

    a = dep_job("unit-test-dep@1", 4);
    b = dep_job("unit-test-dep@2", 4);
    CHECK("the departure jobs register", NULL != a && NULL != b);
    if (NULL == a || NULL == b) {
        goto cleanup;
    }
    PMIX_LOAD_PROCID(&members[0], a->nspace, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&members[1], b->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);

    /* one daemon's report of a whole job ending: one event naming the job */
    dep_nevents = 0;
    for (r = 0; r < 4; r++) {
        dep_depart(b, r, 0);
    }
    CHECK("nothing is sent while the pass is running", 0 == dep_nevents);
    dep_drain();
    CHECK("a job's ending in one pass is one event", 1 == dep_nevents);
    CHECK("it is a departure", PMIX_ERR_PROC_TERM_WO_SYNC == dep_events[0].status);
    CHECK("it names the whole job",
          1 == dep_events[0].naffected && PMIX_RANK_WILDCARD == dep_events[0].affected[0].rank &&
          PMIX_CHECK_NSPACE_STRICT(dep_events[0].affected[0].nspace, b->nspace));
    CHECK("it carries the exit code they share",
          dep_events[0].have_exit && 0 == dep_events[0].exit_code);
    CHECK("it goes to the assemblage", 2 == dep_events[0].ntargets);

    /* part of a job: one event listing the procs */
    dep_nevents = 0;
    dep_depart(a, 0, 0);
    dep_depart(a, 2, 3);
    dep_drain();
    CHECK("two departures in one pass are one event", 1 == dep_nevents);
    CHECK("it lists both procs",
          2 == dep_events[0].naffected && 0 == dep_events[0].affected[0].rank &&
          2 == dep_events[0].affected[1].rank);
    CHECK("a mixed exit code is not reported", !dep_events[0].have_exit);
    CHECK("the source is the job, not one proc", PMIX_RANK_WILDCARD == dep_events[0].source.rank);

    /* one departure on its own looks as it always has */
    dep_nevents = 0;
    dep_depart(a, 1, 7);
    dep_drain();
    CHECK("a lone departure is one event", 1 == dep_nevents);
    CHECK("it names that proc", 1 == dep_events[0].naffected && 1 == dep_events[0].affected[0].rank);
    CHECK("with its exit code", dep_events[0].have_exit && 7 == dep_events[0].exit_code);

    /* ranks of one job owed to different audiences are not folded together */
    p = dep_job("unit-test-dep@3", 2);
    c = dep_job("unit-test-dep@4", 2);
    if (NULL == p || NULL == c) {
        CHECK("the grouping jobs register", false);
        goto cleanup;
    }
    PMIX_LOAD_PROCID(&members[0], p->nspace, 0);
    PMIX_LOAD_PROCID(&members[1], c->nspace, 0);
    prte_pmix_server_connection_record(members, 2);
    PMIX_LOAD_PROCID(&members[0], p->nspace, 1);
    PMIX_LOAD_PROCID(&members[1], c->nspace, 1);
    prte_pmix_server_connection_record(members, 2);
    dep_nevents = 0;
    dep_depart(c, 0, 0);
    dep_depart(c, 1, 0);
    dep_drain();
    CHECK("two audiences are two events", 2 == dep_nevents);
    CHECK("neither names the whole job",
          1 == dep_events[0].naffected && 0 == dep_events[0].affected[0].rank &&
          1 == dep_events[1].naffected && 1 == dep_events[1].affected[0].rank);

    /* a job the master ordered down is held for its end */
    dep_nevents = 0;
    prte_pmix_server_connection_teardown(a->nspace);
    for (r = 0; r < 4; r++) {
        dep_depart(a, r, 0);
    }
    dep_drain();
    CHECK("a torn-down job's departures are held", 0 == dep_nevents);
    prte_pmix_server_connection_job_ended(a);
    CHECK("and sent as one event at its end", 1 == dep_nevents);
    CHECK("naming the whole job",
          1 == dep_events[0].naffected && PMIX_RANK_WILDCARD == dep_events[0].affected[0].rank);

    /* a failure with fate sharing: the culprit, the job killed for it, and
     * nothing per proc from either */
    x = dep_job("unit-test-dep@5", 2);
    y = dep_job("unit-test-dep@6", 2);
    if (NULL == x || NULL == y) {
        CHECK("the failure jobs register", false);
        goto cleanup;
    }
    PMIX_LOAD_PROCID(&members[0], x->nspace, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&members[1], y->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);
    culprit = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&culprit->name, x->nspace, 1);
    culprit->exit_code = 9;
    prte_set_attribute(&x->attributes, PRTE_JOB_ABORTED_PROC, PRTE_ATTR_LOCAL, culprit,
                       PMIX_POINTER);
    dep_nevents = 0;
    nkilled = PMIx_Argv_count(fate_killed);
    prte_pmix_server_connection_job_failed(x->nspace);
    CHECK("a failure is announced at once, with the job it costs", 2 == dep_nevents);
    /* a process told why it is going could act on it before its kill
     * arrived, and finish the work it was to be stopped from finishing */
    CHECK("and only once the job it costs has been ordered killed",
          fate_was_killed(y->nspace) && nkilled < dep_events[0].nkilled);
    CHECK("first the proc that failed",
          PMIX_ERR_PROC_TERM_WO_SYNC == dep_events[0].status &&
          1 == dep_events[0].naffected && 1 == dep_events[0].affected[0].rank &&
          dep_events[0].have_exit && 9 == dep_events[0].exit_code);
    CHECK("then the job killed because of it",
          PMIX_ERR_JOB_TERM_WO_SYNC == dep_events[1].status &&
          PMIX_CHECK_NSPACE_STRICT(dep_events[1].affected[0].nspace, y->nspace));
    for (r = 0; r < 2; r++) {
        dep_depart(x, r, 0);
        dep_depart(y, r, 0);
    }
    dep_drain();
    prte_pmix_server_connection_job_ended(x);
    prte_pmix_server_connection_job_ended(y);
    CHECK("nobody in a condemned assemblage is told of its procs going", 2 == dep_nevents);

    /* without fate sharing, the culprit at once and the rest at the end */
    prte_pmix_server_globals.terminate_connected = false;
    PMIX_LOAD_PROCID(&members[0], x->nspace, 0);
    PMIX_LOAD_PROCID(&members[1], a->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);
    PMIX_LOAD_PROCID(&members[0], b->nspace, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&members[1], c->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);
    culprit = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&culprit->name, b->nspace, 2);
    culprit->exit_code = 5;
    prte_set_attribute(&b->attributes, PRTE_JOB_ABORTED_PROC, PRTE_ATTR_LOCAL, culprit,
                       PMIX_POINTER);
    dep_nevents = 0;
    prte_pmix_server_connection_job_failed(b->nspace);
    CHECK("the failure alone is announced", 1 == dep_nevents);
    CHECK("naming the proc", 2 == dep_events[0].affected[0].rank);
    for (r = 0; r < 4; r++) {
        dep_depart(b, r, 0);
    }
    dep_drain();
    CHECK("the rest of the job is held", 1 == dep_nevents);
    prte_pmix_server_connection_job_ended(b);
    CHECK("and goes as one event at its end", 2 == dep_nevents);
    CHECK("naming the whole job",
          PMIX_ERR_PROC_TERM_WO_SYNC == dep_events[1].status &&
          PMIX_RANK_WILDCARD == dep_events[1].affected[0].rank &&
          PMIX_CHECK_NSPACE_STRICT(dep_events[1].affected[0].nspace, b->nspace));
    CHECK("no job is killed without fate sharing", NULL == fate_killed ||
          !fate_was_killed(c->nspace));

    /* a spawn: once the children have gone, the parent is connected to
     * nobody, and its own procs' exits are nobody else's news */
    s = dep_job("unit-test-dep@7", 1);
    k = dep_job("unit-test-dep@8", 2);
    if (NULL == s || NULL == k) {
        CHECK("the spawn jobs register", false);
        goto cleanup;
    }
    PMIX_LOAD_PROCID(&members[0], s->nspace, 0);
    PMIX_LOAD_PROCID(&members[1], k->nspace, PMIX_RANK_WILDCARD);
    prte_pmix_server_connection_record(members, 2);
    dep_nevents = 0;
    for (r = 0; r < 2; r++) {
        dep_depart(k, r, 0);
    }
    dep_drain();
    CHECK("the children's exit is announced to the parent", 1 == dep_nevents);
    dep_drop_job(k);
    k = NULL;
    prte_pmix_server_connection_purge(members[1].nspace);
    dep_depart(s, 0, 0);
    dep_drain();
    CHECK("the parent's own exit afterwards is not", 1 == dep_nevents);

cleanup:
    prte_plm = saved_plm;
    PMIx_Argv_free(fate_killed);
    fate_killed = NULL;
    prte_pmix_server_connection_xcast = prte_grpcomm_xcast;
    dep_drop_job(a);
    dep_drop_job(b);
    dep_drop_job(p);
    dep_drop_job(c);
    dep_drop_job(x);
    dep_drop_job(y);
    dep_drop_job(s);
    dep_drop_job(k);
    prte_pmix_server_globals.initialized = false;
    prte_pmix_server_globals.terminate_connected = true;
    prte_pmix_server_connection_finalize();
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_connection_departures\n");
    }
    return failures;
}

/*
 * prte_pmix_server_connection_spawned(): which launches have a parent
 * process to connect to.
 *
 * A spawn by an application process connects the child to it.  A tool's
 * launch does not - and a tool started from a job script holds the name of
 * one of that job's processes, so the requester's name cannot be the test:
 * PRTE_JOB_NO_PARENT_PROC is (issue #2862).  Connected, a failing step took
 * the job script down with it by fate sharing.
 */
static int test_tool_spawn_parent(void)
{
    int failures = 0;
    prte_job_t *script = NULL, *child = NULL, *step = NULL;
    pmix_proc_t proxy;
    pmix_nspace_t saved_nspace;
    bool made_array = false;

    PMIX_CONSTRUCT(&prte_pmix_server_globals.connections, pmix_list_t);
    prte_pmix_server_globals.initialized = true;
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }

    script = fate_job("unit-test-step@1");
    child = fate_job("unit-test-step@2");
    step = fate_job("unit-test-step@3");
    CHECK("the job-script jobs register", NULL != script && NULL != child && NULL != step);
    if (NULL == script || NULL == child || NULL == step) {
        goto cleanup;
    }
    PMIX_LOAD_PROCID(&proxy, script->nspace, 0);

    /* rank 0 of the script spawns: a child, connected to it */
    prte_set_attribute(&child->attributes, PRTE_JOB_LAUNCH_PROXY, PRTE_ATTR_GLOBAL,
                       &proxy, PMIX_PROC);
    prte_pmix_server_connection_spawned(child);
    CHECK("a process's spawn connects the child to it",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* a prun the script started, under rank 0's name, launches a step */
    prte_set_attribute(&step->attributes, PRTE_JOB_LAUNCH_PROXY, PRTE_ATTR_GLOBAL,
                       &proxy, PMIX_PROC);
    prte_set_bool_attribute(&step->attributes, PRTE_JOB_NO_PARENT_PROC, PRTE_ATTR_GLOBAL, true);
    prte_pmix_server_connection_spawned(step);
    CHECK("a tool's launch under that same name connects nothing",
          1 == pmix_list_get_size(&prte_pmix_server_globals.connections));

    /* ...and only the child is linked under the script: the step does not
     * join its spawn tree, which is what kept prun waiting for its own
     * script to end */
    CHECK("the script is its child's spawn parent", script == prte_get_spawn_parent(child));
    CHECK("...and not the parent of the tool's step", NULL == prte_get_spawn_parent(step));
    /* a tool with a namespace of its own still roots its launches' tree */
    PRTE_FLAG_SET(script, PRTE_JOB_FLAG_TOOL);
    CHECK("a tool's own job still parents what it launches",
          script == prte_get_spawn_parent(step));
    PRTE_FLAG_UNSET(script, PRTE_JOB_FLAG_TOOL);

    /* whose results a job's are: the step's belong to the tool that asked
     * for it - which said it was a tool - and the script's child's to the
     * DVM; and prterun's own job is not a tool's even when it carries the
     * mark, since prterun asked for it itself */
    CHECK("a job a process spawned is not a tool's", !prte_job_requested_by_tool(child));
    prte_set_bool_attribute(&step->attributes, PRTE_JOB_DVM_JOB, PRTE_ATTR_GLOBAL, true);
    CHECK("a job a tool asked for is the tool's", prte_job_requested_by_tool(step));
    /* this binary has no DVM, so give the master a name for the case */
    PMIX_LOAD_NSPACE(saved_nspace, PRTE_PROC_MY_NAME->nspace);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "unit-test-step-dvm");
    PMIX_LOAD_PROCID(&proxy, PRTE_PROC_MY_NAME->nspace, 0);
    prte_set_attribute(&child->attributes, PRTE_JOB_LAUNCH_PROXY, PRTE_ATTR_GLOBAL,
                       &proxy, PMIX_PROC);
    prte_set_bool_attribute(&child->attributes, PRTE_JOB_DVM_JOB, PRTE_ATTR_GLOBAL, true);
    CHECK("prterun's own job is not a tool's, mark or no mark",
          !prte_job_requested_by_tool(child));
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, saved_nspace);

cleanup:
    if (NULL != script) {
        pmix_pointer_array_set_item(prte_job_data, script->index, NULL);
        PMIX_RELEASE(script);
    }
    if (NULL != child) {
        pmix_pointer_array_set_item(prte_job_data, child->index, NULL);
        PMIX_RELEASE(child);
    }
    if (NULL != step) {
        pmix_pointer_array_set_item(prte_job_data, step->index, NULL);
        PMIX_RELEASE(step);
    }
    prte_pmix_server_globals.initialized = false;
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.connections);
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_tool_spawn_parent\n");
    }
    return failures;
}

/*
 * prte_parse_uint_option(): the numeric option values.
 *
 * strtoul() reports success and zero for a string with no digits in it, and
 * zero is meaningful at nearly every place PRRTE asks for a number - "no
 * timeout", "rank 0", "let the mapping policy decide" - so a misspelled
 * value did not fail, it quietly meant something else.
 */
static int test_uint_option(void)
{
    int failures = 0;
    unsigned long v;
    size_t n;
    const char *bad[] = {"four", "", "2x", " 2", "-1", "+2", "0x10", "1 ", NULL};

    for (n = 0; NULL != bad[n]; n++) {
        v = 12345;
        CHECK(bad[n][0] ? bad[n] : "<empty>",
              PRTE_SUCCESS != prte_parse_uint_option(bad[n], UINT32_MAX, &v));
        CHECK("bad/zeroed", 0 == v);
    }

    CHECK("good/0", PRTE_SUCCESS == prte_parse_uint_option("0", 100, &v) && 0 == v);
    CHECK("good/7", PRTE_SUCCESS == prte_parse_uint_option("7", 100, &v) && 7 == v);
    CHECK("good/limit", PRTE_SUCCESS == prte_parse_uint_option("100", 100, &v) && 100 == v);
    /* the caller names the field the value has to fit: silently truncating
     * into it turns the value the user chose into a different one */
    CHECK("over/limit", PRTE_SUCCESS != prte_parse_uint_option("101", 100, &v));
    CHECK("over/int", PRTE_SUCCESS != prte_parse_uint_option("4294967297", UINT32_MAX, &v));
    CHECK("null", PRTE_SUCCESS != prte_parse_uint_option(NULL, 100, &v));

    return failures;
}

/* is KEY in the converted job info, and is it true? */
static int jinfo_true(pmix_data_array_t *da, const char *key, bool *found)
{
    pmix_info_t *info;
    size_t n;

    *found = false;
    if (NULL == da->array) {
        return 0;
    }
    info = (pmix_info_t *) da->array;
    for (n = 0; n < da->size; n++) {
        if (PMIx_Check_key(info[n].key, key)) {
            *found = true;
            return PMIX_INFO_TRUE(&info[n]) ? 1 : 0;
        }
    }
    return 0;
}

/*
 * prte_prun_parse_common_cli(): the job-level directives a tool builds from
 * its command line, for prun, prterun and prte alike.
 *
 *  - --get-stack-traces and --report-state-on-timeout are the bare presence
 *    of an option, and were handed a "flag" that only the --enable-recovery
 *    and --continuous blocks above them ever assigned.  On any command line
 *    that gave neither - which is every command line that asks only for
 *    stack traces - the DVM was told to take them "false", and the option
 *    did nothing.  The DVM reads the value, not the key's presence.
 *
 *  - a value that has to be a number has to be checked for being one, or
 *    the option is silently dropped (--timeout) or aimed somewhere else
 *    (--stdin, which would have gone to rank 0).
 */
typedef struct {
    const char *desc;
    const char *tool;       /* which tool's option table to parse against */
    const char *argv[8];
    bool accept;
    const char *truekey;    /* directive that must be present AND true */
} common_cli_case_t;

static common_cli_case_t common_cli_cases[] = {
    {"stacktraces", "prterun", {"prterun", "--get-stack-traces", "hostname", NULL},
     true, PMIX_TIMEOUT_STACKTRACES},
    {"reportstate", "prterun", {"prterun", "--report-state-on-timeout", "hostname", NULL},
     true, PMIX_TIMEOUT_REPORT_STATE},
    /* --enable-recovery and --continuous are the only two blocks that ever
     * wrote the shared "flag", and they exist only in prun's option table -
     * so for prterun the value read below them was ALWAYS uninitialized.
     * Check both tools: prun with the writer present, and prun without it. */
    {"stacktraces/prun", "prun", {"prun", "--get-stack-traces", "hostname", NULL},
     true, PMIX_TIMEOUT_STACKTRACES},
    {"stacktraces/prun+recovery", "prun",
     {"prun", "--enable-recovery", "--get-stack-traces", "hostname", NULL},
     true, PMIX_TIMEOUT_STACKTRACES},
    {"timeout/good", "prterun", {"prterun", "--timeout", "10", "hostname", NULL}, true, NULL},
    {"timeout/word", "prterun", {"prterun", "--timeout", "ten", "hostname", NULL}, false, NULL},
    {"timeout/empty", "prterun", {"prterun", "--timeout", "", "hostname", NULL}, false, NULL},
    {"spawn-timeout/word", "prterun",
     {"prterun", "--spawn-timeout", "soon", "hostname", NULL}, false, NULL},
    {"stdin/all", "prterun", {"prterun", "--stdin", "all", "hostname", NULL}, true, NULL},
    {"stdin/none", "prterun", {"prterun", "--stdin", "none", "hostname", NULL}, true, NULL},
    {"stdin/rank", "prterun", {"prterun", "--stdin", "3", "hostname", NULL}, true, NULL},
    {"stdin/word", "prterun", {"prterun", "--stdin", "second", "hostname", NULL}, false, NULL},
    {NULL, NULL, {NULL}, false, NULL}
};

static int test_common_cli(void)
{
    prte_schizo_base_module_t *schizo;
    common_cli_case_t *c;
    pmix_cli_result_t results;
    pmix_list_t apps;
    pmix_data_array_t darray;
    pmix_status_t prc;
    int failures = 0, rc;
    bool found, istrue;
    char buf[128];
    char *saved_actual;

    schizo = envar_test_schizo();
    if (NULL == schizo) {
        return 1;
    }
    /* parse_cli picks its option table off prte_tool_actual, and the two
     * tools do not offer the same options */
    saved_actual = prte_tool_actual;

    for (c = common_cli_cases; NULL != c->desc; c++) {
        void *jinfo;

        prte_tool_actual = (char *) c->tool;
        PMIX_CONSTRUCT(&results, pmix_cli_result_t);
        rc = schizo->parse_cli((char **) c->argv, &results, PMIX_CLI_SILENT);
        snprintf(buf, sizeof(buf), "%s/parse", c->desc);
        CHECK(buf, PRTE_SUCCESS == rc);
        if (PRTE_SUCCESS != rc) {
            PMIX_DESTRUCT(&results);
            continue;
        }

        PMIX_CONSTRUCT(&apps, pmix_list_t);
        PMIX_INFO_LIST_START(jinfo);
        rc = prte_prun_parse_common_cli(jinfo, &results, schizo, &apps);
        snprintf(buf, sizeof(buf), "%s/rc", c->desc);
        CHECK(buf, c->accept == (PRTE_SUCCESS == rc));

        if (c->accept && PRTE_SUCCESS == rc && NULL != c->truekey) {
            PMIX_INFO_LIST_CONVERT(prc, jinfo, &darray);
            istrue = jinfo_true(&darray, c->truekey, &found);
            snprintf(buf, sizeof(buf), "%s/present", c->desc);
            CHECK(buf, PMIX_SUCCESS == prc && found);
            snprintf(buf, sizeof(buf), "%s/true", c->desc);
            CHECK(buf, istrue);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
        }

        PMIX_INFO_LIST_RELEASE(jinfo);
        PMIX_LIST_DESTRUCT(&apps);
        PMIX_DESTRUCT(&results);
    }
    prte_tool_actual = saved_actual;

    return failures;
}

/*
 * Access to a job by user and group.
 *
 * ids no real account should have stand in for other users; "nobody", where
 * the system has one, stands in for a user belonging to a group.
 */
#define ACC_OWNER    4242
#define ACC_OWNGRP   4343
#define ACC_LISTED   5151
#define ACC_STRANGER 9999

/* what a daemon registers the job with, from what it has cached - its
 * info cache, as the registration drains it */
static pmix_status_t record_cached(prte_job_t *jdata)
{
    pmix_list_t *cache = NULL;
    prte_info_item_t *kv;
    pmix_info_t *info;
    size_t n = 0, ninfo;
    pmix_status_t rc;

    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE, (void **) &cache,
                            PMIX_POINTER) || NULL == cache) {
        return prte_pmix_server_access_record(jdata, NULL, 0);
    }
    ninfo = pmix_list_get_size(cache);
    PMIX_INFO_CREATE(info, ninfo);
    PMIX_LIST_FOREACH (kv, cache, prte_info_item_t) {
        PMIX_INFO_XFER(&info[n], &kv->info);
        ++n;
    }
    rc = prte_pmix_server_access_record(jdata, info, ninfo);
    PMIX_INFO_FREE(info, ninfo);
    return rc;
}

static bool cached(prte_job_t *jdata, const char *key)
{
    pmix_list_t *cache = NULL;
    prte_info_item_t *kv;

    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_INFO_CACHE, (void **) &cache,
                           PMIX_POINTER) && NULL != cache) {
        PMIX_LIST_FOREACH (kv, cache, prte_info_item_t) {
            if (PMIX_CHECK_KEY(&kv->info, key)) {
                return true;
            }
        }
    }
    return false;
}

/* Who a job's processes run as (P01's rule): ours or root's as ourselves;
 * anybody else's as its owner when we are root, and not at all when we
 * are not - never as ourselves, which would lend the job our privileges.
 * Where the owner is taken on, its group is the one every daemon is told
 * of, else the HNP's record, and with neither the job cannot be started. */
static int test_run_as(void)
{
    int failures = 0, rc;
    prte_job_t *jdata;
    uid_t uid, save_euid = prte_process_info.euid;
    gid_t gid, save_egid = prte_process_info.egid;
    uint32_t owner = ACC_OWNER, grp = ACC_OWNGRP, req = 0;
    bool change = true;

    /* the rule itself */
    rc = prte_pmix_server_run_as(ACC_OWNER, ACC_OWNER, &change);
    CHECK("run-as/own job as ourselves", PRTE_SUCCESS == rc && !change);
    rc = prte_pmix_server_run_as(0, ACC_OWNER, &change);
    CHECK("run-as/root takes on the owner", PRTE_SUCCESS == rc && change);
    rc = prte_pmix_server_run_as(0, 0, &change);
    CHECK("run-as/root's own job as root", PRTE_SUCCESS == rc && !change);
    rc = prte_pmix_server_run_as(ACC_OWNER, 0, &change);
    CHECK("run-as/root's job on a user's DVM as that user", PRTE_SUCCESS == rc && !change);
    rc = prte_pmix_server_run_as(ACC_OWNER, ACC_STRANGER, &change);
    CHECK("run-as/a stranger's job refused", PRTE_ERR_PERM == rc && !change);

    /* a job, as this (unprivileged) process sees it */
    jdata = fresh_job();
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/a job with no owner is ours",
          PRTE_SUCCESS == rc && !change && prte_process_info.euid == uid &&
          prte_process_info.egid == gid);
    if (0 != prte_process_info.euid) {
        prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &owner,
                           PMIX_UINT32);
        rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
        CHECK("run-as/another's job refused, naming ourselves",
              PRTE_ERR_PERM == rc && !change && prte_process_info.euid == uid);
    }

    /* our own user's job runs under the job's group, whatever ours is -
     * and that is not becoming another user */
    PMIX_RELEASE(jdata);
    jdata = fresh_job();
    /* an ordinary user's daemon, whoever runs this */
    prte_process_info.euid = (uid_t) 4747;
    prte_process_info.egid = (gid_t) 4848;
    owner = (uint32_t) prte_process_info.euid;
    grp = (uint32_t) prte_process_info.egid + 1;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &owner,
                       PMIX_UINT32);
    jdata->gid = (gid_t) grp + 1;
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/our job under the master's record of its group",
          PRTE_SUCCESS == rc && !change && prte_process_info.euid == uid &&
          (gid_t) grp + 1 == gid);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL, &grp,
                       PMIX_UINT32);
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/our job under the group every daemon is told of",
          PRTE_SUCCESS == rc && !change && (gid_t) grp == gid);

    /* the group a job asks for: the one it has needs no check, and one its
     * user is not in is refused and changes nothing */
    CHECK("take-group/none asked for",
          PRTE_SUCCESS == prte_pmix_server_job_take_group(jdata) && (gid_t) grp + 1 == jdata->gid);
    req = 54321;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, PRTE_ATTR_GLOBAL, &req,
                       PMIX_UINT32);
    CHECK("take-group/not a member",
          PRTE_ERR_PERM == prte_pmix_server_job_take_group(jdata) &&
          (gid_t) grp + 1 == jdata->gid);
    jdata->gid = (gid_t) req;
    CHECK("take-group/the group it has",
          PRTE_SUCCESS == prte_pmix_server_job_take_group(jdata));
    req = (uint32_t) prte_process_info.egid;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, PRTE_ATTR_GLOBAL, &req,
                       PMIX_UINT32);
    CHECK("take-group/a group of the user's",
          PRTE_SUCCESS == prte_pmix_server_job_take_group(jdata) &&
          prte_process_info.egid == jdata->gid);

    /* root's job on our DVM: under our group, not root's - unless root
     * asks for another */
    PMIX_RELEASE(jdata);
    jdata = fresh_job();
    owner = 0;
    grp = 0;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &owner,
                       PMIX_UINT32);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL, &grp,
                       PMIX_UINT32);
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/root's job here under our group",
          PRTE_SUCCESS == rc && !change && prte_process_info.egid == gid);
    req = 4545;
    prte_set_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, PRTE_ATTR_GLOBAL, &req,
                       PMIX_UINT32);
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/root's job here under the group it asked for",
          PRTE_SUCCESS == rc && !change && 4545 == gid);
    prte_process_info.euid = save_euid;
    prte_process_info.egid = save_egid;
    owner = ACC_OWNER;
    grp = ACC_OWNGRP;

    /* and as root would - the group the job is run under */
    prte_process_info.euid = 0;
    PMIX_RELEASE(jdata);
    jdata = fresh_job();
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &owner,
                       PMIX_UINT32);
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/no group known: not started", PRTE_ERR_NOT_FOUND == rc && !change);
    jdata->gid = (gid_t) 4444;
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/the HNP's record of the group",
          PRTE_SUCCESS == rc && change && ACC_OWNER == uid && 4444 == gid);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL, &grp,
                       PMIX_UINT32);
    rc = prte_pmix_server_job_run_as(jdata, &uid, &gid, &change);
    CHECK("run-as/the group every daemon is told of comes first",
          PRTE_SUCCESS == rc && change && ACC_OWNER == uid && ACC_OWNGRP == gid);
    prte_process_info.euid = save_euid;
    PMIX_RELEASE(jdata);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_run_as\n");
    }
    return failures;
}

static int test_access(void)
{
    int failures = 0;
    prte_job_t *jdata;
    pmix_info_t info[2];
    pmix_proc_t other;
    uint32_t id, owner = ACC_OWNER, grp = ACC_OWNGRP;
    pmix_proc_t me;
    pmix_info_t tinfo;
    pmix_status_t prc;
    prte_job_t *tool, *sched;
    prte_session_t *session;
    pmix_info_t ents[2];
    pmix_data_array_t da, *ids;
    pmix_user_t *user;
    struct passwd *pw;
    char spec[128];
    bool made_array = false, found;
    pmix_proc_t savesched;

    /* an access list is kept as a data array, which PMIx copies - and
     * will only once it has been initialized, as a daemon's always is */
    PMIX_INFO_LOAD(&tinfo, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    prc = PMIx_tool_init(&me, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "FAIL [access]: PMIx_tool_init: %s\n", PMIx_Error_string(prc));
        return 1;
    }
    /* later tests unpack as this process, which PMIx resolves by nspace */
    PMIX_XFER_PROCID(&pmix_me, &me);
    /* the users we judge, as the server's initialization would set up */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);

    jdata = fresh_job();
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &owner,
                       PMIX_UINT32);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL, &grp,
                       PMIX_UINT32);

    /* the rule */
    CHECK("access/owner", prte_pmix_server_job_permitted(ACC_OWNER, jdata));
    CHECK("access/root", prte_pmix_server_job_permitted(0, jdata));
    CHECK("access/our-user", prte_pmix_server_job_permitted(prte_process_info.euid, jdata));
    CHECK("access/stranger", !prte_pmix_server_job_permitted(ACC_STRANGER, jdata));
    CHECK("access/no-job-stranger", !prte_pmix_server_job_permitted(ACC_OWNER, NULL));
    CHECK("access/no-job-root", prte_pmix_server_job_permitted(0, NULL));

    /* who is asking */
    PMIX_LOAD_PROCID(&other, "unit-test-access-tool", 0);
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &owner, PMIX_UINT32);
    CHECK("access/request-owner", prte_pmix_server_request_permitted(&other, info, 1, jdata));
    PMIX_INFO_DESTRUCT(&info[0]);
    id = ACC_STRANGER;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
    CHECK("access/request-stranger",
          !prte_pmix_server_request_permitted(PRTE_PROC_MY_NAME, info, 1, jdata));
    PMIX_INFO_DESTRUCT(&info[0]);
    /* a request naming nobody: our own, when it comes from us */
    CHECK("access/request-ourselves",
          prte_pmix_server_request_permitted(PRTE_PROC_MY_NAME, NULL, 0, jdata));
    CHECK("access/request-unnamed", !prte_pmix_server_request_permitted(&other, NULL, 0, jdata));

    /* --rtos users= travels with the job's info, and a daemon keeps what it
     * registers */
    CHECK("access/rtos-users",
          PRTE_SUCCESS == prte_state_base_set_runtime_options(jdata, "users=5151:9998"));
    CHECK("access/rtos-cached", cached(jdata, PMIX_ACCESS_PERMISSIONS));
    CHECK("access/not-yet-registered", !prte_pmix_server_job_permitted(ACC_LISTED, jdata));
    CHECK("access/record", PMIX_SUCCESS == record_cached(jdata));
    CHECK("access/listed", prte_pmix_server_job_permitted(ACC_LISTED, jdata));
    CHECK("access/listed-second", prte_pmix_server_job_permitted(9998, jdata));
    CHECK("access/still-stranger", !prte_pmix_server_job_permitted(ACC_STRANGER, jdata));
    CHECK("access/still-owner", prte_pmix_server_job_permitted(ACC_OWNER, jdata));
    /* ...but access is not acting as the job: what is done as the job is
     * done as its owner, so only the owner, root and our own user may take
     * one of its ranks or be the parent of a job of its */
    CHECK("owner/owner", prte_pmix_server_job_owner_permitted(ACC_OWNER, jdata));
    CHECK("owner/root", prte_pmix_server_job_owner_permitted(0, jdata));
    CHECK("owner/our-user", prte_pmix_server_job_owner_permitted(prte_process_info.euid, jdata));
    CHECK("owner/listed", !prte_pmix_server_job_owner_permitted(ACC_LISTED, jdata));
    CHECK("owner/stranger", !prte_pmix_server_job_owner_permitted(ACC_STRANGER, jdata));
    CHECK("owner/no-uid", !prte_pmix_server_job_owner_permitted(PRTE_INVALID_UID, jdata));
    /* the owner's group goes with its uid wherever the DVM speaks for the
     * owner - recorded, or else the owner's primary group */
    {
        prte_job_t *gj = PMIX_NEW(prte_job_t);
        uint32_t g = 4343;
        /* a user that exists and is not the one the DVM runs as */
        uid_t pu = (0 == prte_process_info.euid) ? geteuid() : 0;
        struct passwd *ppw = getpwuid(pu);

        gj->uid = pu;
        gj->gid = 4444;
        prte_set_attribute(&gj->attributes, PRTE_JOB_OWNER_GID, PRTE_ATTR_GLOBAL, &g,
                           PMIX_UINT32);
        CHECK("owner-gid/recorded", 4343 == prte_pmix_server_job_owner_gid(gj));
        prte_remove_attribute(&gj->attributes, PRTE_JOB_OWNER_GID);
        CHECK("owner-gid/job", 4444 == prte_pmix_server_job_owner_gid(gj));
        gj->gid = PRTE_INVALID_GID;
        if (pu != prte_process_info.euid && NULL != ppw) {
            CHECK("owner-gid/primary", ppw->pw_gid == prte_pmix_server_job_owner_gid(gj));
        }
        gj->uid = prte_process_info.euid;
        CHECK("owner-gid/ours", prte_process_info.egid == prte_pmix_server_job_owner_gid(gj));
        PMIX_RELEASE(gj);
    }
    {
        pmix_proc_t parent;
        bool made = false;
        unsigned int savelimit = prte_pmix_server_globals.tool_rank_limit;

        if (NULL == prte_job_data) {
            prte_job_data = PMIX_NEW(pmix_pointer_array_t);
            pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
            made = true;
        }
        PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-access-parent@1");
        CHECK("owner/job-filed", PRTE_SUCCESS == prte_set_job_data_object(jdata));
        PMIX_LOAD_PROCID(&parent, "unit-test-access-parent@1", 0);
        id = ACC_LISTED;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("parent/listed-refused",
              !prte_pmix_server_parent_permitted(&other, info, 1, &parent));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &owner, PMIX_UINT32);
        CHECK("parent/owner", prte_pmix_server_parent_permitted(&other, info, 1, &parent));
        PMIX_INFO_DESTRUCT(&info[0]);
        CHECK("parent/ourselves",
              prte_pmix_server_parent_permitted(PRTE_PROC_MY_NAME, NULL, 0, &parent));
        CHECK("parent/own-job", prte_pmix_server_parent_permitted(&parent, NULL, 0, &parent));
        /* a tool's namespace takes any rank below the limit, so only the
         * owner rule can refuse here */
        prte_pmix_server_globals.tool_rank_limit = 1048576;
        PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
        CHECK("join/listed-refused",
              PRTE_EXISTS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0, ACC_LISTED, 0));
        CHECK("join/owner",
              PRTE_SUCCESS == prte_pmix_server_tool_may_join(jdata->nspace, jdata, 0, ACC_OWNER, 0));
        PRTE_FLAG_UNSET(jdata, PRTE_JOB_FLAG_TOOL);
        prte_pmix_server_globals.tool_rank_limit = savelimit;
        pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
        if (made) {
            PMIX_RELEASE(prte_job_data);
            prte_job_data = NULL;
        }
    }
    CHECK("access/rtos-unknown-name",
          PRTE_SUCCESS != prte_state_base_set_runtime_options(jdata,
                                                              "users=prte-unit-no-such-user"));
    CHECK("access/rtos-empty-list",
          PRTE_SUCCESS != prte_state_base_set_runtime_options(jdata, "groups=:"));
    pw = getpwnam("nobody");
    if (NULL != pw && 0 != pw->pw_uid && prte_process_info.euid != pw->pw_uid) {
        /* a user is in its own primary group */
        CHECK("access/unlisted-member", !prte_pmix_server_job_permitted(pw->pw_uid, jdata));
        snprintf(spec, sizeof(spec), "groups=%u", (unsigned) pw->pw_gid);
        CHECK("access/rtos-groups", PRTE_SUCCESS == prte_state_base_set_runtime_options(jdata, spec));
        CHECK("access/record-groups", PMIX_SUCCESS == record_cached(jdata));
        CHECK("access/group-member", prte_pmix_server_job_permitted(pw->pw_uid, jdata));
        CHECK("access/users-kept", prte_pmix_server_job_permitted(ACC_LISTED, jdata));
        /* a user's groups, as an allocation request may name them */
        CHECK("access/in-own-group", prte_pmix_server_in_group(pw->pw_uid, pw->pw_gid));
        CHECK("access/not-in-group", !prte_pmix_server_in_group(pw->pw_uid, 3999999));
    } else {
        pw = NULL;
    }
    CHECK("access/root-in-any-group", prte_pmix_server_in_group(0, 3999999));
    CHECK("access/our-user-in-own-group",
          prte_pmix_server_in_group(prte_process_info.euid, prte_process_info.egid));
    if (0 != prte_process_info.euid) {
        CHECK("access/our-user-not-in-group",
              !prte_pmix_server_in_group(prte_process_info.euid, 3999999));
    }
    CHECK("access/no-user-in-no-group", !prte_pmix_server_in_group(PRTE_INVALID_UID, 0));
    PMIX_RELEASE(jdata);

    /* a spawn's PMIX_ACCESS_PERMISSIONS travels with the job's info; the
     * requester's own PMIX_USERID does not */
    jdata = fresh_job();
    PMIX_DATA_ARRAY_CREATE(ids, 1, PMIX_UINT32);
    ((uint32_t *) ids->array)[0] = ACC_LISTED;
    PMIX_INFO_LOAD(&ents[0], PMIX_ACCESS_USERIDS, ids, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(ids);
    PMIX_INFO_LOAD(&ents[1], PMIX_ACCESS_GRPIDS, "0", PMIX_STRING);
    da.type = PMIX_INFO;
    da.size = 2;
    da.array = ents;
    PMIX_INFO_LOAD(&info[0], PMIX_ACCESS_PERMISSIONS, &da, PMIX_DATA_ARRAY);
    id = ACC_STRANGER;
    PMIX_INFO_LOAD(&info[1], PMIX_USERID, &id, PMIX_UINT32);
    CHECK("access/spawn", PRTE_SUCCESS == prte_pmix_xfer_job_info(jdata, info, 2));
    CHECK("access/spawn-cached", cached(jdata, PMIX_ACCESS_PERMISSIONS));
    CHECK("access/spawn-uid-not-cached", !cached(jdata, PMIX_USERID));
    CHECK("access/spawn-record", PMIX_SUCCESS == record_cached(jdata));
    CHECK("access/spawn-listed", prte_pmix_server_job_permitted(ACC_LISTED, jdata));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&ents[0]);
    PMIX_INFO_DESTRUCT(&ents[1]);
    PMIX_RELEASE(jdata);

    /* session operations: who is asking, and nothing else */
    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }
    session = PMIX_NEW(prte_session_t);
    session->owner_uid = ACC_OWNER;
    session->owner_gid = (NULL != pw) ? pw->pw_gid : ACC_OWNGRP;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &owner, PMIX_UINT32);
    CHECK("session/owner", prte_pmix_server_session_permitted(session, &other, info, 1));
    CHECK("session/owner-use", prte_pmix_server_session_usable(session, &other, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    id = 0;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
    CHECK("session/root", prte_pmix_server_session_permitted(session, &other, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    id = prte_process_info.euid;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
    CHECK("session/our-user", prte_pmix_server_session_permitted(session, &other, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    id = ACC_STRANGER;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
    CHECK("session/stranger", !prte_pmix_server_session_permitted(session, &other, info, 1));
    CHECK("session/stranger-use", !prte_pmix_server_session_usable(session, &other, info, 1));
    /* naming the owner's namespace changes nothing - only who is asking */
    PMIX_LOAD_PROCID(&other, "unit-test-access-owner-ns", 0);
    PMIX_LOAD_NSPACE(session->owner, other.nspace);
    CHECK("session/namespace-irrelevant",
          !prte_pmix_server_session_permitted(session, &other, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    if (NULL != pw) {
        /* a member of the owner's group is admitted only when the group was
         * named for the session (PRTE_SESSION_FLAG_GROUP_ACCESS) - not when
         * it was filled in from the requester's own primary group */
        id = (uint32_t) pw->pw_uid;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("session/owner-group-not-named",
              !prte_pmix_server_session_permitted(session, &other, info, 1));
        CHECK("session/owner-group-not-named-use",
              !prte_pmix_server_session_usable(session, &other, info, 1));
        PRTE_FLAG_SET(session, PRTE_SESSION_FLAG_GROUP_ACCESS);
        CHECK("session/owner-group-named-use",
              prte_pmix_server_session_usable(session, &other, info, 1));
        /* ...but may not manage it: what it holds is the owner's to give
         * back or change */
        CHECK("session/owner-group-named-no-manage",
              !prte_pmix_server_session_permitted(session, &other, info, 1));
        CHECK("session/owner-group-named-no-manage-uid",
              !prte_pmix_server_session_permitted_uid(session, pw->pw_uid));
        CHECK("session/owner-group-named-use-uid",
              prte_pmix_server_session_usable_uid(session, pw->pw_uid));
        PRTE_FLAG_UNSET(session, PRTE_SESSION_FLAG_GROUP_ACCESS);
        PMIX_INFO_DESTRUCT(&info[0]);
    }
    CHECK("session/ourselves",
          prte_pmix_server_session_permitted(session, PRTE_PROC_MY_NAME, NULL, 0));
    CHECK("session/unnamed", !prte_pmix_server_session_permitted(session, &other, NULL, 0));
    /* the scheduler, which said so when it connected - whoever it runs as */
    savesched = prte_pmix_server_globals.scheduler;
    PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, "unit-test-access-sched", 0);
    id = ACC_STRANGER;
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
    CHECK("session/scheduler",
          prte_pmix_server_session_permitted(session, &prte_pmix_server_globals.scheduler, info,
                                             1));
    CHECK("session/not-scheduler", !prte_pmix_server_session_permitted(session, &other, info, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    prte_pmix_server_globals.scheduler = savesched;
    PMIX_RELEASE(session);

    /* a requester that may change what the DVM consists of: the scheduler,
     * root, our own user, ourselves - and the users the DVM was started
     * with */
    {
        uint32_t uids[3] = {0, (uint32_t) prte_process_info.euid, ACC_STRANGER};
        const char *labels[3] = {"dvm/root", "dvm/our-user", "dvm/stranger"};
        prte_job_t *dvm;
        int u;

        PMIX_LOAD_PROCID(&other, "unit-test-access-tool", 0);
        for (u = 0; u < 3; u++) {
            PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uids[u], PMIX_UINT32);
            CHECK(labels[u], (2 != u) == prte_pmix_server_dvm_permitted(&other, info, 1));
            PMIX_INFO_DESTRUCT(&info[0]);
        }
        CHECK("dvm/ourselves", prte_pmix_server_dvm_permitted(PRTE_PROC_MY_NAME, NULL, 0));
        CHECK("dvm/unnamed", !prte_pmix_server_dvm_permitted(&other, NULL, 0));
        savesched = prte_pmix_server_globals.scheduler;
        PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, "unit-test-access-sched", 0);
        id = ACC_STRANGER;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("dvm/scheduler",
              prte_pmix_server_dvm_permitted(&prte_pmix_server_globals.scheduler, info, 1));
        CHECK("dvm/not-scheduler", !prte_pmix_server_dvm_permitted(&other, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        /* with no scheduler, an empty name matches nothing */
        PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, NULL, PMIX_RANK_INVALID);
        PMIX_LOAD_PROCID(&other, NULL, 0);
        id = ACC_STRANGER;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("dvm/no-scheduler-empty-name", !prte_pmix_server_dvm_permitted(&other, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        /* the scheduler is its own name exactly: another rank of its
         * namespace, or a wildcard, is not it */
        PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, "unit-test-access-sched", 0);
        CHECK("scheduler/exact", prte_pmix_server_is_scheduler(&prte_pmix_server_globals.scheduler));
        PMIX_LOAD_PROCID(&other, "unit-test-access-sched", 1);
        CHECK("scheduler/other-rank", !prte_pmix_server_is_scheduler(&other));
        PMIX_LOAD_PROCID(&other, "unit-test-access-sched", PMIX_RANK_WILDCARD);
        CHECK("scheduler/wildcard-rank", !prte_pmix_server_is_scheduler(&other));
        CHECK("scheduler/namespace", prte_pmix_server_scheduler_nspace("unit-test-access-sched"));
        CHECK("scheduler/other-namespace",
              !prte_pmix_server_scheduler_nspace("unit-test-access-sched2"));
        id = ACC_STRANGER;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("dvm/scheduler-other-rank", !prte_pmix_server_dvm_permitted(&other, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        /* and nothing may take that namespace as a tool, at any rank - a
         * tool that took it from its environment is told it exists, so it
         * connects again under a name of its own */
        unsigned int savelimit = prte_pmix_server_globals.tool_rank_limit;
        prte_pmix_server_globals.tool_rank_limit = 1048576;
        CHECK("scheduler/tool-may-not-join-its-name",
              PRTE_EXISTS == prte_pmix_server_tool_may_join("unit-test-access-sched", NULL, 0,
                                                            prte_process_info.euid, 0));
        CHECK("scheduler/tool-may-not-join-its-namespace",
              PRTE_EXISTS == prte_pmix_server_tool_may_join("unit-test-access-sched", NULL, 1,
                                                            prte_process_info.euid, 0));
        CHECK("scheduler/tool-may-join-another",
              PRTE_SUCCESS == prte_pmix_server_tool_may_join("unit-test-access-tool", NULL, 0,
                                                             prte_process_info.euid, 0));
        PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, NULL, PMIX_RANK_INVALID);
        CHECK("scheduler/none-reserves-nothing",
              !prte_pmix_server_scheduler_nspace("unit-test-access-sched") &&
              !prte_pmix_server_scheduler_nspace(""));
        prte_pmix_server_globals.tool_rank_limit = savelimit;
        PMIX_LOAD_PROCID(&other, "unit-test-access-tool", 0);
        prte_pmix_server_globals.scheduler = savesched;

        /* the DVM started with --rtos users=: those users too, and only
         * through the DVM's rule - not as members of its job */
        PMIX_LOAD_PROCID(&other, "unit-test-access-tool", 0);
        dvm = fresh_job();
        PMIX_LOAD_NSPACE(dvm->nspace, "unit-test-access-dvm");
        CHECK("dvm/rtos-users",
              PRTE_SUCCESS == prte_state_base_set_runtime_options(dvm, "users=5151"));
        CHECK("dvm/record", PRTE_SUCCESS == prte_pmix_server_access_record_dvm(dvm));
        id = ACC_LISTED;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("dvm/listed", prte_pmix_server_dvm_permitted(&other, info, 1));
        CHECK("dvm/listed-not-job-member", !prte_pmix_server_job_permitted(ACC_LISTED, dvm));
        /* bringing hosts in: a listed user may name hosts, as it may create
         * a session, directly or in a file of them (which is read as that
         * user). Naming an account to reach a host as is refused from
         * anyone, by the parsers, so it is no part of this rule */
        CHECK("grow/listed names hosts", prte_pmix_server_grow_permitted(&other, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        CHECK("grow/root names hosts", prte_pmix_server_grow_permitted_uid(0));
        CHECK("grow/our user names hosts",
              prte_pmix_server_grow_permitted_uid(prte_process_info.euid));
        CHECK("grow/a stranger may not name hosts",
              !prte_pmix_server_grow_permitted_uid(ACC_STRANGER));
        CHECK("grow/a request of our own names hosts",
              prte_pmix_server_grow_permitted(PRTE_PROC_MY_NAME, NULL, 0));
        CHECK("grow/an unnamed request may not",
              !prte_pmix_server_grow_permitted(&other, NULL, 0));
        id = ACC_STRANGER;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("dvm/unlisted", !prte_pmix_server_dvm_permitted(&other, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        if (NULL != pw) {
            /* and groups= - a user is in its own primary group */
            snprintf(spec, sizeof(spec), "groups=%u", (unsigned) pw->pw_gid);
            CHECK("dvm/rtos-groups", PRTE_SUCCESS == prte_state_base_set_runtime_options(dvm, spec));
            CHECK("dvm/record-groups", PRTE_SUCCESS == prte_pmix_server_access_record_dvm(dvm));
            id = (uint32_t) pw->pw_uid;
            PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
            CHECK("dvm/group-member", prte_pmix_server_dvm_permitted(&other, info, 1));
            PMIX_INFO_DESTRUCT(&info[0]);
        }
        prte_pmix_server_access_release_dvm();
        id = ACC_LISTED;
        PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
        CHECK("dvm/released", !prte_pmix_server_dvm_permitted(&other, info, 1));
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_RELEASE(dvm);
    }

    /* the users a scheduler may run as: root, our own user, and the ones
     * prte_pmix_scheduler_uids names - by number or by name */
    {
        char *saveuids = prte_pmix_server_globals.scheduler_uids;
        char list[64];

        CHECK("sched/root", prte_pmix_server_scheduler_permitted(0));
        CHECK("sched/our-user", prte_pmix_server_scheduler_permitted(prte_process_info.euid));
        CHECK("sched/unlisted", !prte_pmix_server_scheduler_permitted(ACC_LISTED));
        snprintf(list, sizeof(list), "%u,root", (unsigned) ACC_LISTED);
        prte_pmix_server_globals.scheduler_uids = list;
        CHECK("sched/resolve", PRTE_SUCCESS == prte_pmix_server_scheduler_uids_resolve());
        CHECK("sched/listed", prte_pmix_server_scheduler_permitted(ACC_LISTED));
        CHECK("sched/still-stranger", !prte_pmix_server_scheduler_permitted(ACC_STRANGER));
        /* the same users, as the PMIX_SERVER_UID list the DVM connects to
         * its scheduler with: root, ours, the listed one, each once (root
         * was listed by name too) */
        {
            char *ul = prte_pmix_server_scheduler_uid_list();
            char want[64];

            if (0 == prte_process_info.euid) {
                snprintf(want, sizeof(want), "0,%u", (unsigned) ACC_LISTED);
            } else {
                snprintf(want, sizeof(want), "0,%u,%u", (unsigned) prte_process_info.euid,
                         (unsigned) ACC_LISTED);
            }
            CHECK("sched/uid-list", NULL != ul && 0 == strcmp(ul, want));
            free(ul);
        }
        snprintf(list, sizeof(list), "prte-unit-no-such-user");
        prte_pmix_server_globals.scheduler_uids = list;
        CHECK("sched/unknown-name", PRTE_SUCCESS != prte_pmix_server_scheduler_uids_resolve());
        CHECK("sched/unknown-cleared", !prte_pmix_server_scheduler_permitted(ACC_LISTED));
        {
            char *ul = prte_pmix_server_scheduler_uid_list();
            char want[32];

            if (0 == prte_process_info.euid) {
                snprintf(want, sizeof(want), "0");
            } else {
                snprintf(want, sizeof(want), "0,%u", (unsigned) prte_process_info.euid);
            }
            CHECK("sched/uid-list-unlisted", NULL != ul && 0 == strcmp(ul, want));
            free(ul);
        }
        prte_pmix_server_globals.scheduler_uids = saveuids;
        (void) prte_pmix_server_scheduler_uids_resolve();
    }

    /* naming a spawn's parent: a process of one's own job, or of a job one
     * may access - a job not known here, only if privileged */
    {
        prte_job_t *pjob;
        pmix_proc_t parent;

        pjob = PMIX_NEW(prte_job_t);
        PMIX_LOAD_NSPACE(pjob->nspace, "unit-test-access-parent");
        prte_set_attribute(&pjob->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &owner,
                           PMIX_UINT32);
        if (PRTE_SUCCESS == prte_set_job_data_object(pjob)) {
            PMIX_LOAD_PROCID(&parent, pjob->nspace, 0);
            PMIX_LOAD_PROCID(&other, "unit-test-access-tool", 0);
            id = ACC_STRANGER;
            PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
            CHECK("parent/stranger", !prte_pmix_server_parent_permitted(&other, info, 1, &parent));
            /* the requester's own job may always be named */
            PMIX_LOAD_PROCID(&parent, other.nspace, 3);
            CHECK("parent/own-job", prte_pmix_server_parent_permitted(&other, info, 1, &parent));
            /* a job nobody here knows */
            PMIX_LOAD_PROCID(&parent, "unit-test-access-nowhere", 0);
            CHECK("parent/unknown-stranger",
                  !prte_pmix_server_parent_permitted(&other, info, 1, &parent));
            /* an empty name is no job at all, not a wildcard */
            PMIX_LOAD_PROCID(&parent, NULL, 0);
            CHECK("parent/empty", !prte_pmix_server_parent_permitted(&other, info, 1, &parent));
            PMIX_INFO_DESTRUCT(&info[0]);
            PMIX_LOAD_PROCID(&parent, pjob->nspace, 0);
            PMIX_INFO_LOAD(&info[0], PMIX_USERID, &owner, PMIX_UINT32);
            CHECK("parent/owner", prte_pmix_server_parent_permitted(&other, info, 1, &parent));
            PMIX_INFO_DESTRUCT(&info[0]);
            id = 0;
            PMIX_INFO_LOAD(&info[0], PMIX_USERID, &id, PMIX_UINT32);
            PMIX_LOAD_PROCID(&parent, "unit-test-access-nowhere", 0);
            CHECK("parent/unknown-root", prte_pmix_server_parent_permitted(&other, info, 1, &parent));
            PMIX_INFO_DESTRUCT(&info[0]);
            CHECK("parent/ourselves",
                  prte_pmix_server_parent_permitted(PRTE_PROC_MY_NAME, NULL, 0, &parent));
            pmix_pointer_array_set_item(prte_job_data, pjob->index, NULL);
        } else {
            CHECK("parent/fixture", false);
        }
        PMIX_RELEASE(pjob);
    }

    /* a user is let go once nothing of theirs is left */
    tool = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(tool->nspace, "unit-test-access-last");
    PRTE_FLAG_SET(tool, PRTE_JOB_FLAG_TOOL);
    tool->uid = ACC_LISTED;
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "unit-test-access-first");
    jdata->uid = ACC_LISTED;
    /* judging the user against a job it does not own makes its record */
    sched = fresh_job();
    (void) prte_pmix_server_job_permitted(ACC_LISTED, sched);
    PMIX_RELEASE(sched);
    if (PRTE_SUCCESS == prte_set_job_data_object(tool) &&
        PRTE_SUCCESS == prte_set_job_data_object(jdata)) {
        prte_pmix_server_access_job_done(jdata->nspace);
        found = false;
        PMIX_LIST_FOREACH (user, &prte_pmix_server_globals.users, pmix_user_t) {
            found = found || (ACC_LISTED == user->uid);
        }
        CHECK("access/user-kept-while-in-use", found);
        pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
        prte_pmix_server_access_job_done(tool->nspace);
        found = false;
        PMIX_LIST_FOREACH (user, &prte_pmix_server_globals.users, pmix_user_t) {
            found = found || (ACC_LISTED == user->uid);
        }
        CHECK("access/user-dropped-when-unused", !found);
        pmix_pointer_array_set_item(prte_job_data, tool->index, NULL);
    } else {
        CHECK("access/user-fixture", false);
    }
    PMIX_RELEASE(tool);
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }
    /* relaying a request: whom a relay may act for, whom we attribute
     * its request to, and what we pass on */
    {
        pmix_info_t rel[4], out[4];
        uint32_t ruid = ACC_LISTED, rgid = ACC_OWNGRP, reqg = 77, v = 0;
        uid_t got = 0;
        size_t nout, k, nuid, ngid, nreq;

        CHECK("relay/same-user-permitted",
              prte_pmix_server_relay_permitted(ACC_LISTED, ACC_LISTED));
        CHECK("relay/own-user-permitted",
              prte_pmix_server_relay_permitted(prte_process_info.euid, 4242));
        CHECK("relay/other-user-refused", !prte_pmix_server_relay_permitted(ACC_LISTED, 4242));

        /* the request is the uid and gid PMIx gave us - the first of each,
         * as PMIx gives only one */
        PMIX_INFO_LOAD(&rel[0], PMIX_USERID, &ruid, PMIX_UINT32);
        PMIX_INFO_LOAD(&rel[1], PMIX_GRPID, &rgid, PMIX_UINT32);
        PMIX_INFO_LOAD(&rel[2], PMIX_REQUESTED_GRPID, &reqg, PMIX_UINT32);
        CHECK("relay/requester-is-the-stamped-uid",
              prte_pmix_server_requester_uid(rel, 3, &got) && ACC_LISTED == got);
        CHECK("relay/requester-group-is-the-stamped-gid",
              (gid_t) ACC_OWNGRP == prte_pmix_server_requester_gid(rel, 3));
        CHECK("relay/requested-group-is-not-the-requesters",
              PRTE_INVALID_GID == prte_pmix_server_requester_gid(&rel[2], 1));
        CHECK("relay/no-uid-no-requester", !prte_pmix_server_requester_uid(&rel[1], 2, &got));
        CHECK("relay/no-group-given", PRTE_INVALID_GID == prte_pmix_server_requester_gid(rel, 1));
        PMIX_INFO_DESTRUCT(&rel[2]);

        /* passing one on: the identity PMIx gave us travels as it is, and
         * the rest with it */
        PMIX_INFO_LOAD(&rel[2], "prte.unit.data", "x", PMIX_STRING);
        PMIX_INFO_LOAD(&rel[3], PMIX_REQUESTED_GRPID, &reqg, PMIX_UINT32);
        nout = prte_pmix_server_relay_copy(out, rel, 4);
        nuid = ngid = nreq = 0;
        for (k = 0; k < nout; k++) {
            if (PMIX_CHECK_KEY(&out[k], PMIX_USERID)) {
                ++nuid;
                v = out[k].value.data.uint32;
            } else if (PMIX_CHECK_KEY(&out[k], PMIX_GRPID)) {
                ++ngid;
                CHECK("relay/stamped-gid-copied-unchanged", ACC_OWNGRP == out[k].value.data.uint32);
            } else if (PMIX_CHECK_KEY(&out[k], PMIX_REQUESTED_GRPID)) {
                ++nreq;
            }
        }
        CHECK("relay/stamped-uid-copied-unchanged", 1 == nuid && ACC_LISTED == v);
        CHECK("relay/stamped-gid-copied-once", 1 == ngid);
        CHECK("relay/requested-group-copied", 1 == nreq);
        CHECK("relay/nothing-added", 4 == nout);
        for (k = 0; k < nout; k++) {
            PMIX_INFO_DESTRUCT(&out[k]);
        }

        /* a requestor the up-call names is not passed on: the caller adds
         * the one it acts for, and two would leave the server to guess */
        {
            pmix_proc_t claimed;
            size_t nreqr = 0, nother = 0;

            PMIX_LOAD_PROCID(&claimed, "prte.unit.someone-else", 3);
            PMIX_INFO_DESTRUCT(&rel[1]);
            PMIX_INFO_LOAD(&rel[1], PMIX_REQUESTOR, &claimed, PMIX_PROC);
            PMIX_INFO_DESTRUCT(&rel[3]);
            PMIX_INFO_LOAD(&rel[3], "prte.unit.other", "x", PMIX_STRING);
            nout = prte_pmix_server_relay_copy(out, rel, 4);
            for (k = 0; k < nout; k++) {
                if (PMIX_CHECK_KEY(&out[k], PMIX_REQUESTOR)) {
                    ++nreqr;
                } else if (PMIX_CHECK_KEY(&out[k], "prte.unit.other")) {
                    ++nother;
                }
            }
            CHECK("relay/requestor-not-copied", 0 == nreqr);
            CHECK("relay/requestor-rest-still-copied", 1 == nother);
            for (k = 0; k < nout; k++) {
                PMIX_INFO_DESTRUCT(&out[k]);
            }
        }
        /* nor is a requester type: PMIx stamps one on a spawn only, and
         * nothing passed on here is a spawn, so it is the sender's word.
         * The pid PMIx stamped goes on with the uid and gid */
        {
            pmix_info_t typ[5], tout[5];
            pid_t rpid = 4321;
            size_t ntype = 0, npid = 0, nid = 0;

            PMIX_INFO_LOAD(&typ[0], PMIX_USERID, &ruid, PMIX_UINT32);
            PMIX_INFO_LOAD(&typ[1], PMIX_GRPID, &rgid, PMIX_UINT32);
            PMIX_INFO_LOAD(&typ[2], PMIX_REQUESTOR_PID, &rpid, PMIX_PID);
            PMIX_INFO_LOAD(&typ[3], PMIX_REQUESTOR_IS_TOOL, NULL, PMIX_BOOL);
            PMIX_INFO_LOAD(&typ[4], PMIX_REQUESTOR_IS_CLIENT, NULL, PMIX_BOOL);
            CHECK("relay/type-keys-known",
                  prte_pmix_server_is_requester_type_key(PMIX_REQUESTOR_IS_TOOL) &&
                  prte_pmix_server_is_requester_type_key(PMIX_REQUESTOR_IS_CLIENT) &&
                  !prte_pmix_server_is_requester_type_key(PMIX_REQUESTOR_PID));
            nout = prte_pmix_server_relay_copy(tout, typ, 5);
            for (k = 0; k < nout; k++) {
                if (prte_pmix_server_is_requester_type_key(tout[k].key)) {
                    ++ntype;
                } else if (PMIX_CHECK_KEY(&tout[k], PMIX_REQUESTOR_PID)) {
                    ++npid;
                    CHECK("relay/pid-copied-unchanged", rpid == tout[k].value.data.pid);
                } else if (PMIX_CHECK_KEY(&tout[k], PMIX_USERID) ||
                           PMIX_CHECK_KEY(&tout[k], PMIX_GRPID)) {
                    ++nid;
                }
            }
            CHECK("relay/requester-type-not-copied", 0 == ntype);
            CHECK("relay/pid-copied", 1 == npid);
            CHECK("relay/type-dropped-identity-kept", 2 == nid && 3 == nout);
            for (k = 0; k < nout; k++) {
                PMIX_INFO_DESTRUCT(&tout[k]);
            }
            for (k = 0; k < 5; k++) {
                PMIX_INFO_DESTRUCT(&typ[k]);
            }
        }
        for (k = 0; k < 4; k++) {
            PMIX_INFO_DESTRUCT(&rel[k]);
        }
    }
    PMIX_RELEASE(jdata);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);
    /* PMIx is finalized in main(), after the frameworks are closed: in an
     * --enable-mca-dso build, finalizing it unloads the component code
     * those frameworks still have to close */
    return failures;
}

/* what the daemon command handler handed filem's job_complete, if anything */
static pmix_nspace_t completed_job;
static void record_job_complete(const pmix_nspace_t job)
{
    PMIX_LOAD_NSPACE(completed_job, job);
}

/* a job-cleanup command for `job`, from `from` */
static void cleanup_cmd(const pmix_proc_t *from, const char *job)
{
    prte_daemon_cmd_flag_t cmd = PRTE_DAEMON_DVM_CLEANUP_JOB_CMD;
    pmix_data_buffer_t *buf;
    pmix_proc_t sender = *from;
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, job);
    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &cmd, 1, PMIX_UINT8);
    (void) PMIx_Data_pack(NULL, buf, &ns, 1, PMIX_PROC_NSPACE);
    prte_daemon_recv(PRTE_SUCCESS, &sender, buf, PRTE_RML_TAG_DAEMON, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}

/*
 * Only the master commands a daemon: directly, or by a broadcast, which
 * grpcomm hands to the command tag as a message from the daemon itself.  A
 * command from any other daemon is ignored.  The job-cleanup command shows
 * it: before anything else, it has filem release what was staged for the
 * job, whether or not this daemon knows the job.
 */
static int test_daemon_commands_from_master(void)
{
    int failures = 0;
    pmix_proc_t save_me = *PRTE_PROC_MY_NAME, save_hnp = *PRTE_PROC_MY_HNP, peer;
    prte_filem_base_job_complete_fn_t save_fn = prte_filem.job_complete;

    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "prted-test-dvm", 3);
    PMIX_LOAD_PROCID(PRTE_PROC_MY_HNP, "prted-test-dvm", 0);
    PMIX_LOAD_PROCID(&peer, "prted-test-dvm", 5);
    prte_filem.job_complete = record_job_complete;

    memset(completed_job, 0, sizeof(completed_job));
    cleanup_cmd(&peer, "prted-test-gone");
    CHECK("a command from another daemon is ignored", '\0' == completed_job[0]);
    cleanup_cmd(PRTE_PROC_MY_HNP, "prted-test-gone");
    CHECK("one from the master is carried out",
          PMIX_CHECK_NSPACE_STRICT(completed_job, "prted-test-gone"));
    memset(completed_job, 0, sizeof(completed_job));
    cleanup_cmd(PRTE_PROC_MY_NAME, "prted-test-gone");
    CHECK("and so is one broadcast to us",
          PMIX_CHECK_NSPACE_STRICT(completed_job, "prted-test-gone"));

    prte_filem.job_complete = save_fn;
    *PRTE_PROC_MY_NAME = save_me;
    *PRTE_PROC_MY_HNP = save_hnp;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_daemon_commands_from_master\n");
    }
    return failures;
}

/* a process-set entry for jdata, as registering the job makes one */
static void add_pset(const char *name, prte_job_t *jdata)
{
    prte_pmix_server_pset_t *pset = PMIX_NEW(prte_pmix_server_pset_t);

    pset->name = strdup(name);
    PMIX_RETAIN(jdata);
    pset->jdata = jdata;
    pmix_list_append(&prte_pmix_server_globals.psets, &pset->super);
}

/*
 * When the DVM declares a job complete, a daemon other than the master lets
 * the job object go - and with it the process-set entries its apps named,
 * each of which holds a reference to the job.  Only the master used to drop
 * those, so on every other daemon the job lived on for the life of the DVM
 * and answered for its pset's members.  Another job's entries stay.
 */
static int test_daemon_job_done(void)
{
    int failures = 0;
    prte_proc_type_t save_type = prte_process_info.proc_type;
    pmix_pointer_array_t *save_jobs = prte_job_data;
    prte_job_t *gone, *stays;
    prte_pmix_server_pset_t *ps;
    pmix_nspace_t ns_gone, ns_stays;
    size_t nstays = 0, ngone = 0;

    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 2, INT_MAX, 2);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);

    PMIX_LOAD_NSPACE(ns_gone, "prted-test-pset-gone");
    PMIX_LOAD_NSPACE(ns_stays, "prted-test-pset-stays");
    gone = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(gone->nspace, ns_gone);
    prte_set_job_data_object(gone);
    stays = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(stays->nspace, ns_stays);
    prte_set_job_data_object(stays);
    /* one job's two apps naming two sets, and the other's one */
    add_pset("prted-test-set-a", gone);
    add_pset("prted-test-set-b", gone);
    add_pset("prted-test-set-c", stays);

    /* the master runs its own job lifecycle: nothing here is its */
    prte_process_info.proc_type = PRTE_PROC_MASTER;
    prte_daemon_job_done(ns_gone);
    CHECK("job done: the master's job is not let go here",
          gone == prte_get_job_data_object(ns_gone));
    CHECK("job done: ...nor its psets",
          3 == pmix_list_get_size(&prte_pmix_server_globals.psets));

    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    prte_daemon_job_done(ns_gone);
    PMIX_LIST_FOREACH (ps, &prte_pmix_server_globals.psets, prte_pmix_server_pset_t) {
        if (ps->jdata == stays) {
            ++nstays;
        } else {
            ++ngone;
        }
    }
    CHECK("job done: a daemon drops the ended job's psets", 0 == ngone);
    CHECK("job done: ...and keeps another job's", 1 == nstays);
    CHECK("job done: ...and the job object is gone",
          NULL == prte_get_job_data_object(ns_gone));
    CHECK("job done: ...and recorded as departed",
          prte_pmix_server_job_has_departed(ns_gone));
    CHECK("job done: the other job is still there",
          stays == prte_get_job_data_object(ns_stays));
    /* and a job the daemon never heard of is no trouble */
    prte_daemon_job_done(ns_gone);
    CHECK("job done: an unknown job changes nothing",
          1 == pmix_list_get_size(&prte_pmix_server_globals.psets));

    /* the other job goes the same way */
    prte_daemon_job_done(ns_stays);
    CHECK("job done: the last pset goes with its job",
          0 == pmix_list_get_size(&prte_pmix_server_globals.psets));
    CHECK("job done: ...and so does the job",
          NULL == prte_get_job_data_object(ns_stays));

    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    PMIX_RELEASE(prte_job_data);
    prte_job_data = save_jobs;
    prte_process_info.proc_type = save_type;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_daemon_job_done\n");
    }
    return failures;
}

/* a group record, as a construct's release makes one, with a member in each
 * of up to two jobs */
static void add_group(const char *name, const char *job1, const char *job2)
{
    prte_pmix_server_pset_t *grp = PMIX_NEW(prte_pmix_server_pset_t);

    grp->name = strdup(name);
    grp->num_members = (NULL == job2) ? 1 : 2;
    PMIX_PROC_CREATE(grp->members, grp->num_members);
    PMIX_LOAD_PROCID(&grp->members[0], job1, 0);
    if (NULL != job2) {
        PMIX_LOAD_PROCID(&grp->members[1], job2, 0);
    }
    pmix_list_append(&prte_pmix_server_globals.groups, &grp->super);
}

static bool have_group(const char *name)
{
    prte_pmix_server_pset_t *grp;

    PMIX_LIST_FOREACH (grp, &prte_pmix_server_globals.groups, prte_pmix_server_pset_t) {
        if (0 == strcmp(grp->name, name)) {
            return true;
        }
    }
    return false;
}

/* the answer to the last query of a process set or group key */
static char *sq_names;
static size_t sq_num;
static size_t sq_members;

static void sq_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                      pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    size_t n;
    PRTE_HIDE_UNUSED_PARAMS(cbdata);

    vq_status = status;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_STRING == info[n].value.type) {
            free(sq_names);
            sq_names = (NULL == info[n].value.data.string) ? NULL
                                                           : strdup(info[n].value.data.string);
        } else if (PMIX_SIZE == info[n].value.type) {
            sq_num = info[n].value.data.size;
        } else if (PMIX_DATA_ARRAY == info[n].value.type &&
                   NULL != info[n].value.data.darray) {
            sq_members = info[n].value.data.darray->size;
        }
    }
    vq_done = true;
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

/* key, asked by a process of user uid, with the set or group named by qualifier */
static pmix_status_t sq_run(const char *key, uint32_t uid, const char *qualifier,
                            const char *name)
{
    pmix_query_t q;
    pmix_proc_t requestor;
    pmix_status_t rc;
    int spins = 0;

    PMIX_QUERY_CONSTRUCT(&q);
    PMIx_Argv_append_nosize(&q.keys, key);
    q.nqual = (NULL == name) ? 1 : 2;
    PMIX_INFO_CREATE(q.qualifiers, q.nqual);
    PMIX_INFO_LOAD(&q.qualifiers[0], PMIX_USERID, &uid, PMIX_UINT32);
    if (NULL != name) {
        PMIX_INFO_LOAD(&q.qualifiers[1], qualifier, name, PMIX_STRING);
    }
    PMIX_LOAD_PROCID(&requestor, "unit-test-sq", 0);
    free(sq_names);
    sq_names = NULL;
    sq_num = SIZE_MAX;
    sq_members = 0;
    vq_status = PMIX_SUCCESS;
    vq_done = false;
    rc = pmix_server_query_fn(&requestor, &q, 1, sq_cbfunc, NULL);
    while (PMIX_SUCCESS == rc && !vq_done && spins < 1000) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_ONCE | PRTE_EVLOOP_NONBLOCK);
        ++spins;
    }
    PMIX_QUERY_DESTRUCT(&q);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    return vq_done ? vq_status : PMIX_ERR_TIMEOUT;
}

/*
 * A process set or a group is told only to those who may access the job of one
 * of its members: its name, its place in the count, and its members.
 */
static int test_query_visible_sets(void)
{
    int failures = 0, n;
    const uint32_t uids[2] = {4242, 7777};
    const uint32_t other = 9999;
    uint32_t dvm = (uint32_t) prte_process_info.euid;
    pmix_pointer_array_t *save_jobs = prte_job_data;
    pmix_nspace_t ns[2];
    prte_job_t *jobs[2];
    prte_pmix_server_pset_t *ps;

    if (uids[0] == dvm || uids[1] == dvm || other == dvm) {
        fprintf(stdout, "SKIP test_query_visible_sets: needs to run as another user\n");
        return 0;
    }
    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    for (n = 0; n < 2; n++) {
        PMIX_LOAD_NSPACE(ns[n], (0 == n) ? "prted-test-sq-a" : "prted-test-sq-b");
        jobs[n] = PMIX_NEW(prte_job_t);
        PMIX_LOAD_NSPACE(jobs[n]->nspace, ns[n]);
        jobs[n]->uid = (uid_t) uids[n];
        jobs[n]->gid = (gid_t) uids[n];
        prte_set_job_data_object(jobs[n]);
        add_pset((0 == n) ? "set-a" : "set-b", jobs[n]);
        ps = (prte_pmix_server_pset_t *) pmix_list_get_last(&prte_pmix_server_globals.psets);
        ps->num_members = 1;
        ps->members = (pmix_proc_t *) calloc(1, sizeof(pmix_proc_t));
        PMIX_LOAD_PROCID(&ps->members[0], ns[n], 0);
    }
    add_group("grp-a", ns[0], NULL);
    add_group("grp-ab", ns[0], ns[1]);

    CHECK("sets: a user is told the names of its own process sets",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_PSET_NAMES, uids[1], NULL, NULL) &&
          NULL != sq_names && 0 == strcmp(sq_names, "set-b"));
    CHECK("sets: ...and counts those",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_NUM_PSETS, uids[1], NULL, NULL) && 1 == sq_num);
    CHECK("sets: ...and is told their members",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_PSET_MEMBERSHIP, uids[1], PMIX_PSET_NAME, "set-b") &&
          1 == sq_members);
    CHECK("sets: ...but not those of another user's",
          PMIX_ERR_NO_PERMISSIONS ==
              sq_run(PMIX_QUERY_PSET_MEMBERSHIP, uids[1], PMIX_PSET_NAME, "set-a") &&
          0 == sq_members);
    CHECK("sets: a user with no job counts none",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_NUM_PSETS, other, NULL, NULL) && 0 == sq_num);
    CHECK("sets: the DVM's user is told all of them",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_PSET_NAMES, dvm, NULL, NULL) &&
          NULL != sq_names && 0 == strcmp(sq_names, "set-a,set-b"));

    CHECK("groups: a user is told the names of those with a member in its job",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_GROUP_NAMES, uids[1], NULL, NULL) &&
          NULL != sq_names && 0 == strcmp(sq_names, "grp-ab"));
    CHECK("groups: ...and counts those",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_NUM_GROUPS, uids[1], NULL, NULL) && 1 == sq_num);
    CHECK("groups: ...and is told all the members of one",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_GROUP_MEMBERSHIP, uids[1], PMIX_GROUP_ID, "grp-ab") &&
          2 == sq_members);
    CHECK("groups: ...but not those of one it has no job in",
          PMIX_ERR_NO_PERMISSIONS ==
              sq_run(PMIX_QUERY_GROUP_MEMBERSHIP, uids[1], PMIX_GROUP_ID, "grp-a") &&
          0 == sq_members);
    CHECK("groups: a user with no job counts none",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_NUM_GROUPS, other, NULL, NULL) && 0 == sq_num);
    CHECK("groups: the DVM's user is told all of them",
          PMIX_SUCCESS == sq_run(PMIX_QUERY_GROUP_NAMES, dvm, NULL, NULL) &&
          NULL != sq_names && 0 == strcmp(sq_names, "grp-a,grp-ab"));

    free(sq_names);
    sq_names = NULL;
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    for (n = 0; n < 2; n++) {
        PMIX_RELEASE(jobs[n]);
    }
    PMIX_RELEASE(prte_job_data);
    prte_job_data = save_jobs;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_query_visible_sets\n");
    }
    return failures;
}

/* what the master answers a job-control request of user uid with, for the set
 * this directive names and up to two members. An accepted one is answered once
 * its broadcast completes, which nothing here waits for. */
static pmix_status_t pr_run(const char *key, uint32_t uid, const void *name,
                            pmix_data_type_t type, const char *first, const char *second)
{
    prte_pmix_server_req_t *req = PMIX_NEW(prte_pmix_server_req_t);
    const char *ns[2] = {first, second};
    pmix_status_t rc;
    size_t n;

    PMIX_LOAD_PROCID(&req->tproc, "unit-test-pr", 0);
    req->copy = true;
    req->ninfo = 2;
    PMIX_INFO_CREATE(req->info, req->ninfo);
    PMIX_INFO_LOAD(&req->info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&req->info[1], key, name, type);
    PMIX_PROC_CREATE(req->procs, 2);
    for (n = 0; n < 2 && NULL != ns[n]; n++) {
        PMIX_LOAD_PROCID(&req->procs[n], ns[n], 0);
        req->nprocs++;
    }
    rc = prte_pmix_server_pset_request(req);
    if (PMIX_SUCCESS != rc) {
        req->nprocs = 2;
        PMIX_RELEASE(req);
    }
    return rc;
}

/* how many members the set of this name has, 0 if there is none */
static size_t pr_members(const char *name)
{
    prte_pmix_server_pset_t *set = prte_pmix_server_pset_find(name);

    return (NULL == set) ? 0 : set->num_members;
}

/*
 * A process set can be defined, and any set deleted, while the DVM runs. The
 * master decides: a name in use is refused, and so is a set over a job its
 * requester may not access, or the deletion of one. The set is found from then
 * on, until it is deleted or the jobs of all its members have ended.
 */
static int test_pset_requests(void)
{
    int failures = 0, n;
    const uint32_t uids[2] = {4242, 7777};
    const char *ns[2] = {"prted-test-pr-a", "prted-test-pr-b"};
    uint32_t dvm = (uint32_t) prte_process_info.euid;
    size_t number = 4242;
    pmix_pointer_array_t *save_jobs = prte_job_data;
    prte_event_base_t *save_base = prte_event_base;
    prte_app_context_t *app;
    prte_job_t *jobs[2];
    pmix_proc_t proc;

    if (uids[0] == dvm || uids[1] == dvm) {
        fprintf(stdout, "SKIP test_pset_requests: needs to run as another user\n");
        return 0;
    }
    /* an accepted request is broadcast from an event. There is nobody to send
     * it to here, so leave those on a base that never runs. */
    prte_event_base = prte_event_base_create();
    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);
    for (n = 0; n < 2; n++) {
        jobs[n] = PMIX_NEW(prte_job_t);
        PMIX_LOAD_NSPACE(jobs[n]->nspace, ns[n]);
        jobs[n]->uid = (uid_t) uids[n];
        jobs[n]->gid = (gid_t) uids[n];
        jobs[n]->state = PRTE_JOB_STATE_RUNNING;
        prte_set_job_data_object(jobs[n]);
    }
    /* the first job was launched with a set */
    app = PMIX_NEW(prte_app_context_t);
    prte_set_attribute(&app->attributes, PRTE_APP_PSET_NAME, PRTE_ATTR_GLOBAL, "launched",
                       PMIX_STRING);
    pmix_pointer_array_set_item(jobs[0]->apps, 0, app);
    add_pset("launched", jobs[0]);

    CHECK("pset request: a name that is not a string is refused",
          PMIX_ERR_BAD_PARAM ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[0], &number, PMIX_SIZE, ns[0], NULL) &&
          PMIX_ERR_BAD_PARAM ==
              pr_run(PMIX_JOB_CTRL_DELETE_PSET, uids[0], &number, PMIX_SIZE, NULL, NULL));
    CHECK("pset request: an empty name is refused",
          PMIX_ERR_BAD_PARAM ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[0], "", PMIX_STRING, ns[0], NULL));
    CHECK("pset request: a set with no members is refused",
          PMIX_ERR_BAD_PARAM ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[0], "ocean", PMIX_STRING, NULL, NULL));
    CHECK("pset request: a set over another user's job is refused",
          PMIX_ERR_NO_PERMISSIONS ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[0], "ocean", PMIX_STRING, ns[0], ns[1]));
    CHECK("pset request: a set over no job there is is refused",
          PMIX_ERR_NOT_FOUND ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, dvm, "ocean", PMIX_STRING, "no-such-job", NULL));
    CHECK("pset request: none of those was recorded", 0 == pr_members("ocean"));

    CHECK("pset request: a set is defined",
          PMIX_SUCCESS ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[0], "ocean", PMIX_STRING, ns[0], NULL) &&
          1 == pr_members("ocean"));
    CHECK("pset request: a name in use is refused, and its set is as it was",
          PMIX_ERR_EXISTS ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, dvm, "ocean", PMIX_STRING, ns[0], ns[1]) &&
          1 == pr_members("ocean"));
    CHECK("pset request: the name of a set given at launch is refused",
          PMIX_ERR_EXISTS ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[0], "launched", PMIX_STRING, ns[0], NULL));
    CHECK("pset request: a job's namespace is refused",
          PMIX_ERR_EXISTS ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[0], ns[1], PMIX_STRING, ns[0], NULL));

    CHECK("pset request: a set that is not there cannot be deleted",
          PMIX_ERR_NOT_FOUND ==
              pr_run(PMIX_JOB_CTRL_DELETE_PSET, dvm, "no-such-set", PMIX_STRING, NULL, NULL));
    CHECK("pset request: nor can another user's",
          PMIX_ERR_NO_PERMISSIONS ==
              pr_run(PMIX_JOB_CTRL_DELETE_PSET, uids[1], "ocean", PMIX_STRING, NULL, NULL) &&
          PMIX_ERR_NO_PERMISSIONS ==
              pr_run(PMIX_JOB_CTRL_DELETE_PSET, uids[1], "launched", PMIX_STRING, NULL, NULL));

    /* changing the members */
    CHECK("pset request: a set is deleted",
          PMIX_SUCCESS ==
              pr_run(PMIX_JOB_CTRL_DELETE_PSET, uids[0], "ocean", PMIX_STRING, NULL, NULL) &&
          0 == pr_members("ocean"));
    CHECK("pset request: ...and defined again with other members",
          PMIX_SUCCESS ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, dvm, "ocean", PMIX_STRING, ns[0], ns[1]) &&
          2 == pr_members("ocean"));
    CHECK("pset request: one with a member in another user's job cannot be deleted",
          PMIX_ERR_NO_PERMISSIONS ==
              pr_run(PMIX_JOB_CTRL_DELETE_PSET, uids[0], "ocean", PMIX_STRING, NULL, NULL) &&
          2 == pr_members("ocean"));

    /* one named at launch */
    CHECK("pset request: a set given at launch is deleted",
          PMIX_SUCCESS ==
              pr_run(PMIX_JOB_CTRL_DELETE_PSET, uids[0], "launched", PMIX_STRING, NULL, NULL) &&
          NULL == prte_pmix_server_pset_find("launched"));
    CHECK("pset request: ...so the job no longer names it",
          !prte_get_attribute(&app->attributes, PRTE_APP_PSET_NAME, NULL, PMIX_STRING));
    CHECK("pset request: ...and the name is free",
          PMIX_SUCCESS ==
              pr_run(PMIX_JOB_CTRL_DEFINE_PSET, uids[1], "launched", PMIX_STRING, ns[1], NULL) &&
          1 == pr_members("launched"));

    /* the jobs end */
    prte_pmix_server_job_departed(jobs[1]->nspace);
    CHECK("pset request: a set goes with the last job of its members",
          0 == pr_members("launched"));
    CHECK("pset request: ...and not before", 2 == pr_members("ocean"));
    prte_pmix_server_job_departed(jobs[0]->nspace);
    CHECK("pset request: ...whichever that is", 0 == pr_members("ocean"));

    /* what goes to the other daemons */
    {
        pmix_data_buffer_t buf;
        pmix_proc_t *members = NULL;
        int32_t num = 0;
        char *name = NULL;

        PMIX_LOAD_PROCID(&proc, ns[0], 3);
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        CHECK("pset request: a set packs",
              PMIX_SUCCESS == prte_pmix_server_pset_pack(&buf, "ocean", &proc, 1));
        CHECK("pset request: ...and unpacks",
              PMIX_SUCCESS == prte_pmix_server_pset_unpack(&buf, &name, &members, &num) &&
              0 == strcmp(name, "ocean") && 1 == num && PMIX_CHECK_PROCID(&members[0], &proc));
        CHECK("pset request: ...and nothing is left",
              PMIX_SUCCESS != prte_pmix_server_pset_unpack(&buf, &name, &members, &num) &&
              NULL == name && NULL == members && 0 == num);
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
    }

    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);
    for (n = 0; n < 2; n++) {
        PMIX_RELEASE(jobs[n]);
    }
    PMIX_RELEASE(prte_job_data);
    prte_job_data = save_jobs;
    prte_event_base = save_base;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_pset_requests\n");
    }
    return failures;
}

/*
 * A job may end without destructing its groups.  A daemon's record of a
 * group goes when the last job with a member in it ends, and not before.
 */
static int test_groups_of_departed_jobs(void)
{
    int failures = 0, n;
    pmix_pointer_array_t *save_jobs = prte_job_data;
    pmix_nspace_t ns[3];
    prte_job_t *jobs[3];

    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 3, INT_MAX, 2);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.groups, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.psets, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.departed_jobs, pmix_list_t);
    for (n = 0; n < 3; n++) {
        PMIX_LOAD_NSPACE(ns[n], (0 == n) ? "prted-test-grp-a"
                                         : (1 == n) ? "prted-test-grp-b" : "prted-test-grp-c");
        jobs[n] = PMIX_NEW(prte_job_t);
        PMIX_LOAD_NSPACE(jobs[n]->nspace, ns[n]);
        prte_set_job_data_object(jobs[n]);
    }
    add_group("only-a", ns[0], NULL);
    add_group("a-and-b", ns[0], ns[1]);
    add_group("only-c", ns[2], NULL);

    /* the job is still in the table as its departure is recorded - and is
     * left there, as it is when something else holds a reference to it */
    prte_pmix_server_job_departed(ns[0]);
    CHECK("groups: an ended job's own group goes", !have_group("only-a"));
    CHECK("groups: one shared with a running job stays", have_group("a-and-b"));
    CHECK("groups: another job's stays", have_group("only-c"));

    prte_pmix_server_job_departed(ns[1]);
    CHECK("groups: a shared one goes with its last job", !have_group("a-and-b"));
    CHECK("groups: ...and another job's still stays", have_group("only-c"));

    prte_pmix_server_job_departed(ns[2]);
    CHECK("groups: none are left with no job running",
          0 == pmix_list_get_size(&prte_pmix_server_globals.groups));

    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.groups);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.psets);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.departed_jobs);
    for (n = 0; n < 3; n++) {
        PMIX_RELEASE(jobs[n]);
    }
    PMIX_RELEASE(prte_job_data);
    prte_job_data = save_jobs;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_groups_of_departed_jobs\n");
    }
    return failures;
}

/* A direct modex is answered for its requester.
 *
 * PMIx asks us about a job that is not registered with it, and takes a
 * success as leave for the requester to have the job's data. So a request
 * is answered here only for a requester the job admits, is left to the
 * daemon hosting the process while we cannot tell, and is never completed
 * by the answer to another requester's. */
static size_t dmdx_ident(pmix_info_t *info, uint32_t uid, const char *nspace, const char *key)
{
    pmix_proc_t who;
    uint32_t gid = uid;

    PMIX_LOAD_PROCID(&who, nspace, 0);
    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_GRPID, &gid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_REQUESTOR, &who, PMIX_PROC);
    PMIX_INFO_LOAD(&info[3], PMIX_REQUIRED_KEY, key, PMIX_STRING);
    return 4;
}

static void answer_dmdx(pmix_proc_t *hnp, pmix_proc_t *target, int room, pmix_status_t st)
{
    pmix_data_buffer_t *buf;
    size_t none = 0;

    PMIX_DATA_BUFFER_CREATE(buf);
    (void) PMIx_Data_pack(NULL, buf, &st, 1, PMIX_STATUS);
    (void) PMIx_Data_pack(NULL, buf, target, 1, PMIX_PROC);
    (void) PMIx_Data_pack(NULL, buf, &room, 1, PMIX_INT);
    (void) PMIx_Data_pack(NULL, buf, &none, 1, PMIX_SIZE);
    pmix_server_dmdx_resp(PRTE_SUCCESS, hnp, buf, PRTE_RML_TAG_DIRECT_MODEX_RESP, NULL);
    PMIX_DATA_BUFFER_RELEASE(buf);
}

static int test_dmodex_requester(void)
{
    static const char *tool = "unit-test-dmdx-tool@1", *tool2 = "unit-test-dmdx-tool@2";
    int failures = 0;
    bool made_array = false;
    pmix_info_t info[DMDX_NREQ][4], acc[2];
    pmix_data_array_t *ids;
    pmix_proc_t target, hnp;
    prte_job_t *jdata;
    prte_proc_t *proc, *dmn;
    prte_node_t *node;
    uint32_t owner = ACC_OWNER;
    size_t n, m;
    pmix_proc_t wild;
    pmix_rank_t gone[2] = {4242, 0}, parent = 0;
    prte_pmix_server_req_t *req = NULL;
    int i;
    struct {
        const char *what;
        uint32_t uid;
        const char *nspace;
        pmix_status_t expect;
    } c[] = {
        {"the job's owner is answered", ACC_OWNER, "unit-test-dmdx-tool@1", PMIX_SUCCESS},
        {"a user on its access list is answered", ACC_LISTED, "unit-test-dmdx-tool@1", PMIX_SUCCESS},
        {"a process of the job is answered", ACC_STRANGER, "unit-test-dmdx-job@1", PMIX_SUCCESS},
        {"any other user is refused", ACC_STRANGER, "unit-test-dmdx-tool@1",
         PMIX_ERR_NO_PERMISSIONS},
    };

    if (NULL == prte_job_data) {
        prte_job_data = PMIX_NEW(pmix_pointer_array_t);
        pmix_pointer_array_init(prte_job_data, 8, INT32_MAX, 8);
        made_array = true;
    }
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);
    PMIX_CONSTRUCT(&prte_pmix_server_globals.local_reqs, pmix_pointer_array_t);
    pmix_pointer_array_init(&prte_pmix_server_globals.local_reqs, 8, INT32_MAX, 8);
    PMIX_LOAD_PROCID(&hnp, PRTE_PROC_MY_NAME->nspace, 0);
    PMIX_LOAD_PROCID(&target, "unit-test-dmdx-job@1", 0);

    /* one process, on a node whose daemon is this one: a request we do not
     * answer is then filed to wait, and sent nowhere */
    jdata = fresh_job();
    PMIX_LOAD_NSPACE(jdata->nspace, target.nspace);
    prte_set_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, PRTE_ATTR_GLOBAL, &owner,
                       PMIX_UINT32);
    dmn = PMIX_NEW(prte_proc_t);
    PMIX_XFER_PROCID(&dmn->name, PRTE_PROC_MY_NAME);
    node = PMIX_NEW(prte_node_t);
    node->name = strdup("unit-test-node");
    node->daemon = dmn;
    proc = PMIX_NEW(prte_proc_t);
    PMIX_XFER_PROCID(&proc->name, &target);
    PMIX_RETAIN(node);
    proc->node = node;
    pmix_pointer_array_set_item(jdata->procs, 0, proc);
    CHECK("dmdx/job-filed", PRTE_SUCCESS == prte_set_job_data_object(jdata));

    /* not registered here yet: we know its owner, and not whom else it
     * admits */
    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    n = dmdx_ident(info[0], ACC_OWNER, tool, PMIX_HOSTNAME);
    (void) pmix_server_dmodex_req_fn(&target, info[0], n, dmdx_cbfunc, (void *) 0);
    dmdx_spin();
    CHECK("the owner of a job not registered yet is answered",
          1 == dmdx_calls[0] && PMIX_SUCCESS == dmdx_status[0] && 0 == dmdx_tracked());
    PMIX_INFO_DESTRUCT(&info[0][0]);
    PMIX_INFO_DESTRUCT(&info[0][1]);
    PMIX_INFO_DESTRUCT(&info[0][2]);
    PMIX_INFO_DESTRUCT(&info[0][3]);

    /* two requests of one requester, one of another user, and one of the
     * first user from another namespace */
    memset(dmdx_calls, 0, sizeof(dmdx_calls));
    (void) dmdx_ident(info[0], ACC_STRANGER, tool, PMIX_HOSTNAME);
    (void) dmdx_ident(info[1], ACC_STRANGER, tool, PMIX_HOSTNAME);
    (void) dmdx_ident(info[2], ACC_LISTED, tool, PMIX_HOSTNAME);
    (void) dmdx_ident(info[3], ACC_STRANGER, tool2, PMIX_HOSTNAME);
    for (n = 0; n < DMDX_NREQ; n++) {
        (void) pmix_server_dmodex_req_fn(&target, info[n], 4, dmdx_cbfunc, (void *) (intptr_t) n);
        dmdx_spin();
    }
    CHECK("anyone else's is left to the hosting daemon",
          0 == dmdx_calls[0] && 0 == dmdx_calls[1] && 0 == dmdx_calls[2] && 0 == dmdx_calls[3] &&
          DMDX_NREQ == dmdx_tracked());
    answer_dmdx(&hnp, &target, 0, PMIX_ERR_NO_PERMISSIONS);
    CHECK("an answer completes the requester's own requests",
          1 == dmdx_calls[0] && 1 == dmdx_calls[1] &&
          PMIX_ERR_NO_PERMISSIONS == dmdx_status[0] && PMIX_ERR_NO_PERMISSIONS == dmdx_status[1]);
    CHECK("...and nobody else's",
          0 == dmdx_calls[2] && 0 == dmdx_calls[3] && 2 == dmdx_tracked());
    answer_dmdx(&hnp, &target, 2, PMIX_SUCCESS);
    CHECK("another user has an answer of its own",
          1 == dmdx_calls[2] && PMIX_SUCCESS == dmdx_status[2] && 0 == dmdx_calls[3]);
    answer_dmdx(&hnp, &target, 3, PMIX_ERR_NO_PERMISSIONS);
    CHECK("...as has another namespace",
          1 == dmdx_calls[3] && PMIX_ERR_NO_PERMISSIONS == dmdx_status[3] && 0 == dmdx_tracked());
    for (n = 0; n < DMDX_NREQ; n++) {
        for (size_t k = 0; k < 4; k++) {
            PMIX_INFO_DESTRUCT(&info[n][k]);
        }
    }

    /* a request for one rank is not completed by the answer for another, nor
     * by one for the job's data */
    {
        parent = proc->parent;
        PMIX_LOAD_PROCID(&wild, target.nspace, PMIX_RANK_WILDCARD);
        CHECK("dmdx/same-target",
              prte_pmix_server_same_target(&target, &target) &&
              prte_pmix_server_same_target(&wild, &wild) &&
              !prte_pmix_server_same_target(&target, &wild) &&
              !prte_pmix_server_same_target(&wild, &target));

        memset(dmdx_calls, 0, sizeof(dmdx_calls));
        (void) dmdx_ident(info[0], ACC_STRANGER, tool, PMIX_HOSTNAME);
        (void) dmdx_ident(info[1], ACC_STRANGER, tool, PMIX_HOSTNAME);
        (void) pmix_server_dmodex_req_fn(&target, info[0], 4, dmdx_cbfunc, (void *) 0);
        dmdx_spin();
        /* as if daemon 7 had the process and had been asked: a second request
         * from the same requester then waits for the same answer */
        for (i = 0; i < prte_pmix_server_globals.local_reqs.size; i++) {
            req = prte_pmix_server_req_find(i, PRTE_PMIX_SERVER_REQ_DMODEX);
            if (NULL != req) {
                req->proxy.rank = 7;
            }
        }
        proc->parent = 7;
        (void) pmix_server_dmodex_req_fn(&target, info[1], 4, dmdx_cbfunc,
                                         (void *) (intptr_t) 1);
        dmdx_spin();
        proc->parent = parent;
        CHECK("dmdx/both-waiting", 2 == dmdx_tracked());
        prte_pmix_server_dmdx_daemons_lost(gone, 1);
        dmdx_spin();
        CHECK("the loss of some other daemon answers nothing",
              0 == dmdx_calls[0] && 0 == dmdx_calls[1] && 2 == dmdx_tracked());
        gone[1] = 7;
        prte_pmix_server_dmdx_daemons_lost(gone, 2);
        dmdx_spin();
        CHECK("the loss of the hosting daemon answers every request it had",
              1 == dmdx_calls[0] && 1 == dmdx_calls[1] &&
              PMIX_ERR_UNREACH == dmdx_status[0] && PMIX_ERR_UNREACH == dmdx_status[1] &&
              0 == dmdx_tracked());
        for (n = 0; n < 2; n++) {
            for (m = 0; m < 4; m++) {
                PMIX_INFO_DESTRUCT(&info[n][m]);
            }
        }
    }

    /* registered: the whole rule is known, and applied here */
    PMIX_DATA_ARRAY_CREATE(ids, 1, PMIX_UINT32);
    ((uint32_t *) ids->array)[0] = ACC_LISTED;
    PMIX_INFO_LOAD(&acc[0], PMIX_USERID, &owner, PMIX_UINT32);
    PMIX_INFO_LOAD(&acc[1], PMIX_ACCESS_USERIDS, ids, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(ids);
    CHECK("dmdx/registered", PMIX_SUCCESS == prte_pmix_server_access_record(jdata, acc, 2));
    PMIX_INFO_DESTRUCT(&acc[0]);
    PMIX_INFO_DESTRUCT(&acc[1]);
    for (n = 0; n < sizeof(c) / sizeof(c[0]); n++) {
        memset(dmdx_calls, 0, sizeof(dmdx_calls));
        (void) dmdx_ident(info[0], c[n].uid, c[n].nspace, PMIX_HOSTNAME);
        (void) pmix_server_dmodex_req_fn(&target, info[0], 4, dmdx_cbfunc, (void *) 0);
        dmdx_spin();
        CHECK(c[n].what,
              1 == dmdx_calls[0] && c[n].expect == dmdx_status[0] && 0 == dmdx_tracked());
        for (size_t k = 0; k < 4; k++) {
            PMIX_INFO_DESTRUCT(&info[0][k]);
        }
    }
    /* a tool's job is never registered, so its owner is the whole rule */
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
    (void) dmdx_ident(info[0], ACC_STRANGER, tool, PMIX_HOSTNAME);
    CHECK("a tool's data is refused to another user",
          PMIX_ERR_NO_PERMISSIONS == prte_pmix_server_data_permitted(info[0], 4, jdata));
    CHECK("a job we know nothing of is not ours to judge",
          PMIX_ERR_NOT_AVAILABLE == prte_pmix_server_data_permitted(info[0], 4, NULL));
    CHECK("a request naming no requester is our own",
          PMIX_SUCCESS == prte_pmix_server_data_permitted(NULL, 0, jdata));
    for (size_t k = 0; k < 4; k++) {
        PMIX_INFO_DESTRUCT(&info[0][k]);
    }

    pmix_pointer_array_set_item(prte_job_data, jdata->index, NULL);
    PMIX_RELEASE(jdata);
    node->daemon = NULL;
    PMIX_RELEASE(node);
    PMIX_RELEASE(dmn);
    PMIX_DESTRUCT(&prte_pmix_server_globals.local_reqs);
    PMIX_LIST_DESTRUCT(&prte_pmix_server_globals.users);
    if (made_array) {
        PMIX_RELEASE(prte_job_data);
        prte_job_data = NULL;
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED test_dmodex_requester\n");
    }
    return failures;
}

int main(void)
{
    int rc, failures = 0, skipped = 0;

    /* the schizo modules pick their option table off prte_tool_actual and
     * put prte_tool_basename in their error text - a tool sets both in
     * main() long before schizo is opened */
    prte_tool_actual = "prterun";
    prte_tool_basename = "prterun";

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }
    rc = prte_event_base_open();
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_event_base_open failed: %d\n", rc);
        prte_finalize();
        return 1;
    }
    /* the directive translator reaches into the rmaps base to parse
     * map-by/rank-by/bind-to, and into the state base for runtime options */
    rc = pmix_mca_base_framework_open(&prte_rmaps_base_framework, PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "rmaps framework open failed: %d\n", rc);
        prte_event_base_close();
        prte_finalize();
        return 1;
    }
    rc = pmix_mca_base_framework_open(&prte_state_base_framework, PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "state framework open failed: %d\n", rc);
        (void) pmix_mca_base_framework_close(&prte_rmaps_base_framework);
        prte_event_base_close();
        prte_finalize();
        return 1;
    }

    /* create_app() runs the cmd line through a schizo personality */
    rc = pmix_mca_base_framework_open(&prte_schizo_base_framework, PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "schizo framework open failed: %d\n", rc);
        (void) pmix_mca_base_framework_close(&prte_state_base_framework);
        (void) pmix_mca_base_framework_close(&prte_rmaps_base_framework);
        prte_event_base_close();
        prte_finalize();
        return 1;
    }
    rc = prte_schizo_base_select();
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "schizo select failed: %d\n", rc);
        (void) pmix_mca_base_framework_close(&prte_schizo_base_framework);
        (void) pmix_mca_base_framework_close(&prte_state_base_framework);
        (void) pmix_mca_base_framework_close(&prte_rmaps_base_framework);
        prte_event_base_close();
        prte_finalize();
        return 1;
    }

    failures += test_request_tracker();
    failures += test_departed_jobs();
    failures += test_dmodex_job_wait();
    failures += test_monitor_accounting();
    failures += test_monitor_targets();
    failures += test_connections();
    failures += test_connection_fate_sharing();
    failures += test_tool_spawn_parent();
    failures += test_tool_registration();
    failures += test_client_pid();
    failures += test_query_qualifiers();
    failures += test_query_visible_nodes();
    failures += test_query_held_until_ready();
    failures += test_query_inventory();
    failures += test_node_resources_check();
    failures += test_resource_block_no_scheduler();
    failures += test_group_left();
    failures += test_prefix_normalization();
    failures += test_singleton_id();
    failures += test_appfile();
    failures += test_xfer_job_info();
    failures += test_connect_endpt();
    failures += test_xfer_app();
    failures += test_job_info_cache();
    failures += test_session_time();
    failures += test_rndz_id();
    failures += test_directive_distribution();
    failures += test_membind_distribution();
    failures += test_xfer_membind();
    failures += test_membind_unbound();
    failures += test_prefix_conflicts();
    failures += test_nprocs();
    failures += test_job_wide_options();
    failures += test_uint_option();
    failures += test_common_cli();
    failures += test_envar_order(&skipped);
    failures += test_envar_order_permutations(&skipped);
    failures += test_envar_order_mpmd(&skipped);
    failures += test_access();
    failures += test_run_as();
    /* it packs what it would broadcast, which needs the PMIx that
     * test_access() leaves up */
    failures += test_connection_departures();
    /* the answers are unpacked from buffers, which needs PMIx up too */
    failures += test_request_kinds();
    failures += test_relayed_session_ctrl();
    failures += test_dmodex_requester();
    failures += test_nidmap_decode();
    failures += test_daemon_commands_from_master();
    failures += test_daemon_job_done();
    failures += test_groups_of_departed_jobs();
    failures += test_query_visible_sets();
    failures += test_pset_requests();

    (void) pmix_mca_base_framework_close(&prte_schizo_base_framework);
    (void) pmix_mca_base_framework_close(&prte_state_base_framework);
    (void) pmix_mca_base_framework_close(&prte_rmaps_base_framework);
    prte_event_base_close();
    /* test_access() brought PMIx up as a tool - only now, with nothing of
     * ours left to close, can it be taken down */
    if (PMIx_Initialized()) {
        (void) PMIx_tool_finalize();
    }
    prte_finalize();

    if (0 < skipped) {
        fprintf(stdout,
                "NOTE: %d envar-ordering case(s) skipped - this PMIx predates "
                "PMIX_CAP_CLI_ORDER,\n      so create_app() cannot order a "
                "directive repeated after another intervened.\n"
                "      Build against a PMIx that has the capability to check "
                "those cases.\n",
                skipped);
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED all prted unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d prted unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
