/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Access to a job, or a session, by user and group - see PMIx's
 * docs/security-plan.rst.
 *
 * A job has an owner and may name further users and groups allowed to act
 * on it; root and the user this DVM runs as may act on any job. The rule is
 * PMIx's pmix_server_access_check(), and we apply exactly it by keeping our
 * own copies of what it needs - PMIx keeps its own, on its own thread:
 *
 *  - each job's owner and access list, a pmix_access_t on the job object
 *    (jdata->access), loaded with pmix_server_access_load() from the very
 *    info we register the job with;
 *  - each user, a pmix_user_t on prte_pmix_server_globals.users, its groups
 *    looked up when we first meet it - a job it owns, a tool it runs, or a
 *    request it makes - and registered with PMIx then
 *    (PMIx_server_register_resources with PMIX_USERID).
 *
 * When no job or tool of a user is left, we drop its record and deregister
 * it from PMIx, so the two stay in step. Root and our own user never get a
 * record: they pass before anything is looked up, which keeps a DVM of one
 * user - and prterun - exactly as it was.
 *
 * Everything here runs on the PRRTE progress thread. */

#include "prte_config.h"

#include <errno.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "src/class/pmix_list.h"
#include "src/pmix/pmix-internal.h"
#include "src/runtime/prte_globals.h"
#include "src/util/attr.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_runas.h"
#include "src/util/proc_info.h"
#include "src/util/prte_show_help.h"
#    include "src/server/pmix_server_ops.h"
#    include "src/util/pmix_idname.h"

#include "src/prted/pmix/pmix_server_internal.h"

bool prte_pmix_server_requester_uid(const pmix_info_t *info, size_t ninfo, uid_t *uid)
{
    uint32_t id = 0;
    size_t n;

    /* PMIx says who made the request: the process connected to us, or the
     * one a peer of root or of our own user relays it for, as the server
     * that process connected to established it */
    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &id, PMIX_UINT32)) {
                return false;
            }
            *uid = (uid_t) id;
            return true;
        }
    }
    return false;
}

gid_t prte_pmix_server_requester_gid(const pmix_info_t *info, size_t ninfo)
{
    uint32_t gid = 0;
    size_t n;

    /* the group of the process prte_pmix_server_requester_uid names */
    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GRPID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &gid, PMIX_UINT32)) {
                return PRTE_INVALID_GID;
            }
            return (gid_t) gid;
        }
    }
    return PRTE_INVALID_GID;
}

bool prte_pmix_server_relay_permitted(uid_t relay, uid_t origin)
{
    return (relay == origin || prte_pmix_server_privileged(relay));
}

bool prte_pmix_server_is_identity_key(const char *key)
{
    return (PMIx_Check_key(key, PMIX_USERID) || PMIx_Check_key(key, PMIX_GRPID) ||
            PMIx_Check_key(key, PMIX_REQUESTOR_PID));
}

bool prte_pmix_server_is_requester_type_key(const char *key)
{
    return (PMIx_Check_key(key, PMIX_REQUESTOR_IS_TOOL) ||
            PMIx_Check_key(key, PMIX_REQUESTOR_IS_CLIENT));
}

bool prte_pmix_server_privileged(uid_t uid)
{
    return (0 == uid || prte_process_info.euid == uid);
}

uid_t prte_pmix_server_job_owner(prte_job_t *jdata)
{
    uint32_t id, *idptr = &id;

    /* the owner every daemon is told of, then the HNP's own record (a
     * tool's job) - and with none known, our own user stands in, as it
     * does in PMIx */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_UID, (void **) &idptr,
                           PMIX_UINT32)) {
        return (uid_t) id;
    }
    if (PRTE_INVALID_UID != jdata->uid) {
        return jdata->uid;
    }
    return prte_process_info.euid;
}

gid_t prte_pmix_server_job_owner_gid(prte_job_t *jdata)
{
    uint32_t id, *idptr = &id;
    uid_t owner;
    struct passwd pwd, *pwp = NULL;
    char pwbuf[4096];

    /* the group recorded with the owner, as prte_pmix_server_job_owner
     * finds the user - and when none was recorded, the owner's primary
     * group: our own, if the owner is us */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, (void **) &idptr,
                           PMIX_UINT32)) {
        return (gid_t) id;
    }
    if (PRTE_INVALID_GID != jdata->gid) {
        return jdata->gid;
    }
    owner = prte_pmix_server_job_owner(jdata);
    if (owner == prte_process_info.euid) {
        return prte_process_info.egid;
    }
    if (0 == getpwuid_r(owner, &pwd, pwbuf, sizeof(pwbuf), &pwp) && NULL != pwp) {
        return pwp->pw_gid;
    }
    return PRTE_INVALID_GID;
}

int prte_pmix_server_run_as(uid_t me, uid_t owner, bool *change)
{
    *change = false;
    if (owner == me) {
        return PRTE_SUCCESS;
    }
    if (0 == me) {
        /* root can start the job as the user it belongs to - and so it
         * must: started as root, it would act with root's privileges */
        *change = true;
        return PRTE_SUCCESS;
    }
    if (0 == owner) {
        /* root may always act as our user, so a job root asked for may
         * run as us */
        return PRTE_SUCCESS;
    }
    /* we cannot become the owner, and must not run its job as ourselves */
    return PRTE_ERR_PERM;
}

int prte_pmix_server_job_run_as(prte_job_t *jdata, uid_t *uid, gid_t *gid, bool *change)
{
    uint32_t id, *idptr = &id;
    uid_t owner = prte_pmix_server_job_owner(jdata);
    int rc;

    *uid = prte_process_info.euid;
    *gid = prte_process_info.egid;
    rc = prte_pmix_server_run_as(prte_process_info.euid, owner, change);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }
    if (!*change) {
        /* as ourselves - but under the job's group, which may be another of
         * our user's: sites account for work by group, so a user changes
         * group between one job and the next, and the DVM, started before,
         * is still under the first. Root's job on our DVM is different:
         * root's group is not one our user can take, so it runs under ours
         * unless root asked for another */
        if (owner == prte_process_info.euid) {
            if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, (void **) &idptr,
                                   PMIX_UINT32)) {
                *gid = (gid_t) id;
            } else if (PRTE_INVALID_GID != jdata->gid) {
                *gid = jdata->gid;
            }
        } else if (prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID,
                                      (void **) &idptr, PMIX_UINT32)) {
            *gid = (gid_t) id;
        }
        return PRTE_SUCCESS;
    }
    /* the owner's group, as every daemon is told of it - or the HNP's own
     * record. An owner with no group known leaves nothing to run the job
     * under: guessing one could hand it a group it does not have */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, (void **) &idptr,
                           PMIX_UINT32)) {
        *gid = (gid_t) id;
    } else if (PRTE_INVALID_GID != jdata->gid) {
        *gid = jdata->gid;
    } else {
        *change = false;
        return PRTE_ERR_NOT_FOUND;
    }
    *uid = owner;
    return PRTE_SUCCESS;
}

int prte_pmix_server_job_take_group(prte_job_t *jdata)
{
    uint32_t id = 0, *idptr = &id;
    uid_t user = 0;

    if (!prte_get_attribute(&jdata->attributes, PRTE_JOB_REQUESTED_GID, (void **) &idptr,
                            PMIX_UINT32)) {
        return PRTE_SUCCESS;
    }
    /* one the requester is running under already needs no looking up - and
     * might not be found, as the system can let a user into a group its
     * records do not put it in */
    if (jdata->gid != (gid_t) id) {
        /* whoever it is that will run under it */
        user = prte_pmix_server_job_owner(jdata);
        if (0 == user) {
            user = prte_process_info.euid;
        }
        if (!prte_pmix_server_in_group(user, (gid_t) id)) {
            return PRTE_ERR_PERM;
        }
        jdata->gid = (gid_t) id;
    }
    return PRTE_SUCCESS;
}

/* fn(arg) as uid and gid, always in a child (pmix_util_run_as_child), so
 * that the wait for it is bounded by pmix_util_runas_timeout whoever it
 * is for: a path a user named can stall on a filesystem that does not
 * answer as surely opened as ourselves as opened as that user */
static int run_as_child(uid_t uid, gid_t gid, bool want_fd, int (*fn)(void *arg), void *arg)
{
    pmix_data_array_t *groups = NULL;
    gid_t *gids = NULL;
    size_t n, ngids = 0;
    bool change;
    int rc, err;

    /* asked of the kernel rather than read from prte_process_info: what
     * matters is whether this process can become uid, and the record is
     * not made until the process is set up */
    if (PRTE_SUCCESS != prte_pmix_server_run_as(geteuid(), uid, &change)) {
        errno = EPERM;
        return -1;
    }
    if (!change) {
        /* as ourselves - the child changes nothing */
        return pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, want_fd, fn, arg);
    }
    if (PRTE_INVALID_GID == gid) {
        /* guessing a group could hand the open one the user does not have */
        errno = EPERM;
        return -1;
    }
    /* looked up here, since the child may not look anything up */
    if (PMIX_SUCCESS != prte_pmix_server_owner_groups(uid, &groups)) {
        errno = ENOMEM;
        return -1;
    }
    if (NULL != groups && 0 < groups->size) {
        gids = (gid_t *) malloc(groups->size * sizeof(gid_t));
        if (NULL == gids) {
            PMIX_DATA_ARRAY_FREE(groups);
            errno = ENOMEM;
            return -1;
        }
        for (n = 0; n < groups->size; n++) {
            gids[n] = (gid_t) ((uint32_t *) groups->array)[n];
        }
        ngids = groups->size;
    }
    if (NULL != groups) {
        PMIX_DATA_ARRAY_FREE(groups);
    }
    rc = pmix_util_run_as_child(uid, gid, gids, ngids, want_fd, fn, arg);
    err = errno;
    free(gids);
    errno = err;
    return rc;
}

int prte_pmix_server_open_as(uid_t uid, gid_t gid, int (*fn)(void *arg), void *arg)
{
    return run_as_child(uid, gid, true, fn, arg);
}

int prte_pmix_server_work_as(uid_t uid, gid_t gid, int (*fn)(void *arg), void *arg)
{
    return run_as_child(uid, gid, false, fn, arg);
}

void prte_pmix_server_job_user(prte_job_t *jdata, uid_t *uid, gid_t *gid)
{
    uint32_t id, *idptr = &id;

    *uid = prte_process_info.euid;
    *gid = prte_process_info.egid;
    if (NULL == jdata) {
        return;
    }
    *uid = prte_pmix_server_job_owner(jdata);
    if (*uid == prte_process_info.euid) {
        return;
    }
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_OWNER_GID, (void **) &idptr,
                           PMIX_UINT32)) {
        *gid = (gid_t) id;
    } else {
        *gid = jdata->gid;
    }
}

void prte_pmix_server_request_user(const pmix_info_t *info, size_t ninfo, uid_t *uid, gid_t *gid)
{
    if (!prte_pmix_server_requester_uid(info, ninfo, uid)) {
        /* a request we made of ourselves */
        *uid = prte_process_info.euid;
        *gid = prte_process_info.egid;
        return;
    }
    *gid = (*uid == prte_process_info.euid) ? prte_process_info.egid
                                            : prte_pmix_server_requester_gid(info, ninfo);
}

typedef struct {
    pmix_info_t *info;
    size_t ninfo;
} user_msg_t;

static void user_reg_cbfunc(pmix_status_t status, void *cbdata)
{
    user_msg_t *msg = (user_msg_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(status);

    PMIX_INFO_FREE(msg->info, msg->ninfo);
    free(msg);
}

/* Tell PMIx of a user we have made a record of, and the groups we found it
 * in - PMIx never looks them up itself, so these are the groups it judges
 * the user by - or, with a NULL user, that we are done with uid */
static void user_tell_pmix(uid_t uid, const pmix_user_t *user)
{
    user_msg_t *msg;
    pmix_data_array_t da;
    uint32_t id = (uint32_t) uid, *gids = NULL;
    uint16_t n;
    pmix_status_t rc;

    msg = (user_msg_t *) calloc(1, sizeof(user_msg_t));
    if (NULL == msg) {
        return;
    }
    /* no groups found makes no array to send (PMIx will not copy an empty
     * one) - PMIx then keeps no record, and judges the user by the one
     * group each of its requests is made under */
    msg->ninfo = (NULL != user && 0 < user->ngids) ? 2 : 1;
    PMIX_INFO_CREATE(msg->info, msg->ninfo);
    if (NULL == msg->info) {
        free(msg);
        return;
    }
    PMIX_INFO_LOAD(&msg->info[0], PMIX_USERID, &id, PMIX_UINT32);
    if (NULL != user) {
        if (2 == msg->ninfo) {
            gids = (uint32_t *) malloc(user->ngids * sizeof(uint32_t));
            if (NULL == gids) {
                PMIX_INFO_FREE(msg->info, msg->ninfo);
                free(msg);
                return;
            }
            for (n = 0; n < user->ngids; n++) {
                gids[n] = (uint32_t) user->gids[n];
            }
            da.type = PMIX_UINT32;
            da.size = user->ngids;
            da.array = gids;
#ifdef PMIX_USER_GRPIDS
            PMIX_INFO_LOAD(&msg->info[1], PMIX_USER_GRPIDS, &da, PMIX_DATA_ARRAY);
#else
            /* an older PMIx took a user's groups as a PMIX_GRPID array */
            PMIX_INFO_LOAD(&msg->info[1], PMIX_GRPID, &da, PMIX_DATA_ARRAY);
#endif
            free(gids);
        }
        rc = PMIx_server_register_resources(msg->info, msg->ninfo, user_reg_cbfunc, msg);
    } else {
        rc = PMIx_server_deregister_resources(msg->info, msg->ninfo, user_reg_cbfunc, msg);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_INFO_FREE(msg->info, msg->ninfo);
        free(msg);
    }
}

/* our record of uid - made, its groups looked up and PMIx told, if we have
 * none. Never called for root or our own user */
static pmix_user_t *user_get(uid_t uid)
{
    pmix_user_t *user;

    PMIX_LIST_FOREACH (user, &prte_pmix_server_globals.users, pmix_user_t) {
        if (user->uid == uid) {
            return user;
        }
    }
    user = pmix_server_user_create(uid);
    if (NULL != user) {
        (void) pmix_server_user_refresh(user);
        pmix_list_append(&prte_pmix_server_globals.users, &user->super);
        user_tell_pmix(uid, user);
    }
    return user;
}

pmix_status_t prte_pmix_server_owner_groups(uid_t uid, pmix_data_array_t **out)
{
    pmix_user_t *user;
    uint16_t n;

    *out = NULL;
    if (PRTE_INVALID_UID == uid || prte_pmix_server_privileged(uid)) {
        /* root and our own user need no groups */
        return PMIX_SUCCESS;
    }
    user = user_get(uid);
    if (NULL == user) {
        return PMIX_ERR_NOMEM;
    }
    /* Looked up afresh for every job the user owns - PMIx never looks a
     * user's groups up, so a user added to a group is seen from its next
     * job on. A lookup that fails keeps the groups the record had */
    (void) pmix_server_user_refresh(user);
    if (0 == user->ngids) {
        return PMIX_SUCCESS;
    }
    PMIX_DATA_ARRAY_CREATE(*out, user->ngids, PMIX_UINT32);
    if (NULL == *out) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < user->ngids; n++) {
        ((uint32_t *) (*out)->array)[n] = (uint32_t) user->gids[n];
    }
    return PMIX_SUCCESS;
}

bool prte_pmix_server_in_group(uid_t uid, gid_t gid)
{
    pmix_user_t *user;
    bool found = false;
    uint16_t n;

    if (0 == uid) {
        return true;
    }
    if (PRTE_INVALID_UID == uid || PRTE_INVALID_GID == gid) {
        return false;
    }
    if (prte_process_info.euid == uid) {
        /* we keep no record of our own user, so look its groups up for
         * this question alone */
        if (prte_process_info.egid == gid) {
            return true;
        }
        user = pmix_server_user_create(uid);
        if (NULL == user) {
            return false;
        }
        (void) pmix_server_user_refresh(user);
    } else {
        user = user_get(uid);
        if (NULL == user) {
            return false;
        }
        /* membership as the system has it now - see
         * prte_pmix_server_owner_groups */
        (void) pmix_server_user_refresh(user);
    }
    for (n = 0; n < user->ngids; n++) {
        if (user->gids[n] == gid) {
            found = true;
            break;
        }
    }
    if (prte_process_info.euid == uid) {
        PMIX_RELEASE(user);
    }
    return found;
}

void prte_pmix_server_access_user(uid_t uid)
{
    if (PRTE_INVALID_UID != uid && !prte_pmix_server_privileged(uid)) {
        (void) user_get(uid);
    }
}


/* the rule for uid against an owner (and, when valid, one group) alone */
static bool owner_permitted(uid_t uid, uid_t owner, gid_t group)
{
    pmix_access_t acc;
    pmix_user_t *user;
    uint32_t gid = (uint32_t) group;
    pmix_status_t rc;

    user = user_get(uid);
    if (NULL == user) {
        return false;
    }
    pmix_server_access_construct(&acc);
    acc.registered = true;
    acc.source = PMIX_OWNER_REGISTERED;
    acc.uid = owner;
    if (PRTE_INVALID_GID != group) {
        acc.gids = &gid;
        acc.ngids = 1;
    }
    rc = pmix_server_access_check(user, &acc);
    /* the group list was ours, not the struct's */
    acc.gids = NULL;
    acc.ngids = 0;
    pmix_server_access_destruct(&acc);
    return (PMIX_SUCCESS == rc);
}

bool prte_pmix_server_job_permitted(uid_t uid, prte_job_t *jdata)
{
    uid_t owner;
    pmix_user_t *user;

    /* root and our own user, before anything is looked up */
    if (prte_pmix_server_privileged(uid)) {
        return true;
    }
    if (NULL == jdata) {
        /* no job to judge by */
        return false;
    }
    owner = prte_pmix_server_job_owner(jdata);
    if (owner == uid) {
        return true;
    }
    if (NULL == jdata->access) {
        /* not registered here yet - all we know is its owner */
        return owner_permitted(uid, owner, PRTE_INVALID_GID);
    }
    user = user_get(uid);
    if (NULL == user) {
        return false;
    }
    return (PMIX_SUCCESS == pmix_server_access_check(user, (pmix_access_t *) jdata->access));
}

bool prte_pmix_server_request_permitted(const pmix_proc_t *requestor, const pmix_info_t *info,
                                        size_t ninfo, prte_job_t *jdata)
{
    uid_t uid;

    if (!prte_pmix_server_requester_uid(info, ninfo, &uid)) {
        /* PMIx names the requester of every request a client or tool
         * makes, replacing any id it supplied - so a request naming none
         * is one we made of our own PMIx server (prterun forwarding its
         * stdin or a signal), and we are not restricted. Anything else
         * naming none is refused */
        return (NULL != requestor && PMIX_CHECK_PROCID(requestor, PRTE_PROC_MY_NAME));
    }
    return prte_pmix_server_job_permitted(uid, jdata);
}

/* the process a direct modex's info says is asking, or NULL */
static const pmix_proc_t *data_requester(const pmix_info_t *info, size_t ninfo)
{
    size_t n;

    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_REQUESTOR) && PMIX_PROC == info[n].value.type) {
            return info[n].value.data.proc;
        }
    }
    return NULL;
}

static bool names_user(const pmix_info_t *info, size_t ninfo)
{
    size_t n;

    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
            return true;
        }
    }
    return false;
}

pmix_status_t prte_pmix_server_data_permitted(const pmix_info_t *info, size_t ninfo,
                                              prte_job_t *jdata)
{
    const pmix_proc_t *requester;
    uid_t uid;

    if (!names_user(info, ninfo)) {
        /* PMIx names the requester of every one a client or tool makes */
        return PMIX_SUCCESS;
    }
    if (!prte_pmix_server_requester_uid(info, ninfo, &uid)) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    if (NULL == jdata) {
        return prte_pmix_server_privileged(uid) ? PMIX_SUCCESS : PMIX_ERR_NOT_AVAILABLE;
    }
    /* the daemons' own namespace describes the DVM, not anyone's job */
    if (PMIX_CHECK_NSPACE_STRICT(jdata->nspace, PRTE_PROC_MY_NAME->nspace)) {
        return PMIX_SUCCESS;
    }
    requester = data_requester(info, ninfo);
    if (NULL != requester && PMIX_CHECK_NSPACE_STRICT(requester->nspace, jdata->nspace)) {
        return PMIX_SUCCESS;
    }
    if (prte_pmix_server_job_permitted(uid, jdata)) {
        return PMIX_SUCCESS;
    }
    /* a tool's job is never registered, so its owner is all there is */
    if (NULL == jdata->access && !PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_TOOL)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }
    return PMIX_ERR_NO_PERMISSIONS;
}

bool prte_pmix_server_same_requester(const pmix_info_t *a, size_t na,
                                     const pmix_info_t *b, size_t nb)
{
    const pmix_proc_t *pa, *pb;
    uid_t ua = PRTE_INVALID_UID, ub = PRTE_INVALID_UID;

    if (prte_pmix_server_requester_uid(a, na, &ua) != prte_pmix_server_requester_uid(b, nb, &ub) ||
        ua != ub ||
        prte_pmix_server_requester_gid(a, na) != prte_pmix_server_requester_gid(b, nb)) {
        return false;
    }
    pa = data_requester(a, na);
    pb = data_requester(b, nb);
    if (NULL == pa || NULL == pb) {
        return pa == pb;
    }
    return PMIX_CHECK_NSPACE_STRICT(pa->nspace, pb->nspace);
}

bool prte_pmix_server_parent_permitted(const pmix_proc_t *requestor, const pmix_info_t *info,
                                       size_t ninfo, const pmix_proc_t *parent)
{
    uid_t uid;

    /* naming a process of one's own job as the parent is naming oneself */
    if (NULL != requestor && !PMIX_NSPACE_INVALID(parent->nspace) &&
        PMIX_CHECK_NSPACE(parent->nspace, requestor->nspace)) {
        return true;
    }
    /* the DVM itself - the only one that names a parent other than the
     * requester (prte_pmix_xfer_job_info) */
    if (NULL != requestor && PMIX_CHECK_PROCID_STRICT(requestor, PRTE_PROC_MY_NAME)) {
        return true;
    }
    /* anything else makes the job the parent's, and run as the parent
     * job's owner - so it is for that owner, root and our own user. A job
     * not known here is one we cannot judge, which admits only the last
     * two */
    if (!prte_pmix_server_requester_uid(info, ninfo, &uid)) {
        return false;
    }
    return prte_pmix_server_job_owner_permitted(uid, prte_get_job_data_object(parent->nspace));
}

/* May a user act as a job's owner - take one of its ranks, or be the parent
 * of a job of its? The owner, root and our own user. A job's access list
 * grants access to the job, which is a different thing: what is done as the
 * job is done with its owner's identity, and on a root DVM as its owner. */
bool prte_pmix_server_job_owner_permitted(uid_t uid, prte_job_t *jdata)
{
    if (prte_pmix_server_privileged(uid)) {
        return true;
    }
    if (NULL == jdata || PRTE_INVALID_UID == uid) {
        return false;
    }
    return (uid == prte_pmix_server_job_owner(jdata));
}

/* The scheduler's name, and only its own: the scheduler connects to the
 * master alone (_toolconn() refuses the role at any other daemon), and the
 * master refuses every other connection that claims its namespace, at the
 * master or relayed by another daemon, and every relayed request made in
 * that namespace (pmix_server_sched). So on the master a requester of that
 * name is the scheduler's own connection. Compared strictly: an empty
 * namespace or a wildcard rank is a wildcard to PMIX_CHECK_PROCID, and
 * there may be no scheduler at all. */
bool prte_pmix_server_scheduler_nspace(const char *nspace)
{
    return (NULL != nspace &&
            !PMIX_NSPACE_INVALID(prte_pmix_server_globals.scheduler.nspace) &&
            PMIX_CHECK_NSPACE_STRICT(prte_pmix_server_globals.scheduler.nspace, nspace));
}

bool prte_pmix_server_is_scheduler(const pmix_proc_t *proc)
{
    return (NULL != proc && prte_pmix_server_scheduler_nspace(proc->nspace) &&
            proc->rank == prte_pmix_server_globals.scheduler.rank);
}

bool prte_pmix_server_dvm_permitted(const pmix_proc_t *requestor, const pmix_info_t *info,
                                    size_t ninfo)
{
    uid_t uid;

    /* the scheduler - see prte_pmix_server_is_scheduler */
    if (prte_pmix_server_is_scheduler(requestor)) {
        return true;
    }
    if (!prte_pmix_server_requester_uid(info, ninfo, &uid)) {
        /* a request we made of ourselves - see
         * prte_pmix_server_request_permitted */
        return (NULL != requestor && PMIX_CHECK_PROCID(requestor, PRTE_PROC_MY_NAME));
    }
    return prte_pmix_server_dvm_permitted_uid(uid);
}

bool prte_pmix_server_dvm_permitted_uid(uid_t uid)
{
    pmix_user_t *user;

    if (prte_pmix_server_privileged(uid)) {
        return true;
    }
    /* and the users and groups the DVM was started with (--rtos users=,
     * groups= - see prte_pmix_server_access_record_dvm) */
    if (NULL == prte_pmix_server_globals.dvm_access) {
        return false;
    }
    user = user_get(uid);
    if (NULL == user) {
        return false;
    }
    return (PMIX_SUCCESS ==
            pmix_server_access_check(user, (pmix_access_t *) prte_pmix_server_globals.dvm_access));
}

bool prte_pmix_server_grow_permitted_uid(uid_t uid)
{
    /* hosts brought into the DVM change what it consists of, and get the
     * DVM's key: for whoever may change the DVM, as creating a session is.
     * A file of hosts is read as whoever named it, and asks for no more
     * than the hosts it names */
    return prte_pmix_server_dvm_permitted_uid(uid);
}

bool prte_pmix_server_grow_permitted(const pmix_proc_t *requestor, const pmix_info_t *info,
                                     size_t ninfo)
{
    uid_t uid;

    /* the scheduler - see prte_pmix_server_is_scheduler */
    if (prte_pmix_server_is_scheduler(requestor)) {
        return true;
    }
    if (!prte_pmix_server_requester_uid(info, ninfo, &uid)) {
        /* a request we made of ourselves - see
         * prte_pmix_server_request_permitted */
        return (NULL != requestor && PMIX_CHECK_PROCID(requestor, PRTE_PROC_MY_NAME));
    }
    return prte_pmix_server_grow_permitted_uid(uid);
}

void prte_pmix_server_access_release_dvm(void)
{
    if (NULL != prte_pmix_server_globals.dvm_access) {
        pmix_server_access_destruct((pmix_access_t *) prte_pmix_server_globals.dvm_access);
        free(prte_pmix_server_globals.dvm_access);
        prte_pmix_server_globals.dvm_access = NULL;
    }
}

int prte_pmix_server_access_record_dvm(prte_job_t *daemons)
{
    pmix_list_t *cache = NULL;
    prte_info_item_t *kv;
    pmix_info_t *info;
    pmix_access_t *acc;
    size_t n = 0, ninfo = 1;
    uint32_t uid = (uint32_t) prte_process_info.euid;
    pmix_status_t rc;

    /* our own user as the owner, and whatever access list --rtos cached on
     * the DVM's job */
    if (prte_get_attribute(&daemons->attributes, PRTE_JOB_INFO_CACHE, (void **) &cache,
                           PMIX_POINTER) && NULL != cache) {
        PMIX_LIST_FOREACH (kv, cache, prte_info_item_t) {
            if (PMIX_CHECK_KEY(&kv->info, PMIX_ACCESS_PERMISSIONS)) {
                ++ninfo;
            }
        }
    }
    PMIX_INFO_CREATE(info, ninfo);
    if (NULL == info) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    PMIX_INFO_LOAD(&info[n++], PMIX_USERID, &uid, PMIX_UINT32);
    if (NULL != cache) {
        PMIX_LIST_FOREACH (kv, cache, prte_info_item_t) {
            if (PMIX_CHECK_KEY(&kv->info, PMIX_ACCESS_PERMISSIONS)) {
                PMIX_INFO_XFER(&info[n++], &kv->info);
            }
        }
    }
    prte_pmix_server_access_release_dvm();
    acc = (pmix_access_t *) malloc(sizeof(pmix_access_t));
    if (NULL == acc) {
        PMIX_INFO_FREE(info, ninfo);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    pmix_server_access_construct(acc);
    rc = pmix_server_access_load(acc, info, ninfo);
    PMIX_INFO_FREE(info, ninfo);
    if (PMIX_SUCCESS != rc) {
        pmix_server_access_destruct(acc);
        free(acc);
        return prte_pmix_convert_status(rc);
    }
    prte_pmix_server_globals.dvm_access = acc;
    return PRTE_SUCCESS;
}

/* Resolve a comma-separated list of user names and numbers into *ids. A
 * name nobody has is refused (PRTE_ERR_NOT_FOUND), and handed back in
 * *bad for the caller to report - each under its own help topic */
static int resolve_uid_list(const char *list, uint32_t **idsout, size_t *nout, char **bad)
{
    char **names;
    uint32_t *ids;
    size_t n, nnames;
    int rc = PRTE_SUCCESS;

    free(*idsout);
    *idsout = NULL;
    *nout = 0;
    *bad = NULL;
    if (NULL == list) {
        return PRTE_SUCCESS;
    }
    names = PMIx_Argv_split(list, ',');
    nnames = PMIx_Argv_count(names);
    if (0 == nnames) {
        PMIx_Argv_free(names);
        return PRTE_SUCCESS;
    }
    ids = (uint32_t *) malloc(nnames * sizeof(uint32_t));
    if (NULL == ids) {
        PMIx_Argv_free(names);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    for (n = 0; n < nnames; n++) {
        if (PMIX_SUCCESS != pmix_util_uid_from_string(names[n], &ids[n])) {
            *bad = strdup(names[n]);
            rc = PRTE_ERR_NOT_FOUND;
            break;
        }
    }
    PMIx_Argv_free(names);
    if (PRTE_SUCCESS != rc) {
        free(ids);
        return rc;
    }
    *idsout = ids;
    *nout = nnames;
    return PRTE_SUCCESS;
}

int prte_pmix_server_scheduler_uids_resolve(void)
{
    char *bad = NULL;
    int rc;

    rc = resolve_uid_list(prte_pmix_server_globals.scheduler_uids,
                          &prte_pmix_server_globals.sched_uids,
                          &prte_pmix_server_globals.nsched_uids, &bad);
    if (PRTE_ERR_NOT_FOUND == rc) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt",
                       "scheduler-uid-unknown", true, (NULL == bad) ? "" : bad,
                       prte_pmix_server_globals.scheduler_uids);
        rc = PRTE_ERR_SILENT;
    }
    free(bad);
    return rc;
}

char *prte_pmix_server_scheduler_uid_list(void)
{
    char **ids = NULL, *list;
    char num[16];
    size_t n;

    /* root, our own user, then the ones the parameter names */
    snprintf(num, sizeof(num), "0");
    if (PMIX_SUCCESS != pmix_argv_append_unique_nosize(&ids, num)) {
        return NULL;
    }
    snprintf(num, sizeof(num), "%u", (unsigned) prte_process_info.euid);
    if (PMIX_SUCCESS != pmix_argv_append_unique_nosize(&ids, num)) {
        pmix_argv_free(ids);
        return NULL;
    }
    for (n = 0; n < prte_pmix_server_globals.nsched_uids; n++) {
        snprintf(num, sizeof(num), "%u", (unsigned) prte_pmix_server_globals.sched_uids[n]);
        if (PMIX_SUCCESS != pmix_argv_append_unique_nosize(&ids, num)) {
            pmix_argv_free(ids);
            return NULL;
        }
    }
    list = pmix_argv_join(ids, ',');
    pmix_argv_free(ids);
    return list;
}

bool prte_pmix_server_scheduler_permitted(uid_t uid)
{
    size_t n;

    if (prte_pmix_server_privileged(uid)) {
        return true;
    }
    for (n = 0; n < prte_pmix_server_globals.nsched_uids; n++) {
        if ((uint32_t) uid == prte_pmix_server_globals.sched_uids[n]) {
            return true;
        }
    }
    return false;
}

/* Who is asking about session, as an up-call's info says: the scheduler
 * and a request we made of ourselves are decided here, anyone else by
 * their uid - by the rule for managing the session or, if use, the rule
 * for using it */
static bool session_requester_permitted(prte_session_t *session, const pmix_proc_t *requestor,
                                        const pmix_info_t *info, size_t ninfo, bool use)
{
    uid_t uid;

    if (NULL == session) {
        return false;
    }
    /* the scheduler manages every session - it said so when it connected,
     * and requestor is who PMIx says is asking, not a PMIX_REQUESTOR the
     * request names for itself */
    if (prte_pmix_server_is_scheduler(requestor)) {
        return true;
    }
    if (!prte_pmix_server_requester_uid(info, ninfo, &uid)) {
        /* a request we made of ourselves - see
         * prte_pmix_server_request_permitted */
        return (NULL != requestor && PMIX_CHECK_PROCID(requestor, PRTE_PROC_MY_NAME));
    }
    return use ? prte_pmix_server_session_usable_uid(session, uid)
               : prte_pmix_server_session_permitted_uid(session, uid);
}

bool prte_pmix_server_session_permitted(prte_session_t *session, const pmix_proc_t *requestor,
                                        const pmix_info_t *info, size_t ninfo)
{
    return session_requester_permitted(session, requestor, info, ninfo, false);
}

bool prte_pmix_server_session_usable(prte_session_t *session, const pmix_proc_t *requestor,
                                     const pmix_info_t *info, size_t ninfo)
{
    return session_requester_permitted(session, requestor, info, ninfo, true);
}

/* a session with no recorded owner - the default session among them - is
 * ours */
static uid_t session_owner(const prte_session_t *session)
{
    return (PRTE_INVALID_UID == session->owner_uid) ? prte_process_info.euid
                                                    : session->owner_uid;
}

bool prte_pmix_server_session_permitted_uid(prte_session_t *session, uid_t uid)
{
    if (NULL == session) {
        return false;
    }
    /* Managing a session - giving back its nodes or its time, adding to
     * it, cancelling, terminating, pausing or signalling it - is for its
     * owner, root and our own user. Its group's members may use it, but
     * what it holds is the owner's to give back or change. */
    return prte_pmix_server_user_permitted(uid, session_owner(session), PRTE_INVALID_GID);
}

bool prte_pmix_server_session_usable_uid(prte_session_t *session, uid_t uid)
{
    if (NULL == session) {
        return false;
    }
    /* Its group's members may use it too, but only when the group was named
     * for it: the requester's own primary group, filled in when it named
     * none, is often one every user on the system is in, and saying nothing
     * about groups is not asking to share */
    return prte_pmix_server_user_permitted(uid, session_owner(session),
                                           PRTE_FLAG_TEST(session, PRTE_SESSION_FLAG_GROUP_ACCESS)
                                               ? session->owner_gid
                                               : PRTE_INVALID_GID);
}

bool prte_pmix_server_user_permitted(uid_t uid, uid_t owner, gid_t group)
{
    if (PRTE_INVALID_UID == uid) {
        return false;
    }
    if (prte_pmix_server_privileged(uid) || owner == uid) {
        return true;
    }
    /* or a member of the owner's group */
    return owner_permitted(uid, owner, group);
}

/* ------------------------------------------------------------------ */
/* a job's access list                                                 */
/* ------------------------------------------------------------------ */

int prte_pmix_server_access_parse(prte_job_t *jdata, bool group, const char *list)
{
    char **names;
    uint32_t *ids = NULL, *tmp;
    size_t n, nids = 0;
    pmix_data_array_t da, *perms;
    pmix_info_t info;
    pmix_status_t prc;
    int rc = PRTE_SUCCESS;

    if (NULL == list || '\0' == list[0]) {
        return PRTE_ERR_BAD_PARAM;
    }
    /* resolved here, where a name nobody has can still be reported
     * against the command line that gave it */
    names = PMIx_Argv_split(list, ':');
    for (n = 0; NULL != names && NULL != names[n]; n++) {
        tmp = (uint32_t *) realloc(ids, (nids + 1) * sizeof(uint32_t));
        if (NULL == tmp) {
            rc = PRTE_ERR_OUT_OF_RESOURCE;
            break;
        }
        ids = tmp;
        prc = group ? pmix_util_gid_from_string(names[n], &ids[nids])
                    : pmix_util_uid_from_string(names[n], &ids[nids]);
        if (PMIX_SUCCESS != prc) {
            rc = prte_pmix_convert_status(prc);
            break;
        }
        ++nids;
    }
    PMIx_Argv_free(names);
    if (PRTE_SUCCESS == rc && 0 == nids) {
        rc = PRTE_ERR_BAD_PARAM;
    }
    if (PRTE_SUCCESS != rc) {
        free(ids);
        return rc;
    }
    /* carried with the job's info to every daemon, which registers it with
     * PMIx and keeps its own copy (prte_pmix_server_access_record) */
    PMIX_DATA_ARRAY_CREATE(perms, 1, PMIX_INFO);
    if (NULL == perms) {
        free(ids);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    da.type = PMIX_UINT32;
    da.size = nids;
    da.array = ids;
    PMIX_INFO_LOAD(&((pmix_info_t *) perms->array)[0],
                   group ? PMIX_ACCESS_GRPIDS : PMIX_ACCESS_USERIDS, &da, PMIX_DATA_ARRAY);
    free(ids);
    PMIX_INFO_LOAD(&info, PMIX_ACCESS_PERMISSIONS, perms, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(perms);
    pmix_server_cache_job_info(jdata, &info);
    PMIX_INFO_DESTRUCT(&info);
    return PRTE_SUCCESS;
}

pmix_status_t prte_pmix_server_access_record(prte_job_t *jdata, const pmix_info_t *info,
                                             size_t ninfo)
{
    pmix_access_t *acc;

    pmix_status_t rc;

    if (NULL == jdata->access) {
        acc = (pmix_access_t *) malloc(sizeof(pmix_access_t));
        if (NULL == acc) {
            return PMIX_ERR_NOMEM;
        }
        pmix_server_access_construct(acc);
        jdata->access = acc;
    }
    rc = pmix_server_access_load((pmix_access_t *) jdata->access, info, ninfo);
    /* the job's owner is a user we now know */
    if (PMIX_SUCCESS == rc && PMIX_OWNER_UNKNOWN != ((pmix_access_t *) jdata->access)->source) {
        prte_pmix_server_access_user(((pmix_access_t *) jdata->access)->uid);
    }
    return rc;
}

void prte_pmix_server_access_release_job(prte_job_t *jdata)
{
    if (NULL != jdata->access) {
        pmix_server_access_destruct((pmix_access_t *) jdata->access);
        free(jdata->access);
        jdata->access = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* users no longer in use                                              */
/* ------------------------------------------------------------------ */

void prte_pmix_server_access_job_done(const pmix_nspace_t nspace)
{
    prte_job_t *jdata, *other;
    pmix_user_t *user;
    uid_t owner;
    int n;

    jdata = prte_get_job_data_object(nspace);
    if (NULL == jdata) {
        return;
    }
    owner = prte_pmix_server_job_owner(jdata);
    if (prte_pmix_server_privileged(owner)) {
        return;
    }
    /* is anything else of that user's still here? */
    for (n = 0; n < prte_job_data->size; n++) {
        other = (prte_job_t *) pmix_pointer_array_get_item(prte_job_data, n);
        if (NULL == other || other == jdata ||
            PMIX_CHECK_NSPACE_STRICT(other->nspace, PRTE_PROC_MY_NAME->nspace)) {
            continue;
        }
        if (prte_pmix_server_job_owner(other) == owner) {
            return;
        }
    }
    /* no - drop our record of the user, and have PMIx drop its own */
    PMIX_LIST_FOREACH (user, &prte_pmix_server_globals.users, pmix_user_t) {
        if (user->uid == owner) {
            pmix_list_remove_item(&prte_pmix_server_globals.users, &user->super);
            PMIX_RELEASE(user);
            break;
        }
    }
    user_tell_pmix(owner, NULL);
}

/* ------------------------------------------------------------------ */
/* relaying a request                                                  */
/* ------------------------------------------------------------------ */

size_t prte_pmix_server_relay_copy(pmix_info_t *dst, const pmix_info_t *src, size_t nsrc)
{
    size_t n, m = 0;

    /* The identity PMIx gave us for the request - PMIX_USERID, PMIX_GRPID
     * and PMIX_REQUESTOR_PID - goes on as it is: it is the requesting
     * process's, as the server it connected to established it, and no
     * server along the way changes it */
    for (n = 0; NULL != src && n < nsrc; n++) {
        if (PMIX_CHECK_KEY(&src[n], PMIX_REQUESTOR)) {
            /* whom we act for is ours to say, and every caller says it
             * after the copy - a PMIX_REQUESTOR the up-call carried is a
             * claim its sender made, and passing it on would put two
             * requestors in front of the server, of which only one is
             * the process we heard from */
            continue;
        }
        if (prte_pmix_server_is_requester_type_key(src[n].key)) {
            /* PMIx says whether the requester is a tool or a client only
             * on a spawn, and nothing passed on here is one: a type on
             * these requests is the sender's own word, which would reach
             * the server looking like one PMIx gave */
            continue;
        }
        PMIX_INFO_XFER(&dst[m], (pmix_info_t *) &src[n]);
        ++m;
    }
    return m;
}
