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

#include <string.h>

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "src/class/pmix_pointer_array.h"
#include "src/pmix/pmix-internal.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"

#include "src/runtime/data_server/prte_data_server.h"
#include "src/runtime/data_server/ds.h"

/* Is this item one the requestor's unpublish reaches?
 *
 * Any process of the DVM's user may take back a name that user published -
 * a later job its predecessor's, say.  But three ranges name a set of
 * processes narrower than a user's: NAMESPACE, LOCAL and PROC_LOCAL.  The
 * same key may be published on each of them by every such set - two
 * concurrent jobs, each publishing a NAMESPACE-range name for its own
 * processes, is exactly what the duplicate rule permits - and each of those
 * is a different item.  Without this, either job's unpublish took the
 * other's, out from under a job still running.  So an item on one of those
 * ranges is reached only from within its own set, which is the same reach
 * PRTE_PUBLISH_REPLACE has, and the same set a publish by this requestor
 * would collide in.
 *
 * Not for every range: an RM or CUSTOM item need not admit its own
 * publisher, and gating on the range once left those removable by nobody.
 * Those ranges, and the ones open to everyone, hold one item per key, which
 * is reached from anywhere. */
static bool reaches(prte_data_req_t *rq, prte_data_object_t *data)
{
    switch (data->range) {
    case PMIX_RANGE_NAMESPACE:
    case PMIX_RANGE_LOCAL:
    case PMIX_RANGE_PROC_LOCAL:
        return (PMIX_SUCCESS == prte_data_server_check_range(rq, data));
    default:
        return true;
    }
}

pmix_status_t prte_ds_unpublish(pmix_proc_t *sender,
                                pmix_data_buffer_t *buffer,
                                pmix_data_buffer_t *answer)
{
    int32_t count;
    prte_data_object_t *data;
    pmix_status_t rc;
    int k;
    size_t n, ninfo;
    uint32_t i;
    char *str;
    prte_data_req_t rq;
    prte_info_item_t *ds1, *ds2;
    pmix_info_t *info;
    bool removed;
    pmix_status_t st = PMIX_SUCCESS;

    pmix_output_verbose(1, prte_data_store.output,
                        "%s data server got unpublish from %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PRTE_NAME_PRINT(sender));

    PMIX_CONSTRUCT(&rq, prte_data_req_t);
    memcpy(&rq.proxy, sender, sizeof(pmix_proc_t));

    /* unpack the requestor */
    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &rq.requestor, &count, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&rq);
        return rc;
    }

    pmix_output_verbose(1, prte_data_store.output,
                        "%s data server: unpublish data from %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        PMIX_NAME_PRINT(&rq.requestor));

    /* unpack the number of keys */
    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ninfo, &count, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&rq);
        return rc;
    }
    if (0 == ninfo) {
        /* they forgot to send us the keys?? */
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        PMIX_DESTRUCT(&rq);
        return PMIX_ERR_BAD_PARAM;
    }

    /* unpack the keys */
    for (n = 0; n < ninfo; n++) {
        count = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &str, &count, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&rq);
            return rc;
        }
        PMIx_Argv_append_nosize(&rq.keys, str);
        free(str);
    }

    /* unpack the number of directives, if any */
    count = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &ninfo, &count, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&rq);
        return rc;
    }
    if (!prte_pmix_count_fits_type(buffer, ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&rq);
        return rc;
    }
    if (0 < ninfo) {
        PMIX_INFO_CREATE(info, ninfo);
        count = ninfo;
        rc = PMIx_Data_unpack(NULL, buffer, info, &count, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_INFO_FREE(info, ninfo);
            PMIX_DESTRUCT(&rq);
            return rc;
        }
        /* a relay unpublishing on behalf of a process in its own DVM.
         * PMIX_RANGE is not read: an item may be taken back on any range,
         * and the range named on the unpublish does not narrow that. */
        prte_ds_check_requestor(&rq.requestor, info, ninfo);
        /* ignore anything else for now */
        PMIX_INFO_FREE(info, ninfo);
    }

    /* cycle across the provided keys */
    for (i = 0; NULL != rq.keys[i]; i++) {
        /* cycle across the stored data, looking for a match */
        for (k = 0; k < prte_data_store.store.size; k++) {
            data = (prte_data_object_t *) pmix_pointer_array_get_item(&prte_data_store.store, k);
            if (NULL == data) {
                continue;
            }
            /* Any process may remove what the DVM's user published, not
             * only the process that published it: a process takes no data
             * with it when it exits, so an item left by a job that has
             * ended, or that died before it could unpublish, would
             * otherwise be removable by nobody, and its name unusable for
             * the life of the DVM.  What is left to ask is which of the
             * same-keyed items is this requestor's: see reaches(). */
            if (!reaches(&rq, data)) {
                continue;
            }
            /* see if we have this key */
            removed = false;
            PMIX_LIST_FOREACH_SAFE(ds1, ds2, &data->info, prte_info_item_t) {
                if (PMIx_Check_key(ds1->info.key, rq.keys[i])) {
                    /* found it -  remove that item */
                    pmix_list_remove_item(&data->info, &ds1->super);
                    PMIX_RELEASE(ds1);
                    removed = true;
                }
            }
            if (!removed) {
                /* an item that does not hold this key costs nothing - and
                 * is not re-measured */
                continue;
            }
            /* if all the data has been removed, then remove the object */
            if (0 == pmix_list_get_size(&data->info)) {
                prte_ds_drop(data);
            } else {
                /* some keys went and others stayed: recharge what is left */
                prte_ds_charge(data);
            }
        }
    }
    PMIX_DESTRUCT(&rq);

    // send back an answer
    rc = PMIx_Data_pack(NULL, answer, &st, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    PRTE_RML_RELIABLE_SEND(rc, sender->rank, answer, PRTE_RML_TAG_DATA_CLIENT);
    if (PRTE_SUCCESS != rc) {
        /* The send refused the buffer - the requesting daemon is gone - so
         * it is still ours, and releasing it disposes of it.  That is
         * PMIX_SUCCESS by the answer-buffer contract: returning the send's
         * error handed our caller a buffer we had just freed, which it
         * packed the error into, sent, and released again. */
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(answer);
    }
    return PMIX_SUCCESS;
}
