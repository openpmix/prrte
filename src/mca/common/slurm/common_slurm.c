/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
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

#include "src/util/pmix_string_copy.h"
#include "src/util/prte_child.h"

#include "common_slurm.h"

/* The version thresholds, each named for what it gates.
 *
 * Do not fold these into one "minimum supported version".  They are three
 * different questions with three different answers, and a component that
 * asked the wrong one would either refuse a Slurm it can drive or drive one
 * it cannot.
 */
#define PRTE_SLURM_ANCIENT_MAJOR  17   /* below 17.11 PRRTE cannot launch */
#define PRTE_SLURM_ANCIENT_MINOR  11
#define PRTE_SLURM_EARLY_MAJOR    23   /* below 23.11 srun has no */
#define PRTE_SLURM_EARLY_MINOR    11   /*   --external-launcher */
#define PRTE_SLURM_EXTENDED_MAJOR 24   /* 24.05 and up emit the JSON schema */
#define PRTE_SLURM_EXTENDED_MINOR 5    /*   ras/slurm parses */

static prte_common_slurm_version_t slurm_version = {
    .available = false,
    .version = "unknown",
    .major = 0,
    .minor = 0,
    .ancient = false,
    .early = false,
    .extended = false
};
static bool probed = false;

/* Is (major.minor) at or after (want_major.want_minor)? */
static bool at_least(int major, int minor, int want_major, int want_minor)
{
    if (major > want_major) {
        return true;
    }
    if (major < want_major) {
        return false;
    }
    return (minor >= want_minor);
}

/**
 * Run "<cmd> --version" and parse "<package> <major>.<minor>..." out of it.
 * The command is run without a shell, its stderr dropped. This runs during
 * component selection, before any event loop does, so it waits for the
 * command.
 *
 * Returns true when a version was obtained.  Note that a Slurm client
 * establishes a configuration source BEFORE it will print its version, so on
 * a machine with the binaries but no reachable slurm.conf this fails with
 * "Could not establish a configuration source" and no version line at all.
 * That is a legitimate answer -- "there is no Slurm here to speak of" -- not
 * an error to report.
 */
static bool probe_command(const char *cmd)
{
    char *argv[] = {(char *) cmd, "--version", NULL};
    char line[1024], *ptr, *endptr, *verptr;
    prte_child_opts_t opts;
    prte_child_t *child = NULL;
    long major, minor;

    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.output = PRTE_CHILD_OUTPUT_COLLECT;
    opts.max_output = sizeof(line) - 1;
    opts.stderr_to = PRTE_CHILD_STDERR_NULL;
    if (PRTE_SUCCESS != prte_child_run(&opts, &child)) {
        return false;
    }
    /* the first line is the answer */
    if (NULL == child->output || '\0' == child->output[0]) {
        PMIX_RELEASE(child);
        return false;
    }
    pmix_string_copy(line, child->output, sizeof(line));
    PMIX_RELEASE(child);
    ptr = strchr(line, '\n');
    if (NULL != ptr) {
        *(ptr + 1) = '\0';
    }

    /* The line has to BE a version report.  Slurm prefixes its diagnostics
     * with the tool name ("srun: fatal: ..."), so a line whose first word
     * does not name the package is an error message, not an answer.
     *
     * Match the package name as a PREFIX, not as the whole word: Debian and
     * Ubuntu build Slurm under the name "slurm-wlm", so their clients report
     * "slurm-wlm 23.11.4" and a test for "slurm " rejects the answer of the
     * most widely deployed packaging there is.  Rejecting it is not a quiet
     * degradation -- it leaves available == false, which is how a machine
     * with no Slurm at all reads, so plm/slurm declines to select and the
     * DVM falls back to ssh inside a live allocation. */
    if (0 != strncmp(line, "slurm", 5)) {
        return false;
    }
    /* the version is whatever follows the first space */
    verptr = strchr(line, ' ');
    if (NULL == verptr) {
        return false;
    }
    ++verptr;

    /* Parse on the dots.  Step over the separator only if there IS one:
     * "slurm 23" with no minor leaves ptr on the terminating NUL, and
     * walking past that reads whatever the uninitialized tail of the line
     * buffer happens to hold. */
    ptr = verptr;
    major = strtol(ptr, &endptr, 10);
    if (endptr == ptr) {
        return false;
    }
    ptr = endptr;
    if ('\0' != *ptr) {
        ++ptr;
    }
    minor = strtol(ptr, &endptr, 10);
    if (endptr == ptr) {
        minor = 0;
    }

    slurm_version.major = (int) major;
    slurm_version.minor = (int) minor;

    /* keep the reported string, trimmed of its newline, for diagnostics */
    endptr = strpbrk(verptr, " \t\r\n");
    if (NULL != endptr) {
        *endptr = '\0';
    }
    pmix_string_copy(slurm_version.version, verptr, PRTE_COMMON_SLURM_VERSION_MAX);

    return true;
}

char *prte_common_slurm_jobid(void)
{
    char *jobid;

    /* The current spelling first, then the historical one.  Both are set by
     * every Slurm in service today, and they carry the same value when both
     * are present. */
    jobid = getenv("SLURM_JOB_ID");
    if (NULL == jobid) {
        jobid = getenv("SLURM_JOBID");
    }
    return jobid;
}

const prte_common_slurm_version_t *prte_common_slurm_version(void)
{
    /* Several commands are tried rather than just srun because the answer is
     * wanted by two components with two different tools in hand, and any of
     * them reports the same installation's version.  If one is missing from
     * PATH -- a login node with the client tools split across packages, a
     * container with only part of the install -- the next one answers. */
    static const char *const cmds[] = {"srun", "scontrol", "sbatch", "sinfo", NULL};
    int i;

    if (probed) {
        return &slurm_version;
    }
    probed = true;

    for (i = 0; NULL != cmds[i]; i++) {
        if (probe_command(cmds[i])) {
            slurm_version.available = true;
            break;
        }
    }

    if (!slurm_version.available) {
        return &slurm_version;
    }

    slurm_version.ancient = !at_least(slurm_version.major, slurm_version.minor,
                                      PRTE_SLURM_ANCIENT_MAJOR, PRTE_SLURM_ANCIENT_MINOR);
    slurm_version.early = !at_least(slurm_version.major, slurm_version.minor,
                                    PRTE_SLURM_EARLY_MAJOR, PRTE_SLURM_EARLY_MINOR);
    slurm_version.extended = at_least(slurm_version.major, slurm_version.minor,
                                      PRTE_SLURM_EXTENDED_MAJOR, PRTE_SLURM_EXTENDED_MINOR);

    return &slurm_version;
}
