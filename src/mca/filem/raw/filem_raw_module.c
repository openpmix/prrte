/*
 * Copyright (c) 2012-2013 Los Alamos National Security, LLC.
 *                         All rights reserved
 * Copyright (c) 2013-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 *
 */

#include "prte_config.h"
#include "constants.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif /* HAVE_UNISTD_H */
#ifdef HAVE_DIRENT_H
#    include <dirent.h>
#endif /* HAVE_DIRENT_H */
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif

#include "src/class/pmix_list.h"
#include "src/event/event-internal.h"

#include "src/util/pmix_argv.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/prte_show_help.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/grpcomm/grpcomm.h"
#include "src/rml/rml.h"
#include "src/mca/state/state.h"
#include "src/runtime/prte_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"
#include "src/util/session_dir.h"

#include "src/mca/filem/base/base.h"
#include "src/mca/filem/filem.h"

#include "filem_raw.h"

static int raw_init(void);
static int raw_finalize(void);
static void raw_fault_handler(const prte_rml_recovery_status_t *status);
static int raw_preposition_files(prte_job_t *jdata, prte_filem_completion_cbfunc_t cbfunc,
                                 void *cbdata);
static int raw_link_local_files(prte_job_t *jdata, prte_app_context_t *app);
static void raw_job_complete(const pmix_nspace_t job);

prte_filem_base_module_t prte_filem_raw_module = {.filem_init = raw_init,
                                                  .filem_finalize = raw_finalize,
                                                  .fault_handler = raw_fault_handler,
                                                  /* we don't use any of the following */
                                                  .put = prte_filem_base_none_put,
                                                  .put_nb = prte_filem_base_none_put_nb,
                                                  .get = prte_filem_base_none_get,
                                                  .get_nb = prte_filem_base_none_get_nb,
                                                  .rm = prte_filem_base_none_rm,
                                                  .rm_nb = prte_filem_base_none_rm_nb,
                                                  .wait = prte_filem_base_none_wait,
                                                  .wait_all = prte_filem_base_none_wait_all,
                                                  /* now the APIs we *do* use */
                                                  .preposition_files = raw_preposition_files,
                                                  .link_local_files = raw_link_local_files,
                                                  .job_complete = raw_job_complete};

static pmix_list_t outbound_files;
static pmix_list_t incoming_files;

static void send_chunk(int fd, short argc, void *cbdata);
static void chunk_delivered(void *cbdata);
static void write_handler(int fd, short event, void *cbdata);
static void archive_stop(prte_filem_raw_incoming_t *in);
static void xfer_check_complete(prte_filem_raw_xfer_t *xfer);

static int raw_init(void)
{
    PMIX_CONSTRUCT(&incoming_files, pmix_list_t);

    /* start a recv to catch any files sent to me */
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_FILEM_BASE,
                  PRTE_RML_PERSISTENT, prte_filem_raw_recv_files, NULL);

    /* if I'm the HNP, start a recv to catch acks sent to me */
    if (PRTE_PROC_IS_MASTER) {
        PMIX_CONSTRUCT(&outbound_files, pmix_list_t);
        PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_FILEM_BASE_RESP,
                      PRTE_RML_PERSISTENT, prte_filem_raw_recv_ack, NULL);
    }

    return PRTE_SUCCESS;
}

static int raw_finalize(void)
{
    pmix_list_item_t *item;

    /* stop the receives before dropping the state they feed. In a
     * --enable-mca-dso build the framework close that follows unloads this
     * component, so a recv left posted here is an RML callback pointing
     * into memory that is about to be unmapped
     */
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_FILEM_BASE);
    if (PRTE_PROC_IS_MASTER) {
        PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_FILEM_BASE_RESP);
    }

    while (NULL != (item = pmix_list_remove_first(&incoming_files))) {
        PMIX_RELEASE(item);
    }
    PMIX_DESTRUCT(&incoming_files);

    if (PRTE_PROC_IS_MASTER) {
        while (NULL != (item = pmix_list_remove_first(&outbound_files))) {
            PMIX_RELEASE(item);
        }
        PMIX_DESTRUCT(&outbound_files);
    }

    return PRTE_SUCCESS;
}

/* Drop a set of departed ranks from what one transfer is owed.
 *
 * A rank at or above the transfer's horizon joined after the broadcast began,
 * never saw its chunks and owes it nothing, so it is skipped.  Below the
 * horizon there are two cases and they need opposite adjustments: a daemon
 * that had already acked is dropped from nrecvd as well, because its ack no
 * longer stands for a daemon of the DVM, while one that had not acked simply
 * stops being expected.
 */
static void credit_departures(prte_filem_raw_xfer_t *xfer,
                              const pmix_rank_t *failed, size_t nfailed)
{
    size_t n;
    int r;

    for (n = 0; n < nfailed; n++) {
        r = (int) failed[n];
        if ((pmix_rank_t) r >= xfer->horizon) {
            /* joined after this broadcast began - it never owed us an ack */
            continue;
        }
        if (pmix_bitmap_is_set_bit(&xfer->acked, r)) {
            /* it took delivery before it died: the file no longer covers
             * this daemon because the daemon is no longer here
             */
            pmix_bitmap_clear_bit(&xfer->acked, r);
            if (0 < xfer->nrecvd) {
                --xfer->nrecvd;
            }
        }
        if (0 < xfer->nexpected) {
            --xfer->nexpected;
        }
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: daemon %s departed - file %s now"
                             " delivered to %u of %u expected",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_VPID_PRINT(failed[n]), xfer->file,
                             (unsigned) xfer->nrecvd, (unsigned) xfer->nexpected));
    }
}

/* A daemon has left the DVM.  Everything a transfer needs to survive that is
 * already in place elsewhere, so this handler has exactly one job: settle the
 * ack accounting for the daemons that are never going to answer.
 *
 *  - The chunks themselves ride xcast, which re-drives its in-flight ops over
 *    the repaired tree, so a daemon whose parent died still receives the rest
 *    of the file, in order, without anything here.
 *  - The acks travel back over RELM (PRTE_RML_RELIABLE_SEND in
 *    send_complete), so an ack in flight through the daemon that died is
 *    re-driven rather than lost.
 *  - What neither of those can supply is an ack from a daemon that is gone.
 *    Nothing else will ever revisit the transfer - completion is driven by
 *    arriving acks - so a file still owing one to the departed daemon would
 *    hang its outbound forever and wedge the job at VM_READY.  Drop the dead
 *    ranks from what is owed here, and let any transfer that is thereby
 *    finished retire.
 *
 * This is deliberately master-only and deliberately silent on the daemons:
 * outbound_files exists only on the master (raw_init constructs it nowhere
 * else), and a daemon's own incoming transfers need no repair.
 */
static void raw_fault_handler(const prte_rml_recovery_status_t *status){
    prte_filem_raw_outbound_t *outbound;
    prte_filem_raw_xfer_t *xfer, *nxt_x;
    pmix_list_item_t *item, *nxt;
    pmix_rank_t *failed;

    if (!PRTE_PROC_IS_MASTER) {
        return;
    }
    /* the local pass is the one that carries the news first, and it is the
     * only one the elastic shrink path drives at all - keying on it means
     * this runs exactly once per departure, on both routes
     */
    if (PRTE_RML_FAULT_SCOPE_LOCAL != status->scope) {
        return;
    }
    /* a revival reaches us through this same entry point with nothing marked
     * failed (prte_rml_revive_routing_tree), and so does a fault notice whose
     * ranks were all already recorded as gone.  Neither owes us anything.
     */
    if (0 == status->failed_ranks.size || NULL == status->failed_ranks.array) {
        return;
    }
    failed = (pmix_rank_t *) status->failed_ranks.array;

    item = pmix_list_get_first(&outbound_files);
    while (item != pmix_list_get_end(&outbound_files)) {
        /* retiring the last xfer of an outbound releases the outbound, so
         * take the next link before touching its contents
         */
        nxt = pmix_list_get_next(item);
        outbound = (prte_filem_raw_outbound_t *) item;
        /* it holds the list being walked */
        PMIX_RETAIN(outbound);
        PMIX_LIST_FOREACH_SAFE(xfer, nxt_x, &outbound->xfers, prte_filem_raw_xfer_t) {
            credit_departures(xfer, failed, status->failed_ranks.size);
            xfer_check_complete(xfer);
        }
        PMIX_RELEASE(outbound);
        item = nxt;
    }
}

/* Do these two specifications name the same source file?
 *
 * A string compare is not enough: "./mesh.dat" and "mesh.dat" are the same
 * file, and two apps of one job may perfectly well name it each way. Read
 * as different files they would look like two files fighting over one
 * delivered name, and the launch would be refused for a collision that
 * does not exist. Fall back to the string compare if either one cannot be
 * stat'd - the open() that follows will produce the real diagnostic.
 */
static bool same_source(const char *one, const char *two)
{
    struct stat sone, stwo;

    if (0 == strcmp(one, two)) {
        return true;
    }
    if (0 != stat(one, &sone) || 0 != stat(two, &stwo)) {
        return false;
    }
    return (sone.st_dev == stwo.st_dev && sone.st_ino == stwo.st_ino);
}

static bool has_suffix(const char *name, const char *suffix)
{
    size_t ln = strlen(name), ls = strlen(suffix);

    return (ln >= ls && 0 == strcmp(name + ln - ls, suffix));
}

/* Classify a file by the suffix at the END of its name. Anything we know
 * how to unpack is unpacked on arrival; everything else is delivered as
 * the bytes it is.
 */
static int32_t suffix_type(const char *name)
{
    if (has_suffix(name, ".tar.gz") || has_suffix(name, ".tgz") ||
        has_suffix(name, ".gz")) {
        return PRTE_FILEM_TYPE_GZIP;
    }
    if (has_suffix(name, ".tar.bz2") || has_suffix(name, ".tbz2") ||
        has_suffix(name, ".tbz") || has_suffix(name, ".bz2") ||
        has_suffix(name, ".bz")) {
        return PRTE_FILEM_TYPE_BZIP;
    }
    if (has_suffix(name, ".tar")) {
        return PRTE_FILEM_TYPE_TAR;
    }
    return PRTE_FILEM_TYPE_FILE;
}

static const char *type_name(int32_t type)
{
    switch (type) {
    case PRTE_FILEM_TYPE_TAR:
        return "TAR";
    case PRTE_FILEM_TYPE_BZIP:
        return "BZIP";
    case PRTE_FILEM_TYPE_GZIP:
        return "GZIP";
    case PRTE_FILEM_TYPE_EXE:
        return "EXE";
    case PRTE_FILEM_TYPE_FILE:
        return "FILE";
    default:
        return "UNKNOWN";
    }
}

/* Retire a transfer from its outbound request, firing the request's
 * completion callback once the last of its transfers is gone.
 *
 * Nothing is kept of it afterwards. Each job's files are broadcast for that
 * job and staged for it alone: a later job naming the same file, even by
 * the same path, may mean different contents, since a name can be reused
 * and a file edited between jobs.
 */
static void xfer_retire(int status, prte_filem_raw_xfer_t *xfer)
{
    prte_filem_raw_outbound_t *outbound = xfer->outbound;

    /* chunks of this file may still be travelling; each holds a reference
     * and will call back.  Say the transfer is over so that none of them
     * restarts a read on it - see chunk_delivered.
     */
    xfer->retired = true;

    /* transfer the status, if not success */
    if (PRTE_SUCCESS != status) {
        outbound->status = status;
    }

    /* this transfer is complete - remove it from list */
    pmix_list_remove_item(&outbound->xfers, &xfer->super);
    PMIX_RELEASE(xfer);

    /* if the list is now empty, then the xfer is complete */
    if (0 == pmix_list_get_size(&outbound->xfers)) {
        /* do the callback */
        if (NULL != outbound->cbfunc) {
            outbound->cbfunc(outbound->status, outbound->cbdata);
        }
        /* release the object */
        pmix_list_remove_item(&outbound_files, &outbound->super);
        PMIX_RELEASE(outbound);
    }
}

/* Has every daemon this file was broadcast to answered for it?
 *
 * The comparison is against the transfer's own frozen "nexpected", not the
 * live prte_process_info.num_daemons: the DVM's size moves underneath a
 * transfer in both directions, and neither direction says anything about
 * who owes an ack for these bytes.  A daemon that joined after the
 * broadcast never saw the chunks (xcast hands a late joiner the ops it
 * missed as already complete), so it will never ack and must not be
 * counted as owing; a daemon that departed is credited by the fault
 * handler, whose arithmetic must not also be racing a num_daemons that
 * may or may not have been decremented yet.
 */
static void xfer_check_complete(prte_filem_raw_xfer_t *xfer)
{
    if (0 <= xfer->fd) {
        /* still reading and broadcasting this file.  An ack cannot mean
         * "delivered" yet - a receiver only acks at EOF - so this is a
         * receiver reporting an error, and retiring the transfer now would
         * leave send_chunk pumping bytes for a file the job has already been
         * told is in place.  The ack that does complete it always arrives
         * after the last chunk went out.
         */
        return;
    }
    if (xfer->nrecvd < xfer->nexpected) {
        return;
    }
    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: xfer complete for file %s status %d",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), xfer->file, xfer->status));
    xfer_retire(xfer->status, xfer);
}

int prte_filem_raw_take_ack(prte_filem_raw_xfer_t *xfer, const pmix_proc_t *sender,
                            const pmix_nspace_t nspace, const char *file, int st)
{
    if (!PMIX_CHECK_NSPACE_STRICT(nspace, xfer->nspace) || 0 != strcmp(file, xfer->file)) {
        return 0;
    }
    /* Only a daemon the file was broadcast to owes an ack for it: one of
     * this DVM, below the horizon taken when the broadcast began. Its rank
     * is its bit in "acked". A higher rank joined afterwards and never saw
     * a chunk of it. */
    if (!PMIX_CHECK_NSPACE_STRICT(sender->nspace, PRTE_PROC_MY_NAME->nspace) ||
        sender->rank >= xfer->horizon) {
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: ack for %s from %s, which it was not sent to - ignored",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), file, PRTE_NAME_PRINT(sender)));
        return -1;
    }
    /* if the status isn't success, record it */
    if (0 != st) {
        xfer->status = st;
    }
    /* record WHICH daemon answered, and count it only the first time it
     * does: a repeated ack for the same file from the same daemon must not
     * be read as another daemon reporting in, or the transfer completes
     * while some daemon still has no copy of the file
     */
    if (!pmix_bitmap_is_set_bit(&xfer->acked, (int) sender->rank)) {
        pmix_bitmap_set_bit(&xfer->acked, (int) sender->rank);
        xfer->nrecvd++;
    }
    return 1;
}

void prte_filem_raw_recv_ack(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                             prte_rml_tag_t tag, void *cbdata)
{
    pmix_list_item_t *item, *itm;
    prte_filem_raw_outbound_t *outbound;
    prte_filem_raw_xfer_t *xfer;
    pmix_nspace_t nspace;
    char *file, *reason = NULL, *host = NULL;
    int st, n, rc, before = PRTE_SUCCESS;
    PRTE_HIDE_UNUSED_PARAMS(status, tag, cbdata);

    /* unpack the file */
    n = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &file, &n, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    /* an ack that doesn't name a file matches nothing and cannot be
     * compared against anything - drop it rather than dereference it
     */
    if (NULL == file) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        return;
    }

    /* the job it is for, and its status */
    n = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &nspace, &n, PMIX_PROC_NSPACE);
    if (PMIX_SUCCESS == rc) {
        n = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &st, &n, PMIX_INT32);
    }
    if (PMIX_SUCCESS == rc) {
        n = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &reason, &n, PMIX_STRING);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        free(file);
        return;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: recvd ack from %s for file %s of job %s status %d",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender), file,
                         PRTE_JOBID_PRINT(nspace), st));

    /* find the corresponding outbound object */
    for (item = pmix_list_get_first(&outbound_files); item != pmix_list_get_end(&outbound_files);
         item = pmix_list_get_next(item)) {
        outbound = (prte_filem_raw_outbound_t *) item;
        for (itm = pmix_list_get_first(&outbound->xfers);
             itm != pmix_list_get_end(&outbound->xfers); itm = pmix_list_get_next(itm)) {
            xfer = (prte_filem_raw_xfer_t *) itm;
            before = xfer->status;
            rc = prte_filem_raw_take_ack(xfer, sender, nspace, file, st);
            if (0 == rc) {
                continue;
            }
            /* say why the job is about to fail - once for the file, as
             * what stops one daemon staging it often stops them all */
            if (0 < rc && PRTE_SUCCESS == before && PRTE_SUCCESS != st &&
                (NULL == reason || '\0' != reason[0])) {
                host = prte_get_proc_hostname(sender);
                prte_show_help_job(prte_get_job_data_object(nspace), "help-prte-filem-raw.txt",
                                   "preload-failed", true, xfer->src,
                                   (NULL == host) ? PRTE_NAME_PRINT(sender) : host,
                                   (NULL == reason) ? prte_strerror(st) : reason);
            }
            if (0 < rc) {
                xfer_check_complete(xfer);
            }
            free(file);
            free(reason);
            return;
        }
    }
    /* no matching xfer found (e.g. the transfer already completed and was
     * retired) - avoid leaking what was unpacked
     */
    free(file);
    free(reason);
}

/* the directory app's relative preload names are read against, or NULL */
static char *preload_dir(prte_app_context_t *app)
{
    char *dir = NULL;

    if (!prte_get_attribute(&app->attributes, PRTE_APP_PRELOAD_DIR, (void **) &dir,
                            PMIX_STRING)) {
        return NULL;
    }
    return dir;
}

static int raw_preposition_files(prte_job_t *jdata,
                                 prte_filem_completion_cbfunc_t cbfunc,
                                 void *cbdata)
{
    prte_app_context_t *app;
    pmix_list_item_t *item, *itm, *itm2;
    prte_filem_base_file_set_t *fs;
    int fd;
    prte_filem_raw_xfer_t *xfer, *xptr;
    int flags, i, j;
    char **files = NULL;
    prte_filem_raw_outbound_t *outbound, *optr;
    char *cptr, *nxt, *filestring;
    pmix_list_t fsets;
    struct stat sbuf;
    bool already_sent;
    prte_job_t *daemons;

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: preposition files for job %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(jdata->nspace)));

    /* only the master ever calls this - and only the master has the
     * bookkeeping it needs, since raw_init builds outbound_files nowhere
     * else. Appending to a list that was never
     * constructed is not a failure that would announce itself.
     */
    if (!PRTE_PROC_IS_MASTER) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_SUPPORTED);
        return PRTE_ERR_NOT_SUPPORTED;
    }

    /* cycle across the app_contexts looking for files or
     * binaries to be prepositioned
     */
    PMIX_CONSTRUCT(&fsets, pmix_list_t);
    for (i = 0; i < jdata->apps->size; i++) {
        if (NULL == (app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, i))) {
            continue;
        }

        if (PRTE_ATTR_IS_TRUE(&app->attributes, PRTE_APP_PRELOAD_BIN)) {
            /* add the executable to our list */
            PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: preload executable %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), app->app));
            fs = PMIX_NEW(prte_filem_base_file_set_t);
            fs->local_target = strdup(app->app);
            fs->local_dir = preload_dir(app);
            fs->target_flag = PRTE_FILEM_TYPE_EXE;
            pmix_list_append(&fsets, &fs->super);
            /* if we are preloading the binary, then the app must be in relative
             * syntax or we won't find it - the binary will be positioned in the
             * session dir, so ensure the app is relative to that location
             */
            cptr = pmix_basename(app->app);
            free(app->app);
            pmix_asprintf(&app->app, "./%s", cptr);
            free(cptr);
            if (NULL == app->app) {
                PRTE_ERROR_LOG(PRTE_ERR_OUT_OF_RESOURCE);
                PMIX_LIST_DESTRUCT(&fsets);
                return PRTE_ERR_OUT_OF_RESOURCE;
            }
            free(app->argv[0]);
            app->argv[0] = strdup(app->app);
            /* the delivered name is what the app will open, relative to
             * the directory it lands in - so it carries no leading "./"
             */
            fs->remote_target = strdup(prte_filem_base_strip_leading_dots(app->app));
            /* ensure the app uses that location as its cwd */
            prte_set_bool_attribute(&app->attributes, PRTE_APP_SSNDIR_CWD, PRTE_ATTR_GLOBAL, true);
        }

        filestring = NULL;
        if (prte_get_attribute(&app->attributes, PRTE_APP_PRELOAD_FILES,
                               (void **) &filestring, PMIX_STRING) &&
            NULL != filestring) {
            files = PMIx_Argv_split(filestring, ',');
            free(filestring);
            /* an empty list splits to nothing at all - there is no file
             * here to position, and files[0] is not ours to read
             */
            if (NULL == files) {
                continue;
            }
            for (j = 0; NULL != files[j]; j++) {
                fs = PMIX_NEW(prte_filem_base_file_set_t);
                fs->local_target = strdup(files[j]);
                fs->local_dir = preload_dir(app);
                /* the archive suffix is at the END of the name, not after
                 * its first dot - "run.v2.tar.gz" is every bit as much a
                 * gzipped tarball as "run.tar.gz", and reading from the
                 * first dot left it a plain file that was never unpacked
                 */
                fs->target_flag = suffix_type(files[j]);
                PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                                     "%s filem:raw: marking file %s as %s",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), files[j],
                                     type_name(fs->target_flag)));
                /* if we are flattening directory trees, then the
                 * remote path is just the basename file name
                 */
                if (prte_filem_raw_flatten_trees) {
                    fs->remote_target = pmix_basename(files[j]);
                } else {
                    /* the file is going to be placed in the working
                     * directory of the processes that asked for it, so the
                     * name it lands under has to be a relative one - we do
                     * not allow positioning of files to absolute locations
                     * due to the potential for unintentional overwriting
                     * of files. A relative specification is preserved as
                     * given, since that is the name the app will use to
                     * open it. An absolute one cannot be: recreating its
                     * source tree ("/home/me/f.dat" -> "./home/me/f.dat")
                     * puts the file somewhere the app never asked for and
                     * scatters directories through the user's working
                     * directory, so it is placed under its basename.
                     */
                    if (pmix_path_is_absolute(files[j])) {
                        fs->remote_target = pmix_basename(files[j]);
                    } else {
                        fs->remote_target = strdup(files[j]);
                    }
                }
                /* strip any leading '.' directories to avoid stepping
                 * above the session dir location - all files will be
                 * relative to that point. Normalize the file set's own
                 * copy, so the name we check for clashes, the name we
                 * broadcast, and the name we hand back to the app are
                 * all one and the same
                 */
                cptr = (char *) prte_filem_base_strip_leading_dots(fs->remote_target);
                if (cptr != fs->remote_target) {
                    nxt = strdup(cptr);
                    free(fs->remote_target);
                    fs->remote_target = nxt;
                }
                pmix_list_append(&fsets, &fs->super);
                /* prep the filename for matching on the remote end */
                free(files[j]);
                files[j] = strdup(fs->remote_target);
            }
            /* replace the app's file list with the revised one so we
             * can find them on the remote end
             */
            filestring = PMIx_Argv_join(files, ',');
            prte_set_attribute(&app->attributes, PRTE_APP_PRELOAD_FILES, PRTE_ATTR_GLOBAL,
                               filestring, PMIX_STRING);
            /* cleanup for the next app */
            PMIx_Argv_free(files);
            free(filestring);
        }
    }
    /* Every delivered name has to be a plain relative path *under* the
     * directory the file lands in. Stripping the leading dot directories
     * above is not enough to guarantee that: a ".." anywhere else in the
     * path ("a/../../f") still steps above the session directory on every
     * node, where the file would be created with O_TRUNC over whatever is
     * already there. Refuse the request rather than honor it.
     */
    for (item = pmix_list_get_first(&fsets); item != pmix_list_get_end(&fsets);
         item = pmix_list_get_next(item)) {
        fs = (prte_filem_base_file_set_t *) item;
        if (NULL == fs->remote_target || '\0' == fs->remote_target[0] ||
            0 == strcmp(fs->remote_target, ".") ||
            prte_filem_base_has_dotdot(fs->remote_target)) {
            prte_show_help_job(jdata, "help-prte-filem-raw.txt", "preload-bad-path", true,
                               fs->local_target);
            PMIX_LIST_DESTRUCT(&fsets);
            if (NULL != cbfunc) {
                cbfunc(PRTE_ERR_BAD_PARAM, cbdata);
            }
            return PRTE_SUCCESS;
        }
        /* from here on the name is only used to find the file */
        if (NULL != fs->local_dir && !pmix_path_is_absolute(fs->local_target)) {
            cptr = pmix_os_path(false, fs->local_dir, fs->local_target, NULL);
            free(fs->local_target);
            fs->local_target = cptr;
        }
    }

    /* Two different files that would be delivered under the same name in
     * the working directory cannot both be delivered - the second would
     * overwrite the first, silently, and whichever app opened that name
     * would get whichever one happened to be staged last. Say so here
     * rather than picking one: this is the same refusal the daemon makes
     * when the name collides with something already in the directory.
     */
    for (item = pmix_list_get_first(&fsets); item != pmix_list_get_end(&fsets);
         item = pmix_list_get_next(item)) {
        fs = (prte_filem_base_file_set_t *) item;
        for (itm = pmix_list_get_next(item); itm != pmix_list_get_end(&fsets);
             itm = pmix_list_get_next(itm)) {
            prte_filem_base_file_set_t *fs2 = (prte_filem_base_file_set_t *) itm;
            if (0 == strcmp(fs->remote_target, fs2->remote_target) &&
                !same_source(fs->local_target, fs2->local_target)) {
                prte_show_help_job(jdata, "help-prte-filem-raw.txt", "preload-name-clash", true,
                                   fs->local_target, fs2->local_target, fs->remote_target);
                PMIX_LIST_DESTRUCT(&fsets);
                if (NULL != cbfunc) {
                    cbfunc(PRTE_ERR_PRELOAD_CONFLICT, cbdata);
                }
                return PRTE_SUCCESS;
            }
        }
    }

    if (0 == pmix_list_get_size(&fsets)) {
        /* nothing to preposition */
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: nothing to preposition",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        if (NULL != cbfunc) {
            cbfunc(PRTE_SUCCESS, cbdata);
        }
        PMIX_DESTRUCT(&fsets);
        return PRTE_SUCCESS;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: found %d files to position",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) pmix_list_get_size(&fsets)));

    /* track the outbound file sets */
    outbound = PMIX_NEW(prte_filem_raw_outbound_t);
    outbound->cbfunc = cbfunc;
    outbound->cbdata = cbdata;
    pmix_list_append(&outbound_files, &outbound->super);

    /* only the HNP should ever call this function - loop thru the
     * fileset and initiate xcast transfer of each file to every
     * daemon
     */
    while (NULL != (item = pmix_list_remove_first(&fsets))) {
        fs = (prte_filem_base_file_set_t *) item;
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: checking prepositioning of file %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), fs->local_target));

        /* Is this file already being transferred for this job - named by
         * two of its apps, or twice by one? Another job's transfer of it is
         * no substitute: each job's files are staged for that job alone.
         */
        already_sent = false;
        for (itm = pmix_list_get_first(&outbound_files);
             !already_sent && itm != pmix_list_get_end(&outbound_files);
             itm = pmix_list_get_next(itm)) {
            optr = (prte_filem_raw_outbound_t *) itm;
            for (itm2 = pmix_list_get_first(&optr->xfers); itm2 != pmix_list_get_end(&optr->xfers);
                 itm2 = pmix_list_get_next(itm2)) {
                xptr = (prte_filem_raw_xfer_t *) itm2;
                if (PMIX_CHECK_NSPACE_STRICT(jdata->nspace, xptr->nspace) &&
                    same_source(fs->local_target, xptr->src) &&
                    0 == strcmp(fs->remote_target, xptr->file)) {
                    already_sent = true;
                }
            }
        }
        if (already_sent) {
            /* no need to send it again */
            PMIX_OUTPUT_VERBOSE((3, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: file %s is already queued for output - ignoring",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), fs->local_target));
            PMIX_RELEASE(item);
            continue;
        }

        /* attempt to open the specified file */
        if (0 > (fd = open(fs->local_target, O_RDONLY))) {
            prte_show_help_job(jdata, "help-prte-filem-raw.txt", "preload-cannot-open", true,
                               fs->local_target, prte_process_info.nodename, strerror(errno));
            PMIX_RELEASE(item);
            /* record the failure and stop queueing further files, but do NOT
             * tear down the outbound here: files already handed to send_chunk
             * still have live events queued on the progress thread, and their
             * xfers hold open fds. Freeing the outbound now would drain those
             * xfers (use-after-free on the queued events, leaked fds) and
             * would also double-drive FILES_POSN_FAILED, since the caller
             * treats our error return as a failure *and* the completion
             * callback would fire again. Instead let the async path report
             * the error: the callback delivers outbound->status once every
             * queued xfer has acked (or immediately below if none were
             * queued).
             */
            outbound->status = PRTE_ERR_FILE_OPEN_FAILURE;
            break;
        }
        /* set the flags to non-blocking */
        if ((flags = fcntl(fd, F_GETFL, 0)) < 0) {
            pmix_output(prte_filem_base_framework.framework_output,
                        "[%s:%d]: fcntl(F_GETFL) failed with errno=%d\n", __FILE__, __LINE__,
                        errno);
        } else {
            flags |= O_NONBLOCK;
            if (fcntl(fd, F_SETFL, flags) < 0) {
                pmix_output(prte_filem_base_framework.framework_output,
                            "[%s:%d]: fcntl(F_GETFL) failed with errno=%d\n", __FILE__, __LINE__,
                            errno);
            }
        }
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: setting up to position file %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), fs->local_target));
        xfer = PMIX_NEW(prte_filem_raw_xfer_t);
        PMIX_LOAD_NSPACE(xfer->nspace, jdata->nspace);
        /* every daemon in the DVM as it stands right now is a target of the
         * broadcast about to start, and is therefore expected to ack.  The
         * set is fixed here rather than re-read as acks arrive - see
         * xfer_check_complete() - and the vpid horizon is taken from the same
         * instant so a daemon that joins later can be told apart from one
         * that was here all along
         */
        xfer->nexpected = prte_process_info.num_daemons;
        daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
        xfer->horizon = (NULL == daemons) ? prte_process_info.num_daemons
                                          : daemons->num_procs;
        /* save the source so we can avoid duplicate transfers */
        xfer->src = strdup(fs->local_target);
        xfer->fd = fd;
        /* carry the source file's permissions along with its bytes - a
         * staged helper script that arrives unreadable or non-executable
         * is not the file the user asked us to deliver. Nothing else in
         * the chunk stream describes the file, so if this is not sent the
         * receiver has to guess, and it used to guess "0600, unless the
         * whole thing was flagged as the executable".
         */
        if (0 == fstat(fd, &sbuf)) {
            xfer->mode = (uint32_t)(sbuf.st_mode & 0777);
        }
        /* remote_target was normalized and validated above - it is already
         * the relative name the receiving daemon is to write it under
         */
        xfer->file = strdup(fs->remote_target);
        xfer->type = fs->target_flag;
        xfer->outbound = outbound;
        pmix_list_append(&outbound->xfers, &xfer->super);
        PRTE_PMIX_THREADSHIFT(xfer, prte_event_base, send_chunk);
        PMIX_RELEASE(item);
    }
    /* a mid-loop break (open failure) can leave entries on fsets, so use
     * PMIX_LIST_DESTRUCT to release any that remain
     */
    PMIX_LIST_DESTRUCT(&fsets);

    /* check to see if anything remains to be sent - the list is empty if
     * every file was a duplicate, or if the very first file failed to open
     */
    if (0 == pmix_list_get_size(&outbound->xfers)) {
        /* capture the status before releasing the outbound: it is a failure
         * only if an open() failed above, success if all were duplicates
         */
        int st = outbound->status;
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: nothing to position (all duplicates or open failed)",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        pmix_list_remove_item(&outbound_files, &outbound->super);
        PMIX_RELEASE(outbound);
        if (NULL != cbfunc) {
            cbfunc(st, cbdata);
        }
        return PRTE_SUCCESS;
    }

    if (0 < pmix_output_get_verbosity(prte_filem_base_framework.framework_output)) {
        pmix_output(0, "%s Files to be positioned:", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
        for (itm2 = pmix_list_get_first(&outbound->xfers);
             itm2 != pmix_list_get_end(&outbound->xfers); itm2 = pmix_list_get_next(itm2)) {
            xptr = (prte_filem_raw_xfer_t *) itm2;
            pmix_output(0, "%s\t%s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), xptr->src);
        }
    }

    return PRTE_SUCCESS;
}

/* read up to len bytes, tolerating short reads and signals - returns the
 * number of bytes actually read (less than len only at EOF), or -1
 */
static ssize_t read_bytes(int fd, char *buf, size_t len)
{
    size_t total = 0;
    ssize_t nb;

    while (total < len) {
        nb = read(fd, &buf[total], len - total);
        if (0 > nb) {
            if (EINTR == errno) {
                continue;
            }
            return -1;
        }
        if (0 == nb) {
            break;
        }
        total += nb;
    }
    return (ssize_t) total;
}

static int write_bytes(int fd, char *buf, size_t len)
{
    size_t total = 0;
    ssize_t nb;

    while (total < len) {
        nb = write(fd, &buf[total], len - total);
        if (0 > nb) {
            if (EINTR == errno) {
                continue;
            }
            return PRTE_ERR_FILE_WRITE_FAILURE;
        }
        total += nb;
    }
    return PRTE_SUCCESS;
}

/* Is what already sits at "dest" byte-for-byte what we were about to put
 * there?
 *
 * This is the test that separates "the file would overwrite itself" from
 * "the file would overwrite the user's data". It answers yes for every way
 * the same staged file can legitimately arrive at the same destination
 * twice - a second app or a second job in this session sharing the working
 * directory, a working directory shared across nodes where another daemon
 * placed the identical bytes, or the user's own copy of the very file they
 * asked us to stage sitting in the directory they launched from. It answers
 * no for anything else, which is then somebody else's data.
 */
static bool same_contents(char *src, int dfd, const char *leaf)
{
    int fsrc, fdest;
    struct stat sbuf, dbuf;
    char sdata[PRTE_FILEM_RAW_COPY_MAX], ddata[PRTE_FILEM_RAW_COPY_MAX];
    ssize_t ns, nd;
    bool same = false;

    if (0 > (fsrc = open(src, O_RDONLY))) {
        return false;
    }
    /* Deliberately follows a symlink at the destination: a link pointing
     * at an identical file is as much "already there" as the file itself.
     * O_NONBLOCK because we have no idea what is sitting there - opening a
     * fifo for reading would otherwise park the progress thread until
     * somebody opened the other end. The fstat below is what actually
     * decides; anything that is not a plain file is simply "not ours".
     */
    if (0 > (fdest = openat(dfd, leaf, O_RDONLY | O_NONBLOCK | O_CLOEXEC))) {
        close(fsrc);
        return false;
    }
    if (0 != fstat(fsrc, &sbuf) || 0 != fstat(fdest, &dbuf) ||
        !S_ISREG(dbuf.st_mode) || sbuf.st_size != dbuf.st_size) {
        goto done;
    }
    while (1) {
        ns = read_bytes(fsrc, sdata, sizeof(sdata));
        nd = read_bytes(fdest, ddata, sizeof(ddata));
        if (0 > ns || 0 > nd || ns != nd) {
            goto done;
        }
        if (0 == ns) {
            /* both hit EOF having matched all the way */
            same = true;
            goto done;
        }
        if (0 != memcmp(sdata, ddata, ns)) {
            goto done;
        }
    }

done:
    close(fsrc);
    close(fdest);
    return same;
}

/* Put a staged file into the working directory the app will run in.
 *
 * A copy, not a symlink: the bytes were written into this node's session
 * directory, which is not a path any other node can resolve (nor one that
 * outlives the DVM), so a link would be dangling for every proc whose
 * working directory is on a shared filesystem written by some other
 * daemon. Copying is also what "preload the files to the remote machine's
 * working directory" has always claimed to do.
 *
 * We refuse to overwrite anything that is not already exactly what we
 * would have written - see same_contents().
 */
static int place_file(const pmix_nspace_t nspace, char *my_dir, char *wdir, char *fname,
                      mode_t sent)
{
    char *src = NULL, *dest = NULL, *tmpname = NULL, *subdir = NULL;
    const char *leaf;
    struct stat sbuf;
    mode_t mode;
    char data[PRTE_FILEM_RAW_COPY_MAX];
    int fsrc = -1, fdest = -1, dfd = -1;
    ssize_t nb;
    int rc = PRTE_SUCCESS;

    src = pmix_os_path(false, my_dir, fname, NULL);
    dest = pmix_os_path(false, wdir, fname, NULL);
    if (NULL == src || NULL == dest) {
        rc = PRTE_ERR_OUT_OF_RESOURCE;
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }

    /* Split the name into the directories it sits under and the file
     * itself, and open the directory once. Everything below works through
     * that descriptor, so every step acts on the directory the name led to
     * when it was opened - see prte_filem_base_open_dir_under() for the
     * rule each directory has to pass. The working directory itself is the
     * user's, and is created as before if it is not there yet - without
     * touching the mode of one that is. */
    leaf = strrchr(fname, '/');
    if (NULL != leaf) {
        subdir = strndup(fname, (size_t) (leaf - fname));
        ++leaf;
        if (NULL == subdir) {
            rc = PRTE_ERR_OUT_OF_RESOURCE;
            PRTE_ERROR_LOG(rc);
            goto cleanup;
        }
    } else {
        leaf = fname;
    }
    if (0 != stat(wdir, &sbuf)) {
        rc = pmix_os_dirpath_create(wdir, S_IRWXU | S_IRWXG | S_IRWXO);
        if (PMIX_SUCCESS != rc && PMIX_ERR_EXISTS != rc) {
            PMIX_ERROR_LOG(rc);
            rc = prte_pmix_convert_status(rc);
            goto cleanup;
        }
        rc = PRTE_SUCCESS;
    }
    dfd = prte_filem_base_open_dir_under(wdir, subdir, S_IRWXU | S_IRWXG | S_IRWXO);
    if (0 > dfd) {
        pmix_output(0, "%s CANNOT PLACE FILE %s: %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), dest,
                    (ELOOP == errno || ENOTDIR == errno)
                        ? "a directory in its path is a symbolic link or not a directory"
                        : (EACCES == errno)
                              ? "a directory in its path belongs to a user and group other than ours"
                              : strerror(errno));
        rc = PRTE_ERR_FILE_OPEN_FAILURE;
        goto cleanup;
    }

    if (0 == fstatat(dfd, leaf, &sbuf, AT_SYMLINK_NOFOLLOW)) {
        if (same_contents(src, dfd, leaf)) {
            PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: %s is already in place at %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), fname, dest));
            goto cleanup;
        }
        prte_show_help(nspace, "help-prte-filem-raw.txt", "preload-collision", true,
                       fname, wdir, prte_process_info.nodename);
        rc = PRTE_ERR_PRELOAD_CONFLICT;
        goto cleanup;
    }

    PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                         "%s filem:raw: placing %s in %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), fname, wdir));

    if (0 > (fsrc = open(src, O_RDONLY))) {
        pmix_output(0, "%s CANNOT ACCESS STAGED FILE %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), src);
        rc = PRTE_ERR_FILE_OPEN_FAILURE;
        goto cleanup;
    }
    /* the placed copy carries the source file's permissions, which are
     * what the user asked us to deliver - a helper script sent 0755 has to
     * arrive executable. A file sent on its own brings them as `sent`
     * (recv_files keeps them: its staged copy has the owner's bits alone);
     * an archive's member, sent 0, has them on its unpacked copy. chmod
     * after the fact because open() would otherwise let this process's
     * umask trim a mode the user chose deliberately.
     */
    mode = S_IRUSR | S_IWUSR;
    if (0 != sent) {
        mode = (sent & 0777) | S_IRUSR | S_IWUSR;
    } else if (0 == fstat(fsrc, &sbuf)) {
        mode = (sbuf.st_mode & 0777) | S_IRUSR | S_IWUSR;
    }
    /* write a temporary alongside the target and rename it into place. The
     * rename is atomic, so a proc never sees a half-written file - which
     * matters when the working directory is shared and several daemons are
     * placing the identical file at the same moment, each under a name of
     * its own (prte_filem_base_open_temp_at).
     */
    if (0 > (fdest = prte_filem_base_open_temp_at(dfd, leaf, mode, &tmpname))) {
        pmix_output(0, "%s CANNOT CREATE A FILE BESIDE %s: %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                    dest, strerror(errno));
        rc = PRTE_ERR_FILE_OPEN_FAILURE;
        goto cleanup;
    }
    while (0 < (nb = read_bytes(fsrc, data, sizeof(data)))) {
        if (PRTE_SUCCESS != (rc = write_bytes(fdest, data, (size_t) nb))) {
            pmix_output(0, "%s FAILED TO WRITE FILE %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), dest);
            goto cleanup;
        }
    }
    if (0 > nb) {
        pmix_output(0, "%s FAILED TO READ STAGED FILE %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), src);
        rc = PRTE_ERR_FILE_READ_FAILURE;
        goto cleanup;
    }
    /* some file systems report a failed write only here */
    nb = close(fdest);
    fdest = -1;
    if (0 != nb) {
        pmix_output(0, "%s FAILED TO WRITE FILE %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), dest);
        rc = PRTE_ERR_FILE_WRITE_FAILURE;
        goto cleanup;
    }
    if (0 != renameat(dfd, tmpname, dfd, leaf)) {
        pmix_output(0, "%s FAILED TO PLACE FILE %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), dest);
        rc = PRTE_ERR_FILE_WRITE_FAILURE;
        goto cleanup;
    }
    free(tmpname);
    tmpname = NULL;

cleanup:
    if (0 <= fsrc) {
        close(fsrc);
    }
    if (0 <= fdest) {
        close(fdest);
    }
    if (NULL != tmpname) {
        /* we never got it into place */
        unlinkat(dfd, tmpname, 0);
        free(tmpname);
    }
    if (0 <= dfd) {
        close(dfd);
    }
    free(subdir);
    free(src);
    free(dest);
    return rc;
}

static int create_link(char *my_dir, char *path, char *link_pt)
{
    char *mypath, *fullname, *basedir;
    struct stat buf;
    int rc = PRTE_SUCCESS;

    /* form the full source path name */
    mypath = pmix_os_path(false, my_dir, link_pt, NULL);
    /* form the full target path name */
    fullname = pmix_os_path(false, path, link_pt, NULL);
    /* there may have been multiple files placed under the
     * same directory, so check for existence first. lstat, not stat: a
     * link left by an earlier job whose session dir is gone answers stat
     * with ENOENT, and symlink() would then fail with EEXIST and abort
     * the launch over a link that is already ours.
     */
    if (0 != lstat(fullname, &buf)) {
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: creating symlink to %s\n\tmypath: %s\n\tlink: %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), link_pt, mypath, fullname));
        /* create any required path to the link location */
        basedir = pmix_dirname(fullname);
        rc = pmix_os_dirpath_create(basedir, S_IRWXU);
        if (PMIX_SUCCESS != rc && PMIX_ERR_EXISTS != rc) {
            PMIX_ERROR_LOG(rc);
            pmix_output(0, "%s Failed to symlink %s to %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        mypath, fullname);
            free(basedir);
            free(mypath);
            free(fullname);
            rc = prte_pmix_convert_status(rc);
            return rc;
        }
        free(basedir);
        /* the directory now exists (freshly created or already present) -
         * clear the PMIX_ERR_EXISTS that dirpath_create may have left in
         * rc, else a successful link is reported to the caller as a failure
         */
        rc = PRTE_SUCCESS;
        /* do the symlink */
        if (0 != symlink(mypath, fullname)) {
            pmix_output(0, "%s Failed to symlink %s to %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        mypath, fullname);
            rc = PRTE_ERROR;
        }
    }
    free(mypath);
    free(fullname);
    return rc;
}

static int raw_link_local_files(prte_job_t *jdata, prte_app_context_t *app)
{
    char *wdir;
    prte_proc_t *proc;
    int i, j, k, rc;
    bool staged;
    bool launching = false;
    prte_filem_raw_incoming_t *inbnd;
    pmix_list_item_t *item;
    char **files = NULL, *bname, *filestring;

    /* The files this app asked us to preload go where the app will look
     * for them: its working directory. odls resolved that immediately
     * before calling us (setup_path, which has already chdir'd there), so
     * app->cwd is the directory every one of this app's procs on this node
     * will start in - whether that is the user's cwd, a -wdir value, or
     * the session directory a --preload-binary/--set-cwd-to-session-dir
     * job runs from. It is a per-app value, so the files are placed once
     * here and serve every local proc of the app.
     */
    wdir = app->cwd;
    if (NULL == wdir) {
        /* we have no idea where the procs will run */
        rc = PRTE_ERR_BAD_PARAM;
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    /* the staged bytes were written in this job's staging directory on
     * this node (see prte_filem_raw_recv_files), so that is where every
     * placement comes from
     */
    if (NULL == prte_process_info.top_session_dir) {
        rc = PRTE_ERR_BAD_PARAM;
        PRTE_ERROR_LOG(rc);
        return rc;
    }

    /* get the list of files this app wants */
    filestring = NULL;
    if (prte_get_attribute(&app->attributes, PRTE_APP_PRELOAD_FILES,
                           (void **) &filestring, PMIX_STRING) &&
        NULL != filestring) {
        files = PMIx_Argv_split(filestring, ',');
        free(filestring);
    }
    if (PRTE_ATTR_IS_TRUE(&app->attributes, PRTE_APP_PRELOAD_BIN)) {
        /* add the app itself to the list */
        bname = pmix_basename(app->app);
        PMIx_Argv_append_nosize(&files, bname);
        free(bname);
    }

    /* if there are no files to link, then ignore this */
    if (NULL == files) {
        return PRTE_SUCCESS;
    }

    /* only do this if we actually have a proc of this app to launch here -
     * there is no reason to touch the user's working directory otherwise
     */
    for (i = 0; i < prte_local_children->size; i++) {
        if (NULL == (proc = (prte_proc_t *) pmix_pointer_array_get_item(prte_local_children, i))) {
            continue;
        }
        if (!PMIX_CHECK_NSPACE(proc->name.nspace, jdata->nspace) ||
            proc->app_idx != app->idx) {
            continue;
        }
        /* ignore children we have already handled */
        if (PRTE_FLAG_TEST(proc, PRTE_PROC_FLAG_ALIVE) ||
            (PRTE_PROC_STATE_INIT != proc->state && PRTE_PROC_STATE_RESTART != proc->state)) {
            continue;
        }
        launching = true;
        break;
    }
    if (!launching) {
        PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                             "%s filem:raw: no procs of app %d to launch for job %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) app->idx,
                             PRTE_JOBID_PRINT(jdata->nspace)));
        PMIx_Argv_free(files);
        return PRTE_SUCCESS;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: placing preloaded files for job %s in %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_JOBID_PRINT(jdata->nspace),
                         wdir));

    /* cycle thru the incoming files - this job's, and only those that
     * were staged in full */
    for (item = pmix_list_get_first(&incoming_files);
         item != pmix_list_get_end(&incoming_files); item = pmix_list_get_next(item)) {
        inbnd = (prte_filem_raw_incoming_t *) item;
        if (!PMIX_CHECK_NSPACE_STRICT(inbnd->nspace, jdata->nspace) || inbnd->failed ||
            inbnd->receiving || NULL == inbnd->dir) {
            continue;
        }
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: checking file %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), inbnd->file));

        /* is this file for this app_context? */
        for (j = 0; NULL != files[j]; j++) {
            if (0 != strcmp(inbnd->file, files[j])) {
                continue;
            }
            /* this must be one of the files we are to place */
            if (NULL == inbnd->link_pts) {
                PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                                     "%s filem:raw: file %s has no link points",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), inbnd->file));
                break;
            }
            for (k = 0; NULL != inbnd->link_pts[k]; k++) {
                /* A preloaded binary is the one thing we link instead of
                 * copy: --preload-binary sets PRTE_APP_SSNDIR_CWD, so the
                 * working directory resolved above is this job's own
                 * session directory on this node - never shared, never
                 * outliving the job - and a link there costs nothing where
                 * a second copy of an executable can cost a great deal.
                 */
                if (PRTE_FILEM_TYPE_EXE == inbnd->type) {
                    rc = create_link(inbnd->dir, wdir, inbnd->link_pts[k]);
                } else {
                    /* a file sent on its own is placed with the mode it
                     * was sent with; an archive's members with their own */
                    rc = place_file(jdata->nspace, inbnd->dir, wdir,
                                    inbnd->link_pts[k],
                                    (PRTE_FILEM_TYPE_FILE == inbnd->type) ?
                                        (mode_t) inbnd->mode : 0);
                }
                if (PRTE_SUCCESS != rc) {
                    if (PRTE_ERR_PRELOAD_CONFLICT != rc) {
                        /* the collision already said its piece */
                        PRTE_ERROR_LOG(rc);
                    }
                    PMIx_Argv_free(files);
                    return rc;
                }
            }
            break;
        }
    }
    /* Every file this app asked for should have arrived - the HNP does not
     * advance the job past pre-positioning until every daemon has acked
     * every file. If one is missing, the app is about to start in a
     * directory that does not contain a file it was promised, and the only
     * symptom would be the app failing to open it. Say which one instead.
     */
    for (j = 0; NULL != files[j]; j++) {
        inbnd = prte_filem_raw_find_incoming(jdata->nspace, files[j]);
        staged = (NULL != inbnd && !inbnd->failed && !inbnd->receiving);
        if (!staged) {
            prte_show_help_job(jdata, "help-prte-filem-raw.txt", "preload-not-staged", true,
                               files[j], prte_process_info.nodename);
            PMIx_Argv_free(files);
            return PRTE_ERR_FILE_OPEN_FAILURE;
        }
    }
    PMIx_Argv_free(files);
    return PRTE_SUCCESS;
}

static void send_chunk(int xxx, short argc, void *cbdata)
{
    prte_filem_raw_xfer_t *rev = (prte_filem_raw_xfer_t *) cbdata;
    int fd = rev->fd;
    unsigned char data[PRTE_FILEM_RAW_CHUNK_MAX];
    int32_t numbytes;
    int rc;
    pmix_data_buffer_t chunk;
    PRTE_HIDE_UNUSED_PARAMS(xxx, argc);

    PMIX_ACQUIRE_OBJECT(rev);

    /* read up to the fragment size */
    numbytes = read(fd, data, sizeof(data));

    if (numbytes < 0) {
        /* either we have a connection error or it was a non-blocking read */

        /* non-blocking, retry */
        if (EAGAIN == errno || EINTR == errno) {
            PMIX_POST_OBJECT(rev);
            prte_event_add(&rev->ev, 0);
            return;
        }

        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw:read error %s(%d) on file %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             strerror(errno), errno, rev->file));

        /* Un-recoverable error. Allow the code to flow as usual in order to
         * to send the zero bytes message up the stream, and then close the
         * file descriptor and delete the event. Record the failure, though:
         * the receivers cannot tell a truncated file from a complete one
         * and will happily ack it as staged, so this is the only place that
         * knows the bytes the app was promised never left this node.
         */
        prte_show_help_job(prte_get_job_data_object(rev->nspace), "help-prte-filem-raw.txt",
                           "preload-cannot-read", true, rev->src, prte_process_info.nodename,
                           strerror(errno));
        rev->status = PRTE_ERR_FILE_READ_FAILURE;
        numbytes = 0;
    }

    /* if job termination has been ordered, just ignore the
     * data and delete the read event. Retire the transfer rather than
     * simply releasing it - the outbound's xfers list still holds it, and
     * releasing it in place leaves that list walking freed memory
     */
    if (prte_dvm_abort_ordered) {
        if (0 <= rev->fd) {
            close(rev->fd);
            rev->fd = -1;
        }
        xfer_retire(PRTE_ERR_JOB_CANCELLED, rev);
        return;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw:read handler sending chunk %d of %d bytes for file %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), rev->nchunk, numbytes, rev->file));

    /* package it for transmission.
     *
     * Every bailout below has to retire the transfer, not just close the
     * fd and walk away: this xfer is the only thing keeping its outbound
     * request alive, no further event is scheduled for it, and the
     * daemons will never ack a file whose chunks stopped arriving. Left
     * on the outbound's list it would hold the completion callback
     * forever and wedge the job at VM_READY.
     */
    PMIX_DATA_BUFFER_CONSTRUCT(&chunk);
    rc = PMIx_Data_pack(NULL, &chunk, &rev->file, 1, PMIX_STRING);
    /* every chunk names the job as well as the file: a file is staged for
     * one job, and two jobs may each be sending a file of the same name */
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &chunk, &rev->nspace, 1, PMIX_PROC_NSPACE);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &chunk, &rev->nchunk, 1, PMIX_INT32);
    }
    /* the receiver has to ask for exactly the bytes that were packed, so
     * it is told how many come first - the last chunk is usually short,
     * and the EOF chunk carries none, so packs nothing after its count */
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &chunk, &numbytes, 1, PMIX_INT32);
    }
    if (PMIX_SUCCESS == rc && 0 < numbytes) {
        rc = PMIx_Data_pack(NULL, &chunk, data, numbytes, PMIX_BYTE);
    }
    /* if it is the first chunk, then add the file type and the
     * permissions - prte_filem_raw_recv_files() unpacks the same */
    if (PMIX_SUCCESS == rc && 0 == rev->nchunk) {
        rc = PMIx_Data_pack(NULL, &chunk, &rev->type, 1, PMIX_INT32);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Data_pack(NULL, &chunk, &rev->mode, 1, PMIX_UINT32);
        }
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        close(fd);
        rev->fd = -1;
        PMIX_DATA_BUFFER_DESTRUCT(&chunk);
        xfer_retire(prte_pmix_convert_status(rc), rev);
        return;
    }

    /* Goes to all daemons, and we ask to be told when it got there.
     *
     * The reference is what makes that callback safe: this transfer can be
     * retired - by an error ack, by an aborting DVM, by the fault handler -
     * while chunks it broadcast are still travelling, and the callback for
     * one of those would otherwise land on freed memory.  Each in-flight
     * chunk holds one, and chunk_delivered gives it back.
     */
    PMIX_RETAIN(rev);
    rc = prte_grpcomm_xcast_nb(PRTE_RML_TAG_FILEM_BASE, &chunk, chunk_delivered, rev);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_RELEASE(rev);
        PMIX_DATA_BUFFER_DESTRUCT(&chunk);
        close(fd);
        rev->fd = -1;
        xfer_retire(rc, rev);
        return;
    }
    PMIX_DATA_BUFFER_DESTRUCT(&chunk);
    rev->nchunk++;
    rev->inflight++;

    /* if num_bytes was zero, then we need to terminate the event
     * and close the file descriptor
     */
    if (0 == numbytes) {
        close(fd);
        rev->fd = -1;
        /* a daemon that could not stage the file has said so as soon as it
         * found out, which may be before now - and if they all have, no ack
         * is still to come that would end the transfer */
        xfer_check_complete(rev);
        return;
    }

    /* Read on only while this file has fewer than the window's worth of
     * chunks still travelling.  Nothing else limits how far ahead of
     * delivery this loop can run: the file-level ack cannot gate it (a
     * daemon sends that once, at EOF), and re-arming with prte_event_active
     * does not even return to the event loop's poll, so the whole file
     * would be read, compressed and queued without the progress thread
     * servicing anything at all.  See the flow-control commentary on
     * prte_filem_raw_xfer_t.
     */
    if (rev->inflight >= prte_filem_raw_chunk_window) {
        rev->paused = true;
        return;
    }
    /* restart the read event */
    rev->pending = true;
    PMIX_POST_OBJECT(rev);
    prte_event_active(&rev->ev, PRTE_EV_WRITE, 1);
}

/* One broadcast chunk has reached every daemon in the DVM.
 *
 * Fires on the progress thread from grpcomm's completion path, so it may
 * simply restart a read the window had stopped - but only if the transfer
 * is still running.  A transfer that has been retired still owes this
 * callback its reference; it just has nothing left to read.
 */
static void chunk_delivered(void *cbdata)
{
    prte_filem_raw_xfer_t *rev = (prte_filem_raw_xfer_t *) cbdata;

    if (0 < rev->inflight) {
        rev->inflight--;
    }
    if (rev->paused && !rev->retired && 0 <= rev->fd &&
        rev->inflight < prte_filem_raw_chunk_window) {
        rev->paused = false;
        rev->pending = true;
        PMIX_POST_OBJECT(rev);
        prte_event_active(&rev->ev, PRTE_EV_WRITE, 1);
    }
    PMIX_RELEASE(rev);
}

/* Tell the master how this file fared here, and if badly, why: "reason" is
 * NULL where the status says all there is to say, and empty where the user
 * has been told already */
static void send_complete(char *file, const pmix_nspace_t nspace, int status, const char *reason)
{
    pmix_data_buffer_t *buf;
    pmix_nspace_t job;
    int rc;

    PMIX_LOAD_NSPACE(job, nspace);
    PMIX_DATA_BUFFER_CREATE(buf);
    rc = PMIx_Data_pack(NULL, buf, &file, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, &job, 1, PMIX_PROC_NSPACE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    rc = PMIx_Data_pack(NULL, buf, &status, 1, PMIX_INT32);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, buf, &reason, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    /* send this reliably: the ack is the only thing that retires a transfer
     * on the master, and a plain send that is in flight through a daemon
     * which then dies is simply dropped - leaving the master waiting on an
     * ack this daemon believes it has already given, and the job wedged at
     * VM_READY.  RELM re-drives it over the repaired tree.
     */
    PRTE_RML_RELIABLE_SEND(rc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_FILEM_BASE_RESP);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }
}

/* This is a little tricky as the name of the archive doesn't
 * necessarily have anything to do with the paths inside it -
 * so the link points come from the archive's listing
 */
static void link_archive(prte_filem_raw_incoming_t *inbnd, char **members)
{
    size_t len;
    int n;

    /* because app_contexts might share part or all of a
     * directory tree, but link to different files, we
     * have to link to each individual file
     */
    for (n = 0; NULL != members && NULL != members[n]; n++) {
        PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                             "%s filem:raw: path %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             members[n]));
        len = strlen(members[n]);
        /* ignore directories */
        if ('/' == members[n][len - 1]) {
            PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: path %s is a directory - ignoring it",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), members[n]));
            continue;
        }
        /* ignore specific useless directory trees */
        if (NULL != strstr(members[n], ".deps")) {
            PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: path %s includes .deps - ignoring it",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), members[n]));
            continue;
        }
        PMIX_OUTPUT_VERBOSE((10, prte_filem_base_framework.framework_output,
                             "%s filem:raw: adding path %s to link points",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), members[n]));
        PMIx_Argv_append_nosize(&inbnd->link_pts, members[n]);
    }
}

/* Drop whatever this record holds of a transfer: its descriptor, the
 * chunks queued for it and the link points of what it last staged. The
 * event is left alone - it is set once, by the constructor, and a pending
 * one just finds nothing to write. */
static void incoming_reset(prte_filem_raw_incoming_t *in)
{
    pmix_list_item_t *item;

    if (0 <= in->fd) {
        close(in->fd);
        in->fd = -1;
    }
    while (NULL != (item = pmix_list_remove_first(&in->outputs))) {
        PMIX_RELEASE(item);
    }
    PMIx_Argv_free(in->link_pts);
    in->link_pts = NULL;
    in->receiving = false;
    archive_stop(in);
}

/* This daemon could not stage the file. The record stays, marked, so the
 * rest of the file's chunks are dropped against it, and the master hears
 * why. */
static void incoming_failed(prte_filem_raw_incoming_t *in, int status, const char *reason)
{
    incoming_reset(in);
    in->failed = true;
    send_complete(in->file, in->nspace, status, reason);
}

/* tar has finished with the record: drop our reference to it. Cleared by
 * hand, since PMIX_RELEASE clears the pointer only when it frees the object,
 * and prte_child holds its own until the exit callback returns. */
static void archive_done(prte_filem_raw_incoming_t *sink)
{
    prte_child_t *c = sink->unpack;

    sink->unpack = NULL;
    if (NULL != c) {
        PMIX_RELEASE(c);
    }
}

/* An archive is handled by tar, run without a shell and read from events,
 * so a large one does not hold up this daemon: first its listing, "tar
 * tf", which says what extracting it would write and then supplies the
 * link points; then, if every member stays below the directory it is
 * unpacked in, "tar x" in that directory. */
static void archive_extracted(prte_child_t *child, void *cbdata)
{
    prte_filem_raw_incoming_t *sink = (prte_filem_raw_incoming_t *) cbdata;

    archive_done(sink);
    if (!prte_child_succeeded(child->status)) {
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: unpacking %s failed: status %d",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sink->file, child->status));
        PRTE_ERROR_LOG(PRTE_ERROR);
        incoming_failed(sink, PRTE_ERR_FILE_WRITE_FAILURE, "tar could not unpack it");
        return;
    }
    /* setup the link points */
    link_archive(sink, sink->members);
    PMIx_Argv_free(sink->members);
    sink->members = NULL;
    send_complete(sink->file, sink->nspace, PRTE_SUCCESS, NULL);
}

static void archive_member(prte_child_t *child, const char *line, void *cbdata)
{
    prte_filem_raw_incoming_t *sink = (prte_filem_raw_incoming_t *) cbdata;

    /* a member's name cut short is not the name tar would write */
    if (child->line_was_cut) {
        sink->members_cut = true;
        return;
    }
    /* a bare newline names no member */
    if ('\0' != line[0]) {
        PMIx_Argv_append_nosize(&sink->members, line);
    }
}

static void archive_listed(prte_child_t *child, void *cbdata)
{
    prte_filem_raw_incoming_t *sink = (prte_filem_raw_incoming_t *) cbdata;
    char *argv[4];
    prte_child_opts_t opts;
    const char *bad;
    int rc;

    archive_done(sink);
    /* a listing that failed tells us nothing about what extracting the
     * archive would write, so it is not extracted */
    if (!prte_child_succeeded(child->status) || sink->members_cut) {
        PRTE_ERROR_LOG(PRTE_ERR_FILE_READ_FAILURE);
        incoming_failed(sink, PRTE_ERR_FILE_WRITE_FAILURE, "tar could not list what is in it");
        return;
    }
    if (!prte_filem_base_archive_members_ok(sink->members, &bad)) {
        /* about the job that sent it: the master tells whoever asked for
         * that job */
        prte_show_help(sink->nspace, "help-prte-filem-raw.txt", "preload-archive-refused", true,
                       sink->file, bad, prte_process_info.nodename);
        incoming_failed(sink, PRTE_ERR_FILE_WRITE_FAILURE, "");
        return;
    }

    argv[0] = "tar";
    if (PRTE_FILEM_TYPE_TAR == sink->type) {
        argv[1] = "xf";
    } else if (PRTE_FILEM_TYPE_BZIP == sink->type) {
        argv[1] = "xjf";
    } else if (PRTE_FILEM_TYPE_GZIP == sink->type) {
        argv[1] = "xzf";
    } else {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        incoming_failed(sink, PRTE_ERR_FILE_WRITE_FAILURE, prte_strerror(PRTE_ERR_BAD_PARAM));
        return;
    }
    /* by its full path: tar starts in the staging directory, not beside
     * the archive */
    argv[2] = sink->fullpath;
    argv[3] = NULL;
    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: unpacking %s in %s with tar %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sink->file, sink->dir, argv[1]));

    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.cwd = sink->dir;
    opts.output = PRTE_CHILD_OUTPUT_NONE;
    opts.stderr_to = PRTE_CHILD_STDERR_INHERIT;
    opts.exit_fn = archive_extracted;
    opts.cbdata = sink;
    if (PRTE_SUCCESS != (rc = prte_child_start(&opts, &sink->unpack))) {
        PRTE_ERROR_LOG(rc);
        incoming_failed(sink, PRTE_ERR_FILE_WRITE_FAILURE, prte_strerror(rc));
    }
}

static int list_archive(prte_filem_raw_incoming_t *sink)
{
    char *argv[] = {"tar", "tf", sink->fullpath, NULL};
    prte_child_opts_t opts;

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: listing archive %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sink->fullpath));
    PMIx_Argv_free(sink->members);
    sink->members = NULL;
    sink->members_cut = false;

    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.output = PRTE_CHILD_OUTPUT_LINES;
    /* longer than any name the system can open */
    opts.max_output = 4 * PRTE_PATH_MAX;
    opts.stderr_to = PRTE_CHILD_STDERR_INHERIT;
    opts.line_fn = archive_member;
    opts.exit_fn = archive_listed;
    opts.cbdata = sink;
    return prte_child_start(&opts, &sink->unpack);
}

/* Stop the tar of a record being reset or released. It will not call back. */
static void archive_stop(prte_filem_raw_incoming_t *in)
{
    if (NULL != in->unpack) {
        prte_child_disown(in->unpack);
        prte_child_signal(in->unpack, SIGTERM);
        archive_done(in);
    }
    PMIx_Argv_free(in->members);
    in->members = NULL;
    in->members_cut = false;
}

prte_filem_raw_incoming_t *prte_filem_raw_find_incoming(const pmix_nspace_t nspace,
                                                        const char *file)
{
    prte_filem_raw_incoming_t *ptr;

    PMIX_LIST_FOREACH(ptr, &incoming_files, prte_filem_raw_incoming_t) {
        if (PMIX_CHECK_NSPACE_STRICT(nspace, ptr->nspace) && 0 == strcmp(file, ptr->file)) {
            return ptr;
        }
    }
    return NULL;
}

char *prte_filem_raw_stage_dir(const pmix_nspace_t nspace)
{
    const char *name;
    char *dir;

    if (NULL == prte_process_info.top_session_dir) {
        return NULL;
    }
    name = PRTE_LOCAL_JOBID_PRINT(nspace);
    if (NULL == name || '\0' == name[0] || NULL != strchr(name, '/') ||
        0 == strcmp(name, ".") || 0 == strcmp(name, "..")) {
        return NULL;
    }
    dir = pmix_os_path(false, prte_process_info.top_session_dir, "preload", name, NULL);
    return dir;
}

void prte_filem_raw_recv_files(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                               prte_rml_tag_t tag, void *cbdata)
{
    char *file, *tail, *tmp;
    int32_t nchunk, n, nbytes;
    unsigned char data[PRTE_FILEM_RAW_CHUNK_MAX];
    int rc;
    prte_filem_raw_output_t *output;
    prte_filem_raw_incoming_t *incoming;
    int32_t type = PRTE_FILEM_TYPE_UNKNOWN;
    uint32_t mode = 0;
    mode_t staged;
    int err = 0;
    pmix_nspace_t nspace;
    PRTE_HIDE_UNUSED_PARAMS(status, tag, cbdata);

    /* A file's chunks are broadcast, and grpcomm hands a broadcast to its
     * tag as a message from this daemon itself - nothing else sends here. */
    if (!PMIX_CHECK_PROCID_STRICT(sender, PRTE_PROC_MY_NAME)) {
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: file chunk sent directly by %s - ignored",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_NAME_PRINT(sender)));
        return;
    }

    /* unpack the data - see send_chunk() for the order */
    n = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &file, &n, PMIX_STRING);
    if (PMIX_SUCCESS != rc || NULL == file) {
        /* we cannot name the file, and an ack that names no file matches
         * nothing on the HNP - there is nothing useful to report
         */
        PMIX_ERROR_LOG(PMIX_SUCCESS == rc ? PMIX_ERR_BAD_PARAM : rc);
        return;
    }
    n = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &nspace, &n, PMIX_PROC_NSPACE);
    if (PMIX_SUCCESS != rc) {
        /* nor can we say whose it is, and the HNP keys its acks by job */
        PMIX_ERROR_LOG(rc);
        free(file);
        return;
    }
    /* the sender is supposed to have forced this name relative to the
     * staging directory - refuse it if it is empty, absolute or steps
     * above, rather than truncating whatever sits at the resulting path
     */
    if ('\0' == file[0] || '/' == file[0] || prte_filem_base_has_dotdot(file)) {
        PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
        send_complete(file, nspace, PRTE_ERR_BAD_PARAM, NULL);
        free(file);
        return;
    }
    n = 1;
    rc = PMIx_Data_unpack(NULL, buffer, &nchunk, &n, PMIX_INT32);
    if (PMIX_SUCCESS == rc) {
        /* send_chunk() states the count ahead of the bytes - an unpack
         * must ask for exactly what was packed. A count of zero is the end
         * of the file. */
        n = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &nbytes, &n, PMIX_INT32);
    }
    if (PMIX_SUCCESS == rc &&
        (0 > nchunk || 0 > nbytes || PRTE_FILEM_RAW_CHUNK_MAX < nbytes)) {
        rc = PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_SUCCESS == rc && 0 < nbytes) {
        rc = PMIx_Data_unpack(NULL, buffer, data, &nbytes, PMIX_BYTE);
    }
    /* the first chunk also says what the file is and its permissions */
    if (PMIX_SUCCESS == rc && 0 == nchunk) {
        n = 1;
        rc = PMIx_Data_unpack(NULL, buffer, &type, &n, PMIX_INT32);
        if (PMIX_SUCCESS == rc) {
            n = 1;
            rc = PMIx_Data_unpack(NULL, buffer, &mode, &n, PMIX_UINT32);
        }
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        send_complete(file, nspace, prte_pmix_convert_status(rc), NULL);
        free(file);
        return;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s filem:raw: received chunk %d for file %s of job %s containing %d bytes",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), nchunk, file,
                         PRTE_JOBID_PRINT(nspace), nbytes));

    incoming = prte_filem_raw_find_incoming(nspace, file);

    if (0 != nchunk) {
        /* A later chunk belongs to the transfer its first chunk started,
         * and to nothing else: with no such transfer under way - none ever
         * began here, it was refused, or its end was already queued -
         * there is nothing to add it to. */
        if (NULL == incoming || !incoming->receiving) {
            PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: chunk %d of %s for job %s is not part of a"
                                 " transfer under way - dropped",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), nchunk, file,
                                 PRTE_JOBID_PRINT(nspace)));
            free(file);
            return;
        }
    } else {
        /* the first chunk starts the transfer afresh: whatever an earlier
         * one left - a descriptor, chunks not yet written, a refusal - is
         * dropped, and the file is staged again from the beginning */
        if (NULL == incoming) {
            PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: adding file %s of job %s to incoming list",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), file,
                                 PRTE_JOBID_PRINT(nspace)));
            incoming = PMIX_NEW(prte_filem_raw_incoming_t);
            incoming->file = strdup(file);
            PMIX_LOAD_NSPACE(incoming->nspace, nspace);
            pmix_list_append(&incoming_files, &incoming->super);
        } else {
            incoming_reset(incoming);
        }
        incoming->failed = false;
        incoming->type = type;
        /* the sender's permissions, less anything that would stop us
         * writing the file we are about to write - which is what the copy
         * placed in the working directory is given
         */
        incoming->mode = (mode & 0777) | S_IRUSR | S_IWUSR;

        /* Each job's files are staged in a directory of that job's own,
         * below the top session directory. The session dir is ours;
         * everything under it is composed from the job's name and the
         * file's, so walk it without following a symlink. */
        free(incoming->dir);
        incoming->dir = prte_filem_raw_stage_dir(nspace);
        if (NULL == incoming->dir) {
            PRTE_ERROR_LOG(PRTE_ERR_BAD_PARAM);
            incoming_failed(incoming, PRTE_ERR_BAD_PARAM, NULL);
            free(file);
            return;
        }
        free(incoming->fullpath);
        incoming->fullpath = pmix_os_path(false, incoming->dir, file, NULL);

        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: opening target file %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), incoming->fullpath));
        /* create the path to the target, if not already existing */
        tmp = pmix_dirname(file);
        tail = NULL;
        if (NULL == tmp || 0 == strcmp(tmp, ".") || 0 == strcmp(tmp, "/")) {
            rc = pmix_asprintf(&tail, "preload/%s", PRTE_LOCAL_JOBID_PRINT(nspace));
        } else {
            rc = pmix_asprintf(&tail, "preload/%s/%s", PRTE_LOCAL_JOBID_PRINT(nspace), tmp);
        }
        free(tmp);
        if (0 > rc) {
            tail = NULL;
        }
        rc = (NULL == tail) ? PMIX_ERR_NOMEM
                            : pmix_os_dirpath_create_under(prte_process_info.top_session_dir,
                                                           tail, S_IRWXU);
        free(tail);
        if (PMIX_SUCCESS != rc && PMIX_ERR_EXISTS != rc) {
            PMIX_ERROR_LOG(rc);
            incoming_failed(incoming, PRTE_ERR_FILE_WRITE_FAILURE, PMIx_Error_string(rc));
            free(file);
            return;
        }
        /* The staged copy itself is given the owner's bits alone; only our
         * own user's jobs may preload, and they run as our own user, so
         * the owner's bits are all the staged copy needs.
         */
        staged = (mode_t) (incoming->mode & S_IRWXU);
        /* open the file descriptor for writing */
        incoming->fd = pmix_os_dirpath_open_file_under(incoming->dir, file,
                                                       O_RDWR | O_CREAT | O_TRUNC, staged);
        if (0 > incoming->fd) {
            err = errno;
            pmix_output(0, "%s CANNOT CREATE FILE %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        incoming->fullpath);
            incoming_failed(incoming, PRTE_ERR_FILE_WRITE_FAILURE, strerror(err));
            free(file);
            return;
        }
        /* open() only applies the mode when it creates the file, and it
         * trims it by our umask, so set it on the descriptor
         */
        if (0 != fchmod(incoming->fd, staged)) {
            PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                                 "%s filem:raw: could not set mode on %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), incoming->fullpath));
        }
        incoming->receiving = true;
    }

    /* create an output object for this data */
    output = PMIX_NEW(prte_filem_raw_output_t);
    if (0 < nbytes) {
        /* don't copy 0 bytes - we just need to pass
         * the zero bytes so the fd can be closed
         * after it writes everything out
         */
        memcpy(output->data, data, nbytes);
    } else {
        /* the end of the file: nothing after it belongs to this transfer */
        incoming->receiving = false;
    }
    output->numbytes = nbytes;

    /* add this data to the write list for this fd */
    pmix_list_append(&incoming->outputs, &output->super);

    if (!incoming->pending) {
        /* add the event */
        incoming->pending = true;
        PMIX_POST_OBJECT(incoming);
        prte_event_active(&incoming->ev, PRTE_EV_WRITE, 1);
    }

    /* cleanup */
    free(file);
}

static void write_handler(int fd, short event, void *cbdata)
{
    prte_filem_raw_incoming_t *sink = (prte_filem_raw_incoming_t *) cbdata;
    pmix_list_item_t *item;
    prte_filem_raw_output_t *output;
    int num_written;
    int err = 0;
    PRTE_HIDE_UNUSED_PARAMS(fd, event);

    PMIX_ACQUIRE_OBJECT(sink);

    PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                         "%s write:handler writing data to %d", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         sink->fd));

    /* note that the event is off */
    sink->pending = false;

    while (NULL != (item = pmix_list_remove_first(&sink->outputs))) {
        output = (prte_filem_raw_output_t *) item;
        if (0 == output->numbytes) {
            /* indicates we are to close this stream */
            PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                                 "%s write:handler zero bytes - reporting complete for file %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sink->file));
            /* close the file descriptor */
            if (0 <= sink->fd) {
                close(sink->fd);
                sink->fd = -1;
            }
            /* we are done with this EOF marker - release it so it isn't
             * leaked on the finalize paths below
             */
            PMIX_RELEASE(output);
            if (PRTE_FILEM_TYPE_FILE == sink->type || PRTE_FILEM_TYPE_EXE == sink->type) {
                /* the file itself is the one thing to place, under exactly
                 * the relative name the app will open it by
                 */
                PMIx_Argv_append_nosize(&sink->link_pts, sink->file);
                send_complete(sink->file, sink->nspace, PRTE_SUCCESS, NULL);
            } else {
                /* Unarchive the file. It is unpacked at the root of the
                 * job's staging directory - the same point every link point
                 * is relative to - rather than beside the archive itself:
                 * preloading an archive means "unpack this in my working
                 * directory", so "sub/bundle.tar" must still deliver its
                 * contents at the paths the archive names them by, not under
                 * "sub/".
                 *
                 * The archive is listed first, and is not extracted at all
                 * if any member would land outside that directory: whether
                 * the system's tar refuses such a member is up to that tar.
                 * Both are done by tar, and finish in archive_listed and
                 * archive_extracted; the master hears of the file then.
                 */
                int rc = list_archive(sink);

                if (PRTE_SUCCESS != rc) {
                    PRTE_ERROR_LOG(rc);
                    incoming_failed(sink, PRTE_ERR_FILE_WRITE_FAILURE, prte_strerror(rc));
                }
            }
            return;
        }
        num_written = write(sink->fd, output->data, output->numbytes);
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s write:handler wrote %d bytes to file %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), num_written, sink->file));
        if (num_written < 0) {
            if (EAGAIN == errno || EINTR == errno) {
                /* push this item back on the front of the list */
                pmix_list_prepend(&sink->outputs, item);
                /* leave the write event running so it will call us again
                 * when the fd is ready.
                 */
                sink->pending = true;
                PMIX_POST_OBJECT(sink);
                prte_event_add(&sink->ev, 0);
                return;
            }
            err = errno;
            /* otherwise, something bad happened so all we can do is abort
             * this attempt
             */
            PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                                 "%s write:handler error on write for file %s: %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), sink->file, strerror(err)));
            PMIX_RELEASE(output);
            incoming_failed(sink, PRTE_ERR_FILE_WRITE_FAILURE, strerror(err));
            return;
        } else if (num_written < output->numbytes) {
            /* incomplete write - adjust data to avoid duplicate output */
            memmove(output->data, &output->data[num_written], output->numbytes - num_written);
            /* push this item back on the front of the list */
            pmix_list_prepend(&sink->outputs, item);
            /* leave the write event running so it will call us again
             * when the fd is ready
             */
            sink->pending = true;
            PMIX_POST_OBJECT(sink);
            prte_event_active(&sink->ev, PRTE_EV_WRITE, 1);
            return;
        }
        PMIX_RELEASE(output);
    }
}

/* A job has ended: drop the records of its files, and the directory they
 * were staged in. Every daemon runs this for every job, the master too,
 * whether or not the job had a proc here - its files were staged on every
 * node before its launch said where the procs would go. */
static void raw_job_complete(const pmix_nspace_t job)
{
    prte_filem_raw_incoming_t *ptr, *nxt;
    char *dir, *top;
    int rc;

    PMIX_LIST_FOREACH_SAFE(ptr, nxt, &incoming_files, prte_filem_raw_incoming_t) {
        if (PMIX_CHECK_NSPACE_STRICT(job, ptr->nspace)) {
            pmix_list_remove_item(&incoming_files, &ptr->super);
            PMIX_RELEASE(ptr);
        }
    }
    dir = prte_filem_raw_stage_dir(job);
    if (NULL == dir) {
        return;
    }
    rc = pmix_os_dirpath_destroy(dir, true, NULL);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_OUTPUT_VERBOSE((1, prte_filem_base_framework.framework_output,
                             "%s filem:raw: could not remove %s: %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), dir, PMIx_Error_string(rc)));
    }
    free(dir);
    /* and the directory above, once no other job is using it */
    top = pmix_os_path(false, prte_process_info.top_session_dir, "preload", NULL);
    if (NULL != top) {
        (void) rmdir(top);
        free(top);
    }
}

static void xfer_construct(prte_filem_raw_xfer_t *ptr)
{
    memset(&ptr->ev, 0, sizeof(prte_event_t));
    ptr->fd = -1;
    ptr->mode = S_IRUSR | S_IWUSR;
    ptr->outbound = NULL;
    ptr->pending = false;
    ptr->src = NULL;
    ptr->file = NULL;
    PMIX_LOAD_NSPACE(ptr->nspace, NULL);
    ptr->nchunk = 0;
    ptr->status = PRTE_SUCCESS;
    ptr->inflight = 0;
    ptr->paused = false;
    ptr->retired = false;
    ptr->nexpected = 0;
    ptr->nrecvd = 0;
    PMIX_CONSTRUCT(&ptr->acked, pmix_bitmap_t);
    ptr->horizon = 0;
}
static void xfer_destruct(prte_filem_raw_xfer_t *ptr)
{
    if (ptr->pending) {
        prte_event_del(&ptr->ev);
    }
    PMIX_DESTRUCT(&ptr->acked);
    if (NULL != ptr->src) {
        free(ptr->src);
    }
    if (NULL != ptr->file) {
        free(ptr->file);
    }
}
PMIX_CLASS_INSTANCE(prte_filem_raw_xfer_t,
                    pmix_list_item_t,
                    xfer_construct, xfer_destruct);

static void out_construct(prte_filem_raw_outbound_t *ptr)
{
    PMIX_CONSTRUCT(&ptr->xfers, pmix_list_t);
    ptr->status = PRTE_SUCCESS;
    ptr->cbfunc = NULL;
    ptr->cbdata = NULL;
}
static void out_destruct(prte_filem_raw_outbound_t *ptr)
{
    PMIX_LIST_DESTRUCT(&ptr->xfers);
}
PMIX_CLASS_INSTANCE(prte_filem_raw_outbound_t,
                    pmix_list_item_t,
                    out_construct, out_destruct);

static void in_construct(prte_filem_raw_incoming_t *ptr)
{
    /* set once, here, and only ever activated after: the first chunk of a
     * restaged file may find the event still pending, and an event cannot
     * be set again while it is */
    prte_event_set(prte_event_base, &ptr->ev, -1, PRTE_EV_WRITE, write_handler, ptr);
    ptr->pending = false;
    ptr->receiving = false;
    ptr->failed = false;
    ptr->fd = -1;
    ptr->file = NULL;
    ptr->dir = NULL;
    ptr->fullpath = NULL;
    ptr->mode = S_IRUSR | S_IWUSR;
    PMIX_LOAD_NSPACE(ptr->nspace, NULL);
    ptr->link_pts = NULL;
    PMIX_CONSTRUCT(&ptr->outputs, pmix_list_t);
    ptr->unpack = NULL;
    ptr->members = NULL;
    ptr->members_cut = false;
}
static void in_destruct(prte_filem_raw_incoming_t *ptr)
{
    archive_stop(ptr);
    if (ptr->pending) {
        prte_event_del(&ptr->ev);
    }
    if (0 <= ptr->fd) {
        close(ptr->fd);
    }
    if (NULL != ptr->file) {
        free(ptr->file);
    }
    if (NULL != ptr->fullpath) {
        free(ptr->fullpath);
    }
    free(ptr->dir);
    PMIx_Argv_free(ptr->link_pts);
    PMIX_LIST_DESTRUCT(&ptr->outputs);
}
PMIX_CLASS_INSTANCE(prte_filem_raw_incoming_t,
                    pmix_list_item_t,
                    in_construct, in_destruct);

static void output_construct(prte_filem_raw_output_t *ptr)
{
    ptr->numbytes = 0;
}
PMIX_CLASS_INSTANCE(prte_filem_raw_output_t,
                    pmix_list_item_t,
                    output_construct, NULL);
