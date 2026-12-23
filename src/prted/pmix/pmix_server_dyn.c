/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      SiPearl.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#include "prte_config.h"

#include <errno.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "src/hwloc/hwloc-internal.h"
#include "src/pmix/pmix-internal.h"
#include "src/mca/pinstalldirs/pinstalldirs_types.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_getcwd.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/rmaps/base/base.h"
#include "src/rml/rml.h"
#include "src/mca/schizo/base/base.h"
#include "src/mca/state/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/prte_cmd_line.h"
#include "src/util/sys_limits.h"

#include "src/prted/pmix/pmix_server.h"
#include "src/prted/pmix/pmix_server_internal.h"

void pmix_server_notify_spawn(pmix_nspace_t jobid, int room, pmix_status_t ret)
{
    prte_pmix_server_req_t *req;
    prte_job_t *jdata;
    bool grow;

    /* retrieve the request - only a spawn: the room may have come off the
     * wire, and the table holds every kind of request */
    req = prte_pmix_server_req_find(room, PRTE_PMIX_SERVER_REQ_SPAWN);

    /* A request that added procs to a running job (PMIX_SPAWN_ADD_TO_NSPACE)
     * is answered with that job's namespace - and that job's own requester
     * was answered when it started, so the job says it has been notified.
     * That is not this request's answer: it is told regardless, and leaves
     * the job as it found it. */
    grow = (NULL != req && NULL != req->jdata &&
            prte_get_attribute(&req->jdata->attributes, PRTE_JOB_ADD_TO_NSPACE, NULL, PMIX_STRING));

    jdata = prte_get_job_data_object(jobid);
    if (!grow && NULL != jdata &&
        PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_SPAWN_NOTIFIED)) {
        /* already done */
        return;
    }

    if (NULL == req) {
        /* we are hosed */
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        return;
    }
    pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, room, NULL);

    /* execute the callback */
    if (NULL != req->spcbfunc) {
        req->spcbfunc(ret, jobid, req->cbdata);
    } else if (NULL != req->toolcbfunc) {
        if (PMIX_SUCCESS == ret) {
            PMIX_LOAD_PROCID(&req->target, jobid, 0);
        }
        req->toolcbfunc(ret, &req->target, req->cbdata);
    }
    /* cleanup */
    PMIX_RELEASE(req);

    /* mark that we sent it */
    if (NULL != jdata && !grow) {
        prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_SPAWN_NOTIFIED, PRTE_ATTR_GLOBAL, true);
    }
}
void pmix_server_launch_resp(int status, pmix_proc_t *sender,
                             pmix_data_buffer_t *buffer,
                             prte_rml_tag_t tg, void *cbdata)
{
    int rc, room;
    int32_t ret, cnt;
    pmix_nspace_t jobid;
    PRTE_HIDE_UNUSED_PARAMS(status, sender, tg, cbdata);

    /* we deliberately continue past a failed unpack below so that the room
     * number still has a chance of being read - which means the nspace may
     * never be written.  Give it a defined value first: pmix_server_notify_spawn
     * hands it straight to prte_get_job_data_object(), which reads it as a
     * NUL-terminated string, and an unwritten pmix_nspace_t is 256 bytes of
     * whatever the stack last held */
    PMIX_LOAD_NSPACE(jobid, NULL);

    /* unpack the status - this is already a PMIx value */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ret, &cnt, PMIX_INT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        ret = prte_pmix_convert_rc(rc);
    }

    /* unpack the jobid */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &jobid, &cnt, PMIX_PROC_NSPACE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        ret = prte_pmix_convert_rc(rc);
    }
    /* we let the above errors fall thru in the vain hope that the room number can
     * be successfully unpacked, thus allowing us to respond to the requestor */

    /* unpack our tracking room number */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &room, &cnt, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        /* we are hosed */
        return;
    }

    pmix_server_notify_spawn(jobid, room, ret);
}

static void spawn(int sd, short args, void *cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) cbdata;
    int rc;
    pmix_data_buffer_t *buf;
    prte_plm_cmd_flag_t command;
    char nspace[PMIX_MAX_NSLEN + 1];
    /* the packers answer in PMIx statuses and prte_job_pack and the RML in
     * PRRTE ones.  They are separate spaces that agree only on success, so
     * keep them in separate variables: the callback below converts, and it
     * can only convert what is already known to be a PRRTE code */
    pmix_status_t prc;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(req);

    /* add this request to our tracker array */
    prte_pmix_server_req_track(req, PRTE_PMIX_SERVER_REQ_SPAWN);

    /* include the request room number for quick retrieval */
    prte_set_attribute(&req->jdata->attributes, PRTE_JOB_ROOM_NUM,
                       PRTE_ATTR_GLOBAL, &req->local_index, PMIX_INT);

    /* construct a spawn message */
    PMIX_DATA_BUFFER_CREATE(buf);

    command = PRTE_PLM_LAUNCH_JOB_CMD;
    prc = PMIx_Data_pack(NULL, buf, &command, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != prc) {
        PMIX_ERROR_LOG(prc);
        rc = prte_pmix_convert_status(prc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        goto callback;
    }

    /* pack the room number ahead of the job object, so that a request whose
     * job object cannot be unpacked can still be answered: the room number is
     * the requester's only handle on it, and the copy in the job's attributes
     * goes down with the job object */
    prc = PMIx_Data_pack(NULL, buf, &req->local_index, 1, PMIX_INT);
    if (PMIX_SUCCESS != prc) {
        PMIX_ERROR_LOG(prc);
        rc = prte_pmix_convert_status(prc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        goto callback;
    }

    /* pack the jdata object - answers in PRRTE codes */
    rc = prte_job_pack(buf, req->jdata, PRTE_JOB_PACK_ALL);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto callback;
    }

    /* send it to the HNP for processing - might be myself! */
    PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_PLM);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        pmix_pointer_array_set_item(&prte_pmix_server_globals.local_reqs, req->local_index, NULL);
        PMIX_DATA_BUFFER_RELEASE(buf);
        goto callback;
    }
    return;

callback:
    /* this section gets executed solely upon an error */
    if (NULL != req->spcbfunc) {
        prc = prte_pmix_convert_rc(rc);
        PMIX_LOAD_NSPACE(nspace, NULL);
        req->spcbfunc(prc, nspace, req->cbdata);
    }
    PMIX_RELEASE(req);
}

/* Submit a fully-constructed job for launch.  This is the same path a
 * PMIx_Spawn takes once interim() has finished translating it, exposed so
 * that a caller which builds its own job object - notably a session
 * instantiation carrying PMIX_SESSION_APP definitions - can hand it to the
 * PLM without duplicating the request-tracking and packing in spawn().
 *
 * MUST be called on the PRRTE progress thread. cbfunc is invoked with the
 * launched job's namespace once the HNP answers, or with a NULL namespace
 * and a PMIx error if the request could not be sent. */
void prte_pmix_server_launch_job(prte_job_t *jdata,
                                 pmix_spawn_cbfunc_t cbfunc, void *cbdata)
{
    PRTE_SPN_REQ(jdata, spawn, cbfunc, cbdata);
}

/* The type each directive's value has to be, for the directives whose
 * value is read through a pointer member of the pmix_value_t union - a
 * string, a proc, an envar, an array. PMIx carries whatever type the caller
 * gave and does not check it against the key, so reading one of those
 * members out of a value of another type takes an integer as an address.
 * Every directive the two functions below read that way is listed here and
 * checked once, before its branch runs; a directive not listed is either
 * read through PMIx_Value_get_number() or PMIX_INFO_TRUE(), which check the
 * type themselves, or checks it in its own branch because it accepts more
 * than one (PMIX_SPAWN_TARGET, PMIX_SPAWN_ALLOC, the timeouts). A branch
 * added to either function that reads a pointer member belongs here too. */
typedef struct {
    const char *key;
    pmix_data_type_t type;
    pmix_data_type_t elem; /* for a PMIX_DATA_ARRAY, its element type */
} directive_type_t;

static const directive_type_t job_directive_types[] = {
    {PMIX_PREFIX, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PSET_NAME, PMIX_STRING, PMIX_UNDEF},
#if PRTE_HAVE_DPP
    {PMIX_PSETOP_ID, PMIX_STRING, PMIX_UNDEF},
#endif
    {PMIX_MAPPER, PMIX_STRING, PMIX_UNDEF},
    {PMIX_ALLOC_ID, PMIX_STRING, PMIX_UNDEF},
    {PMIX_ALLOC_REQ_ID, PMIX_STRING, PMIX_UNDEF},
    {PMIX_DISPLAY_TOPOLOGY, PMIX_STRING, PMIX_UNDEF},
    {PMIX_DISPLAY_PROCESSORS, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PPR, PMIX_STRING, PMIX_UNDEF},
    {PMIX_MAPBY, PMIX_STRING, PMIX_UNDEF},
    {PMIX_COLOCATE_PROCS, PMIX_DATA_ARRAY, PMIX_PROC},
    {PMIX_RANKBY, PMIX_STRING, PMIX_UNDEF},
    {PMIX_BINDTO, PMIX_STRING, PMIX_UNDEF},
    {PMIX_MEMBIND, PMIX_STRING, PMIX_UNDEF},
    {PMIX_RUNTIME_OPTIONS, PMIX_STRING, PMIX_UNDEF},
    {PMIX_EXEC_AGENT, PMIX_STRING, PMIX_UNDEF},
    {PRTE_XTERM_RANKS, PMIX_STRING, PMIX_UNDEF},
    {PMIX_CPU_LIST, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PARENT_ID, PMIX_PROC, PMIX_UNDEF},
    {PMIX_IOF_OUTPUT_TO_FILE, PMIX_STRING, PMIX_UNDEF},
    {PMIX_OUTPUT_TO_FILE, PMIX_STRING, PMIX_UNDEF},
    {PMIX_IOF_OUTPUT_TO_DIRECTORY, PMIX_STRING, PMIX_UNDEF},
    {PMIX_OUTPUT_TO_DIRECTORY, PMIX_STRING, PMIX_UNDEF},
    {PMIX_STDIN_TGT, PMIX_STRING, PMIX_UNDEF},
    {PMIX_DEBUG_TARGET, PMIX_PROC, PMIX_UNDEF},
    {PMIX_SET_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
    {PMIX_ADD_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
    {PMIX_UNSET_ENVAR, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PREPEND_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
    {PMIX_APPEND_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
#if defined(PMIX_SPAWN_ADD_TO_NSPACE)
    {PMIX_SPAWN_ADD_TO_NSPACE, PMIX_STRING, PMIX_UNDEF},
    {PMIX_SPAWN_RLIMITS, PMIX_STRING, PMIX_UNDEF},
#endif
    {NULL, PMIX_UNDEF, PMIX_UNDEF}
};

static const directive_type_t app_directive_types[] = {
    {PMIX_HOST, PMIX_STRING, PMIX_UNDEF},
    {PMIX_HOSTFILE, PMIX_STRING, PMIX_UNDEF},
    {PMIX_ADD_HOSTFILE, PMIX_STRING, PMIX_UNDEF},
    {PMIX_ADD_HOST, PMIX_STRING, PMIX_UNDEF},
    {PRTE_ACTIVATE_HOSTS, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PREFIX, PMIX_STRING, PMIX_UNDEF},
    {PMIX_WDIR, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PRELOAD_FILES, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PPR, PMIX_STRING, PMIX_UNDEF},
    {PMIX_MAPPER, PMIX_STRING, PMIX_UNDEF},
    {PMIX_MAPBY, PMIX_STRING, PMIX_UNDEF},
    {PMIX_RANKBY, PMIX_STRING, PMIX_UNDEF},
    {PMIX_BINDTO, PMIX_STRING, PMIX_UNDEF},
    {PMIX_MEMBIND, PMIX_STRING, PMIX_UNDEF},
    {PMIX_SET_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
    {PMIX_ADD_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
    {PMIX_UNSET_ENVAR, PMIX_STRING, PMIX_UNDEF},
    {PMIX_PREPEND_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
    {PMIX_APPEND_ENVAR, PMIX_ENVAR, PMIX_UNDEF},
    {PMIX_PSET_NAME, PMIX_STRING, PMIX_UNDEF},
    {NULL, PMIX_UNDEF, PMIX_UNDEF}
};

/* PMIX_UNDEF if the directive's value has the type its branch reads it
 * as, or the type it should have been */
static pmix_data_type_t directive_check(const pmix_info_t *info, const directive_type_t *table)
{
    const pmix_value_t *v = &info->value;
    const directive_type_t *t;

    for (t = table; NULL != t->key; t++) {
        if (!PMIX_CHECK_KEY(info, t->key)) {
            continue;
        }
        if (t->type != v->type) {
            return t->type;
        }
        /* An empty value - a NULL string or proc, which is what a value
         * loaded with nothing arrives as - is for the branch to judge: one
         * that only hands the value onward accepts it, one that reads it
         * refuses it. An array, though, is read by its element type. */
        if (PMIX_DATA_ARRAY == t->type && NULL != v->data.darray && t->elem != v->data.darray->type) {
            return t->type;
        }
        return PMIX_UNDEF;
    }
    return PMIX_UNDEF;
}

static int directive_refuse(prte_job_t *jdata, const pmix_info_t *info, pmix_data_type_t want)
{
    prte_show_help_job(jdata, "help-prte-runtime.txt", "spawn-directive-type", true,
                       info->key, PMIx_Data_type_string(want), PMIx_Data_type_string(info->value.type));
    return PRTE_ERR_BAD_PARAM;
}

/* PMIX_MEMBIND, whichever level it was given at: parsed here, where a bad
 * value can still be refused with the whole request, and recorded as the
 * attribute the odls reads - the parsed value, so no daemon parses it again.
 * directive_check() has already held its type to a string; a string loaded
 * with nothing arrives as NULL, which the parser refuses and reports. Like a
 * second PMIX_BINDTO, a second one for the same job or app is a conflict,
 * never an overwrite. */
static int xfer_membind(prte_job_t *jdata, pmix_info_t *info,
                        pmix_list_t *attributes, prte_attribute_key_t key)
{
    prte_hwloc_base_memattr_t memattr;
    uint16_t u16, prior = 0, *priorptr = &prior;
    int rc;

    rc = prte_hwloc_base_parse_membind(jdata, "PMIX_MEMBIND",
                                       info->value.data.string, &memattr);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }
    if (prte_get_attribute(attributes, key, (void **) &priorptr, PMIX_UINT16)) {
        prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "redefining-policy", true,
                           "memory binding", info->value.data.string,
                           prte_hwloc_base_print_membind((prte_hwloc_base_memattr_t) prior));
        return PRTE_ERR_BAD_PARAM;
    }
    u16 = (uint16_t) memattr;
    prte_set_attribute(attributes, key, PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);
    return PRTE_SUCCESS;
}

int prte_pmix_xfer_job_info(prte_job_t *jdata,
                            pmix_info_t *iptr,
                            size_t ninfo)
{
    pmix_info_t *info;
    size_t n;
    int i, m, rc;
    bool flag;
    uint32_t u32;
    int32_t i32;
    uint16_t u16;
    prte_job_t *djob;
    prte_app_context_t *app;
    pmix_envar_t envar;
    pmix_data_type_t want;

    for (n = 0; n < ninfo; n++) {
        info = &iptr[n];
        /* A job's parent is the process that asked for it, which the DVM
         * records as the job's originator before this is called. Nobody
         * names one for themselves: only the DVM's own process does, as
         * prterun does when it starts a job for the parent that spawned it
         * in another DVM (prte.c). */
        if (PMIX_CHECK_KEY(info, PMIX_PARENT_ID) &&
            !PMIX_CHECK_PROCID_STRICT(&jdata->originator, PRTE_PROC_MY_NAME)) {
            prte_show_help_job(jdata, "help-prte-runtime.txt", "spawn-parent-given", true,
                               PRTE_NAME_PRINT(&jdata->originator));
            return PRTE_ERR_BAD_PARAM;
        }
        if (PMIX_UNDEF != (want = directive_check(info, job_directive_types))) {
            return directive_refuse(jdata, info, want);
        }

            /***   PREFIX   ***/
        if (PMIX_CHECK_KEY(info, PMIX_PREFIX)) {
            /* this is the default PMIx library prefix for the
             * job - apply it to all apps, but avoid overwriting
             * any value specified at the app-level */
            for (m=0; m < jdata->apps->size; m++) {
                app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, m);
                if (NULL == app) {
                    continue;
                }
                if (!prte_get_attribute(&app->attributes, PRTE_APP_PMIX_PREFIX, NULL, PMIX_STRING)) {
                    // an app-level prefix wasn't given, so use this one
                    prte_set_attribute(&app->attributes, PRTE_APP_PMIX_PREFIX,
                                       PRTE_ATTR_GLOBAL, info->value.data.string, PMIX_STRING);
                }
            }

            /***   REQUESTED MAPPER - no longer supported   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_MAPPER)) {
            /* Naming a mapping component is not a directive PRRTE can act
             * on. The choice of mapper IS the mapping policy - each
             * component claims the policies it implements - so a request
             * that names a component says nothing PMIX_MAPBY has not
             * already said, and when the two disagreed there was no answer
             * that could be right. Refuse it rather than silently ignore
             * it: a caller asking for a specific mapper is asking for
             * something we cannot promise. */
            prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "mapper-not-supported", true,
                               (NULL == info->value.data.string) ? "NULL"
                                                             : info->value.data.string);
            return PRTE_ERR_NOT_SUPPORTED;

            /***   DISPLAY ALLOCATION   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DISPLAY_ALLOCATION)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_ALLOC, PRTE_ATTR_GLOBAL, flag);

            /***   ALLOC/SESSION IDs  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_SESSION_ID)) {
            rc = PMIx_Value_get_number(&info->value, &u32, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_SESSION_ID,
                               PRTE_ATTR_GLOBAL, &u32, PMIX_UINT32);
        } else if (PMIX_CHECK_KEY(info, PMIX_ALLOC_ID)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_ALLOC_ID,
                               PRTE_ATTR_GLOBAL, info->value.data.string, PMIX_STRING);
        } else if (PMIX_CHECK_KEY(info, PMIX_ALLOC_REQ_ID)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_REF_ID,
                               PRTE_ATTR_GLOBAL, info->value.data.string, PMIX_STRING);

#if defined(PMIX_SPAWN_TARGET)
            /***   SPAWN TARGET ALLOCATION(S)   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_SPAWN_TARGET)) {
            /* the value is either a single PMIX_ALLOC_ID string or a
             * pmix_data_array_t of PMIX_ALLOC_ID strings. Flatten it into a
             * comma-delimited list (preserving empty tokens, which denote the
             * default session) and stash it as PRTE_JOB_SPAWN_TARGET. Stored
             * GLOBAL so the generic job-attribute pack loop forwards it to the
             * HNP, where the multi-session resolution happens. */
            char *tstr = NULL, *tmp2, *tok;
            if (PMIX_STRING == info->value.type) {
                tok = info->value.data.string;
                tstr = strdup((NULL == tok) ? "" : tok);
            } else if (PMIX_DATA_ARRAY == info->value.type &&
                       NULL != info->value.data.darray &&
                       PMIX_STRING == info->value.data.darray->type) {
                char **strs = (char **) info->value.data.darray->array;
                size_t k;
                for (k = 0; k < info->value.data.darray->size; k++) {
                    tok = (NULL == strs || NULL == strs[k]) ? "" : strs[k];
                    if (NULL == tstr) {
                        tstr = strdup(tok);
                    } else {
                        pmix_asprintf(&tmp2, "%s,%s", tstr, tok);
                        free(tstr);
                        tstr = tmp2;
                    }
                }
            }
            if (NULL != tstr) {
                prte_set_attribute(&jdata->attributes, PRTE_JOB_SPAWN_TARGET,
                                   PRTE_ATTR_GLOBAL, tstr, PMIX_STRING);
                free(tstr);
            }
#endif

#if defined(PMIX_SPAWN_ALLOC)
            /***   ALLOCATION TO OBTAIN FIRST   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_SPAWN_ALLOC)) {
            /* An entire allocation request, to be served before this job is
             * launched. It is carried through to the HNP unexamined - the HNP
             * is where ras lives, and the only thing to be decided here is
             * that the value is the shape the attribute calls for. Stored
             * GLOBAL so the generic job-attribute pack loop forwards it. */
            if (PMIX_DATA_ARRAY != info->value.type ||
                NULL == info->value.data.darray ||
                PMIX_INFO != info->value.data.darray->type ||
                0 == info->value.data.darray->size) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC,
                               PRTE_ATTR_GLOBAL, info->value.data.darray,
                               PMIX_DATA_ARRAY);
#endif

#if defined(PMIX_SPAWN_ADD_TO_NSPACE)
            /***   ADD THE PROCS TO A RUNNING JOB   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_SPAWN_ADD_TO_NSPACE)) {
#if PRTE_PMIX_NSPACE_UPDATE
            /* Carried to the HNP, which decides whether the named job may
             * be grown and by whom. Only its shape is settled here: the
             * new procs are registered with every PMIx server holding the
             * job as an update of it, so a PMIx that cannot take an update
             * cannot take a grow either. */
            if (NULL == info->value.data.string || '\0' == info->value.data.string[0] ||
                PMIX_MAX_NSLEN < strlen(info->value.data.string)) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_ADD_TO_NSPACE,
                               PRTE_ATTR_GLOBAL, info->value.data.string, PMIX_STRING);
#else
            return PRTE_ERR_NOT_SUPPORTED;
#endif
#endif

            /***   DISPLAY MAP   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DISPLAY_MAP)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_MAP, PRTE_ATTR_GLOBAL, flag);

            /***   DISPLAY MAP-DEVEL   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DISPLAY_MAP_DETAILED)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_DEVEL_MAP, PRTE_ATTR_GLOBAL, flag);

            /***   REPORT BINDINGS  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_REPORT_BINDINGS)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_REPORT_BINDINGS, PRTE_ATTR_GLOBAL, flag);

            /***   USE PHYSICAL CPUS  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_REPORT_PHYSICAL_CPUS)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_REPORT_PHYSICAL_CPUS, PRTE_ATTR_GLOBAL, flag);

            /***   DISPLAY TOPOLOGY   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DISPLAY_TOPOLOGY)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_TOPO,
                               PRTE_ATTR_GLOBAL, info->value.data.string, PMIX_STRING);

            /***   DISPLAY PROCESSORS   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DISPLAY_PROCESSORS)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_PROCESSORS,
                               PRTE_ATTR_GLOBAL, info->value.data.string, PMIX_STRING);

            /***   DISPLAY PARSEABLE OUTPUT   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DISPLAY_PARSEABLE_OUTPUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT, PRTE_ATTR_GLOBAL, flag);

        /***   PPR (PROCS-PER-RESOURCE)   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_PPR)) {
            if (PRTE_MAPPING_POLICY_IS_SET(jdata->map->mapping)) {
                /* not allowed to provide multiple mapping policies */
                prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "redefining-policy", true,
                                   "mapping", info->value.data.string,
                                   prte_rmaps_base_print_mapping(prte_rmaps_base.mapping));
                return PRTE_ERR_BAD_PARAM;
            }
            PRTE_SET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_PPR);
            prte_set_attribute(&jdata->attributes, PRTE_JOB_PPR, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

            /***   MAP-BY   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_MAPBY)) {
            if (PRTE_MAPPING_POLICY_IS_SET(jdata->map->mapping)) {
                /* not allowed to provide multiple mapping policies */
                prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "redefining-policy", true,
                                   "mapping", info->value.data.string,
                                   prte_rmaps_base_print_mapping(jdata->map->mapping));
                return PRTE_ERR_BAD_PARAM;
            }
            rc = prte_rmaps_base_set_mapping_policy(jdata, info->value.data.string);
            if (PRTE_SUCCESS != rc) {
                return rc;
            }

            /*** colocation directives ***/
            /***   PROCS WHERE NEW PROCS ARE TO BE COLOCATED   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_COLOCATE_PROCS)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_COLOCATE_PROCS,
                               PRTE_ATTR_GLOBAL, info->value.data.darray, PMIX_DATA_ARRAY);

            /***   NUMBER OF PROCS TO SPAWN AT EACH COLOCATION  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_COLOCATE_NPERPROC)) {
            rc = PMIx_Value_get_number(&info->value, &u16, PMIX_UINT16);
            if (PMIX_SUCCESS != rc) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_COLOCATE_NPERPROC,
                               PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);

            /***   NUMBER OF PROCS TO SPAWN AT EACH COLOCATION  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_COLOCATE_NPERNODE)) {
            rc = PMIx_Value_get_number(&info->value, &u16, PMIX_UINT16);
            if (PMIX_SUCCESS != rc) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_COLOCATE_NPERNODE,
                               PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);

            /***   RANK-BY   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_RANKBY)) {
            if (PRTE_RANKING_POLICY_IS_SET(jdata->map->ranking)) {
                /* not allowed to provide multiple mapping policies */
                prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "redefining-policy", true,
                                   "ranking", info->value.data.string,
                                   prte_rmaps_base_print_ranking(jdata->map->ranking));
                return PRTE_ERR_BAD_PARAM;
            }
            rc = prte_rmaps_base_set_ranking_policy(jdata, info->value.data.string);
            if (PRTE_SUCCESS != rc) {
                return rc;
            }

            /***   BIND-TO   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_BINDTO)) {
            if (PRTE_BINDING_POLICY_IS_SET(jdata->map->binding)) {
                /* not allowed to provide multiple mapping policies */
                prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "redefining-policy", true,
                                   "binding", info->value.data.string,
                                   prte_hwloc_base_print_binding(jdata->map->binding));
                return PRTE_ERR_BAD_PARAM;
            }
            rc = prte_hwloc_base_set_binding_policy(jdata, info->value.data.string);
            if (PRTE_SUCCESS != rc) {
                return rc;
            }

            /***   RUNTIME OPTIONS  - SHOULD ONLY APPEAR IF NOT PRE-PROCESSED BY SCHIZO ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_RUNTIME_OPTIONS)) {
            rc = prte_state_base_set_runtime_options(jdata, info->value.data.string);
            if (PRTE_SUCCESS != rc) {
                return rc;
            }

            /*** ABORT_NON_ZERO  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_ABORT_NON_ZERO_TERM)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_ERROR_NONZERO_EXIT, PRTE_ATTR_GLOBAL, flag);

            /*** DO_NOT_LAUNCH  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DO_NOT_LAUNCH)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DO_NOT_LAUNCH, PRTE_ATTR_GLOBAL, flag);
            /* if we are not in a persistent DVM, then make sure we also
             * apply this to the daemons */
            if (!prte_persistent) {
                djob = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
                if (NULL == djob) {
                    PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
                    return PRTE_ERR_NOT_FOUND;
                }
                prte_set_bool_attribute(&djob->attributes, PRTE_JOB_DO_NOT_LAUNCH, PRTE_ATTR_GLOBAL, flag);
            }

                /*** SHOW_PROGRESS  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_SHOW_LAUNCH_PROGRESS)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_SHOW_PROGRESS, PRTE_ATTR_GLOBAL, flag);

            /*** RECOVER  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_JOB_RECOVERABLE)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_RECOVERABLE, PRTE_ATTR_GLOBAL, flag);

            /*** CONTINUOUS  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_JOB_CONTINUOUS)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_CONTINUOUS, PRTE_ATTR_GLOBAL, flag);

            /*** LAUNCH PROCESS SET  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_PSET_NAME)) {
            /* the job's launch pset - see pmix_server_dpp.c */
            if (NULL == info->value.data.string) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_PSET_NAME, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

#if PRTE_HAVE_DPP
            /*** SET OPERATION LAUNCHING THE JOB  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_PSETOP_ID)) {
            if (NULL == info->value.data.string) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_PSETOP_ID, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);
#endif

            /*** CHILD INDEPENDENCE  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_SPAWN_CHILD_SEP)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_CHILD_SEP, PRTE_ATTR_GLOBAL, flag);

            /***   MAX RESTARTS  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_MAX_RESTARTS)) {
            rc = PMIx_Value_get_number(&info->value, &i32, PMIX_INT32);
            if (PMIX_SUCCESS != rc) {
                return PRTE_ERR_BAD_PARAM;
            }
            for (i = 0; i < jdata->apps->size; i++) {
                app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i);
                if (NULL == app) {
                    continue;
                }
                prte_set_attribute(&app->attributes, PRTE_APP_MAX_RESTARTS, PRTE_ATTR_GLOBAL,
                                   &i32, PMIX_INT32);
            }

           /*** EXEC AGENT ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_EXEC_AGENT)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_EXEC_AGENT, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

            /*** RESOURCE LIMITS ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_SPAWN_RLIMITS)) {
            prte_rlimit_t *lims = NULL;
            size_t nlims = 0;

            /* checked here, where a bad value can still be refused with
             * the whole request; every daemon applies it to the job's
             * children, none higher than its own */
            rc = prte_rlimits_parse(info->value.data.string, &lims, &nlims);
            free(lims);
            if (PRTE_ERR_BAD_PARAM == rc) {
                prte_show_help_job(jdata, "help-prte-runtime.txt", "spawn-rlimits-bad", true,
                                   (NULL == info->value.data.string) ? "(none)"
                                                                     : info->value.data.string);
                return rc;
            }
            if (PRTE_SUCCESS != rc) {
                return rc;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_RLIMITS, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

            /*** XTERM ***/
        } else if (PMIX_CHECK_KEY(info, PRTE_XTERM_RANKS)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_XTERM, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

            /***   MEMBIND   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_MEMBIND)) {
            rc = xfer_membind(jdata, info, &jdata->attributes, PRTE_JOB_MEMBIND);
            if (PRTE_SUCCESS != rc) {
                return rc;
            }

            /***   STOP ON EXEC FOR DEBUGGER   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DEBUG_STOP_ON_EXEC)) {
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_STOP_ON_EXEC, PRTE_ATTR_GLOBAL, true);

        } else if (PMIX_CHECK_KEY(info, PMIX_DEBUG_STOP_IN_INIT)) {
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_STOP_IN_INIT, PRTE_ATTR_GLOBAL, true);
            /* also must add to job-level cache */
            pmix_server_cache_job_info(jdata, info);

        } else if (PMIX_CHECK_KEY(info, PMIX_DEBUG_STOP_IN_APP)) {
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_STOP_IN_APP, PRTE_ATTR_GLOBAL, true);
            /* also must add to job-level cache */
            pmix_server_cache_job_info(jdata, info);

            /***   CPUS/RANK   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_CPUS_PER_PROC)) {
            rc = PMIx_Value_get_number(&info->value, &u16, PMIX_UINT16);
            /* Zero fits a uint16 and means nothing: the mapper divides by
             * this ("ncpus / cpus_per_rank" in prte_rmaps_base_check_avail),
             * so it must be at least one. The command-line
             * spelling of the same request ("--map-by :PE=0") has always been
             * refused for that reason; this is the same request arriving
             * as a spawn attribute. */
            if (PMIX_SUCCESS != rc || 0 == u16) {
                return PRTE_ERR_BAD_PARAM;
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_PES_PER_PROC,
                               PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);

            /***   NO USE LOCAL   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_NO_PROCS_ON_HEAD)) {
            flag = PMIX_INFO_TRUE(info);
            if (flag) {
                PRTE_SET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_NO_USE_LOCAL);
            } else {
                PRTE_UNSET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_NO_USE_LOCAL);
            }
            /* mark that the user specified it */
            PRTE_SET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_LOCAL_GIVEN);

            /***   OVERSUBSCRIBE   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_NO_OVERSUBSCRIBE)) {
            flag = PMIX_INFO_TRUE(info);
            if (flag) {
                PRTE_SET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_NO_OVERSUBSCRIBE);
            } else {
                PRTE_UNSET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_NO_OVERSUBSCRIBE);
            }
            /* mark that the user specified it */
            PRTE_SET_MAPPING_DIRECTIVE(jdata->map->mapping, PRTE_MAPPING_SUBSCRIBE_GIVEN);

            /***   CPU LIST  ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_CPU_LIST)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_CPUSET, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

        } else if (PMIX_CHECK_KEY(info, PMIX_PARENT_ID)) {
            if (NULL == info->value.data.proc) {
                return PRTE_ERR_BAD_PARAM;
            }
            PMIX_XFER_PROCID(&jdata->originator, info->value.data.proc);

            /***   SPAWN REQUESTOR IS TOOL   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_REQUESTOR_IS_TOOL)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DVM_JOB, PRTE_ATTR_GLOBAL, flag);

            /***   NOTIFY UPON JOB COMPLETION   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_NOTIFY_COMPLETION)) {
            flag = PMIX_INFO_TRUE(info);
            /* Recorded as its NEGATION, and by presence.
             *
             * Notifying is what happens by default, so the thing that has to
             * be written down is the request NOT to - which is precisely what
             * PRTE_JOB_SILENT_TERMINATION is, and the same shape the
             * runtime-option parser uses for aggregate-help, which it records
             * as PRTE_JOB_NOAGG_HELP.  state/dvm's dvm_notify() reads it with
             * prte_get_attribute(..., NULL, PMIX_BOOL), i.e. by PRESENCE, so
             * a false boolean has to be ABSENT rather than stored false:
             * prte_set_attribute() drops a false boolean already on the list
             * but APPENDS one that is not, and a stored "false" then reads as
             * "true" to every presence test in the tree.
             *
             * This used to be written to PRTE_JOB_NOTIFY_COMPLETION, which
             * nothing anywhere read, while dvm_notify asked for
             * SILENT_TERMINATION, which nothing anywhere wrote - so the
             * directive was accepted and ignored.  That key is gone. */
            if (flag) {
                prte_remove_attribute(&jdata->attributes, PRTE_JOB_SILENT_TERMINATION);
            } else {
                prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_SILENT_TERMINATION, PRTE_ATTR_GLOBAL, true);
            }

            /***   TAG STDOUT   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_TAG_OUTPUT) ||
                   PMIX_CHECK_KEY(info, PMIX_TAG_OUTPUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_TAG_OUTPUT, PRTE_ATTR_GLOBAL, flag);

            /*** DETAILED OUTPUT TAG */
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_TAG_DETAILED_OUTPUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_TAG_OUTPUT_DETAILED, PRTE_ATTR_GLOBAL, flag);

            /*** FULL NAMESPACE IN OUTPUT TAG */
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_TAG_FULLNAME_OUTPUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_TAG_OUTPUT_FULLNAME, PRTE_ATTR_GLOBAL, flag);

            /***   RANK STDOUT   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_RANK_OUTPUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_RANK_OUTPUT, PRTE_ATTR_GLOBAL, flag);

            /***   TIMESTAMP OUTPUT   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_TIMESTAMP_OUTPUT) ||
                   PMIX_CHECK_KEY(info, PMIX_TIMESTAMP_OUTPUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_TIMESTAMP_OUTPUT, PRTE_ATTR_GLOBAL, flag);

            /***   XML OUTPUT   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_XML_OUTPUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_XML_OUTPUT, PRTE_ATTR_GLOBAL, flag);

            /***   OUTPUT TO FILES   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_OUTPUT_TO_FILE) ||
                   PMIX_CHECK_KEY(info, PMIX_OUTPUT_TO_FILE)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_TO_FILE, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_OUTPUT_TO_DIRECTORY) ||
                   PMIX_CHECK_KEY(info, PMIX_OUTPUT_TO_DIRECTORY)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_TO_DIRECTORY, PRTE_ATTR_GLOBAL,
                               info->value.data.string, PMIX_STRING);

        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_FILE_ONLY) ||
                   PMIX_CHECK_KEY(info, PMIX_OUTPUT_NOCOPY)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_NOCOPY, PRTE_ATTR_GLOBAL, flag);

        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_FILE_PATTERN)) {
            /* the output filename is the requestor's to compose - carry the
             * flag through to the nspace registration, which is what puts it
             * in front of the PMIx IOF that opens the file */
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_OUTPUT_FILE_PATTERN, PRTE_ATTR_GLOBAL, flag);

            /***   MERGE STDERR TO STDOUT   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_MERGE_STDERR_STDOUT) ||
                   PMIX_CHECK_KEY(info, PMIX_MERGE_STDERR_STDOUT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_MERGE_STDERR_STDOUT, PRTE_ATTR_GLOBAL, flag);

            /***   RAW OUTPUT   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_IOF_OUTPUT_RAW)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_RAW_OUTPUT, PRTE_ATTR_GLOBAL, flag);

            /***   STDIN TARGET   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_STDIN_TGT)) {
            if (NULL == info->value.data.string) {
                return PRTE_ERR_BAD_PARAM;
            }
            if (0 == strcmp(info->value.data.string, "all")) {
                jdata->stdin_target = PMIX_RANK_WILDCARD;
            } else if (0 == strcmp(info->value.data.string, "none")) {
                jdata->stdin_target = PMIX_RANK_INVALID;
            } else {
                jdata->stdin_target = strtoul(info->value.data.string, NULL, 10);
            }

            /***   INDEX ARGV   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_INDEX_ARGV)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_INDEX_ARGV, PRTE_ATTR_GLOBAL, flag);

            /***   DEBUGGER DAEMONS   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DEBUGGER_DAEMONS)) {
            PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);

            /***   CO-LOCATE TARGET FOR DEBUGGER DAEMONS    ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DEBUG_TARGET)) {
            prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_TARGET, PRTE_ATTR_GLOBAL,
                               info->value.data.proc, PMIX_PROC);
            pmix_server_cache_job_info(jdata, info);

            /***   NUMBER OF DEBUGGER_DAEMONS PER NODE   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DEBUG_DAEMONS_PER_NODE)) {
            rc = PMIx_Value_get_number(&info->value, &u16, PMIX_UINT16);
            if (PMIX_SUCCESS != rc) {
                return PRTE_ERR_BAD_PARAM;
            }
            PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
            prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_DAEMONS_PER_NODE,
                               PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);

            /***   NUMBER OF DEBUGGER_DAEMONS PER PROC   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_DEBUG_DAEMONS_PER_PROC)) {
            rc = PMIx_Value_get_number(&info->value, &u16, PMIX_UINT16);
            if (PMIX_SUCCESS != rc) {
                return PRTE_ERR_BAD_PARAM;
            }
            PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);
            prte_set_attribute(&jdata->attributes, PRTE_JOB_DEBUG_DAEMONS_PER_PROC,
                               PRTE_ATTR_GLOBAL, &u16, PMIX_UINT16);

        } else if (PMIX_CHECK_KEY(info, PMIX_ENVARS_HARVESTED)) {
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_ENVARS_HARVESTED, PRTE_ATTR_GLOBAL, true);

            /* envar directives are multi-valued, so append: prte_pmix_xfer_app()
             * has already put app_idx 0's directives on this list under these
             * keys, and prte_set_attribute() would overwrite the first one */
        } else if (PMIX_CHECK_KEY(info, PMIX_SET_ENVAR)) {
            envar.envar = info->value.data.envar.envar;
            envar.value = info->value.data.envar.value;
            envar.separator = info->value.data.envar.separator;
            prte_append_attribute(&jdata->attributes, PRTE_JOB_SET_ENVAR,
                                  PRTE_ATTR_GLOBAL, &envar, PMIX_ENVAR);
        } else if (PMIX_CHECK_KEY(info, PMIX_ADD_ENVAR)) {
            envar.envar = info->value.data.envar.envar;
            envar.value = info->value.data.envar.value;
            envar.separator = info->value.data.envar.separator;
            prte_append_attribute(&jdata->attributes, PRTE_JOB_ADD_ENVAR,
                                  PRTE_ATTR_GLOBAL, &envar, PMIX_ENVAR);
        } else if (PMIX_CHECK_KEY(info, PMIX_UNSET_ENVAR)) {
            prte_append_attribute(&jdata->attributes, PRTE_JOB_UNSET_ENVAR,
                                  PRTE_ATTR_GLOBAL, info->value.data.string, PMIX_STRING);
        } else if (PMIX_CHECK_KEY(info, PMIX_PREPEND_ENVAR)) {
            envar.envar = info->value.data.envar.envar;
            envar.value = info->value.data.envar.value;
            envar.separator = info->value.data.envar.separator;
            prte_append_attribute(&jdata->attributes, PRTE_JOB_PREPEND_ENVAR,
                                  PRTE_ATTR_GLOBAL, &envar, PMIX_ENVAR);
        } else if (PMIX_CHECK_KEY(info, PMIX_APPEND_ENVAR)) {
            envar.envar = info->value.data.envar.envar;
            envar.value = info->value.data.envar.value;
            envar.separator = info->value.data.envar.separator;
            prte_append_attribute(&jdata->attributes, PRTE_JOB_APPEND_ENVAR,
                                  PRTE_ATTR_GLOBAL, &envar, PMIX_ENVAR);

        } else if (PMIX_CHECK_KEY(info, PMIX_SPAWN_TOOL)) {
            PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_TOOL);

        } else if (PMIX_CHECK_KEY(info, PMIX_SPAWN_TIMEOUT) ||
                   PMIX_CHECK_KEY(info, PMIX_TIMEOUT)) {
            if (PMIX_STRING == info->value.type) {
                /* PMIX_CONVERT_TIME indexes the split it makes without
                 * checking that there was anything to split, so a NULL
                 * string - which PMIX_INFO_LOAD produces for a PMIX_STRING
                 * loaded with no value - faults inside it */
                if (NULL == info->value.data.string) {
                    return PRTE_ERR_BAD_PARAM;
                }
                rc = PMIX_CONVERT_TIME(info->value.data.string);
            } else {
                i = PMIx_Value_get_number(&info->value, &rc, PMIX_INT);
                if (PMIX_SUCCESS != i) {
                    return PRTE_ERR_BAD_PARAM;
                }
            }
            prte_set_attribute(&jdata->attributes, PRTE_SPAWN_TIMEOUT,
                               PRTE_ATTR_GLOBAL, &rc, PMIX_INT);

        } else if (PMIX_CHECK_KEY(info, PMIX_JOB_TIMEOUT)) {
            if (PMIX_STRING == info->value.type) {
                /* PMIX_CONVERT_TIME indexes the split it makes without
                 * checking that there was anything to split, so a NULL
                 * string - which PMIX_INFO_LOAD produces for a PMIX_STRING
                 * loaded with no value - faults inside it */
                if (NULL == info->value.data.string) {
                    return PRTE_ERR_BAD_PARAM;
                }
                rc = PMIX_CONVERT_TIME(info->value.data.string);
            } else {
                i = PMIx_Value_get_number(&info->value, &rc, PMIX_INT);
                if (PMIX_SUCCESS != i) {
                    return PRTE_ERR_BAD_PARAM;
                }
            }
            prte_set_attribute(&jdata->attributes, PRTE_JOB_TIMEOUT,
                               PRTE_ATTR_GLOBAL, &rc, PMIX_INT);

        } else if (PMIX_CHECK_KEY(info, PMIX_TIMEOUT_STACKTRACES)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_STACKTRACES, PRTE_ATTR_GLOBAL, flag);

        } else if (PMIX_CHECK_KEY(info, PMIX_TIMEOUT_REPORT_STATE)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_REPORT_STATE, PRTE_ATTR_GLOBAL, flag);

        } else if (PMIX_CHECK_KEY(info, PMIX_LOG_AGG)) {
            flag = !PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_NOAGG_HELP, PRTE_ATTR_GLOBAL, flag);

        } else if (PMIX_CHECK_KEY(info, PMIX_AGGREGATE_HELP)) {
            flag = !PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_NOAGG_HELP, PRTE_ATTR_GLOBAL, flag);

        } else if (PMIX_CHECK_KEY(info, PMIX_GPU_SUPPORT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_GPU_SUPPORT, PRTE_ATTR_GLOBAL, flag);

        } else if (PMIX_CHECK_KEY(info, PMIX_FWD_ENVIRONMENT)) {
            flag = PMIX_INFO_TRUE(info);
            prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_FWD_ENVIRONMENT, PRTE_ATTR_GLOBAL, flag);

            /***   THE REQUESTER'S IDENTITY   ***/
        } else if (PMIX_CHECK_KEY(info, PMIX_USERID) ||
                   PMIX_CHECK_KEY(info, PMIX_GRPID)) {
            /* PMIx names the requester this way on every up-call. The
             * job's owner is recorded on the HNP from the job that asked
             * for it, and cached here the requester's id would reach the
             * registration after the owner's */

            /***   DEFAULT - CACHE FOR INCLUSION WITH JOB INFO   ***/
        } else {
            pmix_server_cache_job_info(jdata, info);
        }
    }

    return PRTE_SUCCESS;
}

int prte_pmix_xfer_app(prte_job_t *jdata, pmix_app_t *papp)
{
    prte_app_context_t *app;
    pmix_info_t *info;
    size_t m;
    int rc;
    pmix_status_t prc;
    bool flag;
    pmix_envar_t envar;
    pmix_data_type_t want;
    char cwd[PRTE_PATH_MAX];

    app = PMIX_NEW(prte_app_context_t);
    app->job = (struct prte_job_t*)jdata;
    app->idx = pmix_pointer_array_add(jdata->apps, app);
    jdata->num_apps++;
    if (NULL != papp->cmd) {
        app->app = strdup(papp->cmd);
    } else if (NULL == papp->argv || NULL == papp->argv[0]) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return PRTE_ERR_BAD_PARAM;
    } else {
        app->app = strdup(papp->argv[0]);
    }
    if (NULL != papp->argv) {
        app->argv = PMIx_Argv_copy(papp->argv);
    }
    if (NULL != papp->env) {
        /* every entry is a NAME=value assignment - what the daemons that
         * fork the app take it to be */
        for (m = 0; NULL != papp->env[m]; m++) {
            const char *eq = strchr(papp->env[m], '=');

            if (NULL == eq || eq == papp->env[m]) {
                prte_show_help_job(jdata, "help-prte-runtime.txt",
                                   "spawn-env-entry", true, papp->env[m]);
                return PRTE_ERR_BAD_PARAM;
            }
        }
        app->env = PMIx_Argv_copy(papp->env);
    }
    if (NULL != papp->cwd) {
        app->cwd = strdup(papp->cwd);
    }
    /* zero asks the mapper to work the count out; a negative count is
     * neither. ppr and seq skip the computation for it, map nothing, and
     * add the negative value to the job's unsigned process count */
    if (0 > papp->maxprocs) {
        prte_show_help_job(jdata, "help-prte-runtime.txt",
                           "spawn-maxprocs", true, app->app, papp->maxprocs);
        return PRTE_ERR_BAD_PARAM;
    }
    app->num_procs = papp->maxprocs;

    if (NULL != papp->info) {
        for (m = 0; m < papp->ninfo; m++) {
            info = &papp->info[m];
            if (PMIX_UNDEF != (want = directive_check(info, app_directive_types))) {
                return directive_refuse(jdata, info, want);
            }
            if (PMIX_CHECK_KEY(info, PMIX_HOST)) {
                prte_set_attribute(&app->attributes, PRTE_APP_DASH_HOST, PRTE_ATTR_GLOBAL,
                                   info->value.data.string, PMIX_STRING);

            } else if (PMIX_CHECK_KEY(info, PMIX_HOSTFILE)) {
                prte_set_attribute(&app->attributes, PRTE_APP_HOSTFILE, PRTE_ATTR_GLOBAL,
                                   info->value.data.string, PMIX_STRING);

            } else if (PMIX_CHECK_KEY(info, PMIX_ADD_HOSTFILE)) {
                prte_set_attribute(&app->attributes, PRTE_APP_ADD_HOSTFILE, PRTE_ATTR_GLOBAL,
                                   info->value.data.string, PMIX_STRING);

            } else if (PMIX_CHECK_KEY(info, PMIX_ADD_HOST)) {
                prte_set_attribute(&app->attributes, PRTE_APP_ADD_HOST, PRTE_ATTR_GLOBAL,
                                   info->value.data.string, PMIX_STRING);

            } else if (PMIX_CHECK_KEY(info, PRTE_ACTIVATE_HOSTS)) {
                prte_set_attribute(&app->attributes, PRTE_APP_ACTIVATE_HOSTS, PRTE_ATTR_GLOBAL,
                                   info->value.data.string, PMIX_STRING);

            } else if (PMIX_CHECK_KEY(info, PMIX_PREFIX)) {
                prte_prepend_attribute(&app->attributes, PRTE_APP_PMIX_PREFIX,
                                       PRTE_ATTR_GLOBAL,
                                       info->value.data.string, PMIX_STRING);

            } else if (PMIX_CHECK_KEY(info, PMIX_WDIR)) {
                if (NULL == info->value.data.string) {
                    return PRTE_ERR_BAD_PARAM;
                }
                /* papp->cwd may already have given us one, and this directive
                 * overrides it - so let go of the old value rather than
                 * stranding it */
                if (NULL != app->cwd) {
                    free(app->cwd);
                    app->cwd = NULL;
                }
                /* if this is a relative path, convert it to an absolute path */
                if (pmix_path_is_absolute(info->value.data.string)) {
                    app->cwd = strdup(info->value.data.string);
                } else {
                    /* get the cwd.  pmix_getcwd answers in PMIx statuses and
                     * we answer in PRRTE codes, so convert rather than hand
                     * our caller a code from the wrong space - it converts
                     * what we return on the way back out to the client */
                    prc = pmix_getcwd(cwd, sizeof(cwd));
                    if (PMIX_SUCCESS != prc) {
                        rc = prte_pmix_convert_status(prc);
                        prte_show_help_job(jdata, "help-prted.txt", "cwd", true, "spawn", rc);
                        /* jdata belongs to our caller - it constructed it and
                         * will dispose of it on our error return.  Releasing
                         * it here would leave the caller with a dangling
                         * pointer it goes on to use and release again */
                        return rc;
                    }
                    /* construct the absolute path */
                    app->cwd = pmix_os_path(false, cwd, info->value.data.string, NULL);
                }

            } else if (PMIX_CHECK_KEY(info, PMIX_WDIR_USER_SPECIFIED)) {
                flag = PMIX_INFO_TRUE(info);
                prte_set_bool_attribute(&app->attributes, PRTE_APP_USER_CWD, PRTE_ATTR_GLOBAL, flag);

            } else if (PMIX_CHECK_KEY(info, PMIX_SET_SESSION_CWD)) {
                flag = PMIX_INFO_TRUE(info);
                prte_set_bool_attribute(&app->attributes, PRTE_APP_SSNDIR_CWD, PRTE_ATTR_GLOBAL, flag);

            } else if (PMIX_CHECK_KEY(info, PMIX_PRELOAD_FILES)) {
                prte_set_attribute(&app->attributes, PRTE_APP_PRELOAD_FILES, PRTE_ATTR_GLOBAL,
                                   info->value.data.string, PMIX_STRING);

            } else if (PMIX_CHECK_KEY(info, PMIX_PRELOAD_BIN)) {
                prte_set_bool_attribute(&app->attributes, PRTE_APP_PRELOAD_BIN, PRTE_ATTR_GLOBAL, true);

            /***   PPR (PROCS-PER-RESOURCE)   ***/
            } else if (PMIX_CHECK_KEY(info, PMIX_PPR)) {
                char **ck, *p, *pattern;
                uint16_t pes, appmap = 0, *u16ptr = &appmap;
                int n;
                /* a pattern IS a mapping policy, so it conflicts with a
                 * PMIX_MAPBY on the same app exactly as it does at job
                 * level - and the info array has no order to break the tie */
                if (prte_get_attribute(&app->attributes, PRTE_APP_MAPBY,
                                       (void **) &u16ptr, PMIX_UINT16) &&
                    PRTE_MAPPING_POLICY_IS_SET(appmap)) {
                    prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "redefining-policy", true,
                                       "mapping", info->value.data.string,
                                       prte_rmaps_base_print_mapping(appmap));
                    return PRTE_ERR_BAD_PARAM;
                }
                ck = PMIx_Argv_split(info->value.data.string, ':');
                if (3 > PMIx_Argv_count(ck)) {
                    PMIx_Argv_free(ck);
                    return PRTE_ERR_BAD_PARAM;
                }
                if (0 == strcasecmp(ck[0], "ppr")) {
                    /* ck[1] is the count and ck[2] the object - keep both, in
                     * the spelling the job-level attribute uses. Keeping only
                     * the count placed the app N-per-whatever-object the job
                     * had resolved */
                    pmix_asprintf(&pattern, "%s:%s", ck[1], ck[2]);
                    prte_set_attribute(&app->attributes, PRTE_APP_PPR,
                                       PRTE_ATTR_GLOBAL, pattern, PMIX_STRING);
                    free(pattern);
                    /* a pattern is a mapping directive: without the policy to
                     * go with it, the pattern reached no mapper at all. Set it
                     * on whatever this app's mapping word already holds, so
                     * qualifiers given alongside are kept */
                    PRTE_SET_MAPPING_POLICY(appmap, PRTE_MAPPING_PPR);
                    PRTE_SET_MAPPING_DIRECTIVE(appmap, PRTE_MAPPING_GIVEN);
                    prte_set_attribute(&app->attributes, PRTE_APP_MAPBY,
                                       PRTE_ATTR_GLOBAL, &appmap, PMIX_UINT16);
                    // ck[2] has the object type
                    pes = 0;
                    for (n=2; NULL != ck[n]; n++) {
                        p = strchr(ck[n], '=');
                        if (NULL != p && 0 == strncmp(ck[n], "pe", 2)) {
                            char *end;
                            long lval;
                            /* the same checks as PE= on a mapping policy:
                             * the attribute is a uint16, so a bare strtol
                             * stored "-1" as 65535, dropped 65536 as 0 and
                             * took text for no value at all */
                            ++p;
                            errno = 0;
                            lval = strtol(p, &end, 10);
                            if (end == p || '\0' != *end || 0 != errno ||
                                0 >= lval || UINT16_MAX < lval) {
                                prte_show_help_job(jdata, "help-prte-rmaps-base.txt",
                                                   "invalid-value", true, "mapping policy", "pe", ck[n]);
                                PMIx_Argv_free(ck);
                                return PRTE_ERR_BAD_PARAM;
                            }
                            pes = (uint16_t) lval;
                            break;
                        }
                    }
                    if (0 < pes) {
                        prte_set_attribute(&app->attributes, PRTE_APP_PES_PER_PROC,
                                           PRTE_ATTR_GLOBAL, &pes, PMIX_UINT16);
                    }
                }
                PMIx_Argv_free(ck);

                /***   REQUESTED MAPPER (per-app) - no longer supported   ***/
            } else if (PMIX_CHECK_KEY(info, PMIX_MAPPER)) {
                /* see prte_pmix_xfer_job_info(): the mapping policy is the
                 * choice of mapper, so naming a component is not something
                 * PRRTE can act on - per app any more than per job */
                prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "mapper-not-supported", true,
                                   (NULL == info->value.data.string) ? "NULL"
                                                                 : info->value.data.string);
                return PRTE_ERR_NOT_SUPPORTED;

                /***   MAP-BY (per-app)   ***/
            } else if (PMIX_CHECK_KEY(info, PMIX_MAPBY)) {
                uint16_t appmap = 0, *u16ptr = &appmap;
                /* the same conflict from the other side: this app cannot be
                 * given two mapping policies, whichever spelling they use */
                if (prte_get_attribute(&app->attributes, PRTE_APP_MAPBY,
                                       (void **) &u16ptr, PMIX_UINT16) &&
                    PRTE_MAPPING_POLICY_IS_SET(appmap)) {
                    prte_show_help_job(jdata, "help-prte-rmaps-base.txt", "redefining-policy", true,
                                       "mapping", info->value.data.string,
                                       prte_rmaps_base_print_mapping(appmap));
                    return PRTE_ERR_BAD_PARAM;
                }
                rc = prte_rmaps_base_set_app_mapping_policy(app, info->value.data.string);
                if (PRTE_SUCCESS != rc) {
                    return rc;
                }

                /***   RANK-BY (per-app)   ***/
            } else if (PMIX_CHECK_KEY(info, PMIX_RANKBY)) {
                rc = prte_rmaps_base_set_app_ranking_policy(app, info->value.data.string);
                if (PRTE_SUCCESS != rc) {
                    return rc;
                }

                /***   BIND-TO (per-app)   ***/
            } else if (PMIX_CHECK_KEY(info, PMIX_BINDTO)) {
                rc = prte_rmaps_base_set_app_binding_policy(app, info->value.data.string);
                if (PRTE_SUCCESS != rc) {
                    return rc;
                }

                /***   MEMBIND (per-app)   ***/
            } else if (PMIX_CHECK_KEY(info, PMIX_MEMBIND)) {
                rc = xfer_membind(jdata, info, &app->attributes, PRTE_APP_MEMBIND);
                if (PRTE_SUCCESS != rc) {
                    return rc;
                }

                /***   ENVIRONMENTAL VARIABLE DIRECTIVES   ***/
                /* there can be multiple of these, so we add them to the attribute list */
            } else if (PMIX_CHECK_KEY(info, PMIX_SET_ENVAR)) {
                envar.envar = info->value.data.envar.envar;
                envar.value = info->value.data.envar.value;
                envar.separator = info->value.data.envar.separator;
                if (0 == app->idx) {
                    prte_append_attribute(&jdata->attributes, PRTE_JOB_SET_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                } else {
                    prte_append_attribute(&app->attributes, PRTE_APP_SET_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                }
            } else if (PMIX_CHECK_KEY(info, PMIX_ADD_ENVAR)) {
                envar.envar = info->value.data.envar.envar;
                envar.value = info->value.data.envar.value;
                envar.separator = info->value.data.envar.separator;
                if (0 == app->idx) {
                    prte_append_attribute(&jdata->attributes, PRTE_JOB_ADD_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                } else {
                    prte_append_attribute(&app->attributes, PRTE_APP_ADD_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                }
            } else if (PMIX_CHECK_KEY(info, PMIX_UNSET_ENVAR)) {
                if (0 == app->idx) {
                    prte_append_attribute(&jdata->attributes, PRTE_JOB_UNSET_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          info->value.data.string, PMIX_STRING);
                } else {
                    prte_append_attribute(&app->attributes, PRTE_APP_UNSET_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          info->value.data.string, PMIX_STRING);
                }
            } else if (PMIX_CHECK_KEY(info, PMIX_PREPEND_ENVAR)) {
                envar.envar = info->value.data.envar.envar;
                envar.value = info->value.data.envar.value;
                envar.separator = info->value.data.envar.separator;
                if (0 == app->idx) {
                    prte_append_attribute(&jdata->attributes, PRTE_JOB_PREPEND_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                } else {
                    prte_append_attribute(&app->attributes, PRTE_APP_PREPEND_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                }
            } else if (PMIX_CHECK_KEY(info, PMIX_APPEND_ENVAR)) {
                envar.envar = info->value.data.envar.envar;
                envar.value = info->value.data.envar.value;
                envar.separator = info->value.data.envar.separator;
                if (0 == app->idx) {
                    prte_append_attribute(&jdata->attributes, PRTE_JOB_APPEND_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                } else {
                    prte_append_attribute(&app->attributes, PRTE_APP_APPEND_ENVAR,
                                          PRTE_ATTR_GLOBAL,
                                          &envar, PMIX_ENVAR);
                }

            } else if (PMIX_CHECK_KEY(info, PMIX_PSET_NAME)) {
                prte_set_attribute(&app->attributes, PRTE_APP_PSET_NAME, PRTE_ATTR_GLOBAL,
                                   info->value.data.string, PMIX_STRING);
            } else {
                /* unrecognized key */
                if (9 < pmix_output_get_verbosity(prte_pmix_server_globals.output)) {
                    prte_show_help_job(jdata, "help-prted.txt", "bad-key", true, "spawn",
                                       "application", info->key);
                }
            }
        }
    }
    return PRTE_SUCCESS;
}

/* did the request name the job's parent itself? */
static bool parent_named(const pmix_info_t *info, size_t ninfo)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_PARENT_ID)) {
            return true;
        }
    }
    return false;
}

#if defined(PMIX_SPAWN_ADD_TO_NSPACE)
/* A spawn that adds its procs to a running job (PMIX_SPAWN_ADD_TO_NSPACE)
 * does not make a job of its own, so a placement directive it gives for the
 * whole request cannot be a job-level one: the job it joins was placed by
 * its own policies, and they stay its policies. The request's directives are
 * therefore given to each of its apps, which is where a job's policy can
 * differ from one app to the next, and an app that named its own keeps it.
 * What a request does not say, the new apps take from the job they join. */
static int grow_app_policies(prte_job_t *jdata, const pmix_info_t *info, size_t ninfo)
{
    prte_app_context_t *app;
    char *spec;
    size_t k;
    int n, rc;

    for (k = 0; k < ninfo; k++) {
        int key;

        if (PMIX_CHECK_KEY(&info[k], PMIX_MAPBY) || PMIX_CHECK_KEY(&info[k], PMIX_PPR)) {
            key = PRTE_APP_MAPBY;
        } else if (PMIX_CHECK_KEY(&info[k], PMIX_RANKBY)) {
            key = PRTE_APP_RANKBY;
        } else if (PMIX_CHECK_KEY(&info[k], PMIX_BINDTO)) {
            key = PRTE_APP_BINDTO;
        } else {
            continue;
        }
        /* the job-level pass has already refused a value of another type */
        if (PMIX_STRING != info[k].value.type || NULL == info[k].value.data.string) {
            return PRTE_ERR_BAD_PARAM;
        }
        if (PMIX_CHECK_KEY(&info[k], PMIX_PPR)) {
            pmix_asprintf(&spec, "ppr:%s", info[k].value.data.string);
        } else {
            spec = strdup(info[k].value.data.string);
        }
        for (n = 0; n < jdata->apps->size; n++) {
            app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
            if (NULL == app || prte_get_attribute(&app->attributes, key, NULL, PMIX_UINT16)) {
                continue;
            }
            if (PRTE_APP_MAPBY == key) {
                rc = prte_rmaps_base_set_app_mapping_policy(app, spec);
            } else if (PRTE_APP_RANKBY == key) {
                rc = prte_rmaps_base_set_app_ranking_policy(app, spec);
            } else {
                rc = prte_rmaps_base_set_app_binding_policy(app, spec);
            }
            if (PRTE_SUCCESS != rc) {
                free(spec);
                return rc;
            }
        }
        free(spec);
    }
    return PRTE_SUCCESS;
}
#endif

/* The settings that say what a failure does to a job: whether it survives
 * the loss of a process (recoverable), runs on regardless (continuous), and
 * is told of errors (notify-errors).
 *
 * A spawned job takes these from its parent job when the spawn did not set
 * them, ahead of the site defaults. PMIx connects a spawned job to its parent
 * process and asks that the two be treated as one application, and these
 * settings are how that application asked failures to be handled: a parent
 * started with "--with-ft ulfm" is recoverable, and a child that is not would
 * be terminated by its first failure - and, being connected, take the parent
 * with it. Only a job that has a parent process inherits - see
 * prte_pmix_server_spawn_parent().
 *
 * The three are taken as one choice. A spawn that set any of them has chosen
 * its own error handling, and gets the site defaults for the rest rather than
 * the parent's: mixing the two could make a combination neither asked for,
 * such as notify-errors without recoverable or continuous, which is refused. */
static void inherit_error_handling(prte_job_t *jdata)
{
    static const prte_attribute_key_t keys[] = {PRTE_JOB_RECOVERABLE, PRTE_JOB_CONTINUOUS,
                                                PRTE_JOB_NOTIFY_ERRORS};
    const size_t nkeys = sizeof(keys) / sizeof(keys[0]);
    prte_job_t *parent;
    prte_attr_state_t value;
    size_t n;

    for (n = 0; n < nkeys; n++) {
        if (PRTE_ATTR_NOT_SET != prte_get_bool_attribute(&jdata->attributes, keys[n])) {
            /* the spawn chose */
            return;
        }
    }
    parent = prte_pmix_server_spawn_parent(jdata, &jdata->originator);
    if (NULL == parent) {
        return;
    }
    for (n = 0; n < nkeys; n++) {
        value = prte_get_bool_attribute(&parent->attributes, keys[n]);
        if (PRTE_ATTR_NOT_SET != value) {
            prte_set_bool_attribute(&jdata->attributes, keys[n], PRTE_ATTR_GLOBAL,
                                    PRTE_ATTR_TRUE == value);
        }
    }
}

static void interim(int sd, short args, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    pmix_proc_t *requestor = &cd->proc;
    prte_job_t *jdata;
    prte_app_context_t *app;
    int rc;
    size_t n;
    prte_rmaps_options_t options;
    prte_schizo_base_module_t *schizo;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s spawn called from proc %s with %d apps",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(requestor),
                        (int) cd->napps);

    /* create the job object */
    jdata = PMIX_NEW(prte_job_t);
    jdata->map = PMIX_NEW(prte_job_map_t);
    /* default to the requestor as the originator */
    PMIX_LOAD_PROCID(&jdata->originator, requestor->nspace, requestor->rank);
    /* find the personality being passed - we need this info to direct
     * option parsing */
    for (n=0; n < cd->ninfo; n++) {
        if (PMIX_CHECK_KEY(&cd->info[n], PMIX_PERSONALITY)) {
            if (PMIX_STRING != cd->info[n].value.type || NULL == cd->info[n].value.data.string) {
                rc = directive_refuse(jdata, &cd->info[n], PMIX_STRING);
                goto complete;
            }
            jdata->personality = PMIx_Argv_split(cd->info[n].value.data.string, ',');
            jdata->schizo = (struct prte_schizo_base_module_t*)prte_schizo_base_detect_proxy(cd->info[n].value.data.string);
            pmix_server_cache_job_info(jdata, &cd->info[n]);
            break;
        }
    }
    if (NULL == jdata->personality) {
        /* use the default */
        jdata->schizo = (struct prte_schizo_base_module_t*)prte_schizo_base_detect_proxy(NULL);
    }
    if (NULL == jdata->schizo) {
        /* the requestor named a personality no component claims. Every later
         * use of jdata->schizo (starting with set_default_rto just below) is
         * an unchecked dereference, so reject the request here rather than
         * dereference a NULL module later */
        char *prsn = (NULL == jdata->personality)
                     ? NULL : PMIx_Argv_join(jdata->personality, ',');
        prte_show_help_job(jdata, "help-schizo-base.txt", "no-proxy", true, prte_tool_basename,
                           (NULL == prsn) ? "NULL" : prsn);
        if (NULL != prsn) {
            free(prsn);
        }
        rc = PRTE_ERR_NOT_FOUND;
        goto complete;
    }

    /* transfer the apps across */
    for (n = 0; n < cd->napps; n++) {
        rc = prte_pmix_xfer_app(jdata, &cd->apps[n]);
        if (PRTE_SUCCESS != rc) {
            goto complete;
        }
    }

    /* transfer the job info across */
    rc = prte_pmix_xfer_job_info(jdata, cd->info, cd->ninfo);
    if (PRTE_SUCCESS != rc) {
        goto complete;
    }

#if defined(PMIX_SPAWN_ADD_TO_NSPACE)
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_ADD_TO_NSPACE, NULL, PMIX_STRING)) {
        rc = grow_app_policies(jdata, cd->info, cd->ninfo);
        if (PRTE_SUCCESS != rc) {
            goto complete;
        }
    }
#endif
    /* a parent makes the new job the parent's - its session, its
     * allocation, its connection, its owner - so a parent other than the
     * requester's own job has to be one the requester may act as: only the
     * DVM names one (see prte_pmix_xfer_job_info), and this holds it to the
     * rule even so */
    if (!prte_pmix_server_parent_permitted(requestor, cd->info, cd->ninfo, &jdata->originator)) {
        prte_show_help_job(jdata, "help-prte-runtime.txt", "spawn-parent-refused",
                           true, PRTE_NAME_PRINT(requestor), PRTE_NAME_PRINT(&jdata->originator));
        rc = PRTE_ERR_PERM;
        goto complete;
    }

    /* set debugger flags on apps if needed */
    if (PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        for (n=0; n < (size_t)jdata->apps->size; n++) {
            app = (prte_app_context_t*)pmix_pointer_array_get_item(jdata->apps, n);
            if (NULL != app) {
                PRTE_FLAG_SET(app, PRTE_APP_FLAG_TOOL);
            }
        }
    }

    /* A tool asked for this job for itself, and a tool is no parent: it is
     * not a member of a job and has no procs to be spawned by. Its name
     * does not settle that - a tool started by one of a job's processes
     * takes that process's identity from its environment, which is how a
     * prun in a job script stays inside its job's allocation - so the
     * requester's job cannot be the test. The job is therefore not linked
     * into its requester's spawn tree, not connected to it, and not told it
     * has a PMIX_PARENT_ID, unless the tool named a parent with
     * PMIX_PARENT_ID, as prterun's proxy does. Without this, a prun in a
     * job script waited for its own job to end before returning, and a
     * step that failed took the whole script down by fate sharing. Its
     * session, user and output still follow the requester. */
    if (PRTE_ATTR_IS_TRUE(&jdata->attributes, PRTE_JOB_DVM_JOB) &&
        !parent_named(cd->info, cd->ninfo)) {
        prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_NO_PARENT_PROC,
                                PRTE_ATTR_GLOBAL, true);
    }

    /* A job spawned by an application process belongs to that process's
     * application, so it takes the parent job's error handling for anything
     * the spawn did not say - see inherit_error_handling() */
    inherit_error_handling(jdata);

    /* fill in the runtime options nobody has expressed a view on. This
     * comes after the apps, as some runtime options are for the apps
     * themselves, and after the job info and the parent, since it fills in
     * only what neither the spawn nor the parent settled */
    memset(&options, 0, sizeof(prte_rmaps_options_t));
    options.stream = prte_rmaps_base_framework.framework_output;
    options.verbosity = 5;  // usual value for base-level functions
    schizo = (prte_schizo_base_module_t*)jdata->schizo;
    rc = schizo->set_default_rto(jdata, &options);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        goto complete;
    }

    /* indicate the requestor so bookmarks can be correctly set */
    prte_set_attribute(&jdata->attributes, PRTE_JOB_LAUNCH_PROXY, PRTE_ATTR_GLOBAL,
                       &jdata->originator, PMIX_PROC);

    /* indicate that IO is to be forwarded */
    PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_FORWARD_OUTPUT);

    /* setup a spawn tracker so we know who to call back when this is done
     * and thread-shift the entire thing so it can be safely added to
     * our tracking list */
    PRTE_SPN_REQ(jdata, spawn, cd->spcbfunc, cd->cbdata);
    PMIX_RELEASE(cd);
    return;

complete:
    if (NULL == cd->spcbfunc) {
        /* nobody to answer - discard the partially-built job rather than
         * leaking it */
        PMIX_RELEASE(jdata);
        PMIX_RELEASE(cd);
        return;
    }
    {
        pmix_status_t prc;
        pmix_nspace_t nspace;
        PMIX_LOAD_NSPACE(nspace, NULL);
        prc = prte_pmix_convert_rc(rc);
        /* the requestor learns of the failure directly through this callback */
        cd->spcbfunc(prc, nspace, cd->cbdata);
        /* record the failure on the job itself for any consumer of its state */
        if (0 == jdata->exit_code) {
            jdata->exit_code = rc;
        }
        if (prte_persistent) {
            /* A persistent DVM must survive a failed spawn - a user's typo in,
             * say, a map-by directive cannot be allowed to take down the DVM.
             * The requestor has already been notified of the error through the
             * callback above, and this job was never registered: it has no
             * nspace, is absent from the job pool, and owns no procs or
             * daemons. Pushing such a phantom job into the job-termination
             * state machine (via NEVER_LAUNCHED) drives it through server,
             * IOF, and session cleanup that assume a real registered job,
             * tearing down live state and crashing the HNP. So simply discard
             * the phantom job here and leave the DVM running. */
            PMIX_RELEASE(jdata);
            PMIX_RELEASE(cd);
            return;
        }
        /* We are a one-shot launch (prterun is itself the requestor). The
         * spawn-completion notification above races the DVM teardown triggered
         * by NEVER_LAUNCHED below - if teardown wins, the status is lost and we
         * would exit 0. So, exactly as check_complete() does on normal
         * termination, record the failure directly in our exit status now to
         * guarantee a non-zero exit regardless of the race. */
        PRTE_UPDATE_EXIT_STATUS(rc);
        /* this isn't going to launch, so tear down the one-shot DVM */
        PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_NEVER_LAUNCHED);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_spawn_fn(const pmix_proc_t *proc, const pmix_info_t job_info[],
                                   size_t ninfo, const pmix_app_t apps[], size_t napps,
                                   pmix_spawn_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s spawn upcalled on behalf of proc %s:%u with %" PRIsize_t " job infos",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), proc->nspace, proc->rank, ninfo);

    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    PMIX_LOAD_PROCID(&cd->proc, proc->nspace, proc->rank);
    cd->info = (pmix_info_t *) job_info;
    cd->ninfo = ninfo;
    cd->apps = (pmix_app_t *) apps;
    cd->napps = napps;
    cd->spcbfunc = cbfunc;
    cd->cbdata = cbdata;
    prte_event_set(prte_event_base, &cd->ev, -1, PRTE_EV_WRITE, interim, cd);
    PMIX_POST_OBJECT(cd);
    prte_event_active(&cd->ev, PRTE_EV_WRITE, 1);
    return PMIX_SUCCESS;
}

/*
 * Is this a connect endpoint entry we can act on, and whom does it name?
 *
 * A PMIx_Connect carries two kinds of entry in its fence blob, and both
 * end up as an argument to PMIx_server_register_nspace() on every daemon
 * that hosts a participant:
 *
 *   PMIX_PROC_INFO_ARRAY - a data array of info, the first naming the
 *                          process (PMIX_PROCID) whose posted data follows
 *   PMIX_JOB_INFO_ARRAY  - the same, the first naming a namespace
 *                          (PMIX_NSPACE) whose job-level data follows
 *
 * Neither shape was checked. The array was cast and its first element
 * dereferenced as whatever type was expected, which is only valid for a
 * data array of info, with at least one element, whose first element has
 * that type. And an entry naming a namespace outside the connect was
 * registered against that namespace all the same.
 *
 * The PMIx server builds these entries, and removes any a client passed
 * under those keys among its connect directives - but the blob registered
 * on every daemon is every daemon's contribution, so an entry is accepted
 * only when it is the right shape and names a participant of this connect
 * - a process that is one of them (or of a namespace given whole, by
 * wildcard rank), or a namespace one of them belongs to. The participant
 * list is the one the fence was run over, so every daemon applies the same
 * test to the same blob and comes to the same answer.
 *
 * And it must name only that participant. PMIx files a process entry under
 * the rank of a PMIX_RANK anywhere in it, ahead of its PMIX_PROCID
 * (pmix_gds_base_proc_array_id), and a job entry under its namespace, so an
 * entry whose other identifiers disagree with its first element is refused
 * too: the first element is the one judged.
 *
 * Returns true and fills exactly one of "proc"/"nspace" when the entry is
 * usable. "proc" and "nspace" point into the entry, which keeps ownership.
 */
bool prte_pmix_server_connect_endpt_check(const pmix_info_t *entry,
                                          const pmix_proc_t *procs, size_t nprocs,
                                          const pmix_proc_t **proc, const char **nspace)
{
    const pmix_data_array_t *darray;
    const pmix_info_t *first;
    const pmix_proc_t *p = NULL;
    const char *ns = NULL;
    bool isproc;
    size_t n;

    *proc = NULL;
    *nspace = NULL;

    if (PMIX_CHECK_KEY(entry, PMIX_PROC_INFO_ARRAY)) {
        isproc = true;
    } else if (PMIX_CHECK_KEY(entry, PMIX_JOB_INFO_ARRAY)) {
        isproc = false;
    } else {
        return false;
    }

    if (PMIX_DATA_ARRAY != entry->value.type) {
        return false;
    }
    darray = entry->value.data.darray;
    if (NULL == darray || PMIX_INFO != darray->type ||
        0 == darray->size || NULL == darray->array) {
        return false;
    }
    first = (const pmix_info_t *) darray->array;

    if (isproc) {
        if (!PMIX_CHECK_KEY(first, PMIX_PROCID) ||
            PMIX_PROC != first->value.type ||
            NULL == first->value.data.proc) {
            return false;
        }
        p = first->value.data.proc;
        /* a real process: an unset namespace or a wildcard rank would
         * otherwise match whatever it is compared with */
        if (PMIX_NSPACE_INVALID(p->nspace) || !PMIX_RANK_IS_VALID(p->rank)) {
            return false;
        }
        ns = p->nspace;
    } else {
        if (!PMIX_CHECK_KEY(first, PMIX_NSPACE) ||
            PMIX_PROC_NSPACE != first->value.type ||
            NULL == first->value.data.nspace) {
            return false;
        }
        ns = *first->value.data.nspace;
        if (PMIX_NSPACE_INVALID(ns)) {
            return false;
        }
    }

    /* no other identifier may say otherwise */
    for (n = 1; n < darray->size; n++) {
        const pmix_info_t *el = &((const pmix_info_t *) darray->array)[n];

        if (PMIX_CHECK_KEY(el, PMIX_RANK)) {
            if (!isproc || PMIX_PROC_RANK != el->value.type || el->value.data.rank != p->rank) {
                return false;
            }
        } else if (PMIX_CHECK_KEY(el, PMIX_PROCID)) {
            if (!isproc || PMIX_PROC != el->value.type || NULL == el->value.data.proc ||
                !PMIX_CHECK_PROCID_STRICT(el->value.data.proc, p)) {
                return false;
            }
        } else if (PMIX_CHECK_KEY(el, PMIX_NSPACE)) {
            if (PMIX_PROC_NSPACE == el->value.type && NULL != el->value.data.nspace) {
                if (!PMIX_CHECK_NSPACE_STRICT(*el->value.data.nspace, ns)) {
                    return false;
                }
            } else if (PMIX_STRING == el->value.type && NULL != el->value.data.string) {
                if (!PMIX_CHECK_NSPACE_STRICT(el->value.data.string, ns)) {
                    return false;
                }
            } else {
                return false;
            }
        }
    }

    for (n = 0; n < nprocs; n++) {
        if (!PMIX_CHECK_NSPACE_STRICT(procs[n].nspace, ns)) {
            continue;
        }
        if (!isproc) {
            *nspace = ns;
            return true;
        }
        if (PMIX_RANK_WILDCARD == procs[n].rank || procs[n].rank == p->rank) {
            *proc = p;
            return true;
        }
    }
    return false;
}

// modex callback func for connect
static void connect_release(pmix_status_t status,
                            const char *data, size_t sz,
                            void *cbdata,
                            pmix_release_cbfunc_t rel, void *relcbdata)
{
    prte_pmix_server_req_t *md = (prte_pmix_server_req_t*)cbdata;
    pmix_byte_object_t bo;
    pmix_data_buffer_t pbkt;
    pmix_info_t infostat;
    const pmix_proc_t *procID;
    const char *nspace;
    pmix_status_t rc;
    int32_t cnt;

    PMIX_ACQUIRE_OBJECT(md);

    rc = status;
    if (PMIX_SUCCESS != status) {
        goto release;
    }

    /* process returned data */
    if (NULL != data && 0 != sz) {
        /* prep for unpacking */
        bo.bytes = (char*)data;
        bo.size = sz;
        /* PMIx_Data_embed COPIES the payload into pbkt, so pbkt owns heap of
         * its own from here on and every exit below has to destruct it */
        PMIX_DATA_BUFFER_CONSTRUCT(&pbkt);
        rc = PMIx_Data_embed(&pbkt, &bo);
        if (PMIX_SUCCESS != rc) {
            PMIX_DATA_BUFFER_DESTRUCT(&pbkt);
            goto release;
        }
        // the payload consists of packed info containing
        // endpoint info for each involved process - we have to
        // convert each entry into an array of info, and then
        // load that into a PMIX_PROC_INFO_ARRAY info
        cnt = 1;
        rc = PMIx_Data_unpack(NULL, &pbkt, &infostat, &cnt, PMIX_INFO);
        while (PMIX_SUCCESS == rc) {
            // only interested in the endpt data
            if (PMIX_CHECK_KEY(&infostat, PMIX_PROC_INFO_ARRAY) ||
                PMIX_CHECK_KEY(&infostat, PMIX_JOB_INFO_ARRAY)) {
                /* The daemon that contributed this entry screened it (see
                 * pmix_server_connect_fn), but this blob is every daemon's
                 * contribution, so check it again before dereferencing it.
                 * An entry that fails is dropped - the rest of the exchange is
                 * still good, and the connect itself has completed. */
                if (!prte_pmix_server_connect_endpt_check(&infostat, md->procs, md->nprocs,
                                                          &procID, &nspace)) {
                    pmix_output_verbose(2, prte_pmix_server_globals.output,
                                        "%s connect: dropping a malformed or "
                                        "non-participant endpoint entry",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
                } else {
                    // register this data as an update to the namespace
#if PRTE_PMIX_NSPACE_UPDATE
                    // reginfo[0] is a shallow copy of infostat - the
                    // call is blocking, and infostat is destructed below
                    pmix_info_t reginfo[2];
                    bool update = true;
                    reginfo[0] = infostat;
                    PMIX_INFO_LOAD(&reginfo[1], PMIX_NSPACE_UPDATE, &update, PMIX_BOOL);
                    // a negative count: the update moves no process, so
                    // this node's count of the job's procs is left as it is
                    rc = PMIx_server_register_nspace((NULL != procID) ? procID->nspace : nspace,
                                                     -1, reginfo, 2, NULL, NULL);
#else
                    rc = PMIx_server_register_nspace((NULL != procID) ? procID->nspace : nspace,
                                                     -1, &infostat, 1, NULL, NULL);
#endif
                    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
                        PMIX_ERROR_LOG(rc);
                    }
                }
            }
            PMIX_INFO_DESTRUCT(&infostat);
            cnt = 1;
            rc = PMIx_Data_unpack(NULL, &pbkt, &infostat, &cnt, PMIX_INFO);
        }
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
            PMIX_ERROR_LOG(rc);
        } else {
            rc = PMIX_SUCCESS;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&pbkt);
    }

release:
    /* now release the connect call */
    if (NULL != md->opcbfunc) {
        md->opcbfunc(rc, md->cbdata);
    }

    if (NULL != rel) {
        rel(relcbdata);
    }
    PMIX_RELEASE(md);
}


pmix_status_t pmix_server_connect_fn(const pmix_proc_t procs[], size_t nprocs,
                                     const pmix_info_t info[], size_t ninfo,
                                     pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_req_t *cd;
    pmix_byte_object_t bo;
    size_t n;
    pmix_status_t rc;

    pmix_output_verbose(2, prte_pmix_server_globals.output,
                        "%s connect called with %d procs",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) nprocs);

    /* protect ourselves */
    if (NULL == procs || 0 == nprocs) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* PMIx server only calls us if this is a multi-node operation. In this
     * case, we also need to (a) execute a "fence" across the participating
     * nodes, and (b) send along any endpt information posted by the participants
     * for "remote" scope */

    cd = PMIX_NEW(prte_pmix_server_req_t);
    /* keep the membership: once the fence says the connect completed, the DVM
     * master has to be told who is now connected to whom, since it is the one
     * that owes them an event if a member departs without disconnecting */
    cd->nprocs = nprocs;
    PMIX_PROC_CREATE(cd->procs, cd->nprocs);
    memcpy(cd->procs, procs, nprocs * sizeof(pmix_proc_t));
    for (n=0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY) ||
            PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO_ARRAY)) {
            /* Whatever goes into the blob is registered on every daemon in
             * the fence, so refuse the connect rather than forward an entry
             * that is malformed or names a process or namespace outside it.
             * The PMIx server builds the process entries from what each
             * participant committed, drops any a client passed among its
             * directives, and takes job-level data only for the sender's
             * own namespace, so a well-formed request never has a bad
             * one. */
            const pmix_proc_t *eproc;
            const char *ens;

            if (!prte_pmix_server_connect_endpt_check(&info[n], procs, nprocs, &eproc, &ens)) {
                pmix_output_verbose(2, prte_pmix_server_globals.output,
                                    "%s connect: refusing a malformed or "
                                    "non-participant endpoint entry",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
                PMIX_RELEASE(cd);
                return PMIX_ERR_BAD_PARAM;
            }
            rc = PMIx_Data_pack(NULL, &cd->msg, (pmix_info_t*)&info[n], 1, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_RELEASE(cd);
                return rc;
            }
        }
    }
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* prte_grpcomm_fence() takes OWNERSHIP of the blob it is handed - the
     * fence caddy's destructor frees it, which is right for its other
     * caller, where the blob is the modex bucket PMIx transferred to us on
     * the fence_nb up-call. So this one must hand its bytes over rather
     * than lend them: passing cd->msg's own pointer left the buffer still
     * owning them, and rqdes destructed it after the fence caddy had
     * already freed it. Unloading empties the buffer, so the destruct
     * becomes the no-op it needs to be. An empty buffer unloads to
     * (NULL, 0), which is what a connect carrying no endpoint data
     * passed before. */
    PMIX_BYTE_OBJECT_CONSTRUCT(&bo);
    rc = PMIx_Data_unload(&cd->msg, &bo);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
        return rc;
    }

    /* the DVM master records the assemblage when this converges - once,
     * however many daemons host its participants */
    rc = prte_grpcomm_fence(procs, nprocs, info, ninfo,
                            bo.bytes, bo.size, PRTE_GRPCOMM_FENCE_FOR_CONNECT,
                            connect_release, cd);
    if (PRTE_SUCCESS != rc) {
        /* it refused before taking the blob, so it is still ours */
        if (NULL != bo.bytes) {
            free(bo.bytes);
        }
        /* the release callback will never fire */
        PMIX_RELEASE(cd);
        /* grpcomm answers in PRTE codes, our caller reads PMIx ones */
        return prte_pmix_convert_rc(rc);
    }
    return PMIX_SUCCESS;
}

static void mdxcbfunc(pmix_status_t status,
                      const char *data, size_t ndata, void *cbdata,
                      pmix_release_cbfunc_t relcbfunc, void *relcbdata)
{
    prte_pmix_server_op_caddy_t *cd = (prte_pmix_server_op_caddy_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(data, ndata, relcbfunc, relcbdata);

    PMIX_ACQUIRE_OBJECT(cd);
    /* ack the call */
    if (NULL != cd->cbfunc) {
        cd->cbfunc(status, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_disconnect_fn(const pmix_proc_t procs[], size_t nprocs,
                                        const pmix_info_t info[], size_t ninfo,
                                        pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    prte_pmix_server_op_caddy_t *cd;
    int rc;

    pmix_output_verbose(2, prte_pmix_server_globals.output, "%s disconnect called",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    /* Execute a fence across the participants.  The DVM master forgets the
     * assemblage they formed when it converges - once, however many daemons
     * host them.  Leaving it this way is what discharges the connect's
     * promise: a member that departs afterwards owes nobody an event.
     * Note that we do not need to thread-shift here as the fence function
     * will do it for us */
    cd = PMIX_NEW(prte_pmix_server_op_caddy_t);
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;

    rc = prte_grpcomm_fence(procs, nprocs, info, ninfo, NULL, 0,
                            PRTE_GRPCOMM_FENCE_FOR_DISCONNECT, mdxcbfunc, cd);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        /* grpcomm answers in PRTE codes, our caller reads PMIx ones */
        return prte_pmix_convert_rc(rc);
    }

    return PMIX_SUCCESS;
}
