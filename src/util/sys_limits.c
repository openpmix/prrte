/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2013-2015 Los Alamos National Security, LLC. All rights
 *                         reserved.
 * Copyright (c) 2014-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2020      NVIDIA Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"

#include <stdlib.h>
#include <string.h>

#include <errno.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif
#ifdef HAVE_SYS_RESOURCE_H
#    include <sys/resource.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "constants.h"
#include "src/runtime/prte_globals.h"

#include "src/util/pmix_argv.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_show_help.h"
#include "src/util/sys_limits.h"

/*
 * Create and initialize storage for the system limits
 */
PRTE_EXPORT prte_sys_limits_t prte_sys_limits = {
    /* initialized = */ false,
    /* num_files   = */ -1,
    /* num_procs   = */ -1,
    /* file_size   = */ 0};

static int prte_setlimit(int resource, char *value, rlim_t *out)
{
    struct rlimit rlim, rlim_set;
    rlim_t maxlim;

    rlim.rlim_cur = 0;

    if (NULL == value || '\0' == value[0]) {
        return PRTE_ERR_BAD_PARAM;
    }
    if (0 == strcmp(value, "max")) {
        maxlim = (rlim_t) -1;
    } else if (0 == strncmp(value, "unlimited", strlen(value))) {
        maxlim = RLIM_INFINITY;
    } else {
        char *endptr = NULL;
        long lval;

        /* strtol() reports a non-numeric value as zero, and this function
         * then dutifully *lowered* the limit to zero - "openfiles:many"
         * left the daemon unable to open a single file. Refuse anything
         * that is not a complete non-negative integer instead. */
        errno = 0;
        lval = strtol(value, &endptr, 10);
        if (0 != errno || NULL == endptr || '\0' != *endptr || 0 > lval) {
            return PRTE_ERR_BAD_PARAM;
        }
        maxlim = (rlim_t) lval;
    }

    if (0 <= getrlimit(resource, &rlim)) {
        if (rlim.rlim_max < maxlim) {
            rlim_set.rlim_cur = rlim.rlim_max;
            rlim_set.rlim_max = rlim.rlim_max;
        } else {
            rlim_set.rlim_cur = maxlim;
            rlim_set.rlim_max = maxlim;
        }
        if (0 <= setrlimit(resource, &rlim_set)) {
            rlim.rlim_cur = rlim_set.rlim_cur;
        } else if (RLIM_INFINITY == maxlim) {
            /* if unlimited wasn't allowed, try to set
             * to max allowed
             */
            rlim_set.rlim_cur = rlim.rlim_max;
            rlim_set.rlim_max = rlim.rlim_max;
            if (0 <= setrlimit(resource, &rlim_set)) {
                rlim.rlim_cur = rlim_set.rlim_cur;
            } else {
                return PRTE_ERROR;
            }
        } else {
            return PRTE_ERROR;
        }
    } else {
        return PRTE_ERROR;
    }
    *out = rlim.rlim_cur;
    return PRTE_SUCCESS;
}

int prte_util_init_sys_limits(char **errmsg)
{
    char **lims, **lim = NULL, *setlim;
    int i, rc = PRTE_ERROR;
    rlim_t value;

    /* if limits were not given, then nothing to do */
    if (NULL == prte_set_max_sys_limits) {
        return PRTE_SUCCESS;
    }

    /* parse the requested limits to set - a list with no entries in it
     * asks for nothing */
    lims = PMIx_Argv_split(prte_set_max_sys_limits, ',');
    if (NULL == lims) {
        return PRTE_SUCCESS;
    }

    /* each limit is expressed as a "param:value" pair */
    for (i = 0; NULL != lims[i]; i++) {
        lim = PMIx_Argv_split(lims[i], ':');
        if (NULL == lim) {
            /* nothing but colons */
            *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-unrecognized", true,
                                            lims[i], "");
            goto out;
        }
        if (1 == PMIx_Argv_count(lim)) {
            setlim = "max";
        } else {
            setlim = lim[1];
        }

        /* for historical reasons, a value of "1" means
         * that we set the limits on #files, #children,
         * and max file size
         */
        if (0 == strcmp(lim[0], "1")) {
#if HAVE_DECL_RLIMIT_NOFILE
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_NOFILE, "max", &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "openfiles", "max");
                goto out;
            }
            prte_sys_limits.num_files = value;
#endif
#if HAVE_DECL_RLIMIT_NPROC
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_NPROC, "max", &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "maxchildren", "max");
                goto out;
            }
            prte_sys_limits.num_procs = value;
#endif
#if HAVE_DECL_RLIMIT_FSIZE
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_FSIZE, "max", &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "filesize", "max");
                goto out;
            }
            prte_sys_limits.file_size = value;
#endif
            break;
        } else if (0 == strcmp(lim[0], "0")) {
            /* user didn't want anything set */
            break;
        }

        /* process them separately */
        if (0 == strcmp(lim[0], "core")) {
#if HAVE_DECL_RLIMIT_CORE
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_CORE, setlim, &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "core", setlim);
                goto out;
            }
#endif
        } else if (0 == strcmp(lim[0], "filesize")) {
#if HAVE_DECL_RLIMIT_FSIZE
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_FSIZE, setlim, &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "filesize", setlim);
                goto out;
            }
            prte_sys_limits.file_size = value;
#endif
        } else if (0 == strcmp(lim[0], "maxmem")) {
#if HAVE_DECL_RLIMIT_AS
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_AS, setlim, &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "maxmem", setlim);
                goto out;
            }
#endif
        } else if (0 == strcmp(lim[0], "openfiles")) {
#if HAVE_DECL_RLIMIT_NOFILE
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_NOFILE, setlim, &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "openfiles", setlim);
                goto out;
            }
            prte_sys_limits.num_files = value;
#endif
        } else if (0 == strcmp(lim[0], "stacksize")) {
#if HAVE_DECL_RLIMIT_STACK
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_STACK, setlim, &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "stacksize", setlim);
                goto out;
            }
#endif
        } else if (0 == strcmp(lim[0], "maxchildren")) {
#if HAVE_DECL_RLIMIT_NPROC
            if (PRTE_SUCCESS != prte_setlimit(RLIMIT_NPROC, setlim, &value)) {
                *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-failed", true,
                                                "maxchildren", setlim);
                goto out;
            }
            prte_sys_limits.num_procs = value;
#endif
        } else {
            *errmsg = pmix_show_help_string("help-prte-util.txt", "sys-limit-unrecognized", true,
                                            lim[0], setlim);
            goto out;
        }
        PMIx_Argv_free(lim);
        lim = NULL;
    }

    /* indicate we initialized the limits structure */
    prte_sys_limits.initialized = true;

    rc = PRTE_SUCCESS;

out:
    PMIx_Argv_free(lims);
    if (NULL != lim) {
        PMIx_Argv_free(lim);
    }

    return rc;
}

int prte_getpagesize(void)
{
    static int page_size = -1;

    if (page_size != -1) {
        // testing in a loop showed sysconf() took ~5 usec vs ~0.3 usec with it cached
        return page_size;
    }

#ifdef HAVE_GETPAGESIZE
    return page_size = getpagesize();
#elif defined(_SC_PAGESIZE)
    return page_size = sysconf(_SC_PAGESIZE);
#elif defined(_SC_PAGE_SIZE)
    return page_size = sysconf(_SC_PAGE_SIZE);
#else
    return page_size = 65536; /* safer to overestimate than under */
#endif
}

/* The resources a PMIX_SPAWN_RLIMITS value may name, by the name the
 * attribute gives them: the RLIMIT_ constant, lower case, without the
 * prefix. Only those this system defines are listed - a name it does not
 * have is one the attribute says to skip. Two names may be one resource:
 * macOS defines RLIMIT_RSS as RLIMIT_AS */
static const struct {
    const char *name;
    int resource;
} rlimit_names[] = {
#ifdef RLIMIT_AS
    {"as", RLIMIT_AS},
#endif
#ifdef RLIMIT_CORE
    {"core", RLIMIT_CORE},
#endif
#ifdef RLIMIT_CPU
    {"cpu", RLIMIT_CPU},
#endif
#ifdef RLIMIT_DATA
    {"data", RLIMIT_DATA},
#endif
#ifdef RLIMIT_FSIZE
    {"fsize", RLIMIT_FSIZE},
#endif
#ifdef RLIMIT_LOCKS
    {"locks", RLIMIT_LOCKS},
#endif
#ifdef RLIMIT_MEMLOCK
    {"memlock", RLIMIT_MEMLOCK},
#endif
#ifdef RLIMIT_MSGQUEUE
    {"msgqueue", RLIMIT_MSGQUEUE},
#endif
#ifdef RLIMIT_NICE
    {"nice", RLIMIT_NICE},
#endif
#ifdef RLIMIT_NOFILE
    {"nofile", RLIMIT_NOFILE},
#endif
#ifdef RLIMIT_NPROC
    {"nproc", RLIMIT_NPROC},
#endif
#ifdef RLIMIT_RSS
    {"rss", RLIMIT_RSS},
#endif
#ifdef RLIMIT_RTPRIO
    {"rtprio", RLIMIT_RTPRIO},
#endif
#ifdef RLIMIT_RTTIME
    {"rttime", RLIMIT_RTTIME},
#endif
#ifdef RLIMIT_SIGPENDING
    {"sigpending", RLIMIT_SIGPENDING},
#endif
#ifdef RLIMIT_STACK
    {"stack", RLIMIT_STACK},
#endif
    {NULL, 0}};

/* A limit value: "unlimited", or a whole decimal number. A number at or
 * above RLIM_INFINITY is that - which is not the largest rlim_t
 * everywhere, so it is clamped, and comparisons with it stay right */
static bool rlimit_value(const char *s, size_t len, rlim_t *out)
{
    unsigned long long v = 0;
    size_t k;

    if (0 == len) {
        return false;
    }
    if (strlen("unlimited") == len && 0 == strncmp(s, "unlimited", len)) {
        *out = RLIM_INFINITY;
        return true;
    }
    for (k = 0; k < len; k++) {
        if ('0' > s[k] || '9' < s[k]) {
            return false;
        }
        if ((unsigned long long) RLIM_INFINITY / 10 < v) {
            v = (unsigned long long) RLIM_INFINITY;
            continue;
        }
        v = v * 10 + (unsigned long long) (s[k] - '0');
    }
    if ((unsigned long long) RLIM_INFINITY <= v) {
        *out = RLIM_INFINITY;
    } else {
        *out = (rlim_t) v;
    }
    return true;
}

int prte_rlimits_parse(const char *spec, prte_rlimit_t **out, size_t *n)
{
    prte_rlimit_t *lims;
    const char *p, *end, *eq, *colon;
    size_t nentries = 1, m = 0, k;
    bool named[sizeof(rlimit_names) / sizeof(rlimit_names[0])];
    rlim_t soft, hard;
    int resource;
    bool known;

    memset(named, 0, sizeof(named));

    *out = NULL;
    *n = 0;
    if (NULL == spec) {
        return PRTE_ERR_BAD_PARAM;
    }
    for (p = spec; '\0' != *p; p++) {
        if (',' == *p) {
            ++nentries;
        }
    }
    lims = (prte_rlimit_t *) calloc(nentries, sizeof(prte_rlimit_t));
    if (NULL == lims) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    for (p = spec; '\0' != *p; p = ('\0' == *end) ? end : end + 1) {
        end = strchr(p, ',');
        if (NULL == end) {
            end = p + strlen(p);
        }
        eq = memchr(p, '=', (size_t) (end - p));
        colon = (NULL == eq) ? NULL : memchr(eq, ':', (size_t) (end - eq));
        if (NULL == eq || eq == p || NULL == colon ||
            !rlimit_value(eq + 1, (size_t) (colon - eq - 1), &soft) ||
            !rlimit_value(colon + 1, (size_t) (end - colon - 1), &hard) ||
            soft > hard) {
            free(lims);
            return PRTE_ERR_BAD_PARAM;
        }
        known = false;
        resource = 0;
        for (k = 0; NULL != rlimit_names[k].name; k++) {
            if (strlen(rlimit_names[k].name) == (size_t) (eq - p) &&
                0 == strncmp(rlimit_names[k].name, p, (size_t) (eq - p))) {
                known = true;
                resource = rlimit_names[k].resource;
                break;
            }
        }
        if (!known) {
            continue;
        }
        /* a name given twice is refused: which of the two was meant is
         * not ours to guess. Two names for one resource are both kept -
         * each only ever lowers it, so the lower of the two is what holds */
        if (named[k]) {
            free(lims);
            return PRTE_ERR_BAD_PARAM;
        }
        named[k] = true;
        lims[m].resource = resource;
        lims[m].soft = soft;
        lims[m].hard = hard;
        ++m;
    }
    if (0 == m) {
        free(lims);
        return PRTE_SUCCESS;
    }
    *out = lims;
    *n = m;
    return PRTE_SUCCESS;
}

static void rlimit_print(char *buf, size_t len, rlim_t v)
{
    if (RLIM_INFINITY == v) {
        snprintf(buf, len, "unlimited");
    } else {
        snprintf(buf, len, "%llu", (unsigned long long) v);
    }
}

char *prte_rlimits_collect(void)
{
    char **entries = NULL, *result, soft[32], hard[32], *entry;
    struct rlimit rl;
    size_t k, j;

    for (k = 0; NULL != rlimit_names[k].name; k++) {
        /* a resource once, under the first of its names */
        for (j = 0; j < k && rlimit_names[j].resource != rlimit_names[k].resource; j++) {
        }
        if (j < k) {
            continue;
        }
        if (0 != getrlimit(rlimit_names[k].resource, &rl)) {
            continue;
        }
        rlimit_print(soft, sizeof(soft), rl.rlim_cur);
        rlimit_print(hard, sizeof(hard), rl.rlim_max);
        pmix_asprintf(&entry, "%s=%s:%s", rlimit_names[k].name, soft, hard);
        if (NULL == entry) {
            continue;
        }
        PMIx_Argv_append_nosize(&entries, entry);
        free(entry);
    }
    if (NULL == entries) {
        return NULL;
    }
    result = PMIx_Argv_join(entries, ',');
    PMIx_Argv_free(entries);
    return result;
}

void prte_rlimits_lower(const prte_rlimit_t *lims, size_t n)
{
    struct rlimit rl;
    rlim_t soft, hard;
    size_t k;

    for (k = 0; NULL != lims && k < n; k++) {
        if (0 != getrlimit(lims[k].resource, &rl)) {
            continue;
        }
        hard = (lims[k].hard < rl.rlim_max) ? lims[k].hard : rl.rlim_max;
        soft = (lims[k].soft < rl.rlim_cur) ? lims[k].soft : rl.rlim_cur;
        if (soft > hard) {
            soft = hard;
        }
        if (soft == rl.rlim_cur && hard == rl.rlim_max) {
            continue;
        }
        rl.rlim_cur = soft;
        rl.rlim_max = hard;
        (void) setrlimit(lims[k].resource, &rl);
    }
}
