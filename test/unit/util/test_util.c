/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for src/util -- PRRTE's internal utility layer.
 *
 * Almost everything here is a pure function of its arguments, which is why
 * it is worth testing and also why it never was: the callers are launch,
 * routing and mapping paths that need a live DVM, so a defect in the helper
 * only ever showed up as strange behavior three subsystems away. Each group
 * below pins down one of those helpers, and each one of them is here because
 * this review found a defect in it:
 *
 *  - prte_util_compare_name_fields() compared namespaces by *length*. PRRTE
 *    hands out namespaces that differ only in a trailing job number, so rank
 *    N of one job compared EQUAL to rank N of every sibling job in the same
 *    DVM -- and that function is how errmgr/prted asks "is this proc me?",
 *    how iof/prted finds the proc whose stdin it holds, and how oob/tcp
 *    breaks a simultaneous-connect tie.
 *
 *  - prte_util_print_job_family(), prte_util_print_local_jobid() and
 *    prte_util_convert_string_to_process_name() each punched a temporary
 *    '\0' into the caller's namespace. The argument is normally a live
 *    jdata->nspace, so the truncation was visible to any other thread that
 *    read the name in that window -- and is undefined behavior outright for
 *    a string literal.
 *
 *  - prte_strerror() and the four state-name functions are the only way an
 *    error or a state is ever reported to a user, and a code with no entry
 *    prints "Unknown error" from PRTE_ERROR_LOG(). Five codes had no entry.
 *    test_error_strings() sweeps the whole numeric range rather than a
 *    hand-kept list, so the next code added without a string fails here.
 *
 *  - prte_attr_key_to_str() had a key returning another key's name (a
 *    copy/paste), which no test could see because each string is only ever
 *    printed. Checking that the names are *unique* across the whole key
 *    space catches that class directly.
 *
 *  - prte_attr_load()/prte_attr_unload() round-trip every attribute PRRTE
 *    stores. Reloading a PMIX_ENVAR attribute freed the old strings but only
 *    reassigned the fields the new value happened to supply, leaving a
 *    pointer to freed storage for the destructor to free again.
 *
 *  - prte_util_add_dash_host_nodes() carried its per-token slot state across
 *    tokens, so "--host a:*,b" handed b the auto-detect marker and gave it
 *    zero slots.
 *
 *  - the hostfile parser left its FILE* open and the flex buffer live on
 *    every error path, so the next hostfile parsed in the same process
 *    resumed in the middle of the failed one.
 *
 *  - prte_util_filter_hostfile_nodes() stopped recognizing an allocated node
 *    once its daemon reported a different hostname for it, because the node
 *    matcher only looked at the second node's aliases when the first node had
 *    aliases of its own -- and the node parsed out of the hostfile, which is
 *    always passed first, never has any. A hostfile naming nodes by address
 *    launched once and then failed to map.
 *
 * What is deliberately NOT here: session_dir (creates directories under
 * the real tmpdir), stacktrace (installs signal handlers), daemon_init
 * (forks), and the parts of nidmap that need a populated DVM. Those belong
 * to the live smoke test and to contrib/dockerswarm.
 */

#include "prte_config.h"

#include <limits.h>
#include <stdio.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "constants.h"
#include "types.h"

#include "src/class/pmix_pointer_array.h"
#include "src/mca/plm/plm_types.h"
#include "src/mca/rmaps/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/util/attr.h"
#include "src/util/dash_host/dash_host.h"
#include "src/util/error.h"
#include "src/util/error_strings.h"
#include "src/util/hostfile/hostfile.h"
#include "src/util/name_fns.h"
#include "src/util/prte_json_scan.h"
#include "src/util/prte_json_window.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/proc_info.h"
#include "src/util/sys_limits.h"

extern int test_hostfile_corpus(void);
extern int test_rankfile_corpus(void);
extern int test_textfile(void);
extern int test_dvm_key(void);
extern int test_session_dir(void);
extern int test_output_file(void);
extern int test_config_file(void);
extern int test_child(void);

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* ------------------------------------------------------------------ */
/* name_fns                                                           */
/* ------------------------------------------------------------------ */

static int test_compare_name_fields(void)
{
    int failures = 0;
    pmix_proc_t a, b, wild;

    /* Two namespaces of the SAME LENGTH but different content. This is not a
     * contrived case: every job in a DVM is named "<dvm>@<n>", so these are
     * the first two jobs a single prte launches. */
    PMIX_LOAD_PROCID(&a, "prterun-node01-1234@1", 0);
    PMIX_LOAD_PROCID(&b, "prterun-node01-1234@2", 0);
    CHECK("same-length nspaces are not equal",
          PRTE_EQUAL != prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, &b));
    CHECK("nspace comparison is antisymmetric",
          prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, &b)
              != prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &b, &a));
    /* ...and it orders them, so the oob tie-break has a winner */
    CHECK("lower nspace loses",
          PRTE_VALUE2_GREATER == prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, &b));
    CHECK("higher nspace wins",
          PRTE_VALUE1_GREATER == prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &b, &a));

    /* identical names really are equal */
    PMIX_LOAD_PROCID(&b, "prterun-node01-1234@1", 0);
    CHECK("identical names are equal",
          PRTE_EQUAL == prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, &b));

    /* same job, different rank */
    b.rank = 1;
    CHECK("rank orders within a job",
          PRTE_VALUE2_GREATER == prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, &b));
    CHECK("jobid-only comparison ignores rank",
          PRTE_EQUAL == prte_util_compare_name_fields(PRTE_NS_CMP_JOBID, &a, &b));
    CHECK("vpid-only comparison ignores nspace",
          PRTE_VALUE2_GREATER == prte_util_compare_name_fields(PRTE_NS_CMP_VPID, &a, &b));

    /* a namespace of a different length still compares */
    PMIX_LOAD_PROCID(&b, "prterun-node01-1234@10", 0);
    CHECK("differing-length nspaces are not equal",
          PRTE_EQUAL != prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, &b));

    /* wildcards, when asked for */
    PMIX_LOAD_PROCID(&wild, NULL, PMIX_RANK_WILDCARD);
    CHECK("wildcard matches with CMP_WILD",
          PRTE_EQUAL == prte_util_compare_name_fields(PRTE_NS_CMP_ALL | PRTE_NS_CMP_WILD,
                                                      &a, &wild));
    CHECK("wildcard does not match without CMP_WILD",
          PRTE_EQUAL != prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, &wild));

    /* NULL handling */
    CHECK("both NULL is equal", PRTE_EQUAL == prte_util_compare_name_fields(PRTE_NS_CMP_ALL,
                                                                           NULL, NULL));
    CHECK("NULL loses to a name",
          PRTE_VALUE2_GREATER == prte_util_compare_name_fields(PRTE_NS_CMP_ALL, NULL, &a));
    CHECK("a name beats NULL",
          PRTE_VALUE1_GREATER == prte_util_compare_name_fields(PRTE_NS_CMP_ALL, &a, NULL));

    return failures;
}

/*
 * A signal names its targets by job and rank, and each daemon signals the
 * local procs they name. Only the first target's job used to be signalled,
 * and a target naming one rank signalled the whole of its job.
 */
static int test_proc_targeted(void)
{
    int failures = 0;
    pmix_proc_t t[3], p;

    PMIX_LOAD_PROCID(&t[0], "sig.job1", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&t[1], "sig.job2", 3);
    PMIX_LOAD_PROCID(&t[2], "sig.job3", 0);

    PMIX_LOAD_PROCID(&p, "sig.job1", 7);
    CHECK("targeted: any rank of a job named whole", prte_util_proc_targeted(t, 3, &p));
    PMIX_LOAD_PROCID(&p, "sig.job2", 3);
    CHECK("targeted: the rank named", prte_util_proc_targeted(t, 3, &p));
    PMIX_LOAD_PROCID(&p, "sig.job2", 2);
    CHECK("targeted: not another rank of that job", !prte_util_proc_targeted(t, 3, &p));
    PMIX_LOAD_PROCID(&p, "sig.job3", 0);
    CHECK("targeted: a later target's job, not only the first's",
          prte_util_proc_targeted(t, 3, &p));
    PMIX_LOAD_PROCID(&p, "sig.job4", 0);
    CHECK("targeted: not a job none names", !prte_util_proc_targeted(t, 3, &p));
    CHECK("targeted: no targets name every proc", prte_util_proc_targeted(NULL, 0, &p));
    /* an empty nspace in a target is no job at all, not every job */
    PMIX_LOAD_PROCID(&t[0], NULL, PMIX_RANK_WILDCARD);
    CHECK("targeted: an empty nspace names nothing", !prte_util_proc_targeted(t, 1, &p));
    /* a prefix of a job's name is not that job */
    PMIX_LOAD_PROCID(&t[0], "sig.job", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&p, "sig.job1", 0);
    CHECK("targeted: a job's name is matched whole", !prte_util_proc_targeted(t, 1, &p));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_proc_targeted\n");
    }
    return failures;
}

static int test_name_printing(void)
{
    int failures = 0;
    pmix_nspace_t job;
    pmix_proc_t proc;
    char *str = NULL;
    int rc;

    /* the printers must not modify what they are handed */
    PMIX_LOAD_NSPACE(job, "prterun-node01-1234@7");
    CHECK("job family strips the local jobid",
          0 == strcmp("prterun-node01-1234", prte_util_print_job_family(job)));
    CHECK("print_job_family does not modify its argument",
          0 == strcmp("prterun-node01-1234@7", job));
    CHECK("local jobid is the part after the @",
          0 == strcmp("7", prte_util_print_local_jobid(job)));
    CHECK("print_local_jobid does not modify its argument",
          0 == strcmp("prterun-node01-1234@7", job));

    /* a name with no '@' is not a PRRTE job - it comes back whole */
    PMIX_LOAD_NSPACE(job, "someones-nspace");
    CHECK("non-PRRTE nspace passes through job family",
          0 == strcmp("someones-nspace", prte_util_print_job_family(job)));

    /* the ring of buffers has to give distinct answers for distinct
     * arguments used in one printf - that is its whole reason to exist */
    {
        pmix_proc_t p1, p2;
        char *s1, *s2;
        PMIX_LOAD_PROCID(&p1, "nspace-one", 1);
        PMIX_LOAD_PROCID(&p2, "nspace-two", 2);
        s1 = prte_util_print_name_args(&p1);
        s2 = prte_util_print_name_args(&p2);
        CHECK("two names in flight do not share a buffer", s1 != s2);
        CHECK("first name survived the second", NULL != strstr(s1, "nspace-one"));
        CHECK("second name is correct", NULL != strstr(s2, "nspace-two"));
    }

    /* NULL is safe */
    CHECK("NULL name prints a placeholder", NULL != prte_util_print_name_args(NULL));

    /* string <-> proc conversion, and the input must survive it */
    {
        const char *fixed = "prterun-node01-1234@7.5";
        char buf[64];

        pmix_strncpy(buf, fixed, sizeof(buf) - 1);
        rc = prte_util_convert_string_to_process_name(&proc, buf);
        CHECK("convert_string_to_process_name succeeds", PRTE_SUCCESS == rc);
        CHECK("nspace parsed", 0 == strcmp("prterun-node01-1234@7", proc.nspace));
        CHECK("rank parsed", 5 == proc.rank);
        CHECK("convert_string_to_process_name does not modify its argument",
              0 == strcmp(fixed, buf));

        /* a string with no '.' is not a process name */
        rc = prte_util_convert_string_to_process_name(&proc, "no-rank-here");
        CHECK("a name with no rank is rejected", PRTE_SUCCESS != rc);
        rc = prte_util_convert_string_to_process_name(&proc, NULL);
        CHECK("a NULL name is rejected", PRTE_SUCCESS != rc);
    }

    /* round trip */
    PMIX_LOAD_PROCID(&proc, "prterun-node01-1234@7", 5);
    rc = prte_util_convert_process_name_to_string(&str, &proc);
    CHECK("convert_process_name_to_string succeeds", PRTE_SUCCESS == rc);
    if (NULL != str) {
        pmix_proc_t back;
        CHECK("round trip parses back",
              PRTE_SUCCESS == prte_util_convert_string_to_process_name(&back, str));
        CHECK("round trip preserves nspace", 0 == strcmp(proc.nspace, back.nspace));
        CHECK("round trip preserves rank", proc.rank == back.rank);
        free(str);
        str = NULL;
    }

    /* the version string builder - the interesting cases are the ones with
     * nothing to say, since it used to strdup(NULL) or read uninitialized
     * stack for them */
    str = prte_util_make_version_string("all", 3, 1, 0, NULL, NULL);
    CHECK("version 'all' renders", NULL != str && 0 == strcmp("3.1.0", str));
    free(str);
    str = prte_util_make_version_string("major", 3, 1, 0, NULL, NULL);
    CHECK("version 'major' renders", NULL != str && 0 == strcmp("3", str));
    free(str);
    str = prte_util_make_version_string("greek", 3, 1, 0, NULL, NULL);
    CHECK("version 'greek' with no greek is empty, not a crash",
          NULL != str && 0 == strlen(str));
    free(str);
    str = prte_util_make_version_string("nonsense", 3, 1, 0, NULL, NULL);
    CHECK("an unrecognized scope yields an empty string, not junk",
          NULL != str && 0 == strlen(str));
    free(str);

    return failures;
}

/* ------------------------------------------------------------------ */
/* error.c and error_strings.c                                        */
/* ------------------------------------------------------------------ */

/*
 * Sweep the two contiguous error-code ranges. Every code that constants.h
 * assigns must have a prte_strerror() entry, because PRTE_ERROR_LOG() is the
 * only report a user ever gets for most of them. The offsets listed here are
 * the ones constants.h deliberately skips; keeping them explicit means both
 * "added a code and forgot the string" and "reused a skipped offset" (which
 * the coding rules call out by name) show up as a failure here.
 */
/* The code list is one contiguous run of offsets from PRTE_ERR_BASE, with a
 * deliberate hole between the two groups (see constants.h): offsets 1..72
 * are the codes mirrored from PMIx, 101.. are PRRTE's own. Nothing is
 * assigned in between. */
#define GROUP1_LAST  72  /* PRTE_OPERATION_SUCCEEDED */
#define GROUP2_FIRST 101 /* PRTE_ERR_RECV_LESS_THAN_POSTED */
/* The end of the list is NOT written out here. It used to be -- as "155 /
 * PRTE_ERR_SLURM_SHRINK_FAILURE" -- and it stayed that way when
 * PRTE_ERR_PRELOAD_CONFLICT was appended at offset 156, so this sweep, whose
 * entire job is to catch a code that was added without a string, stopped one
 * short of the code most likely to be missing one. It now derives from
 * PRTE_ERR_MAX in constants.h, and test_error_bound() below fails if that
 * bound has gone stale in either direction. */
#define GROUP2_LAST  (PRTE_ERR_BASE - PRTE_ERR_MAX - 1)

static int test_error_strings(void)
{
    int failures = 0;
    int off;
    const char *s;

    CHECK("success has a string", 0 == strcmp("Success", prte_strerror(PRTE_SUCCESS)));

    for (off = 1; off <= GROUP2_LAST; off++) {
        if (off > GROUP1_LAST && off < GROUP2_FIRST) {
            continue; /* the reserved hole between the groups */
        }
        s = prte_strerror(PRTE_ERR_BASE - off);
        if (NULL == s || 0 == strcmp("Unknown error", s)) {
            fprintf(stderr, "FAIL [strerror]: PRTE_ERR_BASE - %d has no string\n", off);
            failures++;
        }
    }
    /* an offset in the reserved hole must stay unassigned - if it acquires a
     * string, somebody put a code there without saying so */
    CHECK("the reserved hole stays unassigned",
          0 == strcmp("Unknown error", prte_strerror(PRTE_ERR_BASE - (GROUP1_LAST + 1))));
    /* and something well outside the range is still handled */
    CHECK("an unknown code is reported as unknown",
          0 == strcmp("Unknown error", prte_strerror(PRTE_ERR_BASE - 1000)));

    /* PRTE_ERR_SILENT must never be logged - PRTE_ERROR_LOG() suppresses it -
     * but it still needs a name for anything that prints it directly */
    CHECK("silent has a string", NULL != prte_strerror(PRTE_ERR_SILENT));

    return failures;
}

/* The sweep above is only as good as the bound it runs to, and a bound is
 * exactly the kind of thing that goes stale without anyone noticing -- this
 * one did, the first time a code was appended after it was written, and the
 * result was a sweep that quietly stopped short of the newest code.
 *
 * So check the bound itself. prte_strerror() is the oracle: PRTE_ERR_MAX is
 * one past the end, so the offset just inside it must be a real named code
 * and PRTE_ERR_MAX itself must not be. That catches both directions --
 * appending a code and forgetting to bump the bound, and bumping the bound
 * past the last code.
 */
static int test_error_bound(void)
{
    int failures = 0;

    CHECK("the bound is not stale (a code was added without bumping it)",
          0 != strcmp("Unknown error", prte_strerror(PRTE_ERR_MAX + 1)));
    CHECK("the bound is not past the end (nothing is assigned at it)",
          0 == strcmp("Unknown error", prte_strerror(PRTE_ERR_MAX)));

    /* and it really is one past the end of the run the sweep walks */
    CHECK("the bound agrees with the sweep", (PRTE_ERR_BASE - GROUP2_LAST) == (PRTE_ERR_MAX + 1));

    return failures;
}

/*
 * The state-name functions.
 *
 * A numeric sweep is not possible here: unlike the error codes, the state
 * families are #defines with large intentional holes, and reserved-but-unused
 * values must NOT acquire names. So each family is listed explicitly, which
 * buys three checks the code base has no other way to make:
 *
 *   - every state has a name (the coding rules require it: an unnamed state
 *     surfaces to the user as "UNKNOWN STATE!" from --display-map,
 *     --report-state and every errmgr diagnostic);
 *   - no two states share a name (a copy/paste in the switch);
 *   - no two states share a *value*, which the coding rules call out by name
 *     as "a miserable bug to track down" because it silently makes two
 *     distinct states compare equal. The header's numbering already skips
 *     some offsets, and nothing but this check stops a new state from
 *     claiming one that is taken.
 *
 * Adding a state means adding it here too.
 */
typedef struct {
    const char *sym;
    int value;
} state_entry_t;

#define ST(x) {#x, (int) (x)}

static const state_entry_t job_states[] = {
    ST(PRTE_JOB_STATE_UNDEF),          ST(PRTE_JOB_STATE_INIT),
    ST(PRTE_JOB_STATE_INIT_COMPLETE),  ST(PRTE_JOB_STATE_ALLOCATE),
    ST(PRTE_JOB_STATE_ALLOCATION_COMPLETE), ST(PRTE_JOB_STATE_MAP),
    ST(PRTE_JOB_STATE_MAP_COMPLETE),   ST(PRTE_JOB_STATE_SYSTEM_PREP),
    ST(PRTE_JOB_STATE_LAUNCH_DAEMONS), ST(PRTE_JOB_STATE_DAEMONS_LAUNCHED),
    ST(PRTE_JOB_STATE_DAEMONS_REPORTED), ST(PRTE_JOB_STATE_VM_READY),
    ST(PRTE_JOB_STATE_LAUNCH_APPS),    ST(PRTE_JOB_STATE_SEND_LAUNCH_MSG),
    ST(PRTE_JOB_STATE_RUNNING),        ST(PRTE_JOB_STATE_SUSPENDED),
    ST(PRTE_JOB_STATE_REGISTERED),     ST(PRTE_JOB_STATE_LOCAL_LAUNCH_COMPLETE),
    ST(PRTE_JOB_STATE_READY_FOR_DEBUG), ST(PRTE_JOB_STATE_STARTED),
    ST(PRTE_JOB_STATE_UNTERMINATED),   ST(PRTE_JOB_STATE_TERMINATED),
    ST(PRTE_JOB_STATE_NOTIFY_COMPLETED), ST(PRTE_JOB_STATE_NOTIFIED),
    ST(PRTE_JOB_STATE_ALL_JOBS_COMPLETE), ST(PRTE_JOB_STATE_ERROR),
    ST(PRTE_JOB_STATE_KILLED_BY_CMD),  ST(PRTE_JOB_STATE_ABORTED),
    ST(PRTE_JOB_STATE_FAILED_TO_START), ST(PRTE_JOB_STATE_ABORTED_BY_SIG),
    ST(PRTE_JOB_STATE_ABORTED_WO_SYNC), ST(PRTE_JOB_STATE_COMM_FAILED),
    ST(PRTE_JOB_STATE_SENSOR_BOUND_EXCEEDED), ST(PRTE_JOB_STATE_CALLED_ABORT),
    ST(PRTE_JOB_STATE_HEARTBEAT_FAILED), ST(PRTE_JOB_STATE_NEVER_LAUNCHED),
    ST(PRTE_JOB_STATE_ABORT_ORDERED),  ST(PRTE_JOB_STATE_NON_ZERO_TERM),
    ST(PRTE_JOB_STATE_FAILED_TO_LAUNCH), ST(PRTE_JOB_STATE_FORCED_EXIT),
    ST(PRTE_JOB_STATE_DAEMONS_TERMINATED), ST(PRTE_JOB_STATE_SILENT_ABORT),
    ST(PRTE_JOB_STATE_REPORT_PROGRESS), ST(PRTE_JOB_STATE_ALLOC_FAILED),
    ST(PRTE_JOB_STATE_MAP_FAILED),     ST(PRTE_JOB_STATE_CANNOT_LAUNCH),
    ST(PRTE_JOB_STATE_FILES_POSN_FAILED), ST(PRTE_JOB_STATE_WAITING_FOR_DAEMONS),
    ST(PRTE_JOB_STATE_FT_CHECKPOINT),  ST(PRTE_JOB_STATE_FT_CONTINUE),
    ST(PRTE_JOB_STATE_FT_RESTART),     ST(PRTE_JOB_STATE_ANY),
};

static const state_entry_t proc_states[] = {
    ST(PRTE_PROC_STATE_UNDEF),         ST(PRTE_PROC_STATE_INIT),
    ST(PRTE_PROC_STATE_RESTART),       ST(PRTE_PROC_STATE_TERMINATE),
    ST(PRTE_PROC_STATE_RUNNING),       ST(PRTE_PROC_STATE_REGISTERED),
    ST(PRTE_PROC_STATE_IOF_COMPLETE),  ST(PRTE_PROC_STATE_WAITPID_FIRED),
    ST(PRTE_PROC_STATE_MODEX_READY),   ST(PRTE_PROC_STATE_READY_FOR_DEBUG),
    ST(PRTE_PROC_STATE_UNTERMINATED),  ST(PRTE_PROC_STATE_TERMINATED),
    ST(PRTE_PROC_STATE_ERROR),         ST(PRTE_PROC_STATE_KILLED_BY_CMD),
    ST(PRTE_PROC_STATE_ABORTED),       ST(PRTE_PROC_STATE_FAILED_TO_START),
    ST(PRTE_PROC_STATE_ABORTED_BY_SIG), ST(PRTE_PROC_STATE_TERM_WO_SYNC),
    ST(PRTE_PROC_STATE_COMM_FAILED),   ST(PRTE_PROC_STATE_SENSOR_BOUND_EXCEEDED),
    ST(PRTE_PROC_STATE_CALLED_ABORT),  ST(PRTE_PROC_STATE_HEARTBEAT_FAILED),
    ST(PRTE_PROC_STATE_MIGRATING),     ST(PRTE_PROC_STATE_CANNOT_RESTART),
    ST(PRTE_PROC_STATE_TERM_NON_ZERO), ST(PRTE_PROC_STATE_FAILED_TO_LAUNCH),
    ST(PRTE_PROC_STATE_UNABLE_TO_SEND_MSG), ST(PRTE_PROC_STATE_LIFELINE_LOST),
    ST(PRTE_PROC_STATE_NO_PATH_TO_TARGET), ST(PRTE_PROC_STATE_FAILED_TO_CONNECT),
    ST(PRTE_PROC_STATE_PEER_UNKNOWN),  ST(PRTE_PROC_STATE_ANY),
};

static const state_entry_t node_states[] = {
    ST(PRTE_NODE_STATE_UNDEF),   ST(PRTE_NODE_STATE_UNKNOWN),
    ST(PRTE_NODE_STATE_DOWN),    ST(PRTE_NODE_STATE_UP),
    ST(PRTE_NODE_STATE_REBOOT),  ST(PRTE_NODE_STATE_DO_NOT_USE),
    ST(PRTE_NODE_STATE_NOT_INCLUDED), ST(PRTE_NODE_STATE_ADDED),
};

static const state_entry_t app_states[] = {
    ST(PRTE_APP_STATE_UNDEF),      ST(PRTE_APP_STATE_INIT),
    ST(PRTE_APP_STATE_ALL_MAPPED), ST(PRTE_APP_STATE_RUNNING),
    ST(PRTE_APP_STATE_COMPLETED),
};

static int check_state_family(const char *what, const state_entry_t *tbl, size_t n,
                              const char *(*to_str)(int))
{
    int failures = 0;
    size_t i, j;

    for (i = 0; i < n; i++) {
        const char *s = to_str(tbl[i].value);

        if (NULL == s || 0 == strcmp("UNKNOWN STATE!", s)) {
            fprintf(stderr, "FAIL [%s]: %s (%d) has no name\n", what, tbl[i].sym,
                    tbl[i].value);
            failures++;
            continue;
        }
        for (j = 0; j < i; j++) {
            if (tbl[j].value == tbl[i].value) {
                fprintf(stderr, "FAIL [%s]: %s and %s share the value %d\n", what,
                        tbl[j].sym, tbl[i].sym, tbl[i].value);
                failures++;
            }
            if (0 == strcmp(to_str(tbl[j].value), s)) {
                fprintf(stderr, "FAIL [%s]: %s and %s both render as \"%s\"\n", what,
                        tbl[j].sym, tbl[i].sym, s);
                failures++;
            }
        }
    }
    return failures;
}

/* the to_str functions take typedef'd state types, not int */
static const char *job_to_str(int s)
{
    return prte_job_state_to_str((prte_job_state_t) s);
}
static const char *proc_to_str(int s)
{
    return prte_proc_state_to_str((prte_proc_state_t) s);
}
static const char *node_to_str(int s)
{
    return prte_node_state_to_str((prte_node_state_t) s);
}
static const char *app_to_str(int s)
{
    return prte_app_ctx_state_to_str((prte_app_state_t) s);
}

static int test_state_strings(void)
{
    int failures = 0;

    failures += check_state_family("job state", job_states,
                                   sizeof(job_states) / sizeof(job_states[0]), job_to_str);
    failures += check_state_family("proc state", proc_states,
                                   sizeof(proc_states) / sizeof(proc_states[0]), proc_to_str);
    failures += check_state_family("node state", node_states,
                                   sizeof(node_states) / sizeof(node_states[0]), node_to_str);
    failures += check_state_family("app state", app_states,
                                   sizeof(app_states) / sizeof(app_states[0]), app_to_str);

    /* a value that is not a state is reported as such rather than indexing
     * something */
    CHECK("an undefined job state is reported",
          0 == strcmp("UNKNOWN STATE!", prte_job_state_to_str(PRTE_JOB_STATE_FT_RESTART + 100)));
    CHECK("an undefined proc state is reported",
          0 == strcmp("UNKNOWN STATE!",
                      prte_proc_state_to_str(PRTE_PROC_STATE_PEER_UNKNOWN + 100)));

    return failures;
}

/* ------------------------------------------------------------------ */
/* attr.c                                                             */
/* ------------------------------------------------------------------ */

/*
 * Every attribute key must render to a name, and no two keys may render to
 * the same one: a key returning a neighbor's name is invisible in any test
 * that only checks "is it non-empty", and that is exactly the defect this
 * review found (PRTE_JOB_ADD_ENVAR printed "PRTE_APP_ADD_ENVAR").
 */
static int test_attr_key_names(void)
{
    int failures = 0;
    char **seen = NULL;
    int key, i, n;

    for (key = PRTE_ATTR_KEY_BASE + 1; key < PRTE_ATTR_KEY_MAX; key++) {
        const char *name = prte_attr_key_to_str(key);

        if (NULL == name) {
            fprintf(stderr, "FAIL [attr key]: %d rendered NULL\n", key);
            failures++;
            continue;
        }
        if (0 == strncmp(name, "UNKNOWN-KEY", strlen("UNKNOWN-KEY"))) {
            /* an unassigned slot in the key space - not every value between
             * the two markers is a key */
            continue;
        }
        n = PMIx_Argv_count(seen);
        for (i = 0; i < n; i++) {
            if (0 == strcmp(seen[i], name)) {
                fprintf(stderr, "FAIL [attr key]: key %d and an earlier key both "
                                "render as \"%s\"\n", key, name);
                failures++;
                break;
            }
        }
        PMIx_Argv_append_nosize(&seen, name);
    }
    PMIx_Argv_free(seen);

    /* an out-of-range key is reported, not silently accepted */
    CHECK("an unknown key says so",
          0 == strncmp("UNKNOWN-KEY", prte_attr_key_to_str(PRTE_ATTR_KEY_MAX + 1000),
                       strlen("UNKNOWN-KEY")));

    return failures;
}

static int test_attr_round_trip(void)
{
    int failures = 0;
    pmix_list_t attrs;
    int ival = 42, iout = 0, *iptr = &iout;

    char *sout = NULL;
    pmix_envar_t envar, *eout = NULL;
    prte_attribute_t *kv;

    PMIX_CONSTRUCT(&attrs, pmix_list_t);

    /* absent attribute */
    CHECK("an unset attribute is not found",
          !prte_get_attribute(&attrs, PRTE_JOB_ROOM_NUM, NULL, PMIX_INT));

    /* int */
    CHECK("set an int", PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_ROOM_NUM,
                                                           PRTE_ATTR_GLOBAL, &ival, PMIX_INT));
    CHECK("get an int", prte_get_attribute(&attrs, PRTE_JOB_ROOM_NUM, (void **) &iptr, PMIX_INT));
    CHECK("int round trips", 42 == iout);
    /* reload it with a new value */
    ival = 99;
    CHECK("reset an int", PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_ROOM_NUM,
                                                             PRTE_ATTR_GLOBAL, &ival, PMIX_INT));
    iptr = &iout;
    prte_get_attribute(&attrs, PRTE_JOB_ROOM_NUM, (void **) &iptr, PMIX_INT);
    CHECK("reset int round trips", 99 == iout);
    CHECK("a reset does not duplicate the entry", 1 == pmix_list_get_size(&attrs));

    /* asking for the wrong type must fail rather than reinterpret bytes */
    CHECK("a type mismatch on set is refused",
          PRTE_ERR_TYPE_MISMATCH == prte_set_bool_attribute(&attrs, PRTE_JOB_ROOM_NUM, PRTE_ATTR_GLOBAL, true));
    CHECK("a type mismatch on the bool get answers NOT_SET",
          PRTE_ATTR_NOT_SET == prte_get_bool_attribute(&attrs, PRTE_JOB_ROOM_NUM));

    /*** BOOLEANS ARE THREE-STATE ***
     *
     * "false" and "nobody has said" are different answers, and the whole
     * point of the dedicated accessor is that a caller can tell them apart -
     * a default is what NOT_SET is for. The generic accessors refuse
     * PMIX_BOOL outright so that no reader can collapse the three into a
     * bool by accident, which is how PMIX_DO_NOT_LAUNCH=false came to mean
     * "do not launch".
     */
    CHECK("the generic getter refuses a boolean",
          !prte_get_attribute(&attrs, PRTE_JOB_DEBUG_TARGET, NULL, PMIX_BOOL));
    CHECK("the generic setter refuses a boolean",
          PRTE_ERR_BAD_PARAM == prte_set_attribute(&attrs, PRTE_JOB_DEBUG_TARGET,
                                                   PRTE_ATTR_GLOBAL, NULL, PMIX_BOOL));

    CHECK("an unmentioned bool is NOT_SET",
          PRTE_ATTR_NOT_SET == prte_get_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET));
    CHECK("...and PRTE_ATTR_IS_TRUE says no",
          !PRTE_ATTR_IS_TRUE(&attrs, PRTE_JOB_DEBUG_TARGET));

    CHECK("set a bool true",
          PRTE_SUCCESS == prte_set_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL, true));
    CHECK("a true bool reads TRUE",
          PRTE_ATTR_TRUE == prte_get_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET));
    CHECK("...and PRTE_ATTR_IS_TRUE says yes",
          PRTE_ATTR_IS_TRUE(&attrs, PRTE_JOB_DEBUG_TARGET));

    /* the crux: a false value is STORED, not removed */
    CHECK("set the same bool false",
          PRTE_SUCCESS == prte_set_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL, false));
    CHECK("a false bool reads FALSE, not NOT_SET",
          PRTE_ATTR_FALSE == prte_get_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET));
    CHECK("...and is still on the list",
          NULL != prte_fetch_attribute(&attrs, NULL, PRTE_JOB_DEBUG_TARGET));
    CHECK("...and PRTE_ATTR_IS_TRUE says no",
          !PRTE_ATTR_IS_TRUE(&attrs, PRTE_JOB_DEBUG_TARGET));

    /* and removing it is how a key goes back to "nobody has said" */
    prte_remove_attribute(&attrs, PRTE_JOB_DEBUG_TARGET);
    CHECK("a removed bool is NOT_SET again",
          PRTE_ATTR_NOT_SET == prte_get_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET));

    /* setting false on a key nobody has mentioned still records the answer */
    CHECK("set an absent bool false",
          PRTE_SUCCESS == prte_set_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL, false));
    CHECK("an absent key set false reads FALSE",
          PRTE_ATTR_FALSE == prte_get_bool_attribute(&attrs, PRTE_JOB_DEBUG_TARGET));
    prte_remove_attribute(&attrs, PRTE_JOB_DEBUG_TARGET);

    /* string - unload allocates */
    CHECK("set a string",
          PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_CPUSET, PRTE_ATTR_GLOBAL,
                                             "0-3", PMIX_STRING));
    CHECK("get a string", prte_get_attribute(&attrs, PRTE_JOB_CPUSET, (void **) &sout,
                                             PMIX_STRING));
    CHECK("string round trips", NULL != sout && 0 == strcmp("0-3", sout));
    free(sout);
    sout = NULL;
    /* reloading a string must free the old one, not leak or double free */
    CHECK("reset a string",
          PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_CPUSET, PRTE_ATTR_GLOBAL,
                                             "4-7", PMIX_STRING));
    prte_get_attribute(&attrs, PRTE_JOB_CPUSET, (void **) &sout, PMIX_STRING);
    CHECK("reset string round trips", NULL != sout && 0 == strcmp("4-7", sout));
    free(sout);
    sout = NULL;

    /*
     * envar. The reload below is the regression: the second value carries no
     * "value" string, so the old one was freed and the field left pointing
     * at it - the list destruct at the end of this function then freed it a
     * second time.
     */
    envar.envar = strdup("PRTE_TEST_VAR");
    envar.value = strdup("one");
    envar.separator = ':';
    CHECK("set an envar",
          PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_SET_ENVAR, PRTE_ATTR_GLOBAL,
                                             &envar, PMIX_ENVAR));
    free(envar.envar);
    free(envar.value);
    CHECK("get an envar", prte_get_attribute(&attrs, PRTE_JOB_SET_ENVAR, (void **) &eout,
                                             PMIX_ENVAR));
    CHECK("envar name round trips", NULL != eout && NULL != eout->envar
                                        && 0 == strcmp("PRTE_TEST_VAR", eout->envar));
    CHECK("envar value round trips", NULL != eout && NULL != eout->value
                                         && 0 == strcmp("one", eout->value));
    CHECK("envar separator round trips", NULL != eout && ':' == eout->separator);
    if (NULL != eout) {
        PMIX_ENVAR_FREE(eout, 1);
        eout = NULL;
    }

    envar.envar = strdup("PRTE_TEST_VAR");
    envar.value = NULL; /* <-- the case that left a dangling pointer */
    envar.separator = ';';
    CHECK("reset an envar with no value",
          PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_SET_ENVAR, PRTE_ATTR_GLOBAL,
                                             &envar, PMIX_ENVAR));
    free(envar.envar);
    CHECK("get the reset envar", prte_get_attribute(&attrs, PRTE_JOB_SET_ENVAR,
                                                    (void **) &eout, PMIX_ENVAR));
    CHECK("the value really was cleared", NULL != eout && NULL == eout->value);
    if (NULL != eout) {
        PMIX_ENVAR_FREE(eout, 1);
        eout = NULL;
    }

    /* append/fetch: more than one attribute may share a key, and
     * prte_fetch_attribute walks them */
    CHECK("append a second envar",
          PRTE_SUCCESS == prte_append_attribute(&attrs, PRTE_JOB_SET_ENVAR, PRTE_ATTR_GLOBAL,
                                                NULL, PMIX_ENVAR));
    kv = prte_fetch_attribute(&attrs, NULL, PRTE_JOB_SET_ENVAR);
    CHECK("fetch finds the first", NULL != kv);
    kv = prte_fetch_attribute(&attrs, kv, PRTE_JOB_SET_ENVAR);
    CHECK("fetch finds the second", NULL != kv);
    kv = prte_fetch_attribute(&attrs, kv, PRTE_JOB_SET_ENVAR);
    CHECK("fetch stops at the end", NULL == kv);
    CHECK("fetch of an absent key finds nothing",
          NULL == prte_fetch_attribute(&attrs, NULL, PRTE_JOB_TIMEOUT));

    /* A scalar is copied into storage the caller provides, so asking for
     * one without any must be refused - and must leave the caller's
     * pointer as it was rather than write through it */
    iptr = NULL;
    kv = prte_fetch_attribute(&attrs, NULL, PRTE_JOB_ROOM_NUM);
    CHECK("unloading a scalar with no storage is refused",
          NULL != kv && PRTE_ERR_BAD_PARAM == prte_attr_unload(kv, (void **) &iptr, PMIX_INT));
    CHECK("...and leaves the pointer alone", NULL == iptr);

    /* byte object - unload allocates both the object and its bytes */
    {
        pmix_byte_object_t bo, *boout = NULL;
        bo.bytes = "abcd";
        bo.size = 4;
        CHECK("set a byte object",
              PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_APP_SETUP_DATA,
                                                 PRTE_ATTR_GLOBAL, &bo, PMIX_BYTE_OBJECT));
        CHECK("get a byte object",
              prte_get_attribute(&attrs, PRTE_JOB_APP_SETUP_DATA, (void **) &boout,
                                 PMIX_BYTE_OBJECT));
        CHECK("byte object round trips",
              NULL != boout && 4 == boout->size && NULL != boout->bytes
                  && 0 == memcmp("abcd", boout->bytes, 4));
        CHECK("...into storage of its own", NULL != boout && boout->bytes != bo.bytes);
        if (NULL != boout) {
            free(boout->bytes);
            free(boout);
        }
    }

    /* PMIX_POINTER hands back the stored pointer itself - and a NULL one
     * can be stored, so "found" does not mean "non-NULL": every reader of
     * a pointer attribute has to check both */
    {
        void *pout = NULL;
        CHECK("set a pointer",
              PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_TIMEOUT_EVENT,
                                                 PRTE_ATTR_LOCAL, &ival, PMIX_POINTER));
        CHECK("get a pointer",
              prte_get_attribute(&attrs, PRTE_JOB_TIMEOUT_EVENT, &pout, PMIX_POINTER));
        CHECK("the pointer itself round trips", (void *) &ival == pout);
        CHECK("set a NULL pointer",
              PRTE_SUCCESS == prte_set_attribute(&attrs, PRTE_JOB_TIMEOUT_EVENT,
                                                 PRTE_ATTR_LOCAL, NULL, PMIX_POINTER));
        pout = &ival;
        CHECK("a NULL pointer is still found",
              prte_get_attribute(&attrs, PRTE_JOB_TIMEOUT_EVENT, &pout, PMIX_POINTER));
        CHECK("...and reads back NULL", NULL == pout);
        /* not a timer - take it off before the list is destructed */
        prte_remove_attribute(&attrs, PRTE_JOB_TIMEOUT_EVENT);
    }

    /* remove */
    prte_remove_attribute(&attrs, PRTE_JOB_CPUSET);
    CHECK("a removed attribute is gone",
          !prte_get_attribute(&attrs, PRTE_JOB_CPUSET, NULL, PMIX_STRING));

    /* this releases every attribute above - a dangling envar pointer shows
     * up here as a double free */
    PMIX_LIST_DESTRUCT(&attrs);

    return failures;
}

/* ------------------------------------------------------------------ */
/* dash_host                                                          */
/* ------------------------------------------------------------------ */

static prte_node_t *find_node(pmix_list_t *list, const char *name)
{
    prte_node_t *nd;

    PMIX_LIST_FOREACH(nd, list, prte_node_t)
    {
        if (0 == strcmp(nd->name, name)) {
            return nd;
        }
    }
    return NULL;
}

/* A host in a list of hosts is a name alone. A name with characters no host
 * name has is refused, since it goes on the launch agent's command line, and
 * so is one naming an account to reach the host as ("user@host"). */
static int test_dash_host_names(void)
{
    int failures = 0;
    pmix_list_t nodes;
    prte_node_t *nd;
    char *spec;
    size_t k;
    /* An account to reach a host as ("user@host") is refused along with the
     * malformed names: the DVM reaches every node as its own user, so a
     * host may not name another - and is not reached as us instead */
    const char *bad[] = {"no de", "node$x", "-node", "@node", "alice@", "a@b@c", "node'1",
                         "alice@-node", "al;ice@node", "alice@nodeU", "alice@nodeU:2",
                         "nodeA,alice@nodeU", NULL};

    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeU:2,node_1.a-b");
    CHECK("names: a host, and a host of every allowed character",
          PRTE_SUCCESS == prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
    free(spec);
    nd = find_node(&nodes, "nodeU");
    CHECK("names: the node is named for the host", NULL != nd && 2 == nd->slots);
    /* taken - and, its domain being removed where it enters, named
     * "node_1" with the name as given kept to launch to */
    nd = find_node(&nodes, "node_1");
    CHECK("names: dots, dashes and underscores are taken",
          NULL != nd && NULL != nd->rawname && 0 == strcmp(nd->rawname, "node_1.a-b"));
    PMIX_LIST_DESTRUCT(&nodes);

    fprintf(stdout, "-- the next cases are refused; the messages they print are expected --\n");
    for (k = 0; NULL != bad[k]; k++) {
        char label[96];

        PMIX_CONSTRUCT(&nodes, pmix_list_t);
        spec = strdup(bad[k]);
        snprintf(label, sizeof(label), "names: \"%s\" is refused, adding nothing", bad[k]);
        CHECK(label, PRTE_ERR_SILENT == prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0) &&
                         0 == pmix_list_get_size(&nodes));
        free(spec);
        PMIX_LIST_DESTRUCT(&nodes);
    }

    /* "*N" selects N empty nodes, and N is a whole number: "*x" was read
     * as zero nodes and "*2x" as two */
    {
        static const struct {
            const char *spec;
            int marked;     /* -1: refused */
        } star[] = {{"*2", 2}, {"*1", 1}, {"*x", -1}, {"*2x", -1}, {"*-1", -1}};
        pmix_list_t *list;
        size_t b;
        int i, rc, marked;
        char name[32];

        for (b = 0; b < sizeof(star) / sizeof(star[0]); b++) {
            char label[96];

            list = PMIX_NEW(pmix_list_t);
            for (i = 0; i < 3; i++) {
                nd = PMIX_NEW(prte_node_t);
                snprintf(name, sizeof(name), "starnode%d", i);
                nd->name = strdup(name);
                nd->slots = 2;
                pmix_list_append(list, &nd->super);
            }
            spec = strdup(star[b].spec);
            rc = prte_util_filter_dash_host_nodes(list, spec, false, NULL, 0);
            free(spec);
            marked = 0;
            PMIX_LIST_FOREACH(nd, list, prte_node_t) {
                if (PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_MAPPED)) {
                    marked++;
                }
            }
            snprintf(label, sizeof(label), "names: --host %s", star[b].spec);
            if (0 > star[b].marked) {
                CHECK(label, PRTE_ERR_SILENT == rc && 0 == marked);
            } else {
                CHECK(label, PRTE_SUCCESS == rc && star[b].marked == marked);
            }
            PMIX_LIST_RELEASE(list);
        }
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_dash_host_names\n");
    }
    return failures;
}

static int test_dash_host(void)
{
    int failures = 0;
    pmix_list_t nodes;
    prte_node_t *nd;
    char *spec;

    /* plain names get one slot each */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeA,nodeB");
    CHECK("add two plain hosts",
          PRTE_SUCCESS == prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
    free(spec);
    CHECK("two nodes were added", 2 == pmix_list_get_size(&nodes));
    nd = find_node(&nodes, "nodeA");
    CHECK("nodeA present with one slot", NULL != nd && 1 == nd->slots);
    nd = find_node(&nodes, "nodeB");
    CHECK("nodeB present with one slot", NULL != nd && 1 == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);

    /* a repeated name bumps the slot count instead of duplicating */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeA,nodeA,nodeA");
    CHECK("add a repeated host", PRTE_SUCCESS == prte_util_add_dash_host_nodes(&nodes, spec, NULL,
                                                                               0));
    free(spec);
    CHECK("a repeat does not duplicate the node", 1 == pmix_list_get_size(&nodes));
    nd = find_node(&nodes, "nodeA");
    CHECK("a repeat accumulates slots", NULL != nd && 3 == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);

    /* an explicit slot count */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeA:4,nodeB:2");
    CHECK("add hosts with slot counts",
          PRTE_SUCCESS == prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
    free(spec);
    nd = find_node(&nodes, "nodeA");
    CHECK("nodeA got its 4 slots", NULL != nd && 4 == nd->slots);
    CHECK("nodeA is marked slots-given",
          NULL != nd && PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_SLOTS_GIVEN));
    nd = find_node(&nodes, "nodeB");
    CHECK("nodeB got its 2 slots", NULL != nd && 2 == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);

    /*
     * The regression: an auto-detect marker on the FIRST token used to leak
     * into every token after it, because "slots" was not reset per token.
     * nodeB names no count, so it must come out with one slot - not with the
     * zero that "-1 means auto-detect" produced.
     */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeA:*,nodeB");
    CHECK("add an auto-detect host followed by a plain one",
          PRTE_SUCCESS == prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
    free(spec);
    nd = find_node(&nodes, "nodeA");
    CHECK("the auto-detect node defers its slot count",
          NULL != nd && !PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_SLOTS_GIVEN));
    nd = find_node(&nodes, "nodeB");
    CHECK("the following plain host still gets one slot", NULL != nd && 1 == nd->slots);
    CHECK("the following plain host is marked slots-given",
          NULL != nd && PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_SLOTS_GIVEN));
    PMIX_LIST_DESTRUCT(&nodes);

    /*
     * ...and the same for the increment marker: "nodeA:+2" asks to add two
     * slots to whatever nodeA was discovered to have, which is recorded as
     * an attribute. nodeB asked for nothing of the sort.
     */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeA:+2,nodeB:3");
    CHECK("add an increment host followed by an absolute one",
          PRTE_SUCCESS == prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
    free(spec);
    nd = find_node(&nodes, "nodeA");
    CHECK("the increment is recorded on nodeA",
          NULL != nd && PRTE_ATTR_IS_TRUE(&nd->attributes, PRTE_NODE_ADD_SLOTS));
    nd = find_node(&nodes, "nodeB");
    CHECK("the increment does not leak onto nodeB",
          NULL != nd && !PRTE_ATTR_IS_TRUE(&nd->attributes, PRTE_NODE_ADD_SLOTS));
    CHECK("nodeB's absolute count is intact", NULL != nd && 3 == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);

    /* a slot count is a whole number, and is refused otherwise rather than
     * read as whatever digits it starts with - "4x" was 4, "x" was 0 */
    {
        static const char *bad[] = {"nodeA:4x", "nodeA:x", "nodeA:", "nodeA:99999999999"};
        size_t b;

        fprintf(stdout, "-- the next cases give malformed slot counts;"
                        " the errors they print are expected --\n");
        for (b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            spec = strdup(bad[b]);
            CHECK("a malformed slot count is refused",
                  PRTE_SUCCESS != prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
            free(spec);
            PMIX_LIST_DESTRUCT(&nodes);
        }
    }

    /* repeats of a host whose count is already as large as an int can say
     * stay there rather than wrapping negative */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeA:2147483647,nodeA:5");
    CHECK("add a host at the largest count, then again",
          PRTE_SUCCESS == prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
    free(spec);
    nd = find_node(&nodes, "nodeA");
    CHECK("the count is held at INT_MAX", NULL != nd && INT_MAX == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);

    /* compute_slots reads a spec against an already-known node */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    nd = PMIX_NEW(prte_node_t);
    nd->name = strdup("nid0015");
    nd->slots = 8;
    nd->slots_inuse = 2;
    pmix_list_append(&nodes, &nd->super);
    spec = strdup("nid0015:4");
    CHECK("an explicit count is what compute_slots reports",
          4 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);
    spec = strdup("nid0015:*");
    CHECK("an auto-detect count reports what is free",
          6 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);
    spec = strdup("nid0015");
    CHECK("a bare name counts as one slot",
          1 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);
    /* a bare launch id selects the node whose name ends in that number */
    spec = strdup("15:3");
    CHECK("a launch id selects the node",
          3 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);
    spec = strdup("16:3");
    CHECK("a launch id that does not match selects nothing",
          0 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);
    spec = strdup("othernode:3");
    CHECK("a name that does not match selects nothing",
          0 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);

    /* a list of nothing but separators names no host, and is refused */
    spec = strdup(",");
    CHECK("no host: no slots", 0 == prte_util_dash_host_compute_slots(nd, spec));
    CHECK("no host: refused for a job",
          PRTE_SUCCESS != prte_util_filter_dash_host_nodes(&nodes, spec, true, NULL, 0));
    CHECK("no host: the nodes are left alone", 1 == pmix_list_get_size(&nodes));
    PMIX_LIST_DESTRUCT(&nodes);
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    CHECK("no host: refused for an allocation",
          PRTE_SUCCESS != prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0));
    free(spec);
    PMIX_LIST_DESTRUCT(&nodes);

    /* a host may be named more than once, a slot for each mention */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("nodeA,nodeB,nodeC");
    (void) prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0);
    free(spec);
    spec = strdup("nodeB,nodeB,nodeA");
    CHECK("a repeated host is selected",
          PRTE_SUCCESS == prte_util_filter_dash_host_nodes(&nodes, spec, true, NULL, 0));
    CHECK("a repeated host is selected once", 2 == pmix_list_get_size(&nodes));
    nd = find_node(&nodes, "nodeB");
    CHECK("a repeated host has a slot per mention",
          NULL != nd && 2 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);
    PMIX_LIST_DESTRUCT(&nodes);

    return failures;
}

/* ------------------------------------------------------------------ */
/* hostfile                                                           */
/* ------------------------------------------------------------------ */

static char *write_hostfile(const char *body, char *path, size_t pathlen)
{
    FILE *fp;

    snprintf(path, pathlen, "prte_test_hostfile_%lu_%p.txt",
             (unsigned long) getpid(), (void *) body);
    fp = fopen(path, "w");
    if (NULL == fp) {
        return NULL;
    }
    fputs(body, fp);
    fclose(fp);
    return path;
}

static int test_hostfile(void)
{
    int failures = 0;
    pmix_list_t nodes;
    prte_node_t *nd;
    char path[256], badpath[256];
    int rc;

    /* the ordinary case: names, slot counts and comments */
    if (NULL == write_hostfile("# a comment\n"
                               "hostA slots=4\n"
                               "hostB slots=2 max_slots=8\n"
                               "\n"
                               "hostC\n",
                               path, sizeof(path))) {
        fprintf(stderr, "FAIL [hostfile]: could not write a temp hostfile\n");
        return 1;
    }
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    CHECK("a plain hostfile parses", PRTE_SUCCESS == rc);
    CHECK("three hosts were read", 3 == pmix_list_get_size(&nodes));
    nd = find_node(&nodes, "hostA");
    CHECK("hostA slots", NULL != nd && 4 == nd->slots);
    CHECK("hostA is slots-given",
          NULL != nd && PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_SLOTS_GIVEN));
    nd = find_node(&nodes, "hostB");
    CHECK("hostB slots", NULL != nd && 2 == nd->slots);
    CHECK("hostB max_slots", NULL != nd && 8 == nd->slots_max);
    nd = find_node(&nodes, "hostC");
    CHECK("a host with no count gets one slot", NULL != nd && 1 == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);

    /* a hostfile that does not exist is an error, not a silent no-op */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, "prte-no-such-hostfile-anywhere", NULL, 0);
    CHECK("a missing hostfile is refused", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);

    /*
     * ...and so is a path that exists but is not a regular file. This is not
     * pedantry: fopen() opens a directory quite happily, every read from the
     * result fails with EISDIR, and the lexer does not tell that apart from
     * "no input yet" - so it spun, and "prun --hostfile /tmp" hung the tool
     * forever instead of reporting a typo. The refusal has to happen before
     * the file is opened, which is what this pins.
     */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, ".", NULL, 0);
    CHECK("a directory is refused, not parsed", PRTE_SUCCESS != rc);
    CHECK("and contributed no nodes", 0 == pmix_list_get_size(&nodes));
    PMIX_LIST_DESTRUCT(&nodes);

    /*
     * A syntax error has to be refused - and, because the parser is a
     * process-global flex scanner reading a process-global FILE*, it also has
     * to leave nothing behind: the good hostfile parsed immediately
     * afterwards must come out right. The error path used to skip both the
     * fclose() and the lex_destroy() (a descriptor leaked per failed parse,
     * and the flex buffer stayed live), which this pins down by requiring
     * back-to-back parses to be independent. The leak itself is not
     * observable from here; the ordering this asserts is.
     */
    if (NULL == write_hostfile("hostA slots=notanumber\n", badpath, sizeof(badpath))) {
        fprintf(stderr, "FAIL [hostfile]: could not write a temp hostfile\n");
        unlink(path);
        return failures + 1;
    }
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, badpath, NULL, 0);
    CHECK("a malformed slot count is refused", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);

    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    CHECK("a good hostfile still parses after a failed one", PRTE_SUCCESS == rc);
    CHECK("and reads the same three hosts", 3 == pmix_list_get_size(&nodes));
    nd = find_node(&nodes, "hostA");
    CHECK("with the same slot count", NULL != nd && 4 == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);
    unlink(badpath);

    /*
     * An entry with an "@" in it names an account to reach the host with,
     * which is refused - by name, file and line, like every other parse
     * failure here. A malformed one (a second "@") used to print a bare
     * "WARNING: Unhandled user@host-combination" through pmix_output and
     * abandon the rest of the file, naming neither the file nor the line.
     * Both token classes that can carry a name have to refuse it, so check
     * the plain entry and the "rank N=<host>" form.
     */
    if (NULL == write_hostfile("hostA\n"
                               "someone@hostB\n",
                               badpath, sizeof(badpath))) {
        fprintf(stderr, "FAIL [hostfile]: could not write a temp hostfile\n");
        unlink(path);
        return failures + 1;
    }
    /* an account to reach the host as is refused: the DVM reaches every
     * node as its own user, and does not reach this one as us instead */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, badpath, NULL, 0);
    CHECK("a user@host entry is refused", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);
    unlink(badpath);

    if (NULL == write_hostfile("hostA\n"
                               "someone@else@hostB\n"
                               "hostC\n",
                               badpath, sizeof(badpath))) {
        fprintf(stderr, "FAIL [hostfile]: could not write a temp hostfile\n");
        unlink(path);
        return failures + 1;
    }
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, badpath, NULL, 0);
    CHECK("a second @ in a host entry is refused", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);
    unlink(badpath);

    if (NULL == write_hostfile("rank 0=someone@else@hostB\n",
                               badpath, sizeof(badpath))) {
        fprintf(stderr, "FAIL [hostfile]: could not write a temp hostfile\n");
        unlink(path);
        return failures + 1;
    }
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, badpath, NULL, 0);
    CHECK("a second @ in a rank entry is refused", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);
    unlink(badpath);

    /*
     * A "rank N" that never reaches its "=" runs the lexer to the end of the
     * file looking for one, and reported nothing at all when it got there -
     * the user was handed an error logged against a line of our own source.
     */
    if (NULL == write_hostfile("rank 0\n", badpath, sizeof(badpath))) {
        fprintf(stderr, "FAIL [hostfile]: could not write a temp hostfile\n");
        unlink(path);
        return failures + 1;
    }
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, badpath, NULL, 0);
    CHECK("a rank entry with no host is refused", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);
    unlink(badpath);

    /* and the file the parser gave up on left nothing behind for the next */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    CHECK("a good hostfile still parses after a refused @", PRTE_SUCCESS == rc);
    CHECK("and reads its three hosts", 3 == pmix_list_get_size(&nodes));
    PMIX_LIST_DESTRUCT(&nodes);

    /* filtering an allocation down to what a hostfile names */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    if (PRTE_SUCCESS == rc) {
        char filterpath[256];

        if (NULL != write_hostfile("hostB\n", filterpath, sizeof(filterpath))) {
            rc = prte_util_filter_hostfile_nodes(&nodes, filterpath, true, NULL, 0);
            CHECK("filtering succeeds", PRTE_SUCCESS == rc);
            CHECK("only the named host is left", 1 == pmix_list_get_size(&nodes));
            CHECK("and it is the right one", NULL != find_node(&nodes, "hostB"));
            unlink(filterpath);
        }
    }
    PMIX_LIST_DESTRUCT(&nodes);

    /*
     * A hostfile that only excludes still says something.  It used to name
     * nothing positively, so the filter took it for an empty file and
     * returned "take next option" - the job was mapped across every node,
     * the excluded ones included, and the excluded nodes were leaked.
     */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    if (PRTE_SUCCESS == rc) {
        char filterpath[256];

        if (NULL != write_hostfile("^hostB\n", filterpath, sizeof(filterpath))) {
            rc = prte_util_filter_hostfile_nodes(&nodes, filterpath, true, NULL, 0);
            CHECK("an exclusion-only hostfile filters", PRTE_SUCCESS == rc);
            CHECK("...leaving every node it did not exclude",
                  2 == pmix_list_get_size(&nodes) && NULL != find_node(&nodes, "hostA")
                      && NULL != find_node(&nodes, "hostC"));
            CHECK("...and not the one it did", NULL == find_node(&nodes, "hostB"));
            unlink(filterpath);
        }
    }
    PMIX_LIST_DESTRUCT(&nodes);

    /* marking for a daemon (remove == false) honors the exclusion too */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    if (PRTE_SUCCESS == rc) {
        char filterpath[256];

        if (NULL != write_hostfile("^hostB\n", filterpath, sizeof(filterpath))) {
            rc = prte_util_filter_hostfile_nodes(&nodes, filterpath, false, NULL, 0);
            CHECK("an exclusion-only hostfile marks", PRTE_SUCCESS == rc);
            nd = find_node(&nodes, "hostA");
            CHECK("...the nodes it did not exclude",
                  NULL != nd && PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_MAPPED));
            nd = find_node(&nodes, "hostB");
            CHECK("...and not the one it did",
                  NULL != nd && !PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_MAPPED));
            unlink(filterpath);
        }
    }
    PMIX_LIST_DESTRUCT(&nodes);

    /*
     * A node named by position that the job cannot have is refused, as one
     * named outright is.  It used to be skipped without a word, so "+n0"
     * and "+n1" selected one node when the other was not on the list.
     * prte_hnp_is_allocated is false here, so "+n<K>" is pool slot K+1.
     */
    {
        prte_node_t *pool[3];
        static const char *poolnames[3] = {"poolHNP", "poolX", "poolY"};
        char filterpath[256];
        int j;

        for (j = 0; j < 3; j++) {
            pool[j] = PMIX_NEW(prte_node_t);
            pool[j]->name = strdup(poolnames[j]);
            pool[j]->slots = 4;
            pool[j]->index = pmix_pointer_array_add(prte_node_pool, pool[j]);
        }
        if (NULL != write_hostfile("+n0\n+n1\n", filterpath, sizeof(filterpath))) {
            /* the job's list holds poolX only */
            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            PMIX_RETAIN(pool[1]);
            pmix_list_append(&nodes, &pool[1]->super);
            rc = prte_util_filter_hostfile_nodes(&nodes, filterpath, true, NULL, 0);
            CHECK("a relative node the job does not have is refused", PRTE_ERR_SILENT == rc);
            PMIX_LIST_DESTRUCT(&nodes);
            unlink(filterpath);
        }
        if (NULL != write_hostfile("+n0\n", filterpath, sizeof(filterpath))) {
            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            PMIX_RETAIN(pool[1]);
            pmix_list_append(&nodes, &pool[1]->super);
            PMIX_RETAIN(pool[2]);
            pmix_list_append(&nodes, &pool[2]->super);
            rc = prte_util_filter_hostfile_nodes(&nodes, filterpath, true, NULL, 0);
            CHECK("a relative node the job has is selected",
                  PRTE_SUCCESS == rc && 1 == pmix_list_get_size(&nodes)
                      && NULL != find_node(&nodes, "poolX"));
            PMIX_LIST_DESTRUCT(&nodes);
            unlink(filterpath);
        }
        for (j = 0; j < 3; j++) {
            pmix_pointer_array_set_item(prte_node_pool, pool[j]->index, NULL);
            PMIX_RELEASE(pool[j]);
        }
    }

    /*
     * The default hostfile, asked for by name and not there, is reported
     * through show_help - so it must come back silent, or the allocator
     * logs "PRTE ERROR: Not found" against its own source on top of it.
     */
    {
        char *saved_default = prte_default_hostfile;
        bool saved_given = prte_default_hostfile_given;

        prte_default_hostfile = "prte-no-such-default-hostfile";
        prte_default_hostfile_given = true;
        PMIX_CONSTRUCT(&nodes, pmix_list_t);
        rc = prte_util_add_hostfile_nodes(&nodes, prte_default_hostfile, NULL, 0);
        CHECK("a missing default hostfile asked for by name is refused silently",
              PRTE_ERR_SILENT == rc);
        PMIX_LIST_DESTRUCT(&nodes);
        prte_default_hostfile = saved_default;
        prte_default_hostfile_given = saved_given;
    }

    /* a hostfile naming a host the allocation does not have is refused */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    if (PRTE_SUCCESS == rc) {
        char filterpath[256];

        if (NULL != write_hostfile("hostZ\n", filterpath, sizeof(filterpath))) {
            rc = prte_util_filter_hostfile_nodes(&nodes, filterpath, true, NULL, 0);
            CHECK("filtering on an unknown host is refused", PRTE_SUCCESS != rc);
            unlink(filterpath);
        }
    }
    PMIX_LIST_DESTRUCT(&nodes);

    /*
     * A hostfile has to keep matching a node after the daemons report in.
     * prted_report_launch() replaces each node's name with the hostname its
     * own daemon found and demotes the name the allocation used to an alias,
     * so on the second and later passes the hostfile's name lives on the
     * allocation node's ALIAS list while the node parsed out of the file has
     * no aliases at all - and the parsed node is always the first argument to
     * prte_nptr_match(). That is the shape that failed: the matcher only
     * examined the second node's aliases when the first had aliases of its
     * own, so a hostfile naming nodes by address launched once and then died
     * with hostfile:extra-node-not-found. The predicate is pinned directly in
     * test/unit/runtime, but only this reaches it the way the launch does.
     *
     * Address resolution is turned off across the case so the address is
     * compared as a name rather than against whichever interfaces the machine
     * running the test happens to own.
     */
    {
        bool saved_resolve = prte_do_not_resolve;
        char filterpath[256];

        prte_do_not_resolve = true;
        PMIX_CONSTRUCT(&nodes, pmix_list_t);
        nd = PMIX_NEW(prte_node_t);
        nd->name = strdup("node05");
        PMIx_Argv_append_nosize(&nd->aliases, "10.0.0.5");
        nd->slots = 4;
        pmix_list_append(&nodes, &nd->super);
        /* a second node the hostfile does not name, so the filter still has
         * to discriminate and not simply keep whatever it was given */
        nd = PMIX_NEW(prte_node_t);
        nd->name = strdup("node06");
        nd->slots = 4;
        pmix_list_append(&nodes, &nd->super);

        if (NULL != write_hostfile("10.0.0.5\n", filterpath, sizeof(filterpath))) {
            rc = prte_util_filter_hostfile_nodes(&nodes, filterpath, true, NULL, 0);
            CHECK("a hostfile name matches an allocated node's alias", PRTE_SUCCESS == rc);
            CHECK("...and the node is kept under the name its daemon reported",
                  1 == pmix_list_get_size(&nodes) && NULL != find_node(&nodes, "node05"));
            CHECK("...and the node it did not name is gone",
                  NULL == find_node(&nodes, "node06"));
            unlink(filterpath);
        }
        PMIX_LIST_DESTRUCT(&nodes);
        prte_do_not_resolve = saved_resolve;
    }

    unlink(path);
    return failures;
}

/* ------------------------------------------------------------------ */
/* sys_limits                                                         */
/* ------------------------------------------------------------------ */

/*
 * prte_util_init_sys_limits() reads the prte_set_max_sys_limits global. The
 * cases worth checking are the ones it must REFUSE, since obeying them
 * lowers a limit: a non-numeric value used to reach setrlimit() as zero, so
 * "--set-max-sys-limits openfiles:many" left the daemon unable to open a
 * file. Nothing below raises or lowers an actual limit.
 */

/*
 * "+e" asks for the job's empty nodes, in list order, passing over any the
 * file names later. Each case's answer is what the walk over the list that
 * "+e" used to make gives - the filter now takes the empty nodes from a list
 * gathered once, so it must give the same ones.
 *
 * The list for each case is written as names, with "!" marking a node in
 * use: "!b0 e1 !b1 e2 e3". When selecting (remove), the answer is the list
 * left behind, in order; when marking, it is the nodes marked.
 */
static pmix_list_t *empty_list(const char *spec)
{
    pmix_list_t *list = PMIX_NEW(pmix_list_t);
    char **names = PMIx_Argv_split(spec, ' ');
    prte_node_t *nd;
    int i;

    for (i = 0; NULL != names && NULL != names[i]; i++) {
        nd = PMIX_NEW(prte_node_t);
        nd->name = strdup(('!' == names[i][0]) ? names[i] + 1 : names[i]);
        nd->slots = 2;
        nd->slots_inuse = ('!' == names[i][0]) ? 1 : 0;
        pmix_list_append(list, &nd->super);
    }
    PMIx_Argv_free(names);
    return list;
}

static char *list_names(pmix_list_t *list, bool marked)
{
    prte_node_t *nd;
    char *out = strdup(""), *tmp;

    PMIX_LIST_FOREACH(nd, list, prte_node_t) {
        if (marked && !PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_MAPPED)) {
            continue;
        }
        pmix_asprintf(&tmp, "%s%s%s", out, ('\0' == out[0]) ? "" : " ", nd->name);
        free(out);
        out = tmp;
    }
    return out;
}

static int empty_case(const char *label, const char *spec, const char *file, bool remove,
                      int want_rc, const char *want)
{
    int failures = 0, rc;
    pmix_list_t *list = empty_list(spec);
    char path[256], *got;

    if (NULL == write_hostfile(file, path, sizeof(path))) {
        fprintf(stderr, "FAIL [%s]: could not write a temp hostfile\n", label);
        PMIX_RELEASE(list);
        return 1;
    }
    rc = prte_util_filter_hostfile_nodes(list, path, remove, NULL, 0);
    unlink(path);
    if (rc != want_rc) {
        fprintf(stderr, "FAIL [%s]: rc %d, wanted %d\n", label, rc, want_rc);
        failures++;
    } else if (NULL != want) {
        got = list_names(list, !remove);
        if (0 != strcmp(got, want)) {
            fprintf(stderr, "FAIL [%s]: got \"%s\", wanted \"%s\"\n", label, got, want);
            failures++;
        }
        free(got);
    }
    PMIX_LIST_RELEASE(list);
    return failures;
}

static int test_filter_empty(void)
{
    int failures = 0;
    const char *L = "!b0 e1 !b1 e2 e3";

    failures += empty_case("+e takes every empty node", L, "+e\n", true, PRTE_SUCCESS,
                           "e1 e2 e3");
    failures += empty_case("a second +e finds nothing more", L, "+e\n+e\n", true,
                           PRTE_SUCCESS, "e1 e2 e3");
    failures += empty_case("+e:1 three times takes them in order", L, "+e:1\n+e:1\n+e:1\n",
                           true, PRTE_SUCCESS, "e1 e2 e3");
    failures += empty_case("+e:2 takes the first two", L, "+e:2\n", true, PRTE_SUCCESS,
                           "e1 e2");
    failures += empty_case("+e passes over a node named later", L, "+e:1\ne1\n", true,
                           PRTE_SUCCESS, "e2 e1");
    failures += empty_case("+e does not take a node already named", L, "e1\n+e:1\n", true,
                           PRTE_SUCCESS, "e1 e2");
    failures += empty_case("+e:N for more than there are is refused", L, "+e:4\n", true,
                           PRTE_ERR_SILENT, NULL);
    failures += empty_case("+e after +e has none left to give", L, "+e\n+e:1\n", true,
                           PRTE_ERR_SILENT, NULL);
    /* marking leaves the list as it is, so each +e finds the same nodes */
    failures += empty_case("marking: +e:1 twice marks the first", L, "+e:1\n+e:1\n", false,
                           PRTE_SUCCESS, "e1");
    failures += empty_case("marking: +e marks every empty node", L, "+e\n+e\n", false,
                           PRTE_SUCCESS, "e1 e2 e3");
    /* Two nodes of one name, both named later: "+e" passes over both, the
     * name takes the first, and the next "+e" - with nothing named after
     * it - takes the second, which it passed over before */
    failures += empty_case("a node passed over is taken by a later +e", "d d x",
                           "+e:1\nd\n+e:1\n", true, PRTE_SUCCESS, "x d d");

    if (0 == failures) {
        fprintf(stdout, "  PASS test_filter_empty\n");
    }
    return failures;
}

/*
 * A host's name takes its final form where it enters the system: without
 * its domain, unless prte_keep_fqdn_hostnames - so that every comparison
 * after that point is between names of one form, and none of them has to
 * know about domains.  The hostfile and --host parsers stopped doing this
 * when the shortening moved into prte_ras_base_node_insert(), which neither
 * filter goes through, so a hostfile or --host naming "n02.cluster.org"
 * no longer found the "n02" an allocation held.  Each entry point is
 * checked here, with the name as given kept as the name to launch to.
 */
static int test_hostname_domain(void)
{
    int failures = 0;
    pmix_list_t nodes, *list;
    prte_node_t *nd;
    char path[256], buf[64], *spec;
    bool save_keep = prte_keep_fqdn_hostnames;
    int rc;

    prte_keep_fqdn_hostnames = false;

    /* the rule itself */
    pmix_string_copy(buf, "n02.cluster.test", sizeof(buf));
    CHECK("domain: a qualified name loses its domain",
          prte_hostname_strip_domain(buf) && 0 == strcmp(buf, "n02"));
    pmix_string_copy(buf, "n02", sizeof(buf));
    CHECK("domain: a short name is left alone",
          !prte_hostname_strip_domain(buf) && 0 == strcmp(buf, "n02"));
    pmix_string_copy(buf, "10.1.2.3", sizeof(buf));
    CHECK("domain: an address keeps its dots",
          !prte_hostname_strip_domain(buf) && 0 == strcmp(buf, "10.1.2.3"));
    pmix_string_copy(buf, ".cluster.test", sizeof(buf));
    CHECK("domain: a leading dot is no name to shorten",
          !prte_hostname_strip_domain(buf) && 0 == strcmp(buf, ".cluster.test"));
    prte_keep_fqdn_hostnames = true;
    pmix_string_copy(buf, "n02.cluster.test", sizeof(buf));
    CHECK("domain: kept names are kept whole",
          !prte_hostname_strip_domain(buf) && 0 == strcmp(buf, "n02.cluster.test"));
    prte_keep_fqdn_hostnames = false;

    /* a hostfile */
    if (NULL == write_hostfile("unittest-fq-n02.cluster.test slots=2\n"
                               "unittest-fq-n02\n"
                               "^unittest-fq-n03.cluster.test\n",
                               path, sizeof(path))) {
        fprintf(stderr, "FAIL [domain]: could not write a temp hostfile\n");
        prte_keep_fqdn_hostnames = save_keep;
        return 1;
    }
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    unlink(path);
    CHECK("domain: hostfile parses", PRTE_SUCCESS == rc);
    CHECK("domain: hostfile - both spellings are one node", 1 == pmix_list_get_size(&nodes));
    nd = find_node(&nodes, "unittest-fq-n02");
    CHECK("domain: hostfile - named without the domain", NULL != nd);
    CHECK("domain: hostfile - launched to by the name given",
          NULL != nd && NULL != nd->rawname &&
              0 == strcmp(nd->rawname, "unittest-fq-n02.cluster.test"));
    CHECK("domain: hostfile - a later short entry adds its slot",
          NULL != nd && 3 == nd->slots);
    PMIX_LIST_DESTRUCT(&nodes);

    /* a --host list */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    spec = strdup("unittest-fq-n02.cluster.test:2,unittest-fq-n02");
    rc = prte_util_add_dash_host_nodes(&nodes, spec, NULL, 0);
    free(spec);
    CHECK("domain: --host parses", PRTE_SUCCESS == rc);
    CHECK("domain: --host - both spellings are one node", 1 == pmix_list_get_size(&nodes));
    nd = find_node(&nodes, "unittest-fq-n02");
    CHECK("domain: --host - named without the domain", NULL != nd && 3 == nd->slots);
    CHECK("domain: --host - launched to by the name given",
          NULL != nd && NULL != nd->rawname &&
              0 == strcmp(nd->rawname, "unittest-fq-n02.cluster.test"));
    PMIX_LIST_DESTRUCT(&nodes);

    /* selecting from an allocation that names the node without a domain,
     * by a hostfile and by a --host list that name it with one */
    list = PMIX_NEW(pmix_list_t);
    nd = PMIX_NEW(prte_node_t);
    nd->name = strdup("unittest-fq-n02");
    nd->slots = 4;
    pmix_list_append(list, &nd->super);
    if (NULL == write_hostfile("unittest-fq-n02.cluster.test\n", path, sizeof(path))) {
        fprintf(stderr, "FAIL [domain]: could not write a temp hostfile\n");
        PMIX_LIST_RELEASE(list);
        prte_keep_fqdn_hostnames = save_keep;
        return failures + 1;
    }
    rc = prte_util_filter_hostfile_nodes(list, path, false, NULL, 0);
    unlink(path);
    CHECK("domain: a hostfile selects the node by its qualified name",
          PRTE_SUCCESS == rc && PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_MAPPED));
    PRTE_FLAG_UNSET(nd, PRTE_NODE_FLAG_MAPPED);
    spec = strdup("unittest-fq-n02.cluster.test:3");
    rc = prte_util_filter_dash_host_nodes(list, spec, false, NULL, 0);
    CHECK("domain: --host selects the node by its qualified name",
          PRTE_SUCCESS == rc && PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_MAPPED));
    free(spec);
    spec = strdup("unittest-fq-n02.cluster.test:3");
    CHECK("domain: and gives it the slots it names",
          3 == prte_util_dash_host_compute_slots(nd, spec));
    free(spec);
    PMIX_LIST_RELEASE(list);

    prte_keep_fqdn_hostnames = save_keep;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_hostname_domain\n");
    }
    return failures;
}

/*
 * Reading a hostfile, and filtering a job's nodes through one, used to look
 * each entry up by walking every entry before it - or every node on the
 * job's list - so the cost grew with the square of the file: 40000 lines
 * took 27 s. Both now index what they look up. The bound is loose enough
 * for any build, sanitized or not, and far below what the walk took.
 *
 * Filtering also caps each node at the file's "slots=" for the job, and
 * records the count it had (prte_rmaps_base_record_resize) for the map to
 * put back. That record was a list walked for every node it took, so a
 * file capping every node was quadratic again - 40000 nodes took 5 s under
 * ASan, and twice as many four times as long. Every node is recorded once,
 * and the counts go back as a map would put them back.
 */
static double elapsed(struct timeval *t0)
{
    struct timeval t1;

    gettimeofday(&t1, NULL);
    return (double) (t1.tv_sec - t0->tv_sec) + (double) (t1.tv_usec - t0->tv_usec) / 1e6;
}

static int test_hostfile_scale(void)
{
    int failures = 0, rc, i;
    const int n = 40000;
    char path[256], name[32];
    pmix_list_t nodes;
    prte_node_t *nd;
    struct timeval t0;
    double secs;
    FILE *fp;

    snprintf(path, sizeof(path), "prte_hf_scale_%lu.txt", (unsigned long) getpid());
    fp = fopen(path, "w");
    if (NULL == fp) {
        fprintf(stderr, "FAIL [hostfile scale]: could not write a temp hostfile\n");
        return 1;
    }
    for (i = 0; i < n; i++) {
        fprintf(fp, "node%06d slots=2\n", i);
    }
    fclose(fp);

    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    gettimeofday(&t0, NULL);
    rc = prte_util_add_hostfile_nodes(&nodes, path, NULL, 0);
    secs = elapsed(&t0);
    CHECK("a 40000-line hostfile reads", PRTE_SUCCESS == rc && n == (int) pmix_list_get_size(&nodes));
    if (5.0 < secs) {
        fprintf(stderr, "FAIL [hostfile scale]: reading %d lines took %.1f s\n", n, secs);
        failures++;
    }
    PMIX_LIST_DESTRUCT(&nodes);

    /* a job's list of as many nodes, filtered through the same file */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    for (i = 0; i < n; i++) {
        nd = PMIX_NEW(prte_node_t);
        snprintf(name, sizeof(name), "node%06d", i);
        nd->name = strdup(name);
        nd->slots = 4;
        pmix_list_append(&nodes, &nd->super);
    }
    gettimeofday(&t0, NULL);
    rc = prte_util_filter_hostfile_nodes(&nodes, path, true, NULL, 0);
    secs = elapsed(&t0);
    CHECK("a 40000-node list filters", PRTE_SUCCESS == rc && n == (int) pmix_list_get_size(&nodes));
    if (5.0 < secs) {
        fprintf(stderr, "FAIL [hostfile scale]: filtering %d nodes took %.1f s\n", n, secs);
        failures++;
    }
    CHECK("each capped node's count is recorded once",
          n == (int) pmix_list_get_size(&prte_rmaps_base.resized_nodes));
    nd = (prte_node_t *) pmix_list_get_first(&nodes);
    CHECK("...and the file's count is the job's", 2 == nd->slots);
    /* as the map that filtered would, before the nodes go */
    prte_rmaps_base_restore_resized();
    CHECK("...and goes back afterwards", 4 == nd->slots &&
          0 == pmix_list_get_size(&prte_rmaps_base.resized_nodes));
    PMIX_LIST_DESTRUCT(&nodes);
    unlink(path);

    if (0 == failures) {
        fprintf(stdout, "  PASS test_hostfile_scale\n");
    }
    return failures;
}
/*
 * A DVM held to prte_max_vm_size leaves nodes of the allocation without a
 * daemon. A job whose hostfile or --host names one of them runs on the rest;
 * one that names a node that was never allocated is still refused.
 */
static int test_vm_size_filter(void)
{
    int failures = 0, rc = 0, n, saved = prte_max_vm_size;
    prte_node_t *nd[2];
    pmix_list_t *list = NULL;
    char path[256], *spec = NULL;
    const char *names[2] = {"unittest-vm-n01", "unittest-vm-n02"};
    int pass;

    for (n = 0; n < 2; n++) {
        nd[n] = PMIX_NEW(prte_node_t);
        nd[n]->name = strdup(names[n]);
        nd[n]->index = pmix_pointer_array_add(prte_node_pool, nd[n]);
    }
    nd[0]->daemon = PMIX_NEW(prte_proc_t);

    /* with no limit set, then with one */
    for (pass = 0; pass < 2; pass++) {
        prte_max_vm_size = (0 == pass) ? -1 : 1;

        list = PMIX_NEW(pmix_list_t);
        PMIX_RETAIN(nd[0]);
        pmix_list_append(list, &nd[0]->super);
        if (NULL == write_hostfile("unittest-vm-n01\nunittest-vm-n02\n", path, sizeof(path))) {
            fprintf(stderr, "FAIL [vm_size]: could not write a temp hostfile\n");
            PMIX_LIST_RELEASE(list);
            failures++;
            break;
        }
        rc = prte_util_filter_hostfile_nodes(list, path, true, NULL, 0);
        unlink(path);
        CHECK("vm_size: hostfile", (1 == pass) == (PRTE_SUCCESS == rc));
        CHECK("vm_size: hostfile keeps the node in the DVM",
              0 == pass || 1 == pmix_list_get_size(list));
        PMIX_LIST_RELEASE(list);

        list = PMIX_NEW(pmix_list_t);
        PMIX_RETAIN(nd[0]);
        pmix_list_append(list, &nd[0]->super);
        spec = strdup("unittest-vm-n01:1,unittest-vm-n02:1");
        rc = prte_util_filter_dash_host_nodes(list, spec, true, NULL, 0);
        free(spec);
        CHECK("vm_size: --host", (1 == pass) == (PRTE_SUCCESS == rc));
        CHECK("vm_size: --host keeps the node in the DVM",
              0 == pass || 1 == pmix_list_get_size(list));
        PMIX_LIST_RELEASE(list);

        list = PMIX_NEW(pmix_list_t);
        PMIX_RETAIN(nd[0]);
        pmix_list_append(list, &nd[0]->super);
        spec = strdup("unittest-vm-n01:1,unittest-vm-n03:1");
        rc = prte_util_filter_dash_host_nodes(list, spec, true, NULL, 0);
        free(spec);
        CHECK("vm_size: a node never allocated is refused", PRTE_SUCCESS != rc);
        CHECK("vm_size: and the one that matched is let go of",
              1 == nd[0]->super.super.obj_reference_count);
        PMIX_LIST_RELEASE(list);
    }
    prte_max_vm_size = saved;
    PMIX_RELEASE(nd[0]->daemon);
    nd[0]->daemon = NULL;
    for (n = 0; n < 2; n++) {
        pmix_pointer_array_set_item(prte_node_pool, nd[n]->index, NULL);
        PMIX_RELEASE(nd[n]);
    }
    if (0 == failures) {
        fprintf(stdout, "PASSED test_vm_size_filter\n");
    }
    return failures;
}


static int test_sys_limits(void)
{
    int failures = 0;
    char *errmsg = NULL;
    char *saved = prte_set_max_sys_limits;
    int rc;

    prte_set_max_sys_limits = NULL;
    CHECK("no limits requested is a no-op", PRTE_SUCCESS == prte_util_init_sys_limits(&errmsg));
    CHECK("...and says nothing", NULL == errmsg);

    prte_set_max_sys_limits = "openfiles:many";
    errmsg = NULL;
    rc = prte_util_init_sys_limits(&errmsg);
    CHECK("a non-numeric limit is refused", PRTE_SUCCESS != rc);
    CHECK("...and explains why", NULL != errmsg);
    free(errmsg);

    prte_set_max_sys_limits = ":";
    errmsg = NULL;
    rc = prte_util_init_sys_limits(&errmsg);
    CHECK("a limit with no name is refused", PRTE_SUCCESS != rc && NULL != errmsg);
    free(errmsg);

    prte_set_max_sys_limits = "openfiles:-4";
    errmsg = NULL;
    rc = prte_util_init_sys_limits(&errmsg);
    CHECK("a negative limit is refused", PRTE_SUCCESS != rc);
    free(errmsg);

    prte_set_max_sys_limits = "nosuchresource:4";
    errmsg = NULL;
    rc = prte_util_init_sys_limits(&errmsg);
    CHECK("an unknown resource is refused", PRTE_SUCCESS != rc);
    CHECK("...and explains why", NULL != errmsg);
    free(errmsg);

    prte_set_max_sys_limits = "0";
    errmsg = NULL;
    CHECK("an explicit \"0\" asks for nothing and succeeds",
          PRTE_SUCCESS == prte_util_init_sys_limits(&errmsg));
    free(errmsg);

    prte_set_max_sys_limits = saved;

    CHECK("the page size is sane",
          0 < prte_getpagesize() && 0 == (prte_getpagesize() & (prte_getpagesize() - 1)));

    return failures;
}

/* ------------------------------------------------------------------ */

/* The scanner measures one JSON value in bytes and does not parse it.  A
 * caller supplies the bytes in parts, so the scanner must keep its position
 * between the parts and must stop at the exact end of the value. */

/* Measure a value in one buffer.  A number, and each of the words true, false
 * and null, that continues to the end of the buffer is complete only after
 * the caller reports the end of the document.  prte_json_scan_finish() does
 * that. */
static prte_json_scan_status_t scan_value(const char *buf, size_t len, size_t *extent)
{
    prte_json_scan_t scan;
    prte_json_scan_status_t status;
    size_t used;

    prte_json_scan_init(&scan);
    status = prte_json_scan_feed(&scan, buf, len, &used);

    if (PRTE_JSON_SCAN_NEED_MORE == status) {
        status = prte_json_scan_finish(&scan);
    }

    *extent = scan.extent;
    return status;
}

/* The same, fed in fixed-size pieces instead of all at once. */
static prte_json_scan_status_t scan_value_in_pieces(const char *buf, size_t len, size_t piece,
                                                    size_t *extent)
{
    prte_json_scan_t scan;
    prte_json_scan_status_t status = PRTE_JSON_SCAN_NEED_MORE;
    size_t offset = 0;
    size_t used;

    prte_json_scan_init(&scan);

    while (offset < len) {
        size_t take = (len - offset < piece) ? (len - offset) : piece;

        status = prte_json_scan_feed(&scan, buf + offset, take, &used);
        offset += used;

        if (PRTE_JSON_SCAN_DONE == status || PRTE_JSON_SCAN_MALFORMED == status) {
            break;
        }
    }

    if (PRTE_JSON_SCAN_NEED_MORE == status) {
        status = prte_json_scan_finish(&scan);
    }

    *extent = scan.extent;
    return status;
}

/*
 * What the scanner counts as one value.
 *
 * Each case gives a buffer and, spelled out rather than counted, the piece of
 * it the scanner should measure.  Whatever follows that piece belongs to the
 * caller, not to this value.
 */
/*
 * PMIX_SPAWN_RLIMITS: the limits a job's requester asks for.  The spawn
 * refuses a value it cannot read; a resource this system lacks is skipped,
 * as the attribute allows.  A tool sends its own limits, which must read
 * back.  And a child is only ever lowered to them: never raised, and never
 * left with a soft limit above its hard one.
 */
static int test_spawn_rlimits(void)
{
    int failures = 0, rc, status = 0;
    prte_rlimit_t *lims = NULL;
    size_t n = 0;
    char *mine;
    pid_t pid;
    static const char *bad[] = {"core", "core=1", "core=:1", "core=1:", "core=a:b",
                                "core=-1:4", "core=5:4", "=1:2", "core=1:2,core=0:0",
                                ",", "core=0:0,,nofile=1:2", "core=1 :2", NULL};

    rc = prte_rlimits_parse("core=0:unlimited,nofile=256:1024", &lims, &n);
    CHECK("rlimits: a good list parses", PRTE_SUCCESS == rc && 2 == n && NULL != lims);
    CHECK("rlimits: ...with its values",
          2 == n && 0 == lims[0].soft && RLIM_INFINITY == lims[0].hard &&
          256 == lims[1].soft && 1024 == lims[1].hard);
    CHECK("rlimits: ...and its resources",
          2 == n && RLIMIT_CORE == lims[0].resource && RLIMIT_NOFILE == lims[1].resource);
    free(lims);

    rc = prte_rlimits_parse("nosuchlimit=1:2,core=0:0", &lims, &n);
    CHECK("rlimits: a resource this system lacks is skipped",
          PRTE_SUCCESS == rc && 1 == n && RLIMIT_CORE == lims[0].resource);
    free(lims);

    /* two names that are one resource here - macOS makes RLIMIT_RSS
     * RLIMIT_AS - are both kept, and each only lowers it */
    rc = prte_rlimits_parse("rss=1:2,as=3:4", &lims, &n);
    CHECK("rlimits: two names for one resource are both kept", PRTE_SUCCESS == rc && 2 == n);
    free(lims);

    rc = prte_rlimits_parse("nosuchlimit=1:2", &lims, &n);
    CHECK("rlimits: nothing left is nothing asked", PRTE_SUCCESS == rc && 0 == n && NULL == lims);
    rc = prte_rlimits_parse("", &lims, &n);
    CHECK("rlimits: an empty list asks for nothing", PRTE_SUCCESS == rc && 0 == n && NULL == lims);
    rc = prte_rlimits_parse("core=0:0,", &lims, &n);
    CHECK("rlimits: a trailing comma ends the list", PRTE_SUCCESS == rc && 1 == n);
    free(lims);

    rc = prte_rlimits_parse("core=99999999999999999999999999:unlimited", &lims, &n);
    CHECK("rlimits: a number past any limit is unlimited",
          PRTE_SUCCESS == rc && 1 == n && RLIM_INFINITY == lims[0].soft);
    free(lims);

    CHECK("rlimits: no value is refused", PRTE_ERR_BAD_PARAM == prte_rlimits_parse(NULL, &lims, &n));
    for (int k = 0; NULL != bad[k]; k++) {
        lims = NULL;
        rc = prte_rlimits_parse(bad[k], &lims, &n);
        if (PRTE_ERR_BAD_PARAM != rc || NULL != lims) {
            fprintf(stderr, "FAIL [rlimits: \"%s\" is refused]\n", bad[k]);
            failures++;
        }
        free(lims);
    }

    /* what a tool sends is what it runs under, and reads back */
    mine = prte_rlimits_collect();
    CHECK("rlimits: our own limits are collected", NULL != mine);
    CHECK("rlimits: ...naming the open-file limit",
          NULL != mine && NULL != strstr(mine, "nofile="));
    rc = prte_rlimits_parse(mine, &lims, &n);
    CHECK("rlimits: ...and they read back", PRTE_SUCCESS == rc && 0 < n);
    free(lims);
    free(mine);

    /* lowering, in a child of our own so this process keeps its limits:
     * each failed check sets a bit of the exit status */
    pid = fork();
    if (0 == pid) {
        struct rlimit before, after;
        prte_rlimit_t ask;
        int bits = 0;

        if (0 != getrlimit(RLIMIT_NOFILE, &before) || RLIM_INFINITY == before.rlim_cur ||
            4 > before.rlim_cur) {
            _exit(64);
        }
        /* a lower soft limit, and a hard one asked unlimited: the soft
         * limit drops, the hard one is not raised */
        ask.resource = RLIMIT_NOFILE;
        ask.soft = before.rlim_cur - 1;
        ask.hard = RLIM_INFINITY;
        prte_rlimits_lower(&ask, 1);
        (void) getrlimit(RLIMIT_NOFILE, &after);
        if (after.rlim_cur != before.rlim_cur - 1) {
            bits |= 1;
        }
        if (after.rlim_max != before.rlim_max) {
            bits |= 2;
        }
        /* a soft limit asked back up to where it was, under the hard one
         * - which the process itself could do - is not raised */
        ask.soft = before.rlim_cur;
        ask.hard = after.rlim_max;
        prte_rlimits_lower(&ask, 1);
        (void) getrlimit(RLIMIT_NOFILE, &after);
        if (after.rlim_cur != before.rlim_cur - 1) {
            bits |= 32;
        }
        /* a soft limit asked unlimited and a hard one below the current
         * soft: the hard limit drops, and the soft one with it */
        ask.soft = RLIM_INFINITY;
        ask.hard = after.rlim_cur - 1;
        prte_rlimits_lower(&ask, 1);
        (void) getrlimit(RLIMIT_NOFILE, &before);
        if (before.rlim_max != ask.hard) {
            bits |= 4;
        }
        if (before.rlim_cur != ask.hard) {
            bits |= 8;
        }
        /* nothing asked for higher is raised */
        ask.soft = RLIM_INFINITY;
        ask.hard = RLIM_INFINITY;
        prte_rlimits_lower(&ask, 1);
        (void) getrlimit(RLIMIT_NOFILE, &after);
        if (after.rlim_cur != before.rlim_cur || after.rlim_max != before.rlim_max) {
            bits |= 16;
        }
        _exit(bits);
    }
    CHECK("rlimits: a child to lower limits in", 0 < pid);
    if (0 < pid) {
        (void) waitpid(pid, &status, 0);
        if (WIFEXITED(status) && 64 == WEXITSTATUS(status)) {
            fprintf(stdout, "SKIP [rlimits: lowering]: the open-file limit is too low to test\n");
        } else {
            CHECK("rlimits: the child ran", WIFEXITED(status));
            CHECK("rlimits: a lower soft limit is taken", 0 == (WEXITSTATUS(status) & 1));
            CHECK("rlimits: ...and the hard one is not raised", 0 == (WEXITSTATUS(status) & 2));
            CHECK("rlimits: a lower hard limit is taken", 0 == (WEXITSTATUS(status) & 4));
            CHECK("rlimits: ...and the soft one is held under it",
                  0 == (WEXITSTATUS(status) & 8));
            CHECK("rlimits: nothing is raised", 0 == (WEXITSTATUS(status) & 16));
            CHECK("rlimits: ...not even a soft limit under its hard one",
                  0 == (WEXITSTATUS(status) & 32));
        }
    }
    return failures;
}

static int test_json_scan_extent(void)
{
    static const struct {
        const char *buffer;
        const char *value;
    } cases[] = {
        /* an object ends at its closing brace, whatever comes after it */
        {"{\"a\":1},\"next\"",     "{\"a\":1}"},
        {"[1,2,3] trailing",       "[1,2,3]"},

        /* a quote closes a string only when it is not escaped */
        {"\"a\\\"b\" rest",        "\"a\\\"b\""},
        {"\"a\\\\\" rest",         "\"a\\\\\""},

        /* brackets inside a string are text, not structure */
        {"{\"k\":\"v}\"} rest",    "{\"k\":\"v}\"}"},

        /* whitespace before the value is part of it */
        {"   {\"a\":1}",           "   {\"a\":1}"},

        /* a number or literal ends AT its delimiter without consuming it */
        {"-1.5e-3,next",           "-1.5e-3"},
        {"true}",                  "true"},
        {"null ",                  "null"},

        /* ...or at the end of the stream, where there is no delimiter */
        {"42",                     "42"},
    };

    int failures = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t extent = 0;
        prte_json_scan_status_t status = scan_value(cases[i].buffer, strlen(cases[i].buffer),
                                                    &extent);

        if (PRTE_JSON_SCAN_DONE != status) {
            fprintf(stderr, "FAIL [scan %s]: not measured, status %d\n",
                    cases[i].buffer, (int) status);
            failures++;
            continue;
        }

        if (extent != strlen(cases[i].value)) {
            fprintf(stderr, "FAIL [scan %s]: measured %.*s, expected %s\n",
                    cases[i].buffer, (int) extent, cases[i].buffer, cases[i].value);
            failures++;
        }
    }

    return failures;
}

/*
 * What the scanner refuses.
 *
 * The scanner finds the end of a value.  It does not check that the JSON in
 * the value is valid.  These documents have no end for it to find.
 */
static int test_json_scan_refuses(void)
{
    static const struct {
        const char *buffer;
        const char *why;
    } cases[] = {
        {"{\"a\":[}", "a brace closed by a bracket"},
        {"[}",        "a bracket closed by a brace"},
        {"\"abc",     "a string with no closing quote"},
        {"\"a\\",     "a string ending inside an escape"},
        {"{\"a\":",   "an object that stops mid-member"},
        {"   ",       "whitespace where a value should start"},
        {",1",        "a delimiter where a value should start"},
        {"}",         "a close with nothing open"},
    };

    char too_deep[PRTE_JSON_SCAN_MAX_DEPTH + 1];
    int failures = 0;
    size_t extent = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        prte_json_scan_status_t status = scan_value(cases[i].buffer, strlen(cases[i].buffer),
                                                    &extent);

        if (PRTE_JSON_SCAN_MALFORMED != status) {
            fprintf(stderr, "FAIL [scan]: accepted %s (%s)\n", cases[i].buffer, cases[i].why);
            failures++;
        }
    }

    /* The scanner limits the depth, so a malformed document cannot increase
     * it with no end.  The scanner refuses one bracket more than the limit.
     * The limit itself must still work. */
    memset(too_deep, '[', sizeof(too_deep));
    CHECK("scan: one level past the depth bound is refused",
          PRTE_JSON_SCAN_MALFORMED == scan_value(too_deep, sizeof(too_deep), &extent));

    {
        char at_bound[2 * PRTE_JSON_SCAN_MAX_DEPTH];

        memset(at_bound, '[', PRTE_JSON_SCAN_MAX_DEPTH);
        memset(at_bound + PRTE_JSON_SCAN_MAX_DEPTH, ']', PRTE_JSON_SCAN_MAX_DEPTH);
        CHECK("scan: the depth bound itself is usable",
              PRTE_JSON_SCAN_DONE == scan_value(at_bound, sizeof(at_bound), &extent));
        CHECK("scan: a value at the depth bound measures whole",
              sizeof(at_bound) == extent);
    }

    return failures;
}

/* Measure one buffer in one part, then in parts of each size.  Report any
 * difference. */
static int one_value_survives_splitting(const char *buffer, size_t len)
{
    size_t whole_extent = 0;
    prte_json_scan_status_t whole = scan_value(buffer, len, &whole_extent);
    size_t piece;

    for (piece = 1; piece <= len && piece < 64; piece++) {
        size_t extent = 0;
        prte_json_scan_status_t status = scan_value_in_pieces(buffer, len, piece, &extent);

        if (status != whole || extent != whole_extent) {
            fprintf(stderr, "FAIL [scan]: in %zu-byte pieces gave status %d extent %zu,"
                            " whole gave status %d extent %zu, for: %.*s\n",
                    piece, (int) status, extent, (int) whole, whole_extent, (int) len, buffer);
            return 1;
        }
    }

    return 0;
}

static int test_json_scan_resumes(void)
{
    static const char *const cases[] = {
        "{\"a\":1},\"next\"",       /* splits at the closing brace          */
        "\"a\\\"b\"",               /* splits between a backslash and quote */
        "-1.5e-3,",                 /* splits before a number's delimiter   */
        "true",                     /* splits before the end of the stream  */
        "{\"k\":\"v}\"}",           /* splits inside a quoted bracket       */
        "   {\"a\":[1,[2],{}]}",    /* splits anywhere in a nested value    */
        "{\"a\":[}",                /* a refusal must also be reproducible  */
    };

    int failures = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        failures += one_value_survives_splitting(cases[i], strlen(cases[i]));
    }

    /* Ask the scanner the same question two times and compare the two
     * answers.  Make every short string from the characters that can confuse
     * a scanner.  For each string ask where the value ends.  Ask first with
     * all of the bytes in one part, then with the bytes in many parts.  The
     * two answers must be the same.
     *
     * A real reader gets its bytes from a pipe, so a value can arrive in
     * parts that divide it at any byte.  A scanner that loses its position
     * between two parts reports the wrong end for the value.  The reader then
     * reads a member name from the middle of a value. */
    {
        static const char symbols[] = "{}[]\"\\1,";
        const size_t nsymbols = sizeof(symbols) - 1;
        char buffer[5];
        size_t len;

        for (len = 1; len <= sizeof(buffer) && failures < 5; len++) {
            size_t combinations = 1;
            size_t n;

            for (n = 0; n < len; n++) {
                combinations *= nsymbols;
            }

            /* Count from 0 to combinations-1 in base nsymbols.  Each digit
             * selects one symbol, so each string of this length occurs one
             * time. */
            for (n = 0; n < combinations && failures < 5; n++) {
                size_t remaining = n;
                size_t digit;

                for (digit = 0; digit < len; digit++) {
                    buffer[digit] = symbols[remaining % nsymbols];
                    remaining /= nsymbols;
                }

                failures += one_value_survives_splitting(buffer, len);
            }
        }
    }

    return failures;
}

/* ------------------------------------------------------------------ */

/* The window reads a document that arrives in parts.  It holds no more of the
 * document than the one value that a caller asks for.  These tests supply the
 * document from memory, so they can make the buffer small. */

typedef struct {
    const char *doc;
    size_t len;
    size_t pos;
    size_t chunk;       /* bytes handed over per read, as a pipe would */
} window_source_t;

static size_t window_source_read(char *dest, size_t len, void *cbdata)
{
    window_source_t *src = (window_source_t *) cbdata;
    size_t take = src->len - src->pos;

    if (take > len) {
        take = len;
    }

    if (take > src->chunk) {
        take = src->chunk;
    }

    memcpy(dest, src->doc + src->pos, take);
    src->pos += take;
    return take;
}

/* A walk makes a text record of itself, so a test compares one string. */
typedef struct {
    char text[512];
    size_t used;
} window_trace_t;

static void window_trace_put(window_trace_t *trace, const char *text, size_t len)
{
    if (trace->used + len < sizeof(trace->text)) {
        memcpy(trace->text + trace->used, text, len);
        trace->used += len;
    }

    trace->text[trace->used] = '\0';
}

/* This function writes the name of the member, then '=', then the bytes of
 * the value as the document writes them, then a separator.  It writes the
 * name before it takes the value, because the call that takes the value lets
 * the window use the space of the name again. */
static int window_trace_member(prte_json_window_t *win, const char *key, void *cbdata)
{
    window_trace_t *trace = (window_trace_t *) cbdata;
    const char *bytes = NULL;
    size_t len = 0;
    int err;

    window_trace_put(trace, key, strlen(key));
    window_trace_put(trace, "=", 1);
    err = prte_json_window_take(win, &bytes, &len);

    if (PRTE_SUCCESS != err) {
        return err;
    }

    window_trace_put(trace, bytes, len);
    window_trace_put(trace, ";", 1);
    return PRTE_SUCCESS;
}

static int window_nest_member(prte_json_window_t *win, const char *key, void *cbdata);

static int window_nest_element(prte_json_window_t *win, size_t index, void *cbdata)
{
    window_trace_t *trace = (window_trace_t *) cbdata;
    const char *bytes = NULL;
    size_t len = 0;
    char label[24];
    int err = prte_json_window_take(win, &bytes, &len);

    if (PRTE_SUCCESS != err) {
        return err;
    }

    snprintf(label, sizeof(label), "[%zu]=", index);
    window_trace_put(trace, label, strlen(label));
    window_trace_put(trace, bytes, len);
    window_trace_put(trace, ";", 1);
    return PRTE_SUCCESS;
}

/* This function reads the first element and refuses a second one.  A reader
 * that expects one job in an array does the same. */
static int window_only_element(prte_json_window_t *win, size_t index, void *cbdata)
{
    if (0 != index) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    return prte_json_window_walk_object(win, window_nest_member, cbdata);
}

/* This function reads into a member with the name obj.  It reads an array in
 * a member with the name arr.  It expects one object in a member with the
 * name one.  It discards a member with the name skip.  It records every other
 * member complete. */
static int window_nest_member(prte_json_window_t *win, const char *key, void *cbdata)
{
    if (0 == strcmp(key, "skip")) {
        return prte_json_window_skip(win);
    }

    if (0 == strcmp(key, "obj")) {
        return prte_json_window_walk_object(win, window_nest_member, cbdata);
    }

    if (0 == strcmp(key, "arr")) {
        return prte_json_window_walk_array(win, window_nest_element, cbdata);
    }

    if (0 == strcmp(key, "one")) {
        return prte_json_window_walk_array(win, window_only_element, cbdata);
    }

    return window_trace_member(win, key, cbdata);
}

static int window_walk(const char *document, size_t cap, size_t chunk, window_trace_t *trace)
{
    window_source_t src;
    prte_json_window_t win;
    char buf[256];

    src.doc = document;
    src.len = strlen(document);
    src.pos = 0;
    src.chunk = chunk;

    trace->used = 0;
    trace->text[0] = '\0';

    prte_json_window_init(&win, window_source_read, &src, buf,
                          (cap < sizeof(buf)) ? cap : sizeof(buf));
    return prte_json_window_walk_object(&win, window_nest_member, trace);
}

/*
 * What a walk reports.
 *
 * Each case gives a document and a text record of the walk.  The record has
 * one entry for each member.  The walk reads into the members with the names
 * obj, arr and one, so the record holds their contents in place of them.
 */
static int test_json_window_reports(void)
{
    static const struct {
        const char *document;
        const char *trace;
    } cases[] = {
        /* values come back exactly as the document spells them */
        {"{\"a\":1,\"b\":\"two\",\"c\":null}",   "a=1;b=\"two\";c=null;"},
        /* whitespace around the punctuation belongs to nobody */
        {"{ \"a\" : 1 , \"b\" : 2 }",            "a=1;b=2;"},
        /* a member's value can be an object, taken whole */
        {"{\"a\":{\"in\":[1,2]}}",               "a={\"in\":[1,2]};"},
        /* braces and quotes inside a string are not punctuation */
        {"{\"a\":\"}{\\\"\",\"b\":2}",           "a=\"}{\\\"\";b=2;"},
        /* an empty object and an empty array end where they start */
        {"{\"a\":{},\"b\":[]}",                  "a={};b=[];"},
        /* descending reaches members of a nested object */
        {"{\"obj\":{\"a\":1},\"b\":2}",          "a=1;b=2;"},
        /* an array reports its elements in order, by position */
        {"{\"arr\":[1,\"x\",{\"k\":0}]}",        "[0]=1;[1]=\"x\";[2]={\"k\":0};"},
        /* an empty array leaves nothing behind */
        {"{\"arr\":[]}",                         ""},
        /* the shape the Slurm reader walks: one object inside one array */
        {"{\"one\":[{\"a\":1}],\"b\":2}",        "a=1;b=2;"},
    };

    int failures = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        window_trace_t trace;
        int err = window_walk(cases[i].document, 128, 128, &trace);

        if (PRTE_SUCCESS != err || 0 != strcmp(trace.text, cases[i].trace)) {
            fprintf(stderr, "FAIL [window]: %s gave rc %d and \"%s\", expected \"%s\"\n",
                    cases[i].document, err, trace.text, cases[i].trace);
            failures++;
        }
    }

    return failures;
}

/* What a walk refuses, and why. */
static int test_json_window_refuses(void)
{
    static const struct {
        const char *document;
        const char *why;
    } cases[] = {
        {"[1,2]",                   "the document is not an object"},
        {"{\"a\" 1}",               "a member without its colon"},
        {"{\"a\":1 \"b\":2}",       "two members without a comma"},
        {"{\"a\":1",                "the document ends inside the object"},
        {"{\"arr\":[1 2]}",         "two elements without a comma"},
        {"{\"one\":[{},{}]}",       "a second element where one was expected"},
        {"{1:2}",                   "a member name that is not a string"},
        {"{\"a\":1,}",              "a trailing comma in an object"},
        {"{\"arr\":[1,]}",          "a trailing comma in an array"},
    };

    int failures = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        window_trace_t trace;
        int err = window_walk(cases[i].document, 128, 128, &trace);

        if (PRTE_SUCCESS == err) {
            fprintf(stderr, "FAIL [window]: %s was accepted; %s\n",
                    cases[i].document, cases[i].why);
            failures++;
        }
    }

    return failures;
}

/*
 * A buffer that is smaller than the value that the caller wants.
 *
 * The document can be of any length, and the cost to read it is the size of
 * the buffer.  A value that the window gives to a caller must fit in the
 * buffer complete.
 */
static int test_json_window_bounds(void)
{
    static const char skipped[] = "{\"skip\":\"0123456789012345678901234567890123456789\","
                                  "\"a\":1}";
    static const char taken[] = "{\"pad\":\"0123456789012345678901234567890123456789\"}";

    window_trace_t trace;
    int failures = 0;

    CHECK("window: a value far longer than the window is walked past",
          PRTE_SUCCESS == window_walk(skipped, 16, 4, &trace));
    CHECK("window: and the members after it are still reported",
          0 == strcmp(trace.text, "a=1;"));
    CHECK("window: a value the caller wants and cannot fit is refused",
          PRTE_ERR_MEM_LIMIT_EXCEEDED == window_walk(taken, 16, 4, &trace));

    /* A member name must also be in the buffer complete, and the window
     * holds it there while a handler reads the value.  Thus the buffer can
     * become full because of the name and not because of the value.  Read the
     * same document with each buffer size near the length of its name.  Each
     * walk must report the name or refuse for lack of space.  No walk can
     * read the document incorrectly, and no walk can fail to return. */
    {
        static const char named[] = "{\"0123456789abcdef0123456789\":1}";
        size_t cap;

        for (cap = 8; cap <= 40; cap++) {
            int err = window_walk(named, cap, 3, &trace);

            CHECK("window: a long member name is reported or refused, never misread",
                  (PRTE_SUCCESS == err
                   && 0 == strcmp(trace.text, "0123456789abcdef0123456789=1;"))
                      || PRTE_ERR_MEM_LIMIT_EXCEEDED == err);
        }
    }

    return failures;
}

/*
 * The same document with a different buffer.
 *
 * Read one document with each buffer size and each read size, and compare the
 * reports.  All of them must be the same.  The window discards the bytes that
 * it no longer needs, so both sizes change where those discards occur.  A
 * window that loses its position between two reads reports the wrong end for
 * a value.  The walk then reads a member name from the middle of a value.
 */
static int test_json_window_resizes(void)
{
    static const char document[] = "{\"obj\":{\"s\":\"a}b\\\"c\",\"n\":-1.5e-3},"
                                   "\"arr\":[{},[1,[2]],true],\"one\":[{\"z\":null}]}";
    static const char expected[] = "s=\"a}b\\\"c\";n=-1.5e-3;[0]={};[1]=[1,[2]];[2]=true;"
                                   "z=null;";

    int failures = 0;
    size_t cap;

    /* The longest value a caller takes here is 10 bytes, so a window under
     * that cannot hold one and has nothing to say about agreement. */
    for (cap = 12; cap <= 64 && 5 > failures; cap++) {
        size_t chunk;

        for (chunk = 1; chunk <= 16 && 5 > failures; chunk++) {
            window_trace_t trace;
            int err = window_walk(document, cap, chunk, &trace);

            if (PRTE_SUCCESS != err || 0 != strcmp(trace.text, expected)) {
                fprintf(stderr, "FAIL [window]: a %zu-byte window read %zu bytes at a time"
                                " gave rc %d and \"%s\"\n",
                        cap, chunk, err, trace.text);
                failures++;
            }
        }
    }

    return failures;
}

/*
 * A node's name as a resource manager or a daemon gives it is taken unless
 * it is empty, over 255 bytes, holds a space or control character, or
 * begins with '-' - and so may hold any of the characters XML gives a
 * meaning, which the parseable displays escape.
 */
static int test_node_names_and_xml(void)
{
    int failures = 0;
    char name[300];
    char *x;
    size_t k;
    const char *ok[] = {"n1", "node-01.cluster", "n@1", "a+b:c%d=e", "a&b<c>d\"e'f", "UPPER_x",
                        "\xc3\xa9t\xc3\xa9", NULL};
    const char *bad[] = {"", "-n1", "n 1", "n\t1", "n\n1", "n\r1", "n\x7f" "1", "n\x01" "1", NULL};
    const struct {
        const char *in, *out;
    } esc[] = {{"plain", "plain"},
               {"a&b", "a&amp;b"},
               {"<n>", "&lt;n&gt;"},
               {"q\"q'q", "q&quot;q&apos;q"},
               {"&&", "&amp;&amp;"},
               {"", ""}};

    for (k = 0; NULL != ok[k]; k++) {
        char label[96];

        snprintf(label, sizeof(label), "nodename: \"%s\" is taken", ok[k]);
        CHECK(label, prte_util_node_name_ok(ok[k]));
    }
    for (k = 0; NULL != bad[k]; k++) {
        char label[96];

        snprintf(label, sizeof(label), "nodename: bad case %zu is refused", k);
        CHECK(label, !prte_util_node_name_ok(bad[k]));
    }
    CHECK("nodename: NULL is refused", !prte_util_node_name_ok(NULL));
    memset(name, 'a', sizeof(name));
    name[255] = '\0';
    CHECK("nodename: 255 bytes is taken", prte_util_node_name_ok(name));
    name[255] = 'a';
    name[256] = '\0';
    CHECK("nodename: 256 bytes is refused", !prte_util_node_name_ok(name));

    for (k = 0; k < sizeof(esc) / sizeof(esc[0]); k++) {
        char label[96];

        x = prte_xml_escape(esc[k].in);
        snprintf(label, sizeof(label), "xml: \"%s\" escapes", esc[k].in);
        CHECK(label, NULL != x && 0 == strcmp(x, esc[k].out));
        free(x);
    }
    x = prte_xml_escape(NULL);
    CHECK("xml: NULL is an empty string", NULL != x && '\0' == x[0]);
    free(x);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_node_names_and_xml\n");
    }
    return failures;
}

/* Which processes descend from which: a client's or tool's pid is accepted
 * only from the process started for its rank or a descendant of it. */
static int test_pid_descends(void)
{
    int failures = 0, p[2], hold[2];
    pid_t child, grandchild = 0, orphan = 0;
    char c;

    CHECK("descends: a process from itself", prte_pid_descends_from(getpid(), getpid()));
    CHECK("descends: from its parent", prte_pid_descends_from(getpid(), getppid()));
    CHECK("descends: a parent not from its child", !prte_pid_descends_from(getppid(), getpid()));
    CHECK("descends: nothing from no pid", !prte_pid_descends_from(getpid(), 0) &&
                                               !prte_pid_descends_from(0, getpid()) &&
                                               !prte_pid_descends_from(-1, -1));

    if (0 != pipe(p) || 0 != pipe(hold)) {
        fprintf(stderr, "FAIL [test_pid_descends]: no pipe\n");
        return failures + 1;
    }
    /* a child whose own child outlives it: both wait on "hold", the child
     * for one byte and the grandchild for the end of the pipe */
    child = fork();
    if (0 == child) {
        close(hold[1]);
        grandchild = fork();
        if (0 == grandchild) {
            grandchild = getpid();
            (void) !write(p[1], &grandchild, sizeof(grandchild));
            /* the parent has gone when we are no longer its child */
            child = getppid();
            while (child == getppid()) {
                usleep(1000);
            }
            (void) !write(p[1], &grandchild, sizeof(grandchild));
            while (0 < read(hold[0], &c, 1)) {
                continue;
            }
            _exit(0);
        }
        (void) !read(hold[0], &c, 1);
        _exit(0);
    }
    close(hold[0]);
    CHECK("descends: a grandchild reported", sizeof(grandchild) == read(p[0], &grandchild, sizeof(grandchild)));
    CHECK("descends: a child", prte_pid_descends_from(child, getpid()));
    CHECK("descends: a grandchild", prte_pid_descends_from(grandchild, getpid()));
    CHECK("descends: a grandchild from the child", prte_pid_descends_from(grandchild, child));
    (void) !write(hold[1], "x", 1);
    waitpid(child, NULL, 0);
    CHECK("descends: the orphan reported", sizeof(orphan) == read(p[0], &orphan, sizeof(orphan)));
    CHECK("descends: an orphan no longer does", !prte_pid_descends_from(orphan, child));
    close(hold[1]);
    close(p[0]);
    close(p[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_pid_descends\n");
    }
    return failures;
}

int main(void)
{
    int rc, failures = 0;

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }

    /* the hostfile and dash-host parsers ask whether each name they read is
     * one of ours, and the relative-syntax paths index the node pool */
    prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_pool, 8, INT_MAX, 8);

    failures += test_json_scan_extent();
    failures += test_json_scan_refuses();
    failures += test_json_scan_resumes();
    failures += test_json_window_reports();
    failures += test_json_window_refuses();
    failures += test_json_window_bounds();
    failures += test_json_window_resizes();
    failures += test_compare_name_fields();
    failures += test_name_printing();
    failures += test_proc_targeted();
    failures += test_error_strings();
    failures += test_error_bound();
    failures += test_state_strings();
    failures += test_attr_key_names();
    failures += test_attr_round_trip();
    failures += test_dash_host();
    failures += test_dash_host_names();
    failures += test_node_names_and_xml();
    failures += test_hostfile();
    failures += test_filter_empty();
    failures += test_vm_size_filter();
    failures += test_hostname_domain();
    failures += test_hostfile_scale();
    failures += test_textfile();
    failures += test_hostfile_corpus();
    failures += test_rankfile_corpus();
    failures += test_sys_limits();
    failures += test_spawn_rlimits();
    failures += test_dvm_key();
    failures += test_session_dir();
    failures += test_output_file();
    failures += test_config_file();
    failures += test_child();
    failures += test_pid_descends();

    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all util unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d util unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
