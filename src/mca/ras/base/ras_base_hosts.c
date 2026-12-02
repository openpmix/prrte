/*
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2012      Los Alamos National Security, LLC. All rights reserved
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* The DVM's initial node pool as the command line and the default hostfile
 * give it: a rankfile, -host, -hostfile, then the default hostfile.  ras/hosts
 * is the allocator that reads them, and ras/pmix reads them too when it has
 * been told to seed the scheduler's pool from them - one reader, so the two
 * can never take a different pool from the same command line. */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include "src/class/pmix_list.h"
#include "src/util/pmix_argv.h"

#include "src/mca/rmaps/rmaps_types.h"
#include "src/runtime/prte_globals.h"
#include "src/util/dash_host/dash_host.h"
#include "src/util/hostfile/hostfile.h"
#include "src/util/name_fns.h"
#include "src/util/prte_show_help.h"

#include "src/mca/ras/base/base.h"

/* Reporting a hard error is the DRIVER's job, not ours.
 *
 * prte_ras_base_allocate() reads anything outside its return protocol as a
 * real error and answers it with PRTE_ERROR_LOG plus
 * PRTE_ACTIVATE_JOB_STATE(PRTE_JOB_STATE_ALLOC_FAILED).  Two of the five
 * error paths below used to activate that state as well, so a bad hostfile
 * ran the DVM's whole failure teardown twice - two job_errors for the daemon
 * job, and with it two terminate_orteds()/DAEMONS_TERMINATED activations -
 * while the other three paths, and every other ras component, returned the
 * code and left the reporting alone.  Return the error; the driver has it. */
int prte_ras_base_allocate_from_hosts(prte_job_t *jdata, pmix_list_t *nodes)
{
    int rc, i, j;
    char *hosts, **hostlist = NULL;
    bool check;
    prte_app_context_t *app;
    pmix_info_t *req = NULL;
    size_t nreq = 0;

    /* We first see if we were given a rank/seqfile - if so, use it
     * as the hosts will be taken from the mapping */
    hosts = NULL;
    check = prte_get_attribute(&jdata->attributes, PRTE_JOB_FILE, (void **) &hosts, PMIX_STRING);
    if (check && NULL != hosts) {
        PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                             "%s ras:base:allocate_from_hosts parsing rank/seqfile %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), hosts));

        /* a rank/seqfile was provided - parse it, for the job's owner */
        rc = prte_requester_info_job(jdata, &req, &nreq);
        if (PRTE_SUCCESS == rc) {
            rc = prte_util_add_hostfile_nodes(nodes, hosts, req, nreq);
            PMIX_INFO_FREE(req, nreq);
        }
        if (PRTE_SUCCESS != rc) {
            free(hosts);
            return rc;
        }
        free(hosts);
    }

    /* if something was found in the rankfile, then we are done
     */
    if (!pmix_list_is_empty(nodes)) {
        /* Record that the rankfile mapping policy has been selected */
        if (NULL == jdata->map) {
            jdata->map = PMIX_NEW(prte_job_map_t);
            if (NULL == jdata->map) {
                PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                return PRTE_ERR_OUT_OF_RESOURCE;
            }
        }
        PRTE_SET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_GIVEN);
        PRTE_SET_MAPPING_POLICY(jdata->map->mapping, PRTE_MAPPING_BYUSER);
        /* rankfile is considered equivalent to an RM allocation */
        if (!(PRTE_MAPPING_SUBSCRIBE_GIVEN & PRTE_GET_MAPPING_DIRECTIVE(jdata->map->mapping))) {
            PRTE_SET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_NO_OVERSUBSCRIBE);
        }
        return PRTE_SUCCESS;
    }

    /* if a dash-host has been provided, aggregate across all the
     * app_contexts. Any hosts the user wants to add via comm_spawn
     * can be done so using the add_host option */
    for (i = 0; i < jdata->apps->size; i++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i);
        if (NULL ==  app) {
            continue;
        }
        hosts = NULL;
        check = prte_get_attribute(&app->attributes, PRTE_APP_DASH_HOST, (void **) &hosts, PMIX_STRING);
        if (check && NULL != hosts) {
            PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                                 "%s ras:base:allocate adding dash_hosts",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
            rc = prte_requester_info_job(jdata, &req, &nreq);
            if (PRTE_SUCCESS == rc) {
                rc = prte_util_add_dash_host_nodes(nodes, hosts, req, nreq);
                PMIX_INFO_FREE(req, nreq);
            }
            if (PRTE_SUCCESS != rc) {
                free(hosts);
                return rc;
            }
            free(hosts);
        }
    }

    /* if something was found in the dash-host(s), then we are done */
    if (!pmix_list_is_empty(nodes)) {
        return PRTE_SUCCESS;
    }

    /* Our next option is to look for a hostfile and assign our global
     * pool from there.
     *
     * Individual hostfile names, if given, are included
     * in the app_contexts for this job. We therefore need to
     * retrieve the app_contexts for the job, and then cycle
     * through them to see if anything is there. The parser will
     * add the nodes found in each hostfile to our list - i.e.,
     * the resulting list contains the UNION of all nodes specified
     * in hostfiles from across all app_contexts
     *
     * Note that any relative node syntax found in the hostfiles will
     * generate an error in this scenario, so only non-relative syntax
     * can be present
     */
    for (i = 0; i < jdata->apps->size; i++) {
        if (NULL == (app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i))) {
            continue;
        }
        hosts = NULL;
        if (prte_get_attribute(&app->attributes, PRTE_APP_HOSTFILE, (void **) &hosts, PMIX_STRING) &&
            NULL != hosts) {
            PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                                 "%s ras:base:allocate adding hostfile %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), hosts));

            /* hostfile was specified - parse it and add it to the list */
            hostlist = PMIx_Argv_split(hosts, ',');
            if (NULL == hostlist) {
                /* PMIx_Argv_split answers "nothing" with NULL, not with an
                 * empty array, so a value that is empty or all separators
                 * yields no tokens at all and indexing the result faults the
                 * DVM master before it has a node pool to fail over.  That is
                 * a live command line: the persistent branch of prte.c joins
                 * the option's values raw, so "prte --hostfile ''" and
                 * "prte --hostfile ," both arrive here as a string with no
                 * filename in it.  (The prterun branch absolutizes each value
                 * against the tool's cwd first, which is why only prte gets
                 * here with one.)  The user asked for specific hosts and named
                 * none, so say so rather than carrying on with an allocation
                 * they did not ask for. */
                prte_show_help_job(jdata, "help-hostfile.txt", "no-hostfile", true, hosts);
                free(hosts);
                return PRTE_ERR_SILENT;
            }
            free(hosts);
            /* read for the job's owner, who named them */
            rc = prte_requester_info_job(jdata, &req, &nreq);
            for (j = 0; PRTE_SUCCESS == rc && NULL != hostlist[j]; j++) {
                rc = prte_util_add_hostfile_nodes(nodes, hostlist[j], req, nreq);
            }
            if (NULL != req) {
                PMIX_INFO_FREE(req, nreq);
            }
            PMIx_Argv_free(hostlist);
            if (PRTE_SUCCESS != rc) {
                return rc;
            }
        }
    }

    /* if something was found in the hostfile(s), then we are done
     */
    if (!pmix_list_is_empty(nodes)) {
        return PRTE_SUCCESS;
    }

    /* if nothing was found so far, then look for a default hostfile */
    if (NULL != prte_default_hostfile) {
        PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                             "%s ras:base:allocate parsing default hostfile %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), prte_default_hostfile));

        /* a default hostfile was provided - parse it. It is the DVM's own
         * configuration, so read as ourselves */
        if (PRTE_SUCCESS != (rc = prte_util_add_hostfile_nodes(nodes, prte_default_hostfile,
                                                               NULL, 0))) {
            return rc;
        }
    }

    /* if something was found in the default hostfile, then we are done */
    if (!pmix_list_is_empty(nodes)) {
        return PRTE_SUCCESS;
    }

    PMIX_OUTPUT_VERBOSE((5, prte_ras_base_framework.framework_output,
                         "%s ras:base:allocate_from_hosts nothing found in hosts",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    return PRTE_ERR_TAKE_NEXT_OPTION;
}
