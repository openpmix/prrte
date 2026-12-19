/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
 *                         All rights reserved.
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/util/name_fns.h"
#include "src/util/pmix_output.h"
#include "src/util/prte_child.h"

#include "ras_slurm.h"
#include "src/mca/common/slurm/common_slurm.h"
#include "src/mca/ras/base/base.h"

/**
 * @brief Can we serve an elastic allocation request?
 *
 * The whole modify surface -- extend, release and cancel -- rests on reading
 * "scontrol show job <id> --json", and three independent things can stop it.
 * Each of the three entry points asks here first, so a request is refused
 * cleanly rather than half-served, and so the refusal names the actual
 * reason.
 *
 * Two of the three are settled at configure time and folded into one flag by
 * configure.m4: jansson, and whether the Slurm found there was new enough.
 * The third is only knowable here: PRRTE is very often built somewhere other
 * than where it runs -- a build node, a container image, a shared filesystem
 * older than the cluster around it -- so the version that matters is the one
 * on THIS machine, which src/mca/common/slurm probes once and both Slurm
 * components read.
 *
 * The reasons are reported separately on purpose.  They used to share one
 * message naming jansson, which is a plain falsehood on a machine that has
 * jansson and a Slurm too old to emit the schema the parser reads -- and
 * that machine is every stock Ubuntu 24.04, so it is not a corner case.
 *
 * @param[in] quiet  Suppress the diagnostic on refusal (e.g. when the caller
 *                   just wants the answer, not a report to the user).
 *
 * @return true when the request can be served, false (having said why,
 *         unless quiet) when it cannot.
 */
bool prte_ras_slurm_have_extensions(bool quiet)
{
    const prte_common_slurm_version_t *slurm;

#if PRTE_HAVE_SLURM_EXTENSIONS
    if (!prte_ras_slurm_have_jansson()) {
        if (!quiet) {
            pmix_output(0, "ras:slurm:modify: "
                        "Jansson support is required but not enabled in this build");
        }
        return false;
    }

    /* The build is capable; is the scheduler in front of us?  A Slurm we
     * cannot interrogate is NOT treated as too old: this component only runs
     * with SLURM_JOBID set, so something launched us, and refusing on a
     * failed popen would turn a transient into a policy. */
    slurm = prte_common_slurm_version();
    if (slurm->available && !slurm->extended) {
        if (!quiet) {
            pmix_output(0, "ras:slurm:modify: this Slurm (%s) is older than %s, "
                        "whose JSON schema the allocation extensions read. The "
                        "request cannot be served; extend/release/cancel need a "
                        "newer Slurm.",
                        slurm->version, PRTE_SLURM_MIN_EXT_VERSION);
        }
        return false;
    }
    return true;
#else
    /* Say what is true of the build, and let the reader draw the conclusion.
     * Naming a single cause here would be wrong at least a third of the time:
     * the extensions are switched off by an old Slurm, by a missing jansson,
     * or by --disable-slurm-extensions, and configure folds all three into
     * one flag. */
    slurm = prte_common_slurm_version();
    if (!quiet) {
        pmix_output(0, "ras:slurm:modify: the Slurm elastic allocation extensions "
                    "were not built into this PRRTE. They need jansson and Slurm "
                    "%s or later; this tree was configured against Slurm %s, and "
                    "is running under Slurm %s. Rebuild with "
                    "--enable-slurm-extensions (and --with-jansson) to enable "
                    "them.",
                    PRTE_SLURM_MIN_EXT_VERSION, PRTE_SLURM_VERSION_STRING,
                    slurm->version);
    }
    return false;
#endif
}

/*
 * The commands ras/slurm runs - salloc, scancel, scontrol - each through
 * prte_child, so none of them is run by a shell or holds up the progress
 * thread while it waits on slurmctld. Each is recorded here while it runs,
 * so that finalize can deal with the ones still running: the event loop
 * that would deliver their ends does not run again. finalize first sets
 * prte_ras_slurm_finalizing (cmds_finalizing), so that the scancels it
 * runs are waited for, and once they are done disowns every command still
 * running - and kills and reaps the ones started kill_at_finalize, which
 * is salloc: it holds a request Slurm would otherwise go on granting.
 */
typedef struct {
    pmix_list_item_t super;
    prte_child_t *child;
    prte_child_line_fn_t line_fn;
    prte_child_stream_fn_t stream_fn;
    prte_child_exit_fn_t exit_fn;
    void *cbdata;
    bool kill_at_finalize;
} prte_ras_slurm_cmd_t;

static void cmd_con(prte_ras_slurm_cmd_t *c)
{
    c->child = NULL;
    c->line_fn = NULL;
    c->stream_fn = NULL;
    c->exit_fn = NULL;
    c->cbdata = NULL;
    c->kill_at_finalize = false;
}
static void cmd_des(prte_ras_slurm_cmd_t *c)
{
    if (NULL != c->child) {
        PMIX_RELEASE(c->child);
    }
}
static PMIX_CLASS_INSTANCE(prte_ras_slurm_cmd_t, pmix_list_item_t, cmd_con, cmd_des);

static pmix_list_t cmds;
static bool cmds_ready = false;

/* Set once ras/slurm starts to finalize: from then on a command is waited
 * for, since nothing will deliver its end */
bool prte_ras_slurm_finalizing = false;

static void cmd_line(prte_child_t *child, const char *line, void *cbdata)
{
    prte_ras_slurm_cmd_t *c = (prte_ras_slurm_cmd_t *) cbdata;

    c->line_fn(child, line, c->cbdata);
}

static void cmd_stream(prte_child_t *child, void *cbdata)
{
    prte_ras_slurm_cmd_t *c = (prte_ras_slurm_cmd_t *) cbdata;

    c->stream_fn(child, c->cbdata);
}

static void cmd_exit(prte_child_t *child, void *cbdata)
{
    prte_ras_slurm_cmd_t *c = (prte_ras_slurm_cmd_t *) cbdata;

    pmix_list_remove_item(&cmds, &c->super);
    if (NULL != c->exit_fn) {
        c->exit_fn(child, c->cbdata);
    }
    PMIX_RELEASE(c);
}

int prte_ras_slurm_cmd_start(const prte_child_opts_t *opts, prte_child_t **child,
                             bool kill_at_finalize)
{
    prte_ras_slurm_cmd_t *c;
    prte_child_opts_t o;
    int rc;

    if (NULL != child) {
        *child = NULL;
    }
    if (NULL == opts) {
        return PRTE_ERR_BAD_PARAM;
    }
    if (!cmds_ready) {
        PMIX_CONSTRUCT(&cmds, pmix_list_t);
        cmds_ready = true;
    }
    c = PMIX_NEW(prte_ras_slurm_cmd_t);
    if (NULL == c) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    c->line_fn = opts->line_fn;
    c->stream_fn = opts->stream_fn;
    c->exit_fn = opts->exit_fn;
    c->cbdata = opts->cbdata;
    c->kill_at_finalize = kill_at_finalize;

    o = *opts;
    o.line_fn = (NULL == opts->line_fn) ? NULL : cmd_line;
    o.stream_fn = (NULL == opts->stream_fn) ? NULL : cmd_stream;
    o.exit_fn = cmd_exit;
    o.cbdata = c;
    rc = prte_child_start(&o, &c->child);
    if (PRTE_SUCCESS != rc) {
        PMIX_RELEASE(c);
        return rc;
    }
    pmix_list_append(&cmds, &c->super);
    if (NULL != child) {
        PMIX_RETAIN(c->child);
        *child = c->child;
    }
    return PRTE_SUCCESS;
}

void prte_ras_slurm_cmds_finalizing(void)
{
    prte_ras_slurm_finalizing = true;
}

void prte_ras_slurm_cmds_finalize(void)
{
    prte_ras_slurm_cmd_t *c;

    prte_ras_slurm_finalizing = true;
    if (!cmds_ready) {
        return;
    }
    while (NULL != (c = (prte_ras_slurm_cmd_t *) pmix_list_remove_first(&cmds))) {
        if (c->kill_at_finalize) {
            prte_child_terminate(c->child);
        } else {
            prte_child_disown(c->child);
        }
        PMIX_RELEASE(c);
    }
    PMIX_DESTRUCT(&cmds);
    cmds_ready = false;
}

/* What a Slurm command said, for a report: its output and error, as one
 * line, ending in "..." where there was more than the report holds */
const char *prte_ras_slurm_cmd_said(prte_child_t *child)
{
    size_t n;

    if (NULL == child->output || 0 == child->output_len) {
        return "(no output)";
    }
    for (n = 0; n < child->output_len; n++) {
        if ('\n' == child->output[n] || '\r' == child->output[n]) {
            child->output[n] = ' ';
        }
    }
    while (0 < n && ' ' == child->output[n - 1]) {
        child->output[--n] = '\0';
    }
    child->output_len = n;
    if (child->truncated && 3 <= n) {
        memcpy(child->output + n - 3, "...", 3);
    }
    return child->output;
}

/* Options for a short Slurm command whose output only matters as the
 * reason it failed */
void prte_ras_slurm_cmd_opts(prte_child_opts_t *opts, char **argv, prte_child_exit_fn_t exit_fn,
                             void *cbdata)
{
    memset(opts, 0, sizeof(*opts));
    opts->argv = argv;
    opts->output = PRTE_CHILD_OUTPUT_COLLECT;
    opts->stderr_to = PRTE_CHILD_STDERR_OUTPUT;
    opts->max_output = PRTE_SLURM_ERR_STR_MAX_LEN;
    opts->exit_fn = exit_fn;
    opts->cbdata = cbdata;
}

/* The end of an scancel: only a failure has anything to say */
static void kill_done(prte_child_t *child, void *cbdata)
{
    char *job_id = (char *) cbdata;

    if (!prte_child_succeeded(child->status)) {
        pmix_output(0, "ras:slurm:kill_job: failed to kill job %s: %s.", job_id,
                    prte_ras_slurm_cmd_said(child));
    }
    free(job_id);
}

/*
 * Cancel a Slurm job using scancel.
 *
 * Started, not waited for, unless ras/slurm is finalizing - then there is
 * no event loop to hear of its end, and it is waited for. A failure is
 * reported when scancel ends, with what it said.
 *
 * @param[in]  slurm_jobid   Null-terminated Slurm job ID string to cancel.
 */
int prte_ras_slurm_kill_job(const char *slurm_jobid)
{
    char *argv[] = {"scancel", NULL, NULL};
    prte_child_opts_t opts;
    prte_child_t *child = NULL;
    char *job_id = NULL;
    int err;

    /* Make sure the job ID given is something reasonable */
    err = prte_ras_slurm_validate_jobid(slurm_jobid);

    if(PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                        "%s ras:slurm:kill_job: killing job %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), slurm_jobid));

    argv[1] = (char *) slurm_jobid;
    job_id = strdup(slurm_jobid);
    if (NULL == job_id) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    prte_ras_slurm_cmd_opts(&opts, argv, kill_done, job_id);

    if (prte_ras_slurm_finalizing) {
        err = prte_child_run(&opts, &child);
        if (PRTE_SUCCESS == err) {
            kill_done(child, job_id);
            PMIX_RELEASE(child);
            return PRTE_SUCCESS;
        }
    } else {
        err = prte_ras_slurm_cmd_start(&opts, NULL, false);
        if (PRTE_SUCCESS == err) {
            return PRTE_SUCCESS;
        }
    }
    pmix_output(0, "ras:slurm:kill_job: could not run scancel for job %s: %s", slurm_jobid,
                prte_strerror(err));
    free(job_id);
    return err;
}

/*
 * Check whether a string contains control characters
 *
 * Rejects the string if it contains any control characters
 */
int prte_ras_slurm_token_has_control_chars(const char *s, size_t len, bool *has_control_chars)
{
    if (NULL == s || NULL == has_control_chars) {
        return PRTE_ERR_BAD_PARAM;
    }

    *has_control_chars = false;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];

        /* check if control character */
        if (c < 0x20 || c == 0x7f) {
            *has_control_chars = true;
            break;
        }
    }

    return PRTE_SUCCESS;
}
