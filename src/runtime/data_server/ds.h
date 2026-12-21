/*
 * Copyright (c) 2004-2008 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007      Sun Microsystems, Inc.  All rights reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/**
 * @file
 *
 * Data server for PRTE
 */
#ifndef PRTE_DS_INTERNAL_H
#define PRTE_DS_INTERNAL_H

#include "prte_config.h"
#include "types.h"

#include "src/class/pmix_hash_table.h"
#include "src/pmix/pmix-internal.h"

BEGIN_C_DECLS

/* define an object to hold data */
typedef struct {
    /* base object */
    pmix_object_t super;
    /* index of this object in the storage array */
    int32_t index;
    // daemon that sent the data
    pmix_proc_t proxy;
    /* process that owns this data - only the
     * owner can remove it
     */
    pmix_proc_t owner;
    /* effective uid and gid of the owner - absent an accessor list,
     * these ARE the access rule: the data belongs to its publisher */
    uint32_t uid;
    uint32_t gid;
    /* the accessor lists the publisher gave, if any
     * (PMIX_ACCESS_USERIDS / PMIX_ACCESS_GRPIDS, either at the top level
     * or inside a PMIX_ACCESS_PERMISSIONS array).  Each list that is
     * present is a requirement the requestor must meet. */
    uint32_t *auids;
    size_t nauids;
    uint32_t *agids;
    size_t nagids;
    /* characteristics */
    pmix_data_range_t range;
    pmix_persistence_t persistence;
    /* Which application of the owner's job published this, and which
     * session that job was running within - the two lifetimes that a
     * namespace and a rank cannot express on their own.  Both are resolved
     * at publish, from the publisher's own proc and job objects, and both
     * are UINT32_MAX when they cannot be: a relayed publish from another
     * DVM has no proc object here, and a job with no allocation of its own
     * runs in the default session, whose end is the DVM's end.  UINT32_MAX
     * matches no purge, which is the right answer for both. */
    uint32_t app_idx;
    uint32_t session_id;
    /* When this item was last of use to anybody: its publish time,
     * restamped by every lookup that returns one of its keys.  Two
     * persistences name no lifetime at all - PMIX_PERSIST_INDEF, and a
     * PMIX_PERSIST_FIRST_READ item nobody reads - and this is what bounds
     * them.  An idle timeout rather than a lifetime, so that a rendezvous
     * name in active use is never pulled out from under its readers. */
    time_t last_access;
    /* what this item is charged against its publisher's uid, in bytes.
     * Recomputed whenever the item shrinks - a PMIX_PERSIST_FIRST_READ
     * lookup removes one of its keys - so a uid's total tracks what it is
     * actually holding. */
    size_t nbytes;
    /* and the values themselves - we store them as a list
     * because we may (if persistence is set to "first-read")
     * remove them upon read */
    pmix_list_t info;
    /* DPP: the PSet this data was published for (PMIX_PSET_NAME), or NULL.
     * PSet-scoped data only collides with, and is only found by, requests
     * naming the same PSet */
    char *pset_name;
} prte_data_object_t;
PMIX_CLASS_DECLARATION(prte_data_object_t);


/* define a request object for delayed answers */
typedef struct {
    pmix_list_item_t super;
    /* the timeout event, armed only for a parked request that was given a
     * PMIX_TIMEOUT.  Named "ev" by the caddy convention */
    prte_event_t ev;
    bool timer_active;
    pmix_proc_t proxy;
    pmix_proc_t requestor;
    /* the process that sent the request, before any claim it makes to act
     * for another (prte_ds_check_requestor): what a parked lookup goes
     * with, as the requestor it names need be no process that will ever
     * end */
    pmix_proc_t caller;
    /* what a parked lookup is counted against: the requestor when a relay
     * that may act for any user (root or the DVM's own) named it - a whole
     * DVM's processes reach us through one such relay - and otherwise the
     * caller, whose claim of a name costs it nothing */
    pmix_proc_t counted;
    int room_number;
    /* effective uid and gid of the requestor - what an accessor list, or
     * the publisher's own identity, is checked against */
    uint32_t uid;
    uint32_t gid;
    pmix_data_range_t range;
    /* how many of the keys a PMIX_WAIT lookup is waiting for; 0 is all of
     * them, which is also the Standard's default */
    size_t nwait;
    char **keys;
    /* DPP: the PSet named by the request (PMIX_PSET_NAME), or NULL */
    char *pset_name;
} prte_data_req_t;
PMIX_CLASS_DECLARATION(prte_data_req_t);


/* What one uid is holding in this store.  The cap is applied per
 * publishing user and eviction never crosses a uid boundary, so a user who
 * floods the store evicts only their own data - without that, publishing
 * junk in bulk is a way to push somebody else's rendezvous name out.
 * There are as many of these as there are users publishing to one store,
 * which is a small number; a list keeps the lookup, the increment and the
 * decrement in one obvious place. */
typedef struct {
    pmix_list_item_t super;
    uint32_t uid;
    size_t bytes;
    /* whether this uid has already been told it is evicting.  Eviction is
     * the store protecting itself rather than a policy anyone asked for, so
     * it is reported - once, not once per item. */
    bool warned;
} prte_ds_usage_t;
PMIX_CLASS_DECLARATION(prte_ds_usage_t);


/* define a caddy for pointing to pmix_info_t that
 * are to be included in an answer */
typedef struct {
    pmix_list_item_t super;
    pmix_proc_t source;
    pmix_info_t info;
} prte_ds_info_t;
PMIX_CLASS_DECLARATION(prte_ds_info_t);


typedef struct {
    pmix_pointer_array_t store;
    pmix_list_t pending;
    int output;
    int verbosity;
    /* seconds of idleness after which an item that names no lifetime is
     * removed; 0 disables the timeout entirely */
    int timeout;
    /* per-uid byte totals; see prte_ds_usage_t */
    pmix_list_t usage;
    /* the most one uid may hold in this store, in bytes; 0 disables */
    size_t max_size;
    /* one sweep event for the whole store, armed only while it holds
     * something the timeout applies to.  A timer per item would be exact,
     * at the cost of an armed libevent timer per published item and a
     * re-arm on every read. */
    prte_event_t sweep_ev;
    bool sweep_active;
    /* the most lookups one requesting process may have parked here,
     * waiting for data; 0 disables */
    int max_waiting;
    /* how many each process has parked, keyed by "nspace:rank" - an entry
     * exists only while its count is above zero. See prte_ds_park(). */
    pmix_hash_table_t waiting;
} prte_data_store_t;

extern prte_data_store_t prte_data_store;

PRTE_EXPORT pmix_status_t prte_ds_publish(pmix_proc_t *sender,
                                          pmix_data_buffer_t *buffer,
                                          pmix_data_buffer_t *answer);

PRTE_EXPORT pmix_status_t prte_ds_lookup(pmix_proc_t *sender, int room_number,
                                         pmix_data_buffer_t *buffer,
                                         pmix_data_buffer_t *answer);

PRTE_EXPORT pmix_status_t prte_ds_unpublish(pmix_proc_t *sender,
                                            pmix_data_buffer_t *buffer,
                                            pmix_data_buffer_t *answer);

PRTE_EXPORT void prte_ds_purge(pmix_proc_t *sender,
                               pmix_data_buffer_t *buffer,
                               pmix_data_buffer_t *answer);

/* Apply the PUBLISHER's range: may this requestor see this item?  This is
 * an access rule, so it governs lookup - not removal, which is a question
 * of ownership (see ds_unpublish.c). */
PRTE_EXPORT pmix_status_t prte_data_server_check_range(prte_data_req_t *req,
                                                       prte_data_object_t *data);

/* Apply the publisher's ACCESS PERMISSIONS: may this requestor's uid and
 * gid see this item?  A publisher that named no accessors keeps the data to
 * itself - the requestor must present the publisher's own uid and gid - and
 * each list it did name (PMIX_ACCESS_USERIDS, PMIX_ACCESS_GRPIDS) is a
 * requirement rather than a grant, so a requestor must satisfy every list
 * that is present.  Returns PMIX_ERR_NO_PERMISSIONS when refused, which is
 * the status the retrieval rules ask for. */
PRTE_EXPORT pmix_status_t prte_data_server_check_access(prte_data_req_t *req,
                                                        prte_data_object_t *data);

/* Charge an item to its publisher's uid, or recharge one that has shrunk.
 * Measures the item, replaces whatever it was charged before, and adjusts
 * the uid's running total.  Call it once when the item is stored, and
 * again whenever its info list loses a key. */
PRTE_EXPORT void prte_ds_charge(prte_data_object_t *data);

/* Take an item out of the store: uncharge it, clear its slot, release it.
 *
 * EVERY removal path has to go through this, or a uid's total drifts up
 * until it can publish nothing.  There are six of them - the duplicate
 * drop, an unpublish, a FIRST_READ read that empties an item
 * (prte_ds_collect), each purge horizon, the expiry sweep, and eviction -
 * which is exactly why it is one function. */
PRTE_EXPORT void prte_ds_drop(prte_data_object_t *data);

/* Make room for an item about to be stored, evicting the publishing uid's
 * OWN least-recently-used items until it fits.  Returns false when the item
 * could not fit in an empty store, in which case nothing was evicted: a
 * publish that cannot succeed must not cost anybody their data. */
PRTE_EXPORT bool prte_ds_make_room(prte_data_object_t *data);

/* Arm the expiry sweep if this store now holds something the retention
 * timeout applies to and no sweep is running.  Cheap to call on every
 * publish: it returns at once when the timeout is disabled or the sweep is
 * already armed. */
PRTE_EXPORT void prte_ds_arm_sweep(void);

/* Has data with this persistence outlived the lifetime that just ended?
 *
 * The persistence values are not a numeric ladder that can be compared -
 * PMIX_PERSIST_INDEF is 0 and outlives all of them - so the ordering is
 * spelled out rather than derived.  A horizon of PMIX_PERSIST_INVALID means
 * no lifetime ended and the caller asked for everything, which is what an
 * explicit PMIx_Unpublish(NULL, ...) means: a publisher taking back all of
 * its own data regardless of how long it had asked for it to be kept.
 *
 *      horizon      removes
 *      INVALID      everything owned by the target
 *      PROC         PROC
 *      APP          PROC, APP
 *      NSPACE       PROC, APP, NSPACE
 *      SESSION      PROC, APP, NSPACE, SESSION
 *
 * Two persistences are removed by NO horizon.  PMIX_PERSIST_INDEF is
 * retained until specifically deleted, and PMIX_PERSIST_FIRST_READ until
 * the read that consumes it - neither criterion is a lifetime, so neither
 * is met by one ending. */
PRTE_EXPORT bool prte_data_server_expires_by(pmix_persistence_t persist,
                                             pmix_persistence_t horizon);

/* Apply the REQUESTER's range: is this publisher one the lookup asked to
 * search?  The PMIx retrieval rules constrain a lookup to data whose
 * publisher falls within the range the requester gave (the default being
 * PMIX_RANGE_SESSION), which is what keeps duplicate keys published on
 * different ranges apart.  Both checks have to pass. */
PRTE_EXPORT pmix_status_t prte_data_server_check_search_range(prte_data_req_t *req,
                                                              prte_data_object_t *data);

/* Resolve a lookup's keys against this store, applying the same three
 * tests to every item: the publisher's access permissions, its range, and
 * the range the requestor asked us to search.  Returns how many of the
 * keys were found.
 *
 * With "answers" NULL this only counts, and changes nothing - which is how
 * a PMIX_WAIT lookup decides whether it can be answered yet without
 * consuming a PMIX_PERSIST_FIRST_READ value it would then have nowhere to
 * deliver.  With "answers" given, each value found is copied onto it as a
 * prte_ds_info_t, its item's retention clock is restamped, and a FIRST_READ
 * value is taken out of the store (dropping an item left empty).
 *
 * "denied", which may be NULL, is set when a key was held by an item the
 * requestor was refused. */
PRTE_EXPORT size_t prte_ds_collect(prte_data_req_t *req, char **keys,
                                   pmix_list_t *answers, bool *denied);

/* Answer a parked PMIX_WAIT lookup if the store can now meet what it is
 * waiting for.  Returns true once the request is finished with - answered,
 * or impossible to answer - and the caller must then take it off
 * prte_data_store.pending and release it.  Returns false, having changed
 * nothing, while it must keep waiting. */
PRTE_EXPORT bool prte_ds_answer_parked(prte_data_req_t *req);

/* Park a PMIX_WAIT lookup on prte_data_store.pending, counting it against
 * its requesting process. Returns false, having parked nothing, when that
 * process already has prte_data_store.max_waiting lookups parked; the
 * caller then answers the lookup PMIX_ERR_OUT_OF_RESOURCE. */
PRTE_EXPORT bool prte_ds_park(prte_data_req_t *req);

/* Take a parked lookup off prte_data_store.pending, however it leaves -
 * answered, timed out or purged - so its process's count comes down. It
 * does not release the request. */
PRTE_EXPORT void prte_ds_unpark(prte_data_req_t *req);

/* Send a parked request its one reply: room number, the command it
 * answers, the status, and - when "pbo" is given - the values.  A status
 * with no payload is read as the whole answer by the daemon-side receiver,
 * so this is also how a parked request is told it failed.  It does not
 * take the request off prte_data_store.pending or release it; the caller
 * does both. */
PRTE_EXPORT void prte_ds_reply_parked(prte_data_req_t *req, pmix_status_t status,
                                      pmix_byte_object_t *pbo);

/* Relay a request to the external data server named by
 * prte_data_server_uri, and answer the requesting daemon when it replies.
 * Returns PMIX_SUCCESS once it owns the request - including when the
 * request failed and it has already sent the failure - so the caller must
 * not answer one it handed over.  See ds_relay.c. */
PRTE_EXPORT pmix_status_t prte_ds_relay(pmix_proc_t *sender, int room_number,
                                        uint8_t command,
                                        pmix_data_buffer_t *buffer);

/* Build the directive array prte_ds_relay() hands to PMIx: the requester's
 * own directives, less any identity key and any requester type, plus
 * exactly one of each of our own - PMIX_REQUESTOR, PMIX_USERID and
 * PMIX_GRPID, and PMIX_REQUESTOR_PID where one positive pid came with
 * them - naming the process the far end must attribute the operation to
 * and the identity PMIx gave us for it.  A requester that is itself a
 * relay (a tool, under the rule prte_ds_check_requestor() applies) has the
 * process it names passed on; anybody else is named as itself.  "requestor" is updated to the process
 * relayed, and *out is the caller's to PMIX_INFO_FREE. */
PRTE_EXPORT pmix_status_t prte_ds_relay_directives(const pmix_info_t *info, size_t ninfo,
                                                   pmix_proc_t *requestor,
                                                   pmix_info_t **out, size_t *nout);

/* Honor the process a RELAYED request names with PMIX_REQUESTOR as the
 * one it is made on behalf of.  Only a TOOL may name one: a daemon of
 * another DVM attaches to us as a tool and reissues what its own client
 * asked for, whereas an application process has no such standing.  And a
 * process of a job we hold is honored only when the request's user - *uid,
 * the PMIX_USERID PMIx gave us - may act for that job's owner.  The uid
 * and gid themselves are PMIx's to decide, and are not changed: *gid is
 * unused, and both may be NULL where the caller has no use for them. */
PRTE_EXPORT void prte_ds_check_requestor(pmix_proc_t *owner,
                                         uint32_t *uid, uint32_t *gid,
                                         const pmix_info_t info[], size_t ninfo);

/* May a requestor presenting this uid and gid remove - or take back with
 * PRTE_PUBLISH_REPLACE - this item?
 *
 * Published data is owned by the USER that published it, not by the
 * process: a process that exits takes no data with it, and a later job of
 * the same user must be able to reclaim a name its predecessor left
 * behind.  The test is therefore the recorded uid, and the gid where both
 * are known.
 *
 * This is an OWNERSHIP question and has nothing to do with access.  An
 * accessor list widens who may READ an item and confers no removal; an
 * owner whose own accessor list excludes it may remove what it cannot
 * read. */
/* DPP: true if both name the same PSet, or neither names one */
PRTE_EXPORT bool prte_ds_same_pset(const char *a, const char *b);

PRTE_EXPORT bool prte_data_server_owns(uint32_t uid, uint32_t gid,
                                       prte_data_object_t *data);

/* Would a publication on "range", by the publisher "rq" describes, collide
 * with this stored item?  The range word must match, the item must fall
 * within the publisher's view of that range, and it must be either the
 * publisher's own or one the publisher may read.  See ds_main.c. */
PRTE_EXPORT bool prte_data_server_same_range(prte_data_req_t *rq,
                                             prte_data_object_t *data,
                                             pmix_data_range_t range);

END_C_DECLS

#endif /* PRTE_DS_INTERNAL_H */
