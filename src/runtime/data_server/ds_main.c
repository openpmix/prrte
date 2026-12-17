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
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2012-2016 Los Alamos National Security, LLC.
 *                         All rights reserved
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017-2018 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2025      Triad National Security, LLC. All rights
 *                         reserved.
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

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "src/class/pmix_pointer_array.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"
#include "src/util/prte_show_help.h"

#include "src/runtime/data_server/prte_data_server.h"
#include "src/runtime/data_server/ds.h"


// globals
prte_data_store_t prte_data_store = {
    .store = PMIX_POINTER_ARRAY_STATIC_INIT,
    .pending = PMIX_LIST_STATIC_INIT(prte_data_store.pending),
    .output = -1,
    .verbosity = 0
};


/* locals */
static bool initialized = false;

int prte_data_server_init(void)
{
    pmix_status_t rc;

    if (initialized) {
        return PRTE_SUCCESS;
    }
    initialized = true;

    /* register a verbosity */
    prte_data_store.verbosity = -1;
    (void) pmix_mca_base_var_register("prte", "prte", "data", "server_verbose",
                                      "Debug verbosity for PRTE data server",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &prte_data_store.verbosity);
    if (0 <= prte_data_store.verbosity) {
        prte_data_store.output = pmix_output_open(NULL);
        pmix_output_set_verbosity(prte_data_store.output, prte_data_store.verbosity);
    }

    /* How long a published item that names no lifetime is kept.
     *
     * PMIX_PERSIST_INDEF is "retain until specifically deleted" and only
     * its publisher may delete it, so in a DVM that outlives the publisher
     * it is a permanent allocation made by a process that no longer exists.
     * A PMIX_PERSIST_FIRST_READ item nobody reads is the same shape: its
     * criterion is a read that never comes.  Five minutes is chosen for the
     * case the timeout exists to bound - a job publishes a name for its
     * successor and the successor is never run - so it is a rendezvous
     * window rather than a storage lifetime, and a site whose handovers
     * take longer should raise it. */
    prte_data_store.timeout = 300;
    (void) pmix_mca_base_var_register("prte", "prte", "data", "server_timeout",
                                      "Seconds of idleness after which published data that names no "
                                      "lifetime (PMIX_PERSIST_INDEF, or a PMIX_PERSIST_FIRST_READ "
                                      "item nobody read) is removed from the datastore; 0 disables",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &prte_data_store.timeout);
    prte_data_store.sweep_active = false;

    /* The most one PUBLISHING USER may hold in this store.
     *
     * Per uid, and eviction never crosses a uid boundary, because a blanket
     * "replace the oldest" is an abuse primitive in its own right: junk
     * published in bulk would be a way to push somebody else's rendezvous
     * name out of the store.  What a user floods, a user loses. */
    prte_data_store.max_size = 16777216;
    (void) pmix_mca_base_var_register("prte", "prte", "data", "server_max_size",
                                      "Maximum bytes of published data one datastore will hold for "
                                      "any one uid; reaching it evicts that uid's least recently "
                                      "used items.  0 disables the cap",
                                      PMIX_MCA_BASE_VAR_TYPE_SIZE_T,
                                      &prte_data_store.max_size);
    PMIX_CONSTRUCT(&prte_data_store.usage, pmix_list_t);

    PMIX_CONSTRUCT(&prte_data_store.store, pmix_pointer_array_t);
    if (PMIX_SUCCESS != (rc = pmix_pointer_array_init(&prte_data_store.store, 1, INT_MAX, 1))) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    PMIX_CONSTRUCT(&prte_data_store.pending, pmix_list_t);

    /* The most lookups one requesting PROCESS may have parked here.
     *
     * A PMIX_WAIT lookup waits until a publish answers it, its own
     * PMIX_TIMEOUT runs out, or its process ends - and a process using
     * PMIx_Lookup_nb may have any number of them, each holding its keys
     * here and a request on its daemon, and each walked by every publish.
     * Per process rather than per user: the ordinary case is one waiting
     * lookup per process, and every rank of a large job may be waiting on
     * the same name at once, which a per-user cap would refuse. */
    prte_data_store.max_waiting = 64;
    (void) pmix_mca_base_var_register("prte", "prte", "data", "server_max_waiting",
                                      "Maximum number of lookups waiting for data (PMIX_WAIT) "
                                      "that one process may have in a datastore at a time; one "
                                      "beyond it is refused with PMIX_ERR_OUT_OF_RESOURCE.  0 "
                                      "disables the cap",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &prte_data_store.max_waiting);
    PMIX_CONSTRUCT(&prte_data_store.waiting, pmix_hash_table_t);
    pmix_hash_table_init(&prte_data_store.waiting, 128);

    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DATA_SERVER,
                  PRTE_RML_PERSISTENT, prte_data_server, NULL);
    /* requests that are about our own store, whatever else is configured */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_DATA_SERVER_LOCAL,
                  PRTE_RML_PERSISTENT, prte_data_server, NULL);

    return PRTE_SUCCESS;
}

void prte_data_server_finalize(void)
{
    int32_t i;
    prte_data_object_t *data;

    if (!initialized) {
        return;
    }
    initialized = false;

    /* the sweep holds no reference to anything, but leaving it armed
     * leaves libevent holding a pointer into a store we are tearing down */
    if (prte_data_store.sweep_active) {
        prte_event_evtimer_del(&prte_data_store.sweep_ev);
        prte_data_store.sweep_active = false;
    }

    for (i = 0; i < prte_data_store.store.size; i++) {
        data = (prte_data_object_t *) pmix_pointer_array_get_item(&prte_data_store.store, i);
        if (NULL != data) {
            PMIX_RELEASE(data);
        }
    }
    PMIX_DESTRUCT(&prte_data_store.store);
    PMIX_LIST_DESTRUCT(&prte_data_store.pending);
    PMIX_LIST_DESTRUCT(&prte_data_store.usage);
    {
        void *key, *value, *in_node, *out_node;
        size_t keysize;
        pmix_status_t rc;

        rc = pmix_hash_table_get_first_key_ptr(&prte_data_store.waiting, &key, &keysize,
                                               &value, &in_node);
        while (PMIX_SUCCESS == rc) {
            free(value);
            rc = pmix_hash_table_get_next_key_ptr(&prte_data_store.waiting, &key, &keysize,
                                                  &value, in_node, &out_node);
            in_node = out_node;
        }
        PMIX_DESTRUCT(&prte_data_store.waiting);
    }
}

/* one process's parked lookups */
typedef struct {
    int count;
    /* the refusal is reported once while the process has lookups parked */
    bool warned;
} prte_ds_waiting_t;

static size_t waiting_key(const pmix_proc_t *proc, char *key, size_t size)
{
    int len = snprintf(key, size, "%s:%u", proc->nspace, (unsigned) proc->rank);

    return (0 > len) ? 0 : ((size_t) len < size ? (size_t) len : size - 1);
}

bool prte_ds_park(prte_data_req_t *req)
{
    char key[PMIX_MAX_NSLEN + 16];
    size_t klen = waiting_key(&req->counted, key, sizeof(key));
    prte_ds_waiting_t *w = NULL;

    if (PMIX_SUCCESS != pmix_hash_table_get_value_ptr(&prte_data_store.waiting, key, klen,
                                                      (void **) &w)) {
        w = NULL;
    }
    if (NULL != w && 0 < prte_data_store.max_waiting &&
        prte_data_store.max_waiting <= w->count) {
        if (!w->warned) {
            w->warned = true;
            prte_show_help_proc(&req->requestor, "help-prte-data-server.txt",
                                "datastore:max-waiting", true,
                                prte_process_info.nodename, PMIX_NAME_PRINT(&req->counted),
                                prte_data_store.max_waiting);
        }
        return false;
    }
    if (NULL == w) {
        w = (prte_ds_waiting_t *) calloc(1, sizeof(*w));
        if (NULL == w ||
            PMIX_SUCCESS != pmix_hash_table_set_value_ptr(&prte_data_store.waiting, key, klen, w)) {
            free(w);
            return false;
        }
    }
    w->count++;
    pmix_list_append(&prte_data_store.pending, &req->super);
    return true;
}

void prte_ds_unpark(prte_data_req_t *req)
{
    char key[PMIX_MAX_NSLEN + 16];
    size_t klen = waiting_key(&req->counted, key, sizeof(key));
    prte_ds_waiting_t *w = NULL;

    pmix_list_remove_item(&prte_data_store.pending, &req->super);
    if (PMIX_SUCCESS != pmix_hash_table_get_value_ptr(&prte_data_store.waiting, key, klen,
                                                      (void **) &w) ||
        NULL == w) {
        return;
    }
    if (0 < --w->count) {
        return;
    }
    pmix_hash_table_remove_value_ptr(&prte_data_store.waiting, key, klen);
    free(w);
}

void prte_data_server(int status, pmix_proc_t *sender,
                      pmix_data_buffer_t *buffer,
                      prte_rml_tag_t tag, void *cbdata)
{
    uint8_t command;
    int32_t count;
    pmix_data_buffer_t *answer;
    pmix_status_t rc;
    int room_number;
    PRTE_HIDE_UNUSED_PARAMS(status, cbdata);

    pmix_output_verbose(1, prte_data_store.output,
                        "%s data server got message from %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_NAME_PRINT(sender));

    /* unpack the room number of the caller's request */
    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &room_number, &count, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    /* unpack the command */
    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &command, &count, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    PMIX_DATA_BUFFER_CREATE(answer);
    /* pack the room number as this must lead any response */
    rc = PMIx_Data_pack(NULL, answer, &room_number, 1, PMIX_INT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(answer);
        return;
    }
    /* and the command */
    rc = PMIx_Data_pack(NULL, answer, &command, 1, PMIX_UINT8);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(answer);
        return;
    }

    /* When an external data server is configured, this DVM stores nothing
     * that is not local to it: the request is reissued to that server over
     * our PMIx tool connection, and the relay answers this sender when it
     * replies.  Only the master holds that connection, which is why every
     * daemon addressed its request here (pmix_server_pub.c, execute).
     *
     * "Not local to it" is the whole of the exception, and the tag is what
     * carries it.  A PMIX_RANGE_LOCAL item never leaves the daemon that
     * relayed it - execute() routes it to PRTE_PROC_MY_NAME - so sending it
     * on to another DVM would store it where its own publisher could never
     * look it up, and would answer a local-range lookup out of a store that
     * cannot hold local-range data.  By the time we get here the range is
     * buried in a payload whose shape depends on the command, so the sender
     * says which store it means by choosing the tag.
     *
     * A relay that could NOT take the request on has to be reported like any
     * other failure.  This used to log the error and return, answering
     * nobody - so the daemon that asked stayed parked on its room number and
     * the process behind it hung for good.  An unreachable data server is
     * something a caller can be told about; a hang is not. */
    if (NULL != prte_data_server_uri && PRTE_RML_TAG_DATA_SERVER_LOCAL != tag) {
        rc = prte_ds_relay(sender, room_number, command, buffer);
        if (PMIX_SUCCESS == rc) {
            /* the relay owns the request now and answers from a reply of
             * its own, so ours is surplus */
            PMIX_DATA_BUFFER_RELEASE(answer);
            return;
        }
        goto report;
    }

    /* From here on the handlers own "answer": each of them either sends it
     * or releases it and returns PMIX_SUCCESS. Anything else comes back to
     * us still holding the buffer, and we turn it into an error reply. */
    switch (command) {
        case PRTE_PMIX_PUBLISH_CMD:
            rc = prte_ds_publish(sender, buffer, answer);
            break;

        case PRTE_PMIX_LOOKUP_CMD:
            pmix_output_verbose(1, prte_data_store.output,
                                "%s data server: lookup data from %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                PRTE_NAME_PRINT(sender));
            rc = prte_ds_lookup(sender, room_number,
                                buffer, answer);
            break;

        case PRTE_PMIX_UNPUBLISH_CMD:
            rc = prte_ds_unpublish(sender, buffer, answer);
            break;

        case PRTE_PMIX_PURGE_PROC_CMD:
            prte_ds_purge(sender, buffer, answer);
            return;

        default:
            /* rc goes back to a PMIx client, so it is a PMIx status */
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            rc = PMIX_ERR_BAD_PARAM;
            break;
    }

report:
    if (PMIX_SUCCESS != rc) {
        pmix_status_t ret;

        /* rc is a pmix_status_t here, so it takes the PMIx formatter -
         * PRTE_ERROR_NAME knows only PRRTE's codes and rendered every
         * status this reports as "Unknown error" */
        pmix_output_verbose(1, prte_data_store.output,
                            "%s data server: sending error %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PMIx_Error_string(rc));
        /* pack the error code. Keep the pack status in its own variable:
         * overwriting rc with it lost the very code we were reporting, and
         * a failed pack then went out as a "successful" empty answer. */
        ret = PMIx_Data_pack(NULL, answer, &rc, 1, PMIX_STATUS);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_DATA_BUFFER_RELEASE(answer);
            return;
        }
        PRTE_RML_RELIABLE_SEND(ret, sender->rank, answer, PRTE_RML_TAG_DATA_CLIENT);
        if (PRTE_SUCCESS != ret) {
            PRTE_ERROR_LOG(ret);
            PMIX_DATA_BUFFER_RELEASE(answer);
        }
    }

}

void prte_ds_check_requestor(pmix_proc_t *owner, uint32_t *uid, uint32_t *gid,
                             const pmix_info_t info[], size_t ninfo)
{
    prte_job_t *jdata;
    const pmix_info_t *proc = NULL, *ruid = NULL, *rgid = NULL;
    uint32_t relay, claimed;
    size_t n;

    /* The whole claim is read in one pass, and applied after the caller's
     * own scan, because the two overlap: PMIx appends the RELAY's
     * PMIX_USERID and PMIX_GRPID to every request it hands us, so a claimed
     * uid honored mid-scan would be overwritten by the relay's own a few
     * entries later.  Which of the two won would be a question about array
     * order, which is no way to decide an identity.
     *
     * A relay says whom it acts for in PMIX_ORIGIN_USERID/_GRPID, which
     * PMIx passes us untouched beside the relay's own identity. */
    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_REQUESTOR)) {
            proc = &info[n];
        } else if (PMIx_Check_key(info[n].key, PMIX_ORIGIN_USERID)) {
            ruid = &info[n];
        } else if (PMIx_Check_key(info[n].key, PMIX_ORIGIN_GRPID)) {
            rgid = &info[n];
        }
    }
    if (NULL == proc && NULL == ruid && NULL == rgid) {
        return;
    }

    /* Acting for another process is what a RELAY does, and only a tool
     * relays: a daemon of another DVM attaches to us as a tool and
     * reissues the operation its own client asked for.  Anything else
     * claiming it is a process trying to publish - or unpublish - under
     * somebody else's name, so the claim is simply dropped and the
     * operation proceeds under the caller's own identity.
     *
     * That covers the uid and gid as well, and has to: removal is decided
     * by the publishing user, so a process able to assert a uid could
     * remove anything that user published. */
    jdata = prte_get_job_data_object(owner->nspace);
    if (NULL == jdata || !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        pmix_output_verbose(1, prte_data_store.output,
                            "%s data server: %s is not a tool - ignoring its "
                            "claim to act for another process",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PRTE_NAME_PRINT(owner));
        return;
    }
    /* Nor is being a tool enough to speak for another user: any user can
     * connect one.  The tool's own uid - which PMIx established, and the
     * caller has in *uid - has to be one that may relay for the user it
     * names (prte_pmix_server_relay_permitted).  Naming no user names the
     * tool's own, which claims nothing it does not have.  A process it
     * names of a job we hold is held to the same rule against that job's
     * owner, so a tool cannot pass a request off as one from another
     * user's job. */
    relay = (NULL == uid) ? UINT32_MAX : *uid;
    claimed = relay;
    if (UINT32_MAX == relay ||
        (NULL != ruid &&
         PMIX_SUCCESS != PMIx_Value_get_number(&ruid->value, &claimed, PMIX_UINT32)) ||
        !prte_pmix_server_relay_permitted((uid_t) relay, (uid_t) claimed)) {
        pmix_output_verbose(1, prte_data_store.output,
                            "%s data server: %s may not act for another user - "
                            "ignoring its claim",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PRTE_NAME_PRINT(owner));
        return;
    }
    if (NULL != proc && PMIX_PROC == proc->value.type && NULL != proc->value.data.proc) {
        jdata = prte_get_job_data_object(proc->value.data.proc->nspace);
        if (NULL != jdata &&
            !prte_pmix_server_relay_permitted((uid_t) relay,
                                              prte_pmix_server_job_owner(jdata))) {
            pmix_output_verbose(1, prte_data_store.output,
                                "%s data server: %s may not act for %s - "
                                "ignoring its claim",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                PRTE_NAME_PRINT(owner),
                                PMIX_NAME_PRINT(proc->value.data.proc));
            return;
        }
    }

    if (NULL != proc && PMIX_PROC == proc->value.type && NULL != proc->value.data.proc) {
        pmix_output_verbose(1, prte_data_store.output,
                            "%s data server: %s is acting for %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PRTE_NAME_PRINT(owner),
                            PMIX_NAME_PRINT(proc->value.data.proc));
        PMIX_XFER_PROCID(owner, proc->value.data.proc);
    }
    if (NULL != uid) {
        *uid = claimed;
    }
    /* the group it names is believed only from a relay that may name any:
     * a user naming itself names its own uid, which is no claim, but could
     * name any group - and an item published for a group is read on the
     * group alone (prte_data_server_check_access) */
    if (NULL != gid && NULL != rgid && PMIX_UINT32 == rgid->value.type &&
        prte_pmix_server_privileged((uid_t) relay)) {
        *gid = rgid->value.data.uint32;
    }
}

bool prte_data_server_owns(uint32_t uid, uint32_t gid, prte_data_object_t *data)
{
    /* An identity we do not have is not an identity that matches.  PMIx
     * hands us the uid of every publish, lookup and unpublish, so this is
     * a case that should not arise - and if it does, two unknowns comparing
     * equal would let anybody remove anybody's data. */
    if (UINT32_MAX == uid || UINT32_MAX == data->uid) {
        return false;
    }
    if (uid != data->uid) {
        return false;
    }
    /* The gid is the weaker half: it took an openpmix change to be handed
     * over at all, and where it is missing both sides read UINT32_MAX.
     * Degrade to uid alone there rather than locking the owner out - the
     * same degradation the read rule makes. */
    if (UINT32_MAX == gid || UINT32_MAX == data->gid) {
        return true;
    }
    return (gid == data->gid);
}

pmix_status_t prte_ds_get_named_uint8(const pmix_value_t *val,
                                      pmix_data_type_t type, uint8_t *dest)
{
    if (type == val->type) {
        /* both of the types this serves are a uint8 in the union */
        *dest = val->data.uint8;
        return PMIX_SUCCESS;
    }
    /* a plain integer, converted with its value checked against the width.
     * The destination is named as a plain PMIX_UINT8 rather than as the
     * named type, which not every PMIx this can run against converts to. */
    return PMIx_Value_get_number(val, dest, PMIX_UINT8);
}

/* Is a stored item on the SAME DATA RANGE as a publication?
 *
 * The Standard permits duplicate keys on different ranges and requires
 * PMIX_ERR_DUPLICATE_KEY for a duplicate on the same one.  A range is a
 * SET OF PROCESSES, and the pmix_data_range_t is only that set's name as
 * seen from the publisher: PMIX_RANGE_NAMESPACE published by two processes
 * of different namespaces names two disjoint sets, not one, and refusing
 * the second of those would refuse a publish the Standard permits.
 *
 * So "same data range" is the range word matching AND the stored item
 * falling within the publisher's view of that range (the publisher's
 * range check).  For NAMESPACE, LOCAL and PROC_LOCAL that is exactly set
 * equality; for SESSION, GLOBAL and RM it is trivially true, which is what
 * makes those the cases that do collide.
 *
 * Between two USERS the access check separates identically-keyed items as
 * well: neither can see the other's, so neither can shadow it.  But it is
 * the wrong test for the publisher's OWN items.  A publisher may leave
 * itself off its own accessor list, and asking whether it could read such
 * an item answered "no" - so its second publish of the key was stored as
 * a second item beside the first, the readers it named got whichever sat
 * in the lower slot, and PRTE_PUBLISH_REPLACE could not take the first
 * one back.  An item the publisher owns is on its range whether or not it
 * may read it.
 *
 * The req is the PUBLISHER cast as a requestor - the publisher's range is
 * carried in it too, but only so a CUSTOM publication is asked the right
 * question; the range word is compared before either check runs. */
bool prte_data_server_same_range(prte_data_req_t *rq, prte_data_object_t *data,
                                 pmix_data_range_t range)
{
    if (range != data->range) {
        return false;
    }
    if (!prte_data_server_owns(rq->uid, rq->gid, data) &&
        PMIX_SUCCESS != prte_data_server_check_access(rq, data)) {
        return false;
    }
    return (PMIX_SUCCESS == prte_data_server_check_range(rq, data));
}

/* One range rule, applied in both directions.
 *
 * The PMIx retrieval rules for published data impose the range test
 * twice: the publisher's range says who may see the item, and the
 * requester's range says whose items it is willing to see.  Both ask the
 * same question - does "subject" fall within "range" as seen from
 * "anchor" - so both are answered here, with the caller deciding which
 * process plays which role.
 *
 * This is an ACCESS rule: it says who may read an item.  It is therefore
 * the wrong test for who may REMOVE one, which is a question of
 * ownership - see ds_unpublish.c.
 *
 * Every comparison is the STRICT form.  PMIX_CHECK_NSPACE and
 * PMIX_CHECK_PROCID call an empty namespace a wildcard that matches
 * anything, which is the opposite of what a range means: a process whose
 * namespace we do not know is in nobody's namespace. */
static pmix_status_t range_admits(pmix_data_range_t range,
                                  const pmix_proc_t *anchor,
                                  const pmix_proc_t *anchor_proxy,
                                  const pmix_proc_t *subject,
                                  const pmix_proc_t *subject_proxy)
{
    bool match;

    switch (range) {
    case PMIX_RANGE_UNDEF:
    case PMIX_RANGE_SESSION:
    case PMIX_RANGE_GLOBAL:
        // open to everyone
        match = true;
        break;

    case PMIX_RANGE_NAMESPACE:
        match = PMIX_CHECK_NSPACE_STRICT(anchor->nspace, subject->nspace);
        break;

    case PMIX_RANGE_LOCAL:
        // the two must sit behind the same daemon
        match = PMIX_CHECK_PROCID_STRICT(anchor_proxy, subject_proxy);
        break;

    case PMIX_RANGE_PROC_LOCAL:
        match = PMIX_CHECK_PROCID_STRICT(anchor, subject);
        break;

    case PMIX_RANGE_RM:
        /* the subject must be the host environment - which means its
         * nspace must match that of the host's server, which is my own */
        match = PMIX_CHECK_NSPACE_STRICT(subject->nspace, PRTE_PROC_MY_NAME->nspace);
        break;

    case PMIX_RANGE_CUSTOM:
        /* a CUSTOM range is the publisher's accessor list, and only a
         * publisher has one - see prte_data_server_check_range(), which
         * answers this case before we are reached.  In the other
         * direction, where the anchor is a requestor asking us to search,
         * there is no list to consult and nothing it could mean */
        match = false;
        break;

    default:
        match = false;
        break;
    }

    pmix_output_verbose(10, prte_data_store.output,
                        "%s\tRANGE %s ANCHOR %s SUBJECT %s: %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PMIx_Data_range_string(range),
                        PMIX_NAME_PRINT(anchor),
                        PMIX_NAME_PRINT(subject),
                        match ? "ADMIT" : "DENY");

    return match ? PMIX_SUCCESS : PMIX_ERROR;
}

/* the publisher's range: may this requestor see this item? */
pmix_status_t prte_data_server_check_range(prte_data_req_t *req,
                                           prte_data_object_t *data)
{
    if (PMIX_RANGE_CUSTOM == data->range) {
        /* for CUSTOM the accessor list IS the range - "available only to
         * processes as specified in the pmix_info_t associated with this
         * call".  So admit whoever the list admits, which
         * prte_data_server_check_access() decides, and refuse everyone
         * when the publisher named nobody: there is no other reading of a
         * custom range with no custom in it. */
        if (0 == data->nauids && 0 == data->nagids) {
            return PMIX_ERROR;
        }
        return PMIX_SUCCESS;
    }
    return range_admits(data->range, &data->owner, &data->proxy,
                        &req->requestor, &req->proxy);
}

/* the publisher's access permissions: may this requestor's uid and gid see
 * this item?  See the header for the rule; note that a list the publisher
 * gave is a REQUIREMENT, so a publisher whose own uid is not on its own
 * PMIX_ACCESS_USERIDS list cannot look its own data up either.  Removing it
 * is a separate question, answered by ownership - see ds_unpublish.c. */
pmix_status_t prte_data_server_check_access(prte_data_req_t *req,
                                            prte_data_object_t *data)
{
    size_t n;
    bool found;

    if (0 == data->nauids && 0 == data->nagids) {
        /* no accessors named: the data belongs to whoever published it */
        if (req->uid == data->uid && req->gid == data->gid) {
            return PMIX_SUCCESS;
        }
        pmix_output_verbose(10, prte_data_store.output,
                            "%s\tACCESS DENY owner %u/%u requestor %u/%u",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            (unsigned) data->uid, (unsigned) data->gid,
                            (unsigned) req->uid, (unsigned) req->gid);
        return PMIX_ERR_NO_PERMISSIONS;
    }

    if (0 < data->nauids) {
        found = false;
        for (n = 0; n < data->nauids; n++) {
            if (data->auids[n] == req->uid) {
                found = true;
                break;
            }
        }
        if (!found) {
            pmix_output_verbose(10, prte_data_store.output,
                                "%s\tACCESS DENY uid %u not permitted",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                (unsigned) req->uid);
            return PMIX_ERR_NO_PERMISSIONS;
        }
    }

    if (0 < data->nagids) {
        found = false;
        for (n = 0; n < data->nagids; n++) {
            if (data->agids[n] == req->gid) {
                found = true;
                break;
            }
        }
        if (!found) {
            pmix_output_verbose(10, prte_data_store.output,
                                "%s\tACCESS DENY gid %u not permitted",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                (unsigned) req->gid);
            return PMIX_ERR_NO_PERMISSIONS;
        }
    }

    return PMIX_SUCCESS;
}

/* the requester's range: is this publisher one it asked to search? */
pmix_status_t prte_data_server_check_search_range(prte_data_req_t *req,
                                                  prte_data_object_t *data)
{
    return range_admits(req->range, &req->requestor, &req->proxy,
                        &data->owner, &data->proxy);
}

/* ------------------------------------------------------------------ *
 * Per-uid accounting, and the cap it exists to enforce.
 * ------------------------------------------------------------------ */

static prte_ds_usage_t *usage_for(uint32_t uid, bool create)
{
    prte_ds_usage_t *u;

    PMIX_LIST_FOREACH(u, &prte_data_store.usage, prte_ds_usage_t) {
        if (u->uid == uid) {
            return u;
        }
    }
    if (!create) {
        return NULL;
    }
    u = PMIX_NEW(prte_ds_usage_t);
    u->uid = uid;
    pmix_list_append(&prte_data_store.usage, &u->super);
    return u;
}

/* What one value costs us.
 *
 * An accounting figure rather than a malloc total: what matters is that it
 * is monotone in what the publisher stored, so that a publisher cannot
 * evade the cap by choosing a type.  Strings and byte objects - what nearly
 * every publisher stores - are measured directly.  Anything else is
 * measured by what it packs to, which is the one measure that follows a
 * pointer into whatever the type holds.
 *
 * Every other type used to be charged the size of the union, and a
 * PMIX_DATA_ARRAY is a pointer in that union: a publisher could store an
 * array of any length for the price of an integer, and the cap bounded
 * nothing for anybody who noticed. */
static size_t value_size(const pmix_value_t *val)
{
    pmix_data_buffer_t buf;
    size_t size = sizeof(pmix_value_t);

    switch (val->type) {
    case PMIX_STRING:
        return (NULL == val->data.string) ? 0 : strlen(val->data.string) + 1;
    case PMIX_BYTE_OBJECT:
    case PMIX_COMPRESSED_STRING:
    case PMIX_COMPRESSED_BYTE_OBJECT:
        return val->data.bo.size;
    default:
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        /* a value that cannot be packed arrived packed, so this does not
         * fail in practice - and if it did, the union is the floor */
        if (PMIX_SUCCESS == PMIx_Data_pack(NULL, &buf, (pmix_value_t *) val, 1, PMIX_VALUE) &&
            buf.bytes_used > size) {
            size = buf.bytes_used;
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
        return size;
    }
}

static size_t item_size(prte_data_object_t *data)
{
    prte_info_item_t *ds;
    /* the object itself, its accessor lists, and the fixed cost of the slot
     * it occupies - a publisher of many tiny keys costs us more than the
     * bytes in them */
    size_t total = sizeof(prte_data_object_t);

    total += (data->nauids + data->nagids) * sizeof(uint32_t);
    PMIX_LIST_FOREACH(ds, &data->info, prte_info_item_t) {
        total += strlen(ds->info.key) + 1 + value_size(&ds->info.value);
    }
    return total;
}

void prte_ds_charge(prte_data_object_t *data)
{
    prte_ds_usage_t *u = usage_for(data->uid, true);

    /* replace what it was charged before, which is zero for an item being
     * stored for the first time and the old size for one that has shrunk */
    u->bytes -= data->nbytes;
    data->nbytes = item_size(data);
    u->bytes += data->nbytes;
}

void prte_ds_drop(prte_data_object_t *data)
{
    prte_ds_usage_t *u = usage_for(data->uid, false);

    if (NULL != u) {
        u->bytes -= data->nbytes;
        if (0 == u->bytes) {
            /* this uid is holding nothing; it will get a fresh record, and
             * a fresh warning, if it ever publishes again */
            pmix_list_remove_item(&prte_data_store.usage, &u->super);
            PMIX_RELEASE(u);
        }
    }
    if (0 <= data->index) {
        pmix_pointer_array_set_item(&prte_data_store.store, data->index, NULL);
    }
    PMIX_RELEASE(data);
}

/* The publishing uid's own least-recently-used item, by the same clock the
 * retention timeout reads.  A per-uid list in that order would make this
 * O(1), and is deliberately not built: the store is a pointer array whose
 * objects are reached by index on several paths, so a second membership
 * would be another thing every removal path has to keep in step.  This scan
 * runs only when a uid is at its cap. */
static prte_data_object_t *oldest_of(uint32_t uid)
{
    prte_data_object_t *data, *found = NULL;
    int k;

    for (k = 0; k < prte_data_store.store.size; k++) {
        data = (prte_data_object_t *) pmix_pointer_array_get_item(&prte_data_store.store, k);
        if (NULL == data || data->uid != uid) {
            continue;
        }
        if (NULL == found || data->last_access < found->last_access) {
            found = data;
        }
    }
    return found;
}

bool prte_ds_make_room(prte_data_object_t *data)
{
    prte_ds_usage_t *u;
    prte_data_object_t *victim;
    size_t need = item_size(data);

    if (0 == prte_data_store.max_size) {
        return true;
    }
    /* A publish larger than the whole cap cannot be made to fit, and
     * evicting on its behalf would cost this user everything it holds and
     * still fail.  Refuse it before touching anything. */
    if (need > prte_data_store.max_size) {
        return false;
    }
    for (;;) {
        /* Found again on every pass.  prte_ds_drop() releases a uid's record
         * with its last byte, so the record from the previous pass may be
         * gone - and evicting the one item a user holds to make room for a
         * second is the ordinary way to get there.  Holding the pointer
         * across the drop read the loop condition, and wrote the warning
         * flag, through freed memory.  No record means nothing held, and
         * need is already known to fit in that. */
        u = usage_for(data->uid, false);
        if (NULL == u || (u->bytes + need) <= prte_data_store.max_size) {
            break;
        }
        victim = oldest_of(data->uid);
        if (NULL == victim) {
            /* nothing of this uid's left to take: the accounting and the
             * store disagree, which is a bug rather than a full store */
            PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
            return false;
        }
        if (!u->warned) {
            u->warned = true;
            prte_show_help_proc(&data->owner, "help-prte-data-server.txt", "datastore:evicting",
                                true, PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (unsigned long) data->uid,
                                (unsigned long) prte_data_store.max_size);
        }
        pmix_output_verbose(1, prte_data_store.output,
                            "%s data server: evicting %s data from %s to stay within %lu bytes",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            PMIx_Persistence_string(victim->persistence),
                            PMIX_NAME_PRINT(&victim->owner),
                            (unsigned long) prte_data_store.max_size);
        prte_ds_drop(victim);
    }
    return true;
}

// CLASS INSTANCE
static void construct(prte_data_object_t *ptr)
{
    ptr->index = -1;
    /* proxy has to be initialized here as well as owner: it is what the
     * PMIX_RANGE_LOCAL check compares against, and PMIX_NEW does not zero
     * the allocation, so an object whose publisher never filled it in was
     * matching requestors against uninitialized memory */
    PMIX_PROC_CONSTRUCT(&ptr->proxy);
    PMIX_PROC_CONSTRUCT(&ptr->owner);
    ptr->uid = UINT32_MAX;
    ptr->gid = UINT32_MAX;
    ptr->auids = NULL;
    ptr->nauids = 0;
    ptr->agids = NULL;
    ptr->nagids = 0;
    ptr->range = PMIX_RANGE_SESSION;
    /* The Standard's default is PMIX_PERSIST_APP, and PMIx adds no default
     * of its own before handing a publish to the host, so the value here is
     * the one that governs.  PRRTE deliberately says NSPACE instead.
     *
     * PMIX_PERSIST_APP means the publishing process's APPLICATION - one app
     * context - and an MPMD job's applications do not have to end together.
     * Applying the Standard's default literally would therefore shorten the
     * retention every unmarked publish has been getting, as a side effect
     * of reading APP correctly.  NSPACE is that same lifetime, now said out
     * loud.  A publisher that wants app lifetime asks for APP and gets it. */
    ptr->persistence = PMIX_PERSIST_NSPACE;
    ptr->app_idx = UINT32_MAX;
    ptr->session_id = UINT32_MAX;
    ptr->last_access = time(NULL);
    ptr->nbytes = 0;
    PMIX_CONSTRUCT(&ptr->info, pmix_list_t);
}

static void destruct(prte_data_object_t *ptr)
{
    if (NULL != ptr->auids) {
        free(ptr->auids);
    }
    if (NULL != ptr->agids) {
        free(ptr->agids);
    }
    PMIX_LIST_DESTRUCT(&ptr->info);
}

PMIX_CLASS_INSTANCE(prte_data_object_t,
                    pmix_object_t,
                    construct, destruct);


static void rqcon(prte_data_req_t *p)
{
    PMIX_PROC_CONSTRUCT(&p->proxy);
    PMIX_PROC_CONSTRUCT(&p->requestor);
    PMIX_PROC_CONSTRUCT(&p->caller);
    PMIX_PROC_CONSTRUCT(&p->counted);
    p->room_number = -1;
    p->keys = NULL;
    p->uid = UINT32_MAX;
    p->gid = UINT32_MAX;
    p->timer_active = false;
    /* the default range for a lookup or an unpublish is SESSION - the
     * same default the publish side carries */
    p->range = PMIX_RANGE_SESSION;
    p->nwait = 0;
}
static void rqdes(prte_data_req_t *p)
{
    /* a parked request that is answered - or purged - before its timeout
     * fires still owns an armed event, and libevent must not be left
     * holding a pointer into freed storage */
    if (p->timer_active) {
        prte_event_evtimer_del(&p->ev);
        p->timer_active = false;
    }
    PMIx_Argv_free(p->keys);
}
PMIX_CLASS_INSTANCE(prte_data_req_t,
                    pmix_list_item_t,
                    rqcon, rqdes);


static void ucon(prte_ds_usage_t *p)
{
    p->uid = UINT32_MAX;
    p->bytes = 0;
    p->warned = false;
}
PMIX_CLASS_INSTANCE(prte_ds_usage_t,
                    pmix_list_item_t,
                    ucon, NULL);



static void dsicon(prte_ds_info_t *p)
{
    PMIX_PROC_CONSTRUCT(&p->source);
    PMIX_INFO_CONSTRUCT(&p->info);
}
static void dsides(prte_ds_info_t *p)
{
    PMIX_INFO_DESTRUCT(&p->info);
}
PMIX_CLASS_INSTANCE(prte_ds_info_t,
                    pmix_list_item_t,
                    dsicon, dsides);

