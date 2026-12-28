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
#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>

#include "src/class/pmix_list.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/pmix_string_copy.h"

#include "src/mca/rmaps/rmaps_types.h"
#include "src/mca/state/state.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_node_index.h"
#include "src/util/proc_info.h"
#include "src/util/dash_host/dash_host.h"
#include "src/util/hostfile/hostfile.h"
#include "src/util/textfile.h"
#include "ras_hosts.h"

/*
 * Local functions
 */
static int allocate(prte_job_t *jdata, pmix_list_t *nodes);
static int finalize(void);
static pmix_status_t modify(prte_pmix_server_req_t *req);

/*
 * Global variable
 */
prte_ras_base_module_t prte_ras_hosts_module = {
    .init = NULL,
    .allocate = allocate,
    .modify = modify,
    .finalize = finalize
};

static int allocate(prte_job_t *jdata, pmix_list_t *nodes)
{
    return prte_ras_base_allocate_from_hosts(jdata, nodes);
}

/*
 * There's really nothing to do here
 */
static int finalize(void)
{
    return PRTE_SUCCESS;
}

/* Apply a change in the slot count to a node that is already in the
 * global pool.
 *
 * Two things the open-coded version got wrong. It clamped at zero but not at
 * slots_max, so an adjustment could push a node above the ceiling the
 * allocation gave it - unlike every other slot adjustment in the framework
 * (prte_ras_base_node_insert clamps both ends for PRTE_NODE_ADD_SLOTS). And it
 * never told prte_ras_base.total_slots_alloc, so the framework's own running
 * total drifted from the pool it was describing.  Note what that total is
 * NOT: a job's PMIX_UNIV_SIZE / PMIX_MAX_PROCS is jdata->total_slots_alloc,
 * which prte_plm_base_daemons_reported recomputes from the job's own session
 * nodes and which therefore does not come from here. */
static void adjust_slots(prte_node_t *nptr, int slots)
{
    int32_t before = nptr->slots;
    /* sum in a type that cannot overflow on the inputs: both operands are
     * int32_t and the clamp below cannot rescue a sum that has already
     * overflowed - signed overflow is undefined, not a value to be clamped.
     * int64_t rather than long, which is 32 bits in an ILP32 build. */
    int64_t adjusted = (int64_t) before + (int64_t) slots;

    if (0 > adjusted) {
        adjusted = 0;
    } else if (0 < nptr->slots_max && adjusted > (int64_t) nptr->slots_max) {
        adjusted = nptr->slots_max;
    }
    nptr->slots = (int32_t) adjusted;
    prte_ras_base.total_slots_alloc += (nptr->slots - before);
}

/* Read a hostfile slot count.
 *
 * The bare strtol() this replaces answered 0 for anything that is not a
 * number, and 0 is a meaningful count here: an unrecognized "slots=" value
 * gave the node zero slots AND set PRTE_NODE_FLAG_SLOTS_GIVEN, so it joined
 * the DVM able to run nothing and was never re-sized from its topology.  It
 * also truncated a long into an int, which matters because the sign is what
 * the caller acts on: a value too large to fit could arrive with the sign the
 * user did not write, and "a new node may not be given negative slots" is a
 * refusal that then does not fire.
 *
 * Only whitespace may follow the digits. */
static bool parse_slots(const char *value, int *result)
{
    char *endptr = NULL;
    long l;

    if ('+' != value[0] && '-' != value[0] &&
        !isdigit((unsigned char) value[0])) {
        return false;
    }
    errno = 0;
    l = strtol(value, &endptr, 10);
    if (0 != errno || NULL == endptr || endptr == value) {
        return false;
    }
    if ('\0' != *endptr && !isspace((unsigned char) *endptr)) {
        return false;
    }
    if (INT32_MAX < l || INT32_MIN > l) {
        return false;
    }
    *result = (int) l;
    return true;
}

/* Read what follows the name on a line: "<key>=<value>" groups with any
 * whitespace around the "=", where the key is a hostfile's word for a count
 * of slots or for the most a host may have. "slots+=N" and "slots-=N", or a
 * signed value, adjust the count. slots is -1 where the line has none, and
 * max 0. "port=N" is where the host's ssh listens, 0 where the line does not
 * say. On failure, bad is what could not be read. */
static bool parse_counts(char *ptr, int *slots, bool *addslots, int *max, int *port,
                         const char **bad)
{
    char *key = NULL, *end = NULL, sign = '\0';
    prte_hostfile_key_t kind = PRTE_HKEY_UNKNOWN;
    int val = 0;

    *slots = -1;
    *addslots = false;
    *max = 0;
    *port = 0;
    *bad = ptr;

    while (true) {
        while (isspace((unsigned char) *ptr)) {
            ++ptr;
        }
        if ('\0' == *ptr || '#' == *ptr) {
            /* more than the most it may have is a contradiction */
            return 0 == *max || *addslots || *slots <= *max;
        }
        key = ptr;
        *bad = key;
        while ('\0' != *ptr && '=' != *ptr && !isspace((unsigned char) *ptr)) {
            ++ptr;
        }
        end = ptr;
        while (isspace((unsigned char) *ptr)) {
            ++ptr;
        }
        sign = '\0';
        if (('+' == *ptr || '-' == *ptr) && '=' == ptr[1]) {
            sign = *ptr;
            ++ptr;
        } else if (end > key && ('+' == end[-1] || '-' == end[-1])) {
            --end;
            sign = *end;
        }
        if ('=' != *ptr) {
            return false;
        }
        ++ptr;
        *end = '\0';
        kind = prte_util_hostfile_keyword(key);
        if (PRTE_HKEY_SLOTS != kind && PRTE_HKEY_SLOTS_MAX != kind && PRTE_HKEY_PORT != kind) {
            return false;
        }
        while (isspace((unsigned char) *ptr)) {
            ++ptr;
        }
        *bad = ptr;
        if (!parse_slots(ptr, &val)) {
            return false;
        }
        if (PRTE_HKEY_SLOTS != kind) {
            if ('\0' != sign || 0 >= val || !isdigit((unsigned char) *ptr)) {
                return false;
            }
            if (PRTE_HKEY_PORT == kind) {
                *port = val;
            } else {
                *max = val;
            }
        } else if ('\0' != sign) {
            if (!isdigit((unsigned char) *ptr)) {
                return false;
            }
            *addslots = true;
            *slots = ('-' == sign) ? -val : val;
        } else {
            *addslots = !isdigit((unsigned char) *ptr);
            *slots = val;
        }
        while ('\0' != *ptr && !isspace((unsigned char) *ptr)) {
            ++ptr;
        }
    }
}

/* Read the hosts a request adds from hostfile, for the requester rq
 * describes: as their user and group, and what is wrong with the file is
 * told to them - the tool behind the job a spawn's --add-hostfile came
 * with, or that made the allocation request. */
static pmix_status_t read_hostfile(const pmix_info_t *rq, size_t nrq, char *hostfile,
                                   pmix_list_t *nodes, prte_node_index_t *pidx)
{
    uid_t uid;
    gid_t gid;
    prte_textfile_t tf;
    char *line, *cptr, *ptr, *ndname, *lookup;
    const char *bad = NULL;
    bool addslots, failed = false;
    int slots = -1, max = 0, port = 0, rc;
    prte_node_t *nptr, *node;

    /* We don't use the hostfile parsing code in src/util because it
     * has a stricter idea of the range of allowed
     * syntax here. The file is still opened the way that code opens
     * one: this runs on the master's progress thread, and a bare fopen()
     * of a FIFO with no writer would block that thread for good, so the
     * open is non-blocking and only a regular file is read - and it is
     * made as whoever named the file */
    prte_requester_ids(rq, nrq, &uid, &gid);
    rc = prte_textfile_open(&tf, hostfile, uid, gid);
    if (PRTE_ERR_BAD_PARAM == rc) {
        prte_show_help_info(rq, nrq, "help-ras-base.txt",
                       "ras-base:addhost-not-a-file", true, hostfile);
        return PMIX_ERR_SILENT;
    }
    if (PRTE_SUCCESS != rc) {
        prte_show_help_info(rq, nrq, "help-ras-base.txt", "ras-base:addhost-not-found", true,
                            hostfile);
        return PMIX_ERR_SILENT;
    }
    /* a line at a time, within the limits every file we read is held to
     * (prte_textfile_getline) */
    while (NULL != (line = prte_textfile_getline(&tf))) {
        // ignore comments and blank lines
        if (0 == strlen(line)) {
            free(line);
            continue;
        }
        // remove leading whitespace. NOTE: isspace() takes an int whose
        // value must be representable as unsigned char (or EOF); passing a
        // plain char is undefined for any byte with the high bit set, so
        // every ctype call here casts.
        cptr = line;
        while (isspace((unsigned char) *cptr)) {
            ++cptr;
        }
        if ('#' == *cptr) {
            free(line);
            continue;
        }
        /* an entry, held to the count every file we read is (and the
         * failure reported below, as any other limit is) */
        if (!prte_textfile_count_entry(&tf)) {
            free(line);
            break;
        }
        // terminate the name, and read what follows it
        ptr = cptr;
        while ('\0' != *ptr && !isspace((unsigned char) *ptr)) {
            ++ptr;
        }
        if ('\0' != *ptr) {
            *ptr = '\0';
            ++ptr;
        }
        if (!parse_counts(ptr, &slots, &addslots, &max, &port, &bad)) {
            prte_show_help_info(rq, nrq, "help-ras-base.txt", "ras-base:bad-slots", true,
                                cptr, hostfile, bad);
            prte_textfile_close(&tf);
            free(line);
            return PMIX_ERR_BAD_PARAM;
        }

        /* "user@host" used to name an account to reach the host as, and
         * the launcher logged in to it as that account. The DVM reaches
         * every node as its own user and runs no daemon as another, so such
         * an entry is refused, as it is in a --host list - not reached as
         * our own user instead, which is not what the file asked for. The
         * name goes on the launch agent's command line, so it must be one
         * a host can have. */
        ndname = cptr;
        if (NULL != strchr(ndname, '@')) {
            prte_show_help_info(rq, nrq, "help-ras-base.txt",
                           "ras-base:addhost-user-host", true, cptr, hostfile);
            prte_textfile_close(&tf);
            free(line);
            return PMIX_ERR_BAD_PARAM;
        }
        if (!prte_util_host_name_ok(ndname)) {
            prte_show_help_info(rq, nrq, "help-ras-base.txt",
                           "ras-base:addhost-bad-name", true, cptr, hostfile);
            prte_textfile_close(&tf);
            free(line);
            return PMIX_ERR_SILENT;
        }

        /* See if we already have this node.
         *
         * prte_node_match() is the one place that knows how a name reaches a
         * pool entry: it resolves a name that refers to this host to our
         * canonical nodename, searches the per-node alias lists, and tolerates
         * an entry that carries no name at all.  This used to spell that walk
         * out for itself and had already drifted from it - it compared
         * nptr->name with no NULL check, which is the same drift the framework
         * guide records for --display-cpus.
         *
         * The name enters here, so it is looked up in the form the pool's
         * names have - without its domain, unless we keep them.  A new node
         * keeps the name as written: prte_ras_base_node_insert() shortens it
         * and keeps the full form as the name to launch to. */
        lookup = strdup(ndname);
        if (NULL == lookup) {
            prte_textfile_close(&tf);
            free(line);
            return PMIX_ERR_NOMEM;
        }
        prte_hostname_strip_domain(lookup);
        nptr = prte_node_index_match_name(pidx, lookup);
        free(lookup);
        if (NULL != nptr) {
            if (0 < max) {
                nptr->slots_max = max;
                adjust_slots(nptr, 0);
            }
            if (addslots) {
                adjust_slots(nptr, slots);
            } else if (0 <= slots) {
                adjust_slots(nptr, slots - nptr->slots);
                PRTE_FLAG_SET(nptr, PRTE_NODE_FLAG_SLOTS_GIVEN);
            }
        } else {
            // this is a new node - add it
            node = PMIX_NEW(prte_node_t);
            node->name = strdup(ndname);
            node->state = PRTE_NODE_STATE_ADDED;
            if (0 < port) {
                prte_set_attribute(&node->attributes, PRTE_NODE_PORT, PRTE_ATTR_LOCAL, &port,
                                   PMIX_INT);
            }
            if (0 < max) {
                node->slots_max = max;
                if (-1 == slots && !addslots) {
                    /* as in a hostfile, the most it may have is what it has */
                    slots = max;
                }
            }
            if (0 <= slots) {
                /* they gave us the number of slots, so set it - including an
                 * explicit "slots=0", which means this node contributes none
                 * and must NOT be silently re-sized from its core count.
                 * Only the -1 marker (no slots clause at all) leaves the
                 * count to be computed when the daemon reports its topology. */
                node->slots = slots;
                PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
            } else if (addslots) {
                // cannot have a new node with negative slots
                prte_show_help_info(rq, nrq, "help-ras-base.txt", "negative-slots", true,
                               ndname, slots);
                PMIX_RELEASE(node);
                free(line);
                prte_textfile_close(&tf);
                return PMIX_ERR_BAD_PARAM;
            }
            pmix_list_append(nodes, &node->super);
        }
        free(line);
    }
    failed = tf.failed;
    prte_textfile_close(&tf);
    if (failed) {
        if (!prte_textfile_report_limit(&tf, rq, nrq, hostfile)) {
            prte_show_help_info(rq, nrq, "help-prte-util.txt", "file-read-failed", true, hostfile);
        }
        return PMIX_ERR_SILENT;
    }
    return PMIX_SUCCESS;
}

/* Each line is looked up in the node pool, so look it up in an index of
 * the pool (prte_node_index_t) rather than walking the pool once per line,
 * which made a long file quadratic. Nothing here changes the pool: new
 * nodes go on the caller's list, for prte_ras_base_node_insert(). */
static pmix_status_t process_hostfile(const pmix_info_t *rq, size_t nrq, char *hostfile,
                                      pmix_list_t *nodes)
{
    prte_node_index_t pidx;
    pmix_status_t rc;

    prte_node_index_construct(&pidx);
    if (PRTE_SUCCESS != prte_node_index_add_pool(&pidx)) {
        prte_node_index_destruct(&pidx);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    rc = read_hostfile(rq, nrq, hostfile, nodes, &pidx);
    prte_node_index_destruct(&pidx);
    return rc;
}

/* Whether a PMIX_ALLOC_NEW creates a reservation, and so needs an id: an
 * add-host grows the general pool, and a request to share the nodes puts
 * them there (see ras_base_prepare_grow), and neither has an allocation to
 * name. */
static bool makes_reservation(const prte_pmix_server_req_t *req)
{
    size_t n;

    for (n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ADD_HOST) ||
            PMIx_Check_key(req->info[n].key, PMIX_ADD_HOSTFILE)) {
            return false;
        }
#if defined(PMIX_ALLOC_SHARE)
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_SHARE) &&
            PMIX_INFO_TRUE(&req->info[n])) {
            return false;
        }
#endif
    }
    return true;
}

/* With no scheduler, this component grants the allocation, so it assigns
 * the allocation's PMIX_ALLOC_ID - as a scheduler's answer would carry one.
 * The ids are numbers counted from 1, skipping any already naming a
 * reservation. The id is added to the request's info, where
 * prte_ras_base_complete_request() records it with the reservation, along
 * with the requester's PMIX_ALLOC_REQ_ID, and returns both. */
static uint32_t hosts_alloc_counter = 0;

static pmix_status_t assign_alloc_id(prte_pmix_server_req_t *req)
{
    char id[16];

    do {
        if (0 == ++hosts_alloc_counter) {
            hosts_alloc_counter = 1;
        }
        snprintf(id, sizeof(id), "%u", hosts_alloc_counter);
    } while (prte_session_alloc_id_in_use(id));

    return prte_ras_base_add_alloc_id(req, id);
}

static pmix_status_t modify_for(prte_pmix_server_req_t *req, const pmix_info_t *rq, size_t nrq)
{
    int rc;
    pmix_list_t nodes;
    size_t n, k;
    char **hostfiles;
    bool handled = false;

    PMIX_CONSTRUCT(&nodes, pmix_list_t);

    // look for applicable directives
    for (n=0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ADD_HOSTFILE)) {
            /* the value has to be a string we can split - a request that
             * arrived over the wire may carry anything */
            if (PMIX_STRING != req->info[n].value.type ||
                NULL == req->info[n].value.data.string) {
                PMIX_LIST_DESTRUCT(&nodes);
                req->pstatus = PMIX_ERR_BAD_PARAM;
                return req->pstatus;
            }
            // comma-delimited list of hostfiles to add or delete
            hostfiles = PMIx_Argv_split(req->info[n].value.data.string, ',');
            if (NULL == hostfiles) {
                continue;
            }
            for (k=0; NULL != hostfiles[k]; k++) {
                rc = process_hostfile(rq, nrq, hostfiles[k], &nodes);
                if (PMIX_SUCCESS != rc) {
                    PMIX_LIST_DESTRUCT(&nodes);
                    PMIx_Argv_free(hostfiles);
                    req->pstatus = rc;
                    return rc;
                }
            }
            PMIx_Argv_free(hostfiles);
            handled = true;
        }
        if (PMIx_Check_key(req->info[n].key, PMIX_ADD_HOST)) {
            pmix_list_t dhnodes;
            prte_node_t *nd;

            if (PMIX_STRING != req->info[n].value.type ||
                NULL == req->info[n].value.data.string) {
                PMIX_LIST_DESTRUCT(&nodes);
                req->pstatus = PMIX_ERR_BAD_PARAM;
                return req->pstatus;
            }
            // comma-delimited list of hosts to add or delete
            PMIX_CONSTRUCT(&dhnodes, pmix_list_t);
            rc = prte_util_add_dash_host_nodes(&dhnodes, req->info[n].value.data.string, rq, nrq);
            if (PRTE_SUCCESS != rc) {
                PRTE_ERROR_LOG(rc);
                PMIX_LIST_DESTRUCT(&dhnodes);
                PMIX_LIST_DESTRUCT(&nodes);
                req->pstatus = prte_pmix_convert_rc(rc);
                return req->pstatus;
            }
            /* mark these as newly added so the DVM extension will
             * include them despite any static -host filter given
             * when the DVM was started - the hostfile parser above
             * already does this for its new nodes */
            while (NULL != (nd = (prte_node_t *) pmix_list_remove_first(&dhnodes))) {
                nd->state = PRTE_NODE_STATE_ADDED;
                pmix_list_append(&nodes, &nd->super);
            }
            PMIX_DESTRUCT(&dhnodes);
            handled = true;
        }
    }

    if (0 < pmix_list_get_size(&nodes)) {
        /* mark that an updated nidmap must be communicated to existing daemons */
        prte_nidmap_communicated = false;
        rc = prte_ras_base_node_insert(&nodes, req->jdata);
        if (PRTE_SUCCESS != rc) {
            PRTE_ERROR_LOG(rc);
            /* node_insert drains what it consumed; destruct so whatever it
             * did not reach is not leaked along with the list itself */
            PMIX_LIST_DESTRUCT(&nodes);
            req->pstatus = prte_pmix_convert_rc(rc);
            return req->pstatus;
        }
    }
    PMIX_LIST_DESTRUCT(&nodes);

    /* When no external scheduler is present, this component is the DVM's local
     * resource authority for elastic operations.  Claim the size-change
     * directives so the base prte_ras_base_complete_request() logic runs with
     * the ORIGINAL request info intact:
     *   - PMIX_ALLOC_NEW / PMIX_ALLOC_EXTEND carrying PMIX_ALLOC_NODE_LIST add
     *     the named nodes and extend the DVM;
     *   - PMIX_ALLOC_RELEASE removes the named nodes (PMIX_ALLOC_NODE_LIST) or
     *     tears down a whole reservation (PMIX_ALLOC_ID).
     * Keeping the original request info intact preserves the node list and the
     * allocation ids, so a release can target a specific reservation.
     *
     * It also makes our answer say whom the allocation is for, as every
     * module's must: there is no scheduler here to ask, so the allocation is
     * granted for exactly the PMIX_ALLOC_UID/GID the request carries, which
     * prte_ras_base_alloc_owner checked or filled in before we were called.
     *
     * A PMIX_ALLOC_NEW that creates a reservation is given its PMIX_ALLOC_ID
     * here (assign_alloc_id). */
    switch (req->allocdir) {
    case PMIX_ALLOC_NEW:
        if (makes_reservation(req)) {
            rc = assign_alloc_id(req);
            if (PMIX_SUCCESS != rc) {
                req->pstatus = rc;
                return rc;
            }
        }
        handled = true;
        break;
    case PMIX_ALLOC_EXTEND:
    case PMIX_ALLOC_RELEASE:
        handled = true;
        break;
    default:
        break;
    }

    /* If we satisfied something, let the base layer finish it; otherwise defer
     * to the next module (this component is the lowest-priority RAS). */
    if (handled) {
        return PMIX_OPERATION_SUCCEEDED;
    }
    return PMIX_ERR_TAKE_NEXT_OPTION;
}

/* A file or host list a request names is read as whoever named it - the
 * owner of the job a spawn's add-hostfile came with, or the requester of
 * an allocation - and what is wrong with it is told to them. */
static pmix_status_t modify(prte_pmix_server_req_t *req)
{
    pmix_info_t *rq;
    size_t nrq;
    pmix_status_t rc;
    uid_t uid;
    gid_t gid;
    int prc;

    if (NULL != req->jdata) {
        prc = prte_requester_info_job(req->jdata, &rq, &nrq);
    } else {
        prte_pmix_server_request_user(req->info, req->ninfo, &uid, &gid);
        prc = prte_requester_info_proc(&req->tproc, uid, gid, &rq, &nrq);
    }
    if (PRTE_SUCCESS != prc) {
        req->pstatus = prte_pmix_convert_rc(prc);
        return req->pstatus;
    }
    rc = modify_for(req, rq, nrq);
    PMIX_INFO_FREE(rq, nrq);
    return rc;
}
