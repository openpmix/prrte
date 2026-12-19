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

/* Reading a Slurm job record through a fixed window. Nothing here knows
 * the shape of a record beyond jobs[0]. */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include <sys/wait.h>

#if PRTE_TESTBUILD_LAUNCHERS
#    include "src/mca/ras/base/testbuild_jansson.h"
#else
#    include <jansson.h>
#endif

#include "src/mca/errmgr/errmgr.h"
#include "src/util/pmix_output.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/prte_json_window.h"

#include "ras_slurm.h"
#include "ras_slurm_jansson.h"
#include "src/mca/common/slurm/common_slurm.h"

/*
 * A job record read through a fixed window.
 *
 * Slurm prints every socket and every core of every allocated node, so the
 * record grows with the total core count of the job's nodes and reaches
 * hundreds of megabytes on a large one. Parsing it whole costs several times
 * that again as a jansson DOM. prte_json_window walks it instead, and jansson
 * only ever sees the bytes of a member this file asks for.
 */
/*
 * Parse the value the window is at.
 *
 * JSON_DECODE_ANY is needed because a member's value stands on its own here,
 * and most of the ones this file wants are numbers or strings. what names the
 * value in whatever this reports.
 */
int prte_ras_slurm_json_load(prte_json_window_t *win, const char *what, json_t **out)
{
    json_error_t json_err;
    const char *bytes = NULL;
    size_t len = 0;
    int err = prte_json_window_take(win, &bytes, &len);

    *out = NULL;

    if (PRTE_ERR_MEM_LIMIT_EXCEEDED == err) {
        pmix_output(0, "ras:slurm:read_job: %s in the record does not fit the"
                       " %lu bytes this DVM reads a field into.",
                    what, (unsigned long) PRTE_SLURM_JSON_WINDOW_SIZE);
        return err;
    }

    if (PRTE_SUCCESS != err) {
        return err;
    }

    *out = json_loadb(bytes, len, JSON_REJECT_DUPLICATES | JSON_DECODE_ANY, &json_err);

    if (NULL == *out) {
        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
            "%s ras:slurm:read_job: %s did not parse: %s",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), what, json_err.text));
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    return PRTE_SUCCESS;
}

/*
 * The listed name matching key, or NULL.
 *
 * What comes back is the list's own pointer, which outlives the window's view
 * of the name.
 */
static const char *prte_ras_slurm_json_wanted(const char *const *keys, const char *key)
{
    size_t i;

    for (i = 0; NULL != keys[i]; i++) {
        if (0 == strcmp(keys[i], key)) {
            return keys[i];
        }
    }

    return NULL;
}

int prte_ras_slurm_json_keep_member(prte_json_window_t *win, const char *key, void *cbdata)
{
    prte_ras_slurm_json_keep_t *keep = (prte_ras_slurm_json_keep_t *) cbdata;
    const char *wanted = prte_ras_slurm_json_wanted(keep->keys, key);
    json_t *value = NULL;
    int err;

    if (NULL == wanted) {
        return prte_json_window_skip(win);
    }

    if (NULL != json_object_get(keep->kept, wanted)) {
        /* Two of a member we act on leaves no way to say which one the record
         * meant. */
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    err = prte_ras_slurm_json_load(win, wanted, &value);

    if (PRTE_SUCCESS == err && 0 != json_object_set_new(keep->kept, wanted, value)) {
        err = PRTE_ERR_OUT_OF_RESOURCE;
    }

    return err;
}

/*
 * How a record is read.
 *
 * "scontrol show job <id> --json" answers with one document, shaped so:
 *
 *     { "meta": {...}, "errors": [...], "jobs": [ { ...the job... } ] }
 *
 * Only "jobs" is read. Every other member of the record is skipped, as is
 * every member of the job the caller did not ask for. Reading the record
 * therefore takes a handler per level, each one calling into the next:
 *
 *     prte_ras_slurm_json_walk_record
 *       record_member  once per member of the record, skips all but "jobs"
 *       only_job       once per element of "jobs", refuses a second element
 *       job_handler    once per member of the job, supplied by the caller
 *
 * What this takes the record to be:
 *
 * - "jobs" holds exactly one job. The query names a single job id, so a
 *   second element means the answer is not to the question this file asked,
 *   and every field read out of it would be ambiguous.
 * - Member order does not matter here. A caller that needs an order says so
 *   for itself.
 * - A skipped member is measured and discarded, never parsed, so a malformed
 *   value inside one goes unnoticed. Only what a caller keeps is parsed.
 */
typedef struct {
    prte_json_window_member_fn_t job_handler;
    void *job_cbdata;
    bool saw_jobs;   /* the record carried a "jobs" member */
    bool saw_job;    /* that member carried a job          */
} prte_ras_slurm_json_record_t;

static int prte_ras_slurm_json_only_job(prte_json_window_t *win, size_t index, void *cbdata)
{
    prte_ras_slurm_json_record_t *record = (prte_ras_slurm_json_record_t *) cbdata;

    if (0 != index) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    record->saw_job = true;
    return prte_json_window_walk_object(win, record->job_handler, record->job_cbdata);
}

static int prte_ras_slurm_json_record_member(prte_json_window_t *win, const char *key,
                                             void *cbdata)
{
    prte_ras_slurm_json_record_t *record = (prte_ras_slurm_json_record_t *) cbdata;

    if (0 != strcmp(key, "jobs")) {
        return prte_json_window_skip(win);
    }

    if (record->saw_jobs) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    record->saw_jobs = true;
    return prte_json_window_walk_array(win, prte_ras_slurm_json_only_job, record);
}

/* Walk the record's one job, handing each of its members to job_handler. */
static int prte_ras_slurm_json_walk_record(prte_json_window_t *win,
                                           prte_json_window_member_fn_t job_handler,
                                           void *job_cbdata)
{
    prte_ras_slurm_json_record_t record = {job_handler, job_cbdata, false, false};
    int err = prte_json_window_walk_object(win, prte_ras_slurm_json_record_member, &record);

    if (PRTE_SUCCESS == err && !record.saw_job) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    return err;
}

/*
 * Run "scontrol show job <id> --json" and walk the record it prints.
 *
 * Started, not waited for: scontrol answers once slurmctld has, and that
 * wait is an event on the progress thread like any other. Once it starts to
 * print, the record is read through the window as it comes - scontrol makes
 * one request and prints only once it holds the whole reply, so what is left
 * to wait for then is scontrol writing out what it already has. The record
 * is read to its end even when a member is refused, so scontrol is never
 * left writing into a closed pipe and its status means what it says. Its
 * status is checked ahead of the walk's own error, which a scontrol that
 * failed would explain.
 */
typedef struct {
    pmix_object_t super;
    prte_json_window_member_fn_t job_handler;
    void *job_cbdata;
    prte_ras_slurm_json_done_fn_t done;
    void *cbdata;
    prte_child_t *child;
    char *buf;
    int walk_err;
    bool walked;
    bool io_error;
} prte_ras_slurm_json_cmd_t;

static void jcmd_con(prte_ras_slurm_json_cmd_t *j)
{
    j->job_handler = NULL;
    j->job_cbdata = NULL;
    j->done = NULL;
    j->cbdata = NULL;
    j->child = NULL;
    j->buf = NULL;
    j->walk_err = PRTE_SUCCESS;
    j->walked = false;
    j->io_error = false;
}
static void jcmd_des(prte_ras_slurm_json_cmd_t *j)
{
    free(j->buf);
}
static PMIX_CLASS_INSTANCE(prte_ras_slurm_json_cmd_t, pmix_object_t, jcmd_con, jcmd_des);

/* The window's reader: what scontrol has printed, to len bytes or its end */
static size_t prte_ras_slurm_json_read(char *dest, size_t len, void *cbdata)
{
    prte_ras_slurm_json_cmd_t *j = (prte_ras_slurm_json_cmd_t *) cbdata;
    size_t got = 0;
    ssize_t r;

    while (got < len) {
        r = prte_child_read(j->child, dest + got, len - got);
        if (0 > r) {
            j->io_error = true;
            break;
        }
        if (0 == r) {
            break;
        }
        got += (size_t) r;
    }
    return got;
}

static void prte_ras_slurm_json_stream(prte_child_t *child, void *cbdata)
{
    prte_ras_slurm_json_cmd_t *j = (prte_ras_slurm_json_cmd_t *) cbdata;
    prte_json_window_t win;

    j->child = child;
    prte_json_window_init(&win, prte_ras_slurm_json_read, j, j->buf, PRTE_SLURM_JSON_WINDOW_SIZE);
    j->walk_err = prte_ras_slurm_json_walk_record(&win, j->job_handler, j->job_cbdata);
    prte_json_window_drain(&win);
    j->walked = true;
    j->child = NULL;
}

static void prte_ras_slurm_json_exited(prte_child_t *child, void *cbdata)
{
    prte_ras_slurm_json_cmd_t *j = (prte_ras_slurm_json_cmd_t *) cbdata;
    int status = child->status;
    int err;

    if (j->io_error) {
        err = PRTE_ERR_FILE_READ_FAILURE;
        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
            "%s ras:slurm:read_job: error reading from stream.",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        PRTE_ERROR_LOG(err);
    } else if (!WIFEXITED(status)) {
        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
            "%s ras:slurm:read_job: scontrol died on signal %d.",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), WIFSIGNALED(status) ? WTERMSIG(status) : -1));
        err = PRTE_ERR_SLURM_QUERY_FAILURE;
        PRTE_ERROR_LOG(err);
    } else if (0 != WEXITSTATUS(status)) {
        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
            "%s ras:slurm:read_job: non-zero exit code (%d) from scontrol command.",
            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), WEXITSTATUS(status)));
        err = PRTE_ERR_SLURM_QUERY_FAILURE;
        PRTE_ERROR_LOG(err);
    } else if (!j->walked) {
        err = PRTE_ERR_JSON_PARSE_FAILURE;
        PRTE_ERROR_LOG(err);
    } else {
        err = j->walk_err;
        if (PRTE_SUCCESS != err) {
            PRTE_ERROR_LOG(err);
        }
    }
    j->done(err, j->cbdata);
    PMIX_RELEASE(j);
}

/*
 * @param[in] slurm_jobid  Slurm job ID to query.
 * @param[in] job_handler  handler for each member of the job's record.
 * @param[in] job_cbdata   passed to job_handler.
 * @param[in] done         called once, with the outcome, if this returns
 *                         PRTE_SUCCESS; never otherwise.
 */
int prte_ras_slurm_json_start(const char *slurm_jobid, prte_json_window_member_fn_t job_handler,
                              void *job_cbdata, prte_ras_slurm_json_done_fn_t done, void *cbdata)
{
    char *argv[] = {"scontrol", "show", "job", NULL, "--json", NULL};
    prte_ras_slurm_json_cmd_t *j;
    prte_child_opts_t opts;
    int err;

    if (NULL == slurm_jobid || NULL == job_handler || NULL == done) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    err = prte_ras_slurm_validate_jobid(slurm_jobid);

    if (PRTE_SUCCESS != err) {
        PRTE_ERROR_LOG(err);
        return err;
    }

    j = PMIX_NEW(prte_ras_slurm_json_cmd_t);
    if (NULL == j || NULL == (j->buf = malloc(PRTE_SLURM_JSON_WINDOW_SIZE))) {
        if (NULL != j) {
            PMIX_RELEASE(j);
        }
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    j->job_handler = job_handler;
    j->job_cbdata = job_cbdata;
    j->done = done;
    j->cbdata = cbdata;

    argv[3] = (char *) slurm_jobid;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.output = PRTE_CHILD_OUTPUT_STREAM;
    opts.stderr_to = PRTE_CHILD_STDERR_INHERIT;
    opts.stream_fn = prte_ras_slurm_json_stream;
    opts.exit_fn = prte_ras_slurm_json_exited;
    opts.cbdata = j;

    err = prte_ras_slurm_cmd_start(&opts, NULL, false);
    if (PRTE_SUCCESS != err) {
        pmix_output(0, "ras:slurm:read_job: could not run scontrol: %s", prte_strerror(err));
        PMIX_RELEASE(j);
    }
    return err;
}

/*
 * Read the named members of a job's record.
 *
 * What the callback is handed is an object holding whichever of keys the
 * record carried, so the helpers that read a whole record work on it
 * unchanged; it is the callback's to decref.
 */
typedef struct {
    pmix_object_t super;
    prte_ras_slurm_json_keep_t keep;
    prte_ras_slurm_fields_fn_t done;
    void *cbdata;
} prte_ras_slurm_fields_cmd_t;
static PMIX_CLASS_INSTANCE(prte_ras_slurm_fields_cmd_t, pmix_object_t, NULL, NULL);

static void prte_ras_slurm_fields_read(int err, void *cbdata)
{
    prte_ras_slurm_fields_cmd_t *f = (prte_ras_slurm_fields_cmd_t *) cbdata;

    if (PRTE_SUCCESS != err) {
        json_decref(f->keep.kept);
        f->done(err, NULL, f->cbdata);
    } else {
        f->done(PRTE_SUCCESS, f->keep.kept, f->cbdata);
    }
    PMIX_RELEASE(f);
}

/*
 * @param[in]  slurm_jobid   Slurm job ID to query.
 * @param[in]  keys          NULL-terminated member names to keep; must
 *                           last until done is called.
 */
int prte_ras_slurm_read_job_fields(const char *slurm_jobid, const char *const *keys,
                                   prte_ras_slurm_fields_fn_t done, void *cbdata)
{
    prte_ras_slurm_fields_cmd_t *f;
    int err;

    if (NULL == keys || NULL == done) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    }

    f = PMIX_NEW(prte_ras_slurm_fields_cmd_t);
    if (NULL == f) {
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    f->keep.keys = keys;
    f->keep.kept = json_object();
    f->done = done;
    f->cbdata = cbdata;

    if (NULL == f->keep.kept) {
        PMIX_RELEASE(f);
        PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    err = prte_ras_slurm_json_start(slurm_jobid, prte_ras_slurm_json_keep_member, &f->keep,
                                    prte_ras_slurm_fields_read, f);
    if (PRTE_SUCCESS != err) {
        json_decref(f->keep.kept);
        PMIX_RELEASE(f);
    }
    return err;
}

/**
 * Check if we have the Jansson library available in compilation
 */
bool prte_ras_slurm_have_jansson(void)
{
    return true;
}

/*
 * Read the value of one Slurm numeric object out of a job record.
 *
 * A field that is absent, unset or infinite reads back as 0; only a field of
 * the wrong shape fails.
 *
 * @param[in]  job JSON job object.
 * @param[in]  key Field name to read.
 * @param[out] out The number, or 0.
 */
int prte_ras_slurm_get_json_numobj_value(json_t *job, const char *key, int64_t *out)
{
    if (NULL == job || NULL == key || NULL == out) {
        return PRTE_ERR_BAD_PARAM;
    }

    *out = 0;

    json_t *field = json_object_get(job, key);
    if (NULL == field || json_is_null(field)) {
        return PRTE_SUCCESS;
    }
    if (!json_is_object(field)) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    json_t *set_flag = json_object_get(field, num_obj_subfields[NUM_OBJ_SUBFIELD_SET]);
    if (NULL == set_flag || !json_is_boolean(set_flag)) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }
    if (!json_is_true(set_flag)) {
        return PRTE_SUCCESS;
    }

    json_t *inf_flag = json_object_get(field, num_obj_subfields[NUM_OBJ_SUBFIELD_INFINITE]);
    if (NULL == inf_flag || !json_is_boolean(inf_flag)) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }
    if (json_is_true(inf_flag)) {
        return PRTE_SUCCESS;
    }

    json_t *num_field = json_object_get(field, num_obj_subfields[NUM_OBJ_SUBFIELD_NUMBER]);
    if (NULL == num_field || !json_is_integer(num_field)) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    json_int_t num = json_integer_value(num_field);
    if (0 > num) {
        return PRTE_ERR_JSON_PARSE_FAILURE;
    }

    *out = (int64_t) num;

    return PRTE_SUCCESS;
}
