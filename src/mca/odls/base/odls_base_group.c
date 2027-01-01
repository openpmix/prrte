/*
 * Copyright (c) 2027      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 *
 * Run a job under another of our user's groups.
 *
 * A job runs under the group its requester uses, or the one it names
 * (prte_pmix_server_job_run_as). When this daemon runs under another, each
 * child has to change group before it executes its application. Root just
 * does (prte_odls_base_set_credentials). Any other user may not: setgid()
 * refuses every group but the one the process runs under. What it may do
 * is give a file it owns to a group it belongs to, mark it set-group-ID,
 * and execute it - so the child executes prte_run_group, from a copy made
 * that way, and that program does the rest (see prte_run_group.c).
 *
 * The copy is made once for each group, and kept until the daemon ends.
 * Where the system can execute an open descriptor, the file is removed as
 * soon as it has been opened, so nothing is left behind however the daemon
 * ends. Where it cannot (macOS), the file stays in our session directory
 * and goes with it.
 *
 * Not every filesystem will do: one mounted "nosuid" ignores the mark. So
 * each place we can write is tried in turn - our session directory, the
 * job's working directory, the user's home directory - and then the
 * system's own sg command. Each is judged by running it and looking at the
 * group that gives, before any of the job's processes is started. When none
 * works, the job is refused: it never runs under a group other than its
 * own.
 */

#include "prte_config.h"
#include "constants.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#    include <sys/xattr.h>
#endif

#include "src/mca/prteinstalldirs/prteinstalldirs.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/runtime/prte_globals.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/util/proc_info.h"
#include "src/util/prte_show_help.h"

#include "src/mca/odls/base/base.h"
#include "src/mca/odls/base/prte_run_group.h"

#if defined(HAVE_FEXECVE) && HAVE_DECL_FEXECVE
#    define GROUP_EXEC_BY_FD 1
#else
#    define GROUP_EXEC_BY_FD 0
#endif

/* longest we let a check of ours run, in seconds: less than the time
 * prte_pmix_server_open_as() gives the whole of it */
#define GROUP_CHECK_TIMEOUT 5

/* digits of the largest limit, and the NUL */
#define GROUP_STACK_DIGITS 24

/* where a copy could not be used, and why - what the user is told. The
 * child that finds out shares it with us */
typedef enum {
    GROUP_WHY_NONE = 0,
    GROUP_WHY_ERRNO,    /* errnum says */
    GROUP_WHY_NOSUID,   /* it ran, and its group was not changed */
    GROUP_WHY_NOT_RUN   /* it could not be run */
} group_why_t;

typedef struct {
    group_why_t why;
    int errnum;
} group_result_t;

typedef struct {
    const char *helper;     /* the installed program, to copy */
    char *path;             /* where the copy goes - a template when it is not kept */
    gid_t gid;
    char **env;
    char **argv;            /* run this, in place of making a copy */
    group_result_t *result; /* shared with the parent */
} group_try_t;

static void grcon(prte_odls_group_t *p)
{
    p->gid = PRTE_INVALID_GID;
    p->fd = -1;
    p->path = NULL;
    p->argv = NULL;
}
static void grdes(prte_odls_group_t *p)
{
    if (0 <= p->fd) {
        close(p->fd);
    }
    if (NULL != p->path) {
        (void) unlink(p->path);
        free(p->path);
    }
    PMIx_Argv_free(p->argv);
}
PMIX_CLASS_INSTANCE(prte_odls_group_t, pmix_list_item_t, grcon, grdes);

/* Execute a copy, by whichever of the two it is known by. Returns only if
 * that failed. Async-signal-safe. */
static void exec_copy(int fd, const char *path, char **argv, char **env)
{
#if GROUP_EXEC_BY_FD
    if (0 <= fd) {
        fexecve(fd, argv, env);
        return;
    }
#else
    PRTE_HIDE_UNUSED_PARAMS(fd);
#endif
    if (NULL != path) {
        execve(path, argv, env);
    }
}

/* Run what would start the job's processes, and have it say what group it
 * was given. In the child of try_fn, which has one thread and may fork and
 * wait as it likes. 0 if it was given the one asked for. */
static int check_runs(group_try_t *t, int fd, char **argv)
{
    pid_t pid = -1, r = -1;
    int status = 0, null = -1;

    pid = fork();
    if (0 > pid) {
        t->result->why = GROUP_WHY_ERRNO;
        t->result->errnum = errno;
        return -1;
    }
    if (0 == pid) {
        /* away from any terminal, so that sg cannot ask for a password */
        (void) setsid();
        null = open("/dev/null", O_RDWR);
        if (0 <= null) {
            (void) dup2(null, 0);
            (void) dup2(null, 1);
            (void) dup2(null, 2);
        }
        /* outlives the exec, and our own parent if it gives up on us */
        (void) alarm(GROUP_CHECK_TIMEOUT);
        if (NULL != t->argv) {
            execve(argv[0], argv, t->env);
        } else {
            exec_copy(fd, t->path, argv, t->env);
        }
        _exit(127);
    }
    do {
        r = waitpid(pid, &status, 0);
    } while (0 > r && EINTR == errno);
    if (r == pid && WIFEXITED(status) && 0 == WEXITSTATUS(status)) {
        return 0;
    }
    t->result->why = (r == pid && WIFEXITED(status) &&
                      PRTE_RG_EXIT_NO_GROUP == WEXITSTATUS(status))
                         ? GROUP_WHY_NOSUID
                         : GROUP_WHY_NOT_RUN;
    return -1;
}

static int copy_file(int in, int out)
{
    char buf[16384] = {0};
    ssize_t n = 0, m = 0, off = 0;

    while (0 != (n = read(in, buf, sizeof(buf)))) {
        if (0 > n) {
            if (EINTR == errno) {
                continue;
            }
            return -1;
        }
        for (off = 0; off < n; off += m) {
            m = write(out, buf + off, (size_t) (n - off));
            if (0 > m) {
                if (EINTR != errno) {
                    return -1;
                }
                m = 0;
            }
        }
    }
    return 0;
}

/* Make the copy, and see that it works. Run in a child, whose wait is
 * bounded: the directory may be on a filesystem that does not answer. It is
 * also the only process that ever holds the copy open for writing - a file
 * that any process holds so cannot be executed, and one held by the daemon
 * would be inherited by whatever its other threads fork. Returns the copy,
 * open for reading. */
static int try_fn(void *arg)
{
    group_try_t *t = (group_try_t *) arg;
    struct stat made = {0}, now = {0};
    char *argv[3] = {NULL};
    int in = -1, out = -1, fd = -1;
    bool named = false;

    argv[0] = (char *) PRTE_RG_HELPER_NAME;
    argv[1] = (char *) PRTE_RG_CHECK;
    argv[2] = NULL;

    if (NULL != t->argv) {
        if (0 != check_runs(t, -1, t->argv)) {
            return -1;
        }
        /* nothing to hold open, but an answer has to be a descriptor */
        return open("/dev/null", O_RDONLY);
    }

    in = open(t->helper, O_RDONLY | O_CLOEXEC);
    if (0 > in) {
        goto syserr;
    }
#if GROUP_EXEC_BY_FD
    out = mkstemp(t->path);
#else
    /* in our own session directory: one left by an earlier try is ours */
    (void) unlink(t->path);
    out = open(t->path, O_WRONLY | O_CREAT | O_EXCL, S_IRWXU);
#endif
    if (0 > out) {
        goto syserr;
    }
    named = true;
    if (0 > fcntl(out, F_SETFD, FD_CLOEXEC) || 0 != copy_file(in, out)) {
        goto syserr;
    }
#ifdef __linux__
    /* a directory can give the files made in it an access list, and setting
     * the mode below would bring its entries into effect. Not every
     * filesystem has them, or keeps them under this name, so the program
     * also checks who is running it */
    (void) fremovexattr(out, "system.posix_acl_access");
#endif
    /* the group first: changing it takes the set-group-ID bit away. The
     * group has to be able to execute the file for the bit to count, and
     * no one else needs to */
    if (0 != fchown(out, (uid_t) -1, t->gid) || 0 != fchmod(out, S_ISGID | S_IRWXU | S_IXGRP) ||
        0 != fstat(out, &made)) {
        goto syserr;
    }
    if (0 != close(out)) {
        out = -1;
        goto syserr;
    }
    out = -1;
    /* not waiting, should it have become something one waits on */
    fd = open(t->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (0 > fd || 0 != fstat(fd, &now)) {
        goto syserr;
    }
    /* others may be able to write in the directory: be sure this is the
     * file we made, which only we can have written */
    if (made.st_dev != now.st_dev || made.st_ino != now.st_ino) {
        errno = ESTALE;
        goto syserr;
    }
#if GROUP_EXEC_BY_FD
    (void) unlink(t->path);
    named = false;
#endif
    if (0 != check_runs(t, fd, argv)) {
        goto failed;
    }
    close(in);
    return fd;

syserr:
    t->result->why = GROUP_WHY_ERRNO;
    t->result->errnum = errno;
failed:
    if (named) {
        (void) unlink(t->path);
    }
    return -1;
}

/* Try one way, and record why it will not do if it will not */
static int try_one(group_try_t *t, const char *where, char **tried)
{
    char *msg = NULL, *tmp = NULL;
    int fd = -1;

    memset(t->result, 0, sizeof(*t->result));
    fd = prte_pmix_server_open_as(geteuid(), getegid(), try_fn, t);
    if (0 <= fd) {
        pmix_output_verbose(2, prte_odls_base_framework.framework_output,
                            "%s odls:group %lu reached by way of %s",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (unsigned long) t->gid, where);
        return fd;
    }
    switch (t->result->why) {
    case GROUP_WHY_NOSUID:
        pmix_asprintf(&msg, "%s: programs run from here cannot change their group", where);
        break;
    case GROUP_WHY_NOT_RUN:
        pmix_asprintf(&msg, "%s: programs cannot be run from here", where);
        break;
    case GROUP_WHY_ERRNO:
        pmix_asprintf(&msg, "%s: %s", where, strerror(t->result->errnum));
        break;
    default:
        pmix_asprintf(&msg, "%s: %s", where,
                      (ETIMEDOUT == errno) ? "the filesystem did not answer" : strerror(errno));
        break;
    }
    if (NULL != msg) {
        pmix_asprintf(&tmp, "%s    %s\n", (NULL == *tried) ? "" : *tried, msg);
        free(msg);
        if (NULL != tmp) {
            free(*tried);
            *tried = tmp;
        }
    }
    return -1;
}

/* By way of a copy in dir */
static bool try_dir(group_try_t *t, prte_odls_group_t *grp, const char *what, const char *dir,
                    char **tried)
{
    char *where = NULL;

    if (NULL == dir || '/' != dir[0]) {
        return false;
    }
#if GROUP_EXEC_BY_FD
    pmix_asprintf(&t->path, "%s/.prte-group.XXXXXX", dir);
#else
    pmix_asprintf(&t->path, "%s/prte-group-%lu", dir, (unsigned long) t->gid);
#endif
    pmix_asprintf(&where, "%s (%s)", what, dir);
    if (NULL != t->path && NULL != where) {
        grp->fd = try_one(t, where, tried);
    }
    free(where);
    if (0 > grp->fd) {
        free(t->path);
        t->path = NULL;
        return false;
    }
#if GROUP_EXEC_BY_FD
    /* nothing we launch is to inherit it */
    (void) fcntl(grp->fd, F_SETFD, FD_CLOEXEC);
    free(t->path);
#else
    /* run by its name, so that is all there is to keep */
    close(grp->fd);
    grp->fd = -1;
    grp->path = t->path;
#endif
    t->path = NULL;
    return true;
}

/* By way of the system's sg. Only the system's own will do - another
 * package installs something else by that name - and only for a group the
 * system says the user belongs to: it asks for a password otherwise. */
static bool try_sg(group_try_t *t, prte_odls_group_t *grp, char **tried)
{
    static const char *const places[] = {"/usr/bin/sg", "/bin/sg", NULL};
    struct group gr = {0}, *grptr = NULL;
    char buf[16384] = {0}, *cmd = NULL, *tmp = NULL;
    int n = 0, fd = -1;

    for (n = 0; NULL != places[n] && 0 != access(places[n], X_OK); n++) {
    }
    if (NULL == places[n]) {
        pmix_asprintf(&tmp, "%s    the sg command: not on this node\n",
                      (NULL == *tried) ? "" : *tried);
        if (NULL != tmp) {
            free(*tried);
            *tried = tmp;
        }
        return false;
    }
    /* it goes through a shell, inside single quotes */
    if (NULL != strchr(t->helper, '\'') || !prte_pmix_server_in_group(geteuid(), t->gid) ||
        0 != getgrgid_r(t->gid, &gr, buf, sizeof(buf), &grptr) || NULL == grptr) {
        pmix_asprintf(&tmp, "%s    the sg command: this node does not know the user as a "
                            "member of the group\n",
                      (NULL == *tried) ? "" : *tried);
        if (NULL != tmp) {
            free(*tried);
            *tried = tmp;
        }
        return false;
    }
    PMIx_Argv_append_nosize(&grp->argv, places[n]);
    PMIx_Argv_append_nosize(&grp->argv, gr.gr_name);
    PMIx_Argv_append_nosize(&grp->argv, "-c");
    pmix_asprintf(&cmd, "exec '%s' " PRTE_RG_CHECK, t->helper);
    PMIx_Argv_append_nosize(&grp->argv, cmd);
    free(cmd);
    t->argv = grp->argv;
    fd = try_one(t, "the sg command", tried);
    t->argv = NULL;
    if (0 > fd) {
        PMIx_Argv_free(grp->argv);
        grp->argv = NULL;
        return false;
    }
    close(fd);
    /* and the command that runs an application */
    pmix_asprintf(&cmd, "exec '%s'", t->helper);
    free(grp->argv[3]);
    grp->argv[3] = cmd;
    return true;
}

int prte_odls_base_group_get(prte_job_t *jdata, gid_t gid, prte_odls_group_t **out)
{
    prte_odls_group_t *grp = NULL;
    prte_app_context_t *app = NULL;
    struct passwd pwd = {0}, *pwp = NULL;
    char pwbuf[4096] = {0}, *helper = NULL, *tried = NULL, *tmp = NULL;
    group_try_t t = {0};
    bool found = false;
    int n = 0;

    *out = NULL;
    PMIX_LIST_FOREACH (grp, &prte_odls_globals.groups, prte_odls_group_t) {
        if (gid == grp->gid) {
            *out = grp;
            return PRTE_SUCCESS;
        }
    }

    helper = pmix_os_path(false, prte_install_dirs.libexecdir, PRTE_RG_HELPER_DIR,
                          PRTE_RG_HELPER_NAME, NULL);
    if (NULL == helper) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    memset(&t, 0, sizeof(t));
    t.helper = helper;
    t.gid = gid;
    pmix_asprintf(&tmp, "%s=%lu", PRTE_RG_GID, (unsigned long) gid);
    PMIx_Argv_append_nosize(&t.env, tmp);
    free(tmp);
    t.result = (group_result_t *) mmap(NULL, sizeof(group_result_t), PROT_READ | PROT_WRITE,
                                       MAP_SHARED | MAP_ANON, -1, 0);
    if (MAP_FAILED == (void *) t.result) {
        free(helper);
        PMIx_Argv_free(t.env);
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    grp = PMIX_NEW(prte_odls_group_t);
    grp->gid = gid;
    if (0 != access(helper, R_OK | X_OK)) {
        /* every way needs it */
        pmix_asprintf(&tried, "    %s: %s\n", helper, strerror(errno));
        goto done;
    }
    found = try_dir(&t, grp, "session directory", prte_process_info.top_session_dir, &tried);
    /* the others only where we leave nothing behind in them */
    for (n = 0; GROUP_EXEC_BY_FD && !found && n < jdata->apps->size; n++) {
        app = (prte_app_context_t *) pmix_pointer_array_get_item(jdata->apps, n);
        if (NULL != app && PRTE_FLAG_TEST(app, PRTE_APP_FLAG_USED_ON_NODE)) {
            found = try_dir(&t, grp, "working directory", app->cwd, &tried);
        }
    }
    if (GROUP_EXEC_BY_FD && !found &&
        0 == getpwuid_r(geteuid(), &pwd, pwbuf, sizeof(pwbuf), &pwp) && NULL != pwp) {
        found = try_dir(&t, grp, "home directory", pwp->pw_dir, &tried);
    }
    if (!found) {
        found = try_sg(&t, grp, &tried);
    }

done:
    (void) munmap((void *) t.result, sizeof(group_result_t));
    PMIx_Argv_free(t.env);
    free(helper);
    if (!found) {
        PMIX_RELEASE(grp);
        prte_show_help_job(jdata, "help-prte-odls-base.txt", "group-not-reached", true,
                           prte_process_info.nodename, PRTE_JOB_NSPACE(jdata),
                           (unsigned long) gid, (unsigned long) getegid(),
                           (NULL == tried) ? "" : tried);
        free(tried);
        return PRTE_ERR_SILENT;
    }
    free(tried);
    pmix_list_append(&prte_odls_globals.groups, &grp->super);
    *out = grp;
    return PRTE_SUCCESS;
}

/* NAME=value, or NAME<n>=value */
static int add_var(char **env, size_t *m, const char *name, long n, const char *value)
{
    int rc = 0;

    if (0 > n) {
        rc = pmix_asprintf(&env[*m], "%s=%s", name, value);
    } else {
        rc = pmix_asprintf(&env[*m], "%s%ld=%s", name, n, value);
    }
    if (0 > rc) {
        env[*m] = NULL;
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    ++(*m);
    return PRTE_SUCCESS;
}

static int add_num(char **env, size_t *m, const char *name, unsigned long long value)
{
    char num[32] = {0};

    (void) snprintf(num, sizeof(num), "%llu", value);
    return add_var(env, m, name, -1, num);
}

int prte_odls_base_group_prepare(prte_odls_spawn_caddy_t *cd, int write_fd)
{
    prte_odls_group_t *grp = cd->group;
    size_t na = 0, ne = 0, n = 0, m = 0;
    char **env = NULL;

    if (NULL == grp) {
        return PRTE_SUCCESS;
    }
    PMIx_Argv_free(cd->group_argv);
    cd->group_argv = NULL;
    PMIx_Argv_free(cd->group_env);
    cd->group_env = NULL;
    cd->group_stack = NULL;

    if (NULL != grp->argv) {
        cd->group_argv = PMIx_Argv_copy(grp->argv);
    } else {
        PMIx_Argv_append_nosize(&cd->group_argv, PRTE_RG_HELPER_NAME);
    }
    if (NULL == cd->group_argv) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    na = (size_t) PMIx_Argv_count(cd->argv);
    ne = (size_t) PMIx_Argv_count(cd->env);
    /* and the nine others the helper knows of, and the NULL */
    env = (char **) calloc(na + ne + 10, sizeof(char *));
    if (NULL == env) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    cd->group_env = env;
    if (PRTE_SUCCESS != add_num(env, &m, PRTE_RG_GID, (unsigned long long) grp->gid) ||
        PRTE_SUCCESS != add_num(env, &m, PRTE_RG_FD, (unsigned long long) write_fd) ||
        PRTE_SUCCESS != add_num(env, &m, PRTE_RG_NA, na) ||
        PRTE_SUCCESS != add_num(env, &m, PRTE_RG_NE, ne) ||
        PRTE_SUCCESS != add_var(env, &m, PRTE_RG_CMD, -1, cd->cmd)) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    if (NULL != cd->wdir && PRTE_SUCCESS != add_var(env, &m, PRTE_RG_WDIR, -1, cd->wdir)) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    if (cd->stop_on_exec &&
        PRTE_SUCCESS != add_num(env, &m, PRTE_RG_TRACE, (unsigned long long) getpid())) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    if (NULL != grp->argv && PRTE_SUCCESS != add_num(env, &m, PRTE_RG_SAY, 1)) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    /* known only once the child has lowered its limits: room for it */
    env[m] = (char *) calloc(1, sizeof(PRTE_RG_STACK) + GROUP_STACK_DIGITS + 1);
    if (NULL == env[m]) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    memcpy(env[m], PRTE_RG_STACK "=", sizeof(PRTE_RG_STACK));
    cd->group_stack = env[m] + sizeof(PRTE_RG_STACK);
    ++m;
    for (n = 0; n < na; n++) {
        if (PRTE_SUCCESS != add_var(env, &m, PRTE_RG_ARG, (long) n, cd->argv[n])) {
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
    }
    for (n = 0; n < ne; n++) {
        if (PRTE_SUCCESS != add_var(env, &m, PRTE_RG_ENV, (long) n, cd->env[n])) {
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
    }
    return PRTE_SUCCESS;
}

/* In the forked child, and so async-signal-safe: no allocation, no stdio */
void prte_odls_base_group_exec(prte_odls_spawn_caddy_t *cd, int write_fd)
{
    char digits[GROUP_STACK_DIGITS] = {0};
    struct rlimit lim = {0};
    unsigned long long val = 0;
    int n = 0, m = 0;

    if (0 == getrlimit(RLIMIT_STACK, &lim)) {
        val = (unsigned long long) lim.rlim_cur;
        do {
            digits[n++] = (char) ('0' + (val % 10));
            val /= 10;
        } while (0 < val && n < GROUP_STACK_DIGITS);
        while (0 < n) {
            cd->group_stack[m++] = digits[--n];
        }
    }
    /* the helper reports on it, and closes it by executing */
    if (0 > fcntl(write_fd, F_SETFD, 0)) {
        prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_GROUP, errno);
    }
    if (NULL != cd->group->argv) {
        execve(cd->group_argv[0], cd->group_argv, cd->group_env);
    } else {
        exec_copy(cd->group->fd, cd->group->path, cd->group_argv, cd->group_env);
    }
    prte_odls_base_child_fail(write_fd, 1, PRTE_ODLS_CHILD_ERR_GROUP, errno);
}
