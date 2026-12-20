/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2016-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2022 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"

#include <ctype.h>
#include <errno.h>
#include "constants.h"

#include <stdio.h>
#include <string.h>

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/pmix/pmix-internal.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/proc_info.h"

/* The longest base the jobs' names can be made from: "@" and as many as ten
 * digits of jobid follow it, and the whole must fit in a pmix_nspace_t. A
 * longer one leaves the jobid cut off, so that every job would be given the
 * same name. */
#define PRTE_PLM_BASE_NSPACE_MAX (PMIX_MAX_NSLEN - 11)

static int base_nspace_ok(const char *base, const char *source)
{
    size_t len = strlen(base);

    if (PRTE_PLM_BASE_NSPACE_MAX < len) {
        pmix_show_help("help-plm-base.txt", "base-nspace-too-long", true, source,
                       base, (int) len, (int) PRTE_PLM_BASE_NSPACE_MAX);
        return PRTE_ERR_SILENT;
    }
    return PRTE_SUCCESS;
}

/*
 * attempt to create a globally unique name
 */
int prte_plm_base_set_hnp_name(void)
{
    char *evar, *end;
    unsigned long rank;
    int rc;

    /* we may have been passed a PMIx nspace to use */
    if (NULL != (evar = getenv("PMIX_SERVER_NSPACE"))) {
        if (PRTE_SUCCESS != (rc = base_nspace_ok(evar, "PMIX_SERVER_NSPACE"))) {
            return rc;
        }
        PMIX_LOAD_PROCID(&prte_process_info.myproc, evar, 0);
        prte_plm_globals.base_nspace = strdup(evar);

        if (NULL != (evar = getenv("PMIX_SERVER_RANK"))) {
            /* the whole of it a rank, or none of it is used */
            errno = 0;
            rank = strtoul(evar, &end, 10);
            if ('\0' == *evar || '\0' != *end || 0 != errno || !isdigit((unsigned char) *evar) ||
                (unsigned long) (PMIX_RANK_VALID) <= rank) {
                pmix_show_help("help-plm-base.txt", "bad-server-rank", true, evar);
                return PRTE_ERR_SILENT;
            }
            PRTE_PROC_MY_NAME->rank = (pmix_rank_t) rank;
        }
        /* copy it to the HNP field */
        memcpy(PRTE_PROC_MY_HNP, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));
        return PRTE_SUCCESS;
    }

    if (NULL == prte_plm_globals.base_nspace) {
        /* use pmix_basename.hostname-pid as our base nspace */
        pmix_asprintf(&prte_plm_globals.base_nspace, "%s-%s-%u", prte_tool_basename,
                      prte_process_info.nodename, (uint32_t) prte_process_info.pid);
    }

    if (PRTE_SUCCESS != (rc = base_nspace_ok(prte_plm_globals.base_nspace,
                                             "the tool's name, host name and pid"))) {
        return rc;
    }

    /* create the DVM nspace */
    pmix_asprintf(&evar, "%s@0", prte_plm_globals.base_nspace);
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, evar, 0);
    /* copy it to the HNP field */
    memcpy(PRTE_PROC_MY_HNP, PRTE_PROC_MY_NAME, sizeof(pmix_proc_t));

    /* done */
    free(evar);
    return PRTE_SUCCESS;
}

/*
 * Name a job
 *
 * Naming is deliberately separate from entering the job in the global
 * registry, and it happens as early as the HNP can possibly do it: the
 * moment a job object exists here.  An unnamed job carries the EMPTY
 * namespace, and PMIx reads an empty namespace as a WILDCARD -
 * PMIx_Check_nspace() answers true against anything - so every identity
 * test an unnamed job passes through silently succeeds.  That has bitten
 * this code base repeatedly: it disabled a reservation's ownership gate,
 * it let one application's early failure be taken for the daemon job and
 * terminate the DVM, and it let a completing job clear another
 * job's slot in session->jobs.  Each was repaired where it was found; a
 * job that has a name from the outset cannot raise the next one.
 *
 * Registration in prte_job_data waits for INIT (prte_plm_base_setup_job).
 * That array is what a daemon joining the DVM is caught up from
 * (prte_util_pack_job_catchup) and what the job queries enumerate, and a
 * job named at the door may still be waiting on an allocation, or parked
 * in prte_cache until the DVM is ready, with no map to describe yet.
 */
bool prte_plm_base_dvm_nspace(const char *nspace)
{
    size_t len;
    const char *p;

    if (NULL == nspace || NULL == prte_plm_globals.base_nspace) {
        return false;
    }
    len = strlen(prte_plm_globals.base_nspace);
    if (0 != strncmp(nspace, prte_plm_globals.base_nspace, len) || '@' != nspace[len]) {
        return false;
    }
    p = &nspace[len + 1];
    if ('\0' == *p) {
        return false;
    }
    for (; '\0' != *p; p++) {
        if ('0' > *p || '9' < *p) {
            return false;
        }
    }
    return true;
}

int prte_plm_base_next_jobid(pmix_nspace_t nspace)
{
    uint32_t i, jid;
    pmix_nspace_t pjid;

    /* Find an unused jobid at or after next_jobid, wrapping past the end.
     * Every name is checked, not only once the counter has wrapped: a
     * tool may name itself, and one that took "base@N" ahead of us would
     * otherwise be handed the next job, or the next tool, of that name -
     * the job's processes joining the tool's namespace.  The scan starts
     * where we left off rather than at 1 because a name is handed out here
     * but not recorded in prte_job_data until the job reaches INIT: a scan
     * that always restarted at 1 would hand the same hole to every job
     * named while the first one is still waiting for its allocation. */
    jid = prte_plm_globals.next_jobid;
    for (i = 0; i < UINT32_MAX; i++) {
        if (0 == jid || UINT32_MAX == jid) {
            /* "@0" is the DVM itself */
            jid = 1;
        }
        /* a name cut short is no name: every jobid would give the same one.
         * set_hnp_name() refuses a base that long, so this is a guard */
        if (sizeof(pjid) <= (size_t) snprintf(pjid, sizeof(pjid), "%s@%u",
                                              prte_plm_globals.base_nspace, jid)) {
            PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
            return PRTE_ERR_BAD_PARAM;
        }
        /* nor the scheduler's, which it chose itself and holds no job
         * object for */
        if (NULL == prte_get_job_data_object(pjid) &&
            !prte_pmix_server_scheduler_nspace(pjid)) {
            PMIX_LOAD_NSPACE(nspace, pjid);
            prte_plm_globals.next_jobid = jid + 1;
            return PRTE_SUCCESS;
        }
        ++jid;
    }
    /* we have run out of jobids! */
    pmix_output(0, "Whoa! What are you doing starting that many jobs concurrently? We are "
                   "out of jobids!");
    return PRTE_ERR_OUT_OF_RESOURCE;
}

int prte_plm_base_create_jobid(prte_job_t *jdata)
{
    if (!PMIX_NSPACE_INVALID(jdata->nspace)) {
        /* already named - a restarted job keeps the name it had, and a job
         * named at the DVM's door reaches INIT already carrying one */
        return PRTE_SUCCESS;
    }
    return prte_plm_base_next_jobid(jdata->nspace);
}
