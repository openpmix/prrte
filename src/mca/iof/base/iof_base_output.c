/*
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2008-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2017-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017      Mellanox Technologies. All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * These symbols are in a file by themselves to provide nice linker
 * semantics.  Since linkers generally pull in symbols by object
 * files, keeping these symbols as the only symbols in this file
 * prevents utility programs such as "ompi_info" from having to import
 * entire components just to query their version and parameters.
 */

#include "prte_config.h"
#include "constants.h"

#include <stdlib.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <errno.h>
#include <time.h>

#include "src/util/pmix_output.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/state/state.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"

#include "src/mca/iof/base/base.h"

int prte_iof_base_write_output(const pmix_proc_t *name, prte_iof_tag_t stream,
                               const unsigned char *data, int numbytes,
                               prte_iof_write_event_t *channel)
{
    prte_iof_write_output_t *output;
    int num_buffered;
    PRTE_HIDE_UNUSED_PARAMS(stream);

    PMIX_OUTPUT_VERBOSE(
        (1, prte_iof_base_framework.framework_output,
         "%s write:output setting up to write %d bytes to stdin for %s on fd %d",
         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), numbytes,
         PRTE_NAME_PRINT(name), (NULL == channel) ? -1 : channel->fd));

    if (NULL == channel) {
        return 0;
    }

    if (0 < numbytes && NULL != data) {
        int remaining = numbytes;

        /* the chunk buffer is a fixed size, so break the caller's data
         * across as many chunks as it takes - we cannot assume the
         * caller respected our limit
         */
        while (0 < remaining) {
            int nbytes = (PRTE_IOF_BASE_TAGGED_OUT_MAX < remaining)
                             ? PRTE_IOF_BASE_TAGGED_OUT_MAX : remaining;
            output = PMIX_NEW(prte_iof_write_output_t);
            memcpy(output->data, data, nbytes);
            output->numbytes = nbytes;
            pmix_list_append(&channel->outputs, &output->super);
            data += nbytes;
            remaining -= nbytes;
        }
    } else {
        /* don't copy 0 bytes - we just need to pass
         * the zero bytes so the fd can be closed
         * after it writes everything out. A negative
         * count is treated the same way as there is
         * nothing we could write
         */
        output = PMIX_NEW(prte_iof_write_output_t);
        output->numbytes = 0;
        pmix_list_append(&channel->outputs, &output->super);
    }

    /* record how big the buffer is */
    num_buffered = pmix_list_get_size(&channel->outputs);

    /* is the write event issued? */
    if (!channel->pending) {
        /* issue it */
        PMIX_OUTPUT_VERBOSE((1, prte_iof_base_framework.framework_output,
                             "%s write:output adding write event",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        PRTE_IOF_SINK_ACTIVATE(channel);
    }

    return num_buffered;
}

void prte_iof_base_adjust_short_write(prte_iof_write_output_t *output, int num_written)
{
    if (0 >= num_written || num_written >= output->numbytes) {
        /* nothing made it out, or the chunk is complete - either way
         * there is nothing to re-base
         */
        return;
    }

    /* Both the count and the data have to move. Sliding the unwritten
     * tail to the front while leaving numbytes alone leaves the last
     * "num_written" bytes of the chunk holding a stale copy of data we
     * already wrote, and the next write emits them again - so a stream
     * that takes short writes (any pipe whose reader falls behind, i.e.
     * any input larger than the pipe's capacity) comes out of the far
     * end with chunks duplicated, once per retry.
     */
    output->numbytes -= num_written;
    memmove(output->data, &output->data[num_written], output->numbytes);
}

void prte_iof_base_write_handler(int _fd, short event, void *cbdata)
{
    prte_iof_sink_t *sink = (prte_iof_sink_t *) cbdata;
    prte_iof_write_event_t *wev = sink->wev;
    pmix_list_item_t *item;
    prte_iof_write_output_t *output;
    int num_written, total_written = 0;
    PRTE_HIDE_UNUSED_PARAMS(_fd, event);

    PMIX_ACQUIRE_OBJECT(sink);

    PMIX_OUTPUT_VERBOSE((1, prte_iof_base_framework.framework_output,
                         "%s write:handler writing data to %d", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         wev->fd));

    while (NULL != (item = pmix_list_remove_first(&wev->outputs))) {
        output = (prte_iof_write_output_t *) item;
        if (0 == output->numbytes) {
            /* indicates we are to close this stream - the sentinel chunk
             * is off the list now, so it is ours to free before we drop
             * the sink that owned the list
             */
            PMIX_RELEASE(output);
            PMIX_RELEASE(sink);
            return;
        }
        num_written = write(wev->fd, output->data, output->numbytes);
        if (num_written < 0) {
            if (EAGAIN == errno || EINTR == errno) {
                /* push this item back on the front of the list */
                pmix_list_prepend(&wev->outputs, item);
                /* if the list is getting too large, abort */
                if (prte_iof_base_output_limit < (int)pmix_list_get_size(&wev->outputs)) {
                    pmix_output(0, "IO Forwarding is running too far behind - something is "
                                   "blocking us from writing");
                    PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_FORCED_EXIT);
                    goto ABORT;
                }
                /* leave the write event running so it will call us again
                 * when the fd is ready.
                 */
                goto NEXT_CALL;
            }
            /* otherwise, something bad happened so all we can do is abort
             * this attempt
             */
            PMIX_RELEASE(output);
            goto ABORT;
        } else if (num_written < output->numbytes) {
            /* incomplete write - drop what went out and re-base the
             * remainder to avoid duplicate output
             */
            prte_iof_base_adjust_short_write(output, num_written);
            /* push this item back on the front of the list */
            pmix_list_prepend(&wev->outputs, item);
            /* if the list is getting too large, abort */
            if (prte_iof_base_output_limit < (int)pmix_list_get_size(&wev->outputs)) {
                pmix_output(0, "IO Forwarding is running too far behind - something is blocking us "
                               "from writing");
                PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_FORCED_EXIT);
                goto ABORT;
            }
            /* leave the write event running so it will call us again
             * when the fd is ready
             */
            goto NEXT_CALL;
        }
        PMIX_RELEASE(output);

        total_written += num_written;
        if (wev->always_writable && (PRTE_IOF_SINK_BLOCKSIZE <= total_written)) {
            /* If this is a regular file it will never tell us it will block
             * Write no more than PRTE_IOF_REGULARF_BLOCK at a time allowing
             * other fds to progress
             */
            goto NEXT_CALL;
        }
    }
ABORT:
    wev->pending = false;
    PMIX_POST_OBJECT(wev);
    return;
NEXT_CALL:
    PRTE_IOF_SINK_ACTIVATE(wev);
}

void prte_iof_base_send_flow_control(pmix_rank_t daemon, prte_rml_tag_t tag,
                                     const pmix_nspace_t nspace, bool xoff)
{
    prte_iof_tag_t stream = xoff ? PRTE_IOF_XOFF : PRTE_IOF_XON;
    pmix_data_buffer_t *buf;
    pmix_proc_t job;
    int rc;

    PMIX_OUTPUT_VERBOSE((1, prte_iof_base_framework.framework_output,
                         "%s sending %s for job %s to daemon %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), xoff ? "xoff" : "xon", nspace,
                         PRTE_VPID_PRINT(daemon)));

    PMIX_DATA_BUFFER_CREATE(buf);
    /* the tag leads, as in everything the iof sends, and the job it is
     * about is all that follows */
    rc = PMIx_Data_pack(NULL, buf, &stream, 1, PMIX_UINT16);
    if (PMIX_SUCCESS == rc) {
        PMIX_LOAD_PROCID(&job, nspace, PMIX_RANK_WILDCARD);
        rc = PMIx_Data_pack(NULL, buf, &job, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    PRTE_RML_RELIABLE_SEND(rc, daemon, buf, tag);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }
}

static bool feeds(prte_job_t *jdata, const pmix_proc_t *producer)
{
    pmix_proclist_t *p;

    PMIX_LIST_FOREACH(p, &jdata->stdin_producers, pmix_proclist_t)
    {
        if (PMIX_CHECK_PROCID_STRICT(&p->proc, producer)) {
            return true;
        }
    }
    return false;
}

/* another daemon, relaying what is pushed to it */
static bool is_relay(const pmix_proc_t *producer)
{
    return PMIX_CHECK_NSPACE_STRICT(producer->nspace, PRTE_PROC_MY_NAME->nspace) &&
           producer->rank != PRTE_PROC_MY_NAME->rank;
}

/* PMIx names a producer the same way in its push and here: a tool or client
 * by its own name, and the stdin our own library reads by ours. It reaches
 * only those connected to us, so a daemon relaying for one of its own is
 * asked to do the same there */
static void flow_control(prte_job_t *jdata, const pmix_proc_t *producer, bool xoff)
{
    pmix_status_t rc;

    if (is_relay(producer)) {
        /* one we have lost took its tools with it */
        if (prte_rml_is_node_up(producer->rank)) {
            prte_iof_base_send_flow_control(producer->rank, PRTE_RML_TAG_IOF_PROXY,
                                            jdata->nspace, xoff);
        }
        return;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_iof_base_framework.framework_output,
                         "%s iof: %s stdin from %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         xoff ? "pausing" : "resuming", PRTE_NAME_PRINT(producer)));
    rc = PMIx_server_IOF_flow_control(producer, PMIX_FWD_STDIN_CHANNEL, xoff,
                                      NULL, 0, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        PMIX_ERROR_LOG(rc);
    }
}

void prte_iof_base_stdin_producer(prte_job_t *jdata, const pmix_proc_t *producer)
{
    pmix_proclist_t *p;

    if (feeds(jdata, producer)) {
        return;
    }
    p = PMIX_NEW(pmix_proclist_t);
    PMIX_XFER_PROCID(&p->proc, producer);
    pmix_list_append(&jdata->stdin_producers, &p->super);
    if (jdata->stdin_paused) {
        /* the others were told before this one was known */
        flow_control(jdata, producer, true);
    }
}

void prte_iof_base_stdin_pause(prte_job_t *jdata)
{
    pmix_proclist_t *p;

    if (jdata->stdin_paused) {
        return;
    }
    jdata->stdin_paused = true;
    PMIX_LIST_FOREACH(p, &jdata->stdin_producers, pmix_proclist_t)
    {
        flow_control(jdata, &p->proc, true);
    }
}

void prte_iof_base_stdin_resume(prte_job_t *jdata)
{
    pmix_proclist_t *p;
    prte_job_t *other;
    bool wanted;
    int n;

    if (!jdata->stdin_paused) {
        return;
    }
    jdata->stdin_paused = false;
    PMIX_LIST_FOREACH(p, &jdata->stdin_producers, pmix_proclist_t)
    {
        /* it reads one stdin whichever job it is for, so it cannot go on
         * while another job it feeds is still behind. A daemon is told of
         * each job, and works that out for the tools it relays for */
        wanted = false;
        for (n = 0; n < prte_job_data->size && !wanted && !is_relay(&p->proc); n++) {
            other = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, n);
            wanted = (NULL != other && other->stdin_paused && feeds(other, &p->proc));
        }
        if (!wanted) {
            flow_control(jdata, &p->proc, false);
        }
    }
}

void prte_iof_base_stdin_caught_up(prte_job_t *jdata)
{
    if (!jdata->stdin_behind && pmix_bitmap_is_clear(&jdata->stdin_daemons)) {
        prte_iof_base_stdin_resume(jdata);
    }
}

void prte_iof_base_stdin_daemon(prte_job_t *jdata, pmix_rank_t daemon, bool behind)
{
    if (behind) {
        (void) pmix_bitmap_set_bit(&jdata->stdin_daemons, (int) daemon);
        prte_iof_base_stdin_pause(jdata);
        return;
    }
    /* one that never said it was behind may have no bit to clear */
    if ((int) daemon < pmix_bitmap_size(&jdata->stdin_daemons)) {
        (void) pmix_bitmap_clear_bit(&jdata->stdin_daemons, (int) daemon);
    }
    prte_iof_base_stdin_caught_up(jdata);
}
