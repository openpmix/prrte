/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/**
 * @file
 *
 * Relay a data-server request to an EXTERNAL data server.
 *
 * When prte_data_server_uri names a server, this DVM stores only its
 * PMIX_RANGE_LOCAL data - the named DVM stores the rest, so that jobs
 * launched by different invocations can find each other's data (what an MPI
 * application reaches through MPI_Publish_name / MPI_Comm_accept).
 *
 * That server is a DVM of its own, and its daemons are in a different
 * namespace, which the RML cannot address: every send entry point takes a
 * rank and stamps this daemon's own namespace on it, so a foreign daemon is
 * simply not nameable (see src/rml/AGENTS.md).  The crossing is therefore a
 * PMIx TOOL connection - this daemon attaches to the remote DVM's PMIx
 * server (pmix_server_pub.c, init_server) and reissues the request as an
 * ordinary PMIx_Publish/Lookup/Unpublish.  The remote DVM's own
 * publish/lookup upcalls then reach its data server exactly as a local
 * client's would.
 *
 * Only the DVM master attaches, so every request arrives here over the RML -
 * from another daemon, or from the master itself as a send to self - and
 * every answer goes back the same way, in the format
 * pmix_server_keyval_client() expects.  Nothing above this file knows
 * whether the data server was local or remote.
 *
 * The requesting process's identity is carried across in PMIX_REQUESTOR,
 * which the Standard defines for exactly this: "used when relaying a
 * request to the PMIx library on behalf of someone else where the API
 * doesn't include a requestor parameter".  Without it every item published
 * through the relay would be owned by this daemon's tool identity, and the
 * ownership rules at the far end - who may unpublish, what
 * PMIX_RANGE_NAMESPACE admits - would all be answered about the wrong
 * process.
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"

#include "src/runtime/data_server/prte_data_server.h"
#include "src/runtime/data_server/ds.h"

/* one relayed request in flight */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    /* the daemon that asked us, and the room number it is waiting on */
    pmix_proc_t sender;
    int room_number;
    uint8_t command;
    /* what we tell it when the far end answers */
    pmix_status_t status;
    /* the directive array handed to PMIx - ours to free */
    pmix_info_t *info;
    size_t ninfo;
    char **keys;
    /* a lookup's results, copied out of the PMIx callback */
    pmix_pdata_t *pdata;
    size_t npdata;
} prte_ds_relay_t;

static void rlcon(prte_ds_relay_t *p)
{
    PMIX_PROC_CONSTRUCT(&p->sender);
    p->room_number = -1;
    p->command = 0;
    p->status = PMIX_SUCCESS;
    p->info = NULL;
    p->ninfo = 0;
    p->keys = NULL;
    p->pdata = NULL;
    p->npdata = 0;
}
static void rldes(prte_ds_relay_t *p)
{
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (NULL != p->keys) {
        PMIx_Argv_free(p->keys);
    }
    if (NULL != p->pdata) {
        PMIX_PDATA_FREE(p->pdata, p->npdata);
    }
}
static PMIX_CLASS_INSTANCE(prte_ds_relay_t, pmix_object_t, rlcon, rldes);

/* Send the answer the requesting daemon is parked on.
 *
 * The format is the one every handler in this directory produces and
 * pmix_server_keyval_client() unpacks: the room number, the command, the
 * status, and - for a lookup that found something - a byte object holding
 * the count and then a (proc, info) pair per item.
 */
static void answer(prte_ds_relay_t *cd)
{
    pmix_data_buffer_t *reply, pbkt;
    pmix_byte_object_t pbo;
    pmix_status_t rc;
    size_t n;
    int ret;

    PMIX_DATA_BUFFER_CREATE(reply);

    rc = PMIx_Data_pack(NULL, reply, &cd->room_number, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }
    rc = PMIx_Data_pack(NULL, reply, &cd->command, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }
    rc = PMIx_Data_pack(NULL, reply, &cd->status, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(reply);
        return;
    }

    if (PRTE_PMIX_LOOKUP_CMD == cd->command && 0 < cd->npdata) {
        PMIX_DATA_BUFFER_CONSTRUCT(&pbkt);
        rc = PMIx_Data_pack(NULL, &pbkt, &cd->npdata, 1, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_DESTRUCT(&pbkt);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }
        for (n = 0; n < cd->npdata; n++) {
            pmix_info_t item;

            rc = PMIx_Data_pack(NULL, &pbkt, &cd->pdata[n].proc, 1, PMIX_PROC);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_DESTRUCT(&pbkt);
                PMIX_DATA_BUFFER_RELEASE(reply);
                return;
            }
            /* the wire carries a pmix_info_t per item, not a pdata - the
             * owner was packed above and the key/value is what remains */
            PMIX_INFO_CONSTRUCT(&item);
            PMIX_LOAD_KEY(item.key, cd->pdata[n].key);
            PMIX_VALUE_XFER_DIRECT(rc, &item.value, &cd->pdata[n].value);
            if (PMIX_SUCCESS == rc) {
                rc = PMIx_Data_pack(NULL, &pbkt, &item, 1, PMIX_INFO);
            }
            PMIX_INFO_DESTRUCT(&item);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_DESTRUCT(&pbkt);
                PMIX_DATA_BUFFER_RELEASE(reply);
                return;
            }
        }
        rc = PMIx_Data_unload(&pbkt, &pbo);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_DESTRUCT(&pbkt);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }
        rc = PMIx_Data_pack(NULL, reply, &pbo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&pbo);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_BUFFER_RELEASE(reply);
            return;
        }
    }

    PRTE_RML_RELIABLE_SEND(ret, cd->sender.rank, reply, PRTE_RML_TAG_DATA_CLIENT);
    if (PRTE_SUCCESS != ret) {
        PRTE_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(reply);
    }
}

/* completion, on the PRRTE progress thread */
static void relay_complete(int sd, short args, void *cbdata)
{
    prte_ds_relay_t *cd = (prte_ds_relay_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    pmix_output_verbose(1, prte_data_store.output,
                        "%s data server relay: %s answered %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_NAME_PRINT(&prte_pmix_server_globals.server),
                        PMIx_Error_string(cd->status));

    answer(cd);
    PMIX_RELEASE(cd);
}

/* PMIx completion for publish/unpublish/purge - runs on the PMIx progress
 * thread, so it captures the status and shifts */
static void opcb(pmix_status_t status, void *cbdata)
{
    prte_ds_relay_t *cd = (prte_ds_relay_t *) cbdata;

    cd->status = status;
    PRTE_PMIX_THREADSHIFT(cd, prte_event_base, relay_complete);
}

/* PMIx completion for a lookup.  The pdata array belongs to PMIx and is
 * gone once this returns, so it is copied here rather than carried. */
static void lkcb(pmix_status_t status, pmix_pdata_t data[], size_t ndata,
                 void *cbdata)
{
    prte_ds_relay_t *cd = (prte_ds_relay_t *) cbdata;
    size_t n;

    cd->status = status;
    if (0 < ndata && NULL != data) {
        PMIX_PDATA_CREATE(cd->pdata, ndata);
        cd->npdata = ndata;
        for (n = 0; n < ndata; n++) {
            PMIX_PDATA_XFER(&cd->pdata[n], &data[n]);
        }
    }
    PRTE_PMIX_THREADSHIFT(cd, prte_event_base, relay_complete);
}

/* Is this one of the keys that say who made a request - the identity PMIx
 * stamped on it, a relay's claim about whom it acts for, or the
 * requester's type? PMIx stamps a type on a spawn only, so on a publish,
 * lookup or unpublish one is the sender's own word and does not travel */
static bool is_claim(const char *key)
{
    return (PMIx_Check_key(key, PMIX_REQUESTOR) || prte_pmix_server_is_identity_key(key) ||
            prte_pmix_server_is_requester_type_key(key));
}

/* see ds.h */
pmix_status_t prte_ds_relay_directives(const pmix_info_t *info, size_t ninfo,
                                       pmix_proc_t *requestor,
                                       pmix_info_t **out, size_t *nout)
{
    size_t n, m, nclaims = 0, npids = 0;
    uint32_t uid = UINT32_MAX, gid = UINT32_MAX;
    pid_t pid = 0;

    /* The requester's uid and gid are in the array we were handed - its
     * PMIx server stamped them, and any server relaying them since passed
     * them on.  They go across as they are: the far end's PMIx keeps them
     * if we run as root or as its own user, and stamps ours in their place
     * otherwise.  Ownership over there is decided by the publishing user,
     * so they must be the requester's.  The pid PMIx stamped with them - a
     * lookup's or an unpublish's; a publish carries none - goes with them,
     * as the scheduler's relay (prte_pmix_server_relay_copy) passes it. */
    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_USERID)) {
            uid = info[n].value.data.uint32;
        } else if (PMIx_Check_key(info[n].key, PMIX_GRPID)) {
            gid = info[n].value.data.uint32;
        } else if (PMIx_Check_key(info[n].key, PMIX_REQUESTOR_PID)) {
            /* the requester's pid, where its server stamped one - on a
             * lookup or unpublish, never on a publish */
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &pid, PMIX_PID)) {
                pid = 0;
            }
            npids++;
        }
        /* every key that says who asked is dropped below - the stamped
         * identity among them - so each is counted out of the copy */
        if (is_claim(info[n].key)) {
            nclaims++;
        }
    }

    /* The requester may be a relay itself - a tool acting for a process of
     * its own DVM, which is what a DVM pointed at us that we in turn point
     * elsewhere sends.  The process it names is honored under the same
     * rule a local store applies, and it is what we pass on.  Relaying the tool's own
     * identity in place of the claim attributed every item of that other
     * DVM to one tool: a NAMESPACE-range item became visible to all of its
     * jobs, and the first job-end purge took everything any of them had
     * published. */
    prte_ds_check_requestor(requestor, &uid, &gid, info, ninfo);
    /* A request naming nobody is one we make ourselves - a purge as a
     * lifetime ends - so over there it is ours */
    if (UINT32_MAX == uid) {
        uid = (uint32_t) prte_process_info.euid;
        gid = (uint32_t) prte_process_info.egid;
        npids = 0;
    }
    /* The pid goes on with the uid and gid it came with, as the scheduler's
     * relay passes it: one, and a real one. The far end's PMIx refuses a
     * relayed pid that is not, so anything else is left behind and the far
     * end goes without */
    if (1 != npids || 0 >= pid) {
        npids = 0;
    }

    /* ...and exactly one of each goes on, ours after the copy: two would
     * be refused over there, and which one counted would be a question of
     * array order, which is no way to decide an identity. */
    *nout = ninfo - nclaims + 3 + npids;
    PMIX_INFO_CREATE(*out, *nout);
    if (NULL == *out) {
        *nout = 0;
        return PMIX_ERR_NOMEM;
    }
    for (n = 0, m = 0; n < ninfo; n++) {
        if (is_claim(info[n].key)) {
            continue;
        }
        PMIX_INFO_XFER(&(*out)[m], (pmix_info_t *) &info[n]);
        m++;
    }
    /* whom we act for, which the far end's PMIx passes to its host as our
     * claim */
    PMIX_INFO_LOAD(&(*out)[m], PMIX_REQUESTOR, requestor, PMIX_PROC);
    PMIX_INFO_LOAD(&(*out)[m + 1], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&(*out)[m + 2], PMIX_GRPID, &gid, PMIX_UINT32);
    if (0 < npids) {
        PMIX_INFO_LOAD(&(*out)[m + 3], PMIX_REQUESTOR_PID, &pid, PMIX_PID);
    }
    return PMIX_SUCCESS;
}

/* unpack the trailing directive array, if the command carries one */
static pmix_status_t unpack_directives(pmix_data_buffer_t *buffer,
                                       pmix_info_t **info, size_t *ninfo)
{
    pmix_status_t rc;
    int32_t count;

    *info = NULL;
    *ninfo = 0;

    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, ninfo, &count, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        *ninfo = 0;
        return rc;
    }
    if (0 == *ninfo) {
        return PMIX_SUCCESS;
    }
    if (!prte_pmix_count_fits_type(buffer, *ninfo, PMIX_INFO)) {
        *ninfo = 0;
        return PMIX_ERR_BAD_PARAM;
    }
    PMIX_INFO_CREATE(*info, *ninfo);
    count = (int32_t) *ninfo;
    rc = PMIx_Data_unpack(NULL, buffer, *info, &count, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        PMIX_INFO_FREE(*info, *ninfo);
        *info = NULL;
        *ninfo = 0;
        return rc;
    }
    return PMIX_SUCCESS;
}

/* unpack a key array of the form the data-server commands use: a count
 * followed by that many strings */
static pmix_status_t unpack_keys(pmix_data_buffer_t *buffer, char ***keys)
{
    pmix_status_t rc;
    int32_t count;
    size_t n, nkeys;
    char *str;

    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &nkeys, &count, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    for (n = 0; n < nkeys; n++) {
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &str, &count, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Argv_free(*keys);
            *keys = NULL;
            return rc;
        }
        PMIx_Argv_append_nosize(keys, str);
        free(str);
    }
    return PMIX_SUCCESS;
}

pmix_status_t prte_ds_relay(pmix_proc_t *sender, int room_number,
                            uint8_t command, pmix_data_buffer_t *buffer)
{
    prte_ds_relay_t *cd;
    prte_job_t *jdata;
    pmix_proc_t requestor;
    pmix_info_t *info = NULL;
    size_t ninfo = 0;
    pmix_status_t rc;
    int32_t count;

    /* the requestor leads every one of these commands */
    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &requestor, &count, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    cd = PMIX_NEW(prte_ds_relay_t);
    PMIX_XFER_PROCID(&cd->sender, sender);
    cd->room_number = room_number;
    cd->command = command;

    switch (command) {
    case PRTE_PMIX_PUBLISH_CMD:
        rc = unpack_directives(buffer, &info, &ninfo);
        break;

    case PRTE_PMIX_LOOKUP_CMD:
    case PRTE_PMIX_UNPUBLISH_CMD:
        rc = unpack_keys(buffer, &cd->keys);
        if (PMIX_SUCCESS == rc) {
            rc = unpack_directives(buffer, &info, &ninfo);
        }
        break;

    case PRTE_PMIX_PURGE_PROC_CMD:
        /* no keys - a purge names only the process whose data is to go,
         * and the directives that came with it */
        rc = unpack_directives(buffer, &info, &ninfo);
        break;

    default:
        rc = PMIX_ERR_BAD_PARAM;
        break;
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }

    rc = prte_ds_relay_directives(info, ninfo, &requestor, &cd->info, &cd->ninfo);
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }

    /* Make sure we are attached.  Relaying is the master's job, and the
     * master may have no publishing client of its own - in which case
     * nothing else would ever have opened this connection, because the
     * attach used to happen only in execute(), on behalf of a LOCAL
     * client.  Every relayed request then failed PMIX_ERR_UNREACH. */
    rc = prte_pmix_server_init_pubsub();
    if (PRTE_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return prte_pmix_convert_rc(rc);
    }

    /* Point our client-side calls at the data server.  We may hold more
     * than one server connection - a scheduler is the other - and PMIx
     * sends a client operation to whichever one is currently primary, so
     * this is done per request and not once at startup. */
    rc = prte_pmix_set_primary_server(&prte_pmix_server_globals.server);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }

    pmix_output_verbose(1, prte_data_store.output,
                        "%s data server relay: cmd %u for %s to %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (unsigned) command,
                        PRTE_NAME_PRINT(&requestor),
                        PRTE_NAME_PRINT(&prte_pmix_server_globals.server));

    /* Mark the job as one the external server holds something for, so the
     * lifecycle purges know to tell it - and, far more often, know they need
     * not.  A job that never reached the far end has nothing there to
     * purge, and without the mark every process termination in the DVM
     * cost a round trip to another DVM.  A purge is not use; neither is a
     * claimed process of another DVM, which has no job object here and
     * whose purges arrive from its own master. */
    if (PRTE_PMIX_PURGE_PROC_CMD != command) {
        jdata = prte_get_job_data_object(requestor.nspace);
        if (NULL != jdata) {
            PRTE_FLAG_SET(jdata, PRTE_JOB_FLAG_EXTERNAL_DATA);
        }
    }

    switch (command) {
    case PRTE_PMIX_PUBLISH_CMD:
        rc = PMIx_Publish_nb(cd->info, cd->ninfo, opcb, cd);
        break;

    case PRTE_PMIX_LOOKUP_CMD:
        rc = PMIx_Lookup_nb(cd->keys, cd->info, cd->ninfo, lkcb, cd);
        break;

    case PRTE_PMIX_UNPUBLISH_CMD:
        rc = PMIx_Unpublish_nb(cd->keys, cd->info, cd->ninfo, opcb, cd);
        break;

    case PRTE_PMIX_PURGE_PROC_CMD:
        /* a purge is an unpublish of everything the process owns, which
         * PMIx spells as an unpublish naming no keys */
        rc = PMIx_Unpublish_nb(NULL, cd->info, cd->ninfo, opcb, cd);
        break;

    default:
        rc = PMIX_ERR_BAD_PARAM;
        break;
    }

    if (PMIX_SUCCESS != rc) {
        /* the callback will not fire, so answer from here - the requester
         * is parked on this room number and nothing else will release it */
        PMIX_ERROR_LOG(rc);
        cd->status = rc;
        answer(cd);
        PMIX_RELEASE(cd);
    }

    /* either the callback will answer, or we already have - our caller
     * must not answer it again */
    return PMIX_SUCCESS;
}
