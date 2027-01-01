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
 * Start an application under another of the user's groups.
 *
 * A daemon that is not root cannot change its group, even to one its user
 * belongs to: setgid() refuses. Executing a file that carries that group
 * and the set-group-ID bit does change it, so the daemon makes such a copy
 * of this program (see odls_base_group.c) and each child of a job that
 * runs under another group executes it in place of the application. The
 * system's sg command gets it here the other way the daemon knows.
 *
 * What is left to do then is what the child could not do before: make the
 * group the only one this process has, put back what the change of group
 * took away, enter the working directory, and execute the application -
 * reporting to the daemon what fails, exactly as the child does.
 *
 * It is told what to run through its environment, never its arguments:
 * every user of the node can read a process's arguments, and what the
 * application is given in its environment is the user's own business. The
 * application's own variables are carried inside variables of other names,
 * as the loader removes some (LD_LIBRARY_PATH among them) from the
 * environment of a program that changes group, and a shell - sg runs one -
 * drops those whose names it cannot use:
 *
 *    PRTE_RG_GID      the group to run under
 *    PRTE_RG_FD       the descriptor to report on
 *    PRTE_RG_STACK    the soft stack limit to run under
 *    PRTE_RG_TRACE    if given, ask to be traced, by this process
 *    PRTE_RG_SAY      if given, say when about to exec (the descriptor is
 *                     held open by another process, so its closing says
 *                     nothing)
 *    PRTE_RG_WDIR     if given, the working directory
 *    PRTE_RG_CMD      the application to execute
 *    PRTE_RG_NA, _NE  how many arguments and variables there are
 *    PRTE_RG_A<n>     an argument
 *    PRTE_RG_E<n>     a variable, NAME=value
 *
 * With the one argument "check", it says only whether it was given the
 * group PRTE_RG_GID names, by its exit status.
 *
 * A copy that changes group serves the user that owns it and no one else:
 * the mode of the file does not settle that, as an access list on it can let
 * others execute it.
 *
 * Nothing but the C library may be used here: no other library of ours can
 * be found once LD_LIBRARY_PATH is gone.
 */

#include "prte_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef HAVE_SYS_PTRACE_H
#    include <sys/ptrace.h>
#endif
#ifdef __APPLE__
#    include <libproc.h>
#endif

#include "src/mca/odls/base/prte_run_group.h"
#include "src/mca/odls/odls_child_err.h"

extern char **environ;

static int report_fd = -1;

static void report(bool fatal, prte_odls_child_err_t which, int errnum)
{
    prte_odls_pipe_err_msg_t msg = {0};
    const char *p = (const char *) &msg;
    size_t left = sizeof(msg);
    ssize_t n = 0;

    memset(&msg, 0, sizeof(msg));
    msg.fatal = fatal;
    msg.exit_status = fatal ? 1 : 0;
    msg.which = (int) which;
    msg.errnum = errnum;
    while (0 < left) {
        n = write(report_fd, p, left);
        if (0 > n) {
            if (EINTR == errno) {
                continue;
            }
            break;
        }
        p += n;
        left -= (size_t) n;
    }
}

static void fail(prte_odls_child_err_t which, int errnum)
{
    report(true, which, errnum);
    _exit(1);
}

static bool get_number(const char *name, unsigned long long *val)
{
    const char *s = getenv(name);
    char *end = NULL;

    if (NULL == s || '0' > s[0] || '9' < s[0]) {
        return false;
    }
    errno = 0;
    *val = strtoull(s, &end, 10);
    return (0 == errno && '\0' == *end);
}

/* Whether the user running this is the one it was made for, when running it
 * changes the group. A system that cannot say which file it is running has
 * the answer no, and the daemon finds another way. */
static bool is_owner(void)
{
    struct stat sb = {0};
#ifdef __APPLE__
    char self[PROC_PIDPATHINFO_MAXSIZE] = {0};
#else
    const char *self = "/proc/self/exe";
#endif

    if (getegid() == getgid()) {
        /* it changed nothing */
        return true;
    }
#ifdef __APPLE__
    if (0 >= proc_pidpath(getpid(), self, sizeof(self))) {
        return false;
    }
#endif
    return (0 == stat(self, &sb) && sb.st_uid == getuid());
}

/* Make gid this process's only group: real, effective and saved, so
 * nothing can switch it back. Executing the file gave us the effective one
 * alone. */
static int take_group(gid_t gid)
{
    if (getegid() != gid) {
        return EPERM;
    }
    if (0 != setregid(gid, gid)) {
        return errno;
    }
    if (getgid() != gid || getegid() != gid) {
        return EPERM;
    }
#if defined(HAVE_SETRESGID) && HAVE_DECL_SETRESGID
    /* setregid() saves the group only when it changes the real one */
    if (0 != setresgid(gid, gid, gid)) {
        return errno;
    }
#endif
    return 0;
}

/* Collect the count variables named <prefix><n>, n below count, in order */
static char **collect(const char *prefix, unsigned long long count)
{
    size_t len = strlen(prefix), i = 0;
    unsigned long long n = 0;
    char **list = NULL, *end = NULL;

    while (NULL != environ[i]) {
        ++i;
    }
    if (count > i) {
        /* more than there are */
        return NULL;
    }
    list = (char **) calloc((size_t) count + 1, sizeof(char *));
    if (NULL == list) {
        return NULL;
    }
    for (i = 0; NULL != environ[i]; i++) {
        if (0 != strncmp(environ[i], prefix, len) || '0' > environ[i][len] ||
            '9' < environ[i][len]) {
            continue;
        }
        n = strtoull(environ[i] + len, &end, 10);
        if ('=' == *end && n < count) {
            list[n] = end + 1;
        }
    }
    for (i = 0; i < count; i++) {
        if (NULL == list[i]) {
            free(list);
            return NULL;
        }
    }
    return list;
}

int main(int argc, char **argv)
{
    unsigned long long val = 0, na = 0, ne = 0;
    char **args = NULL, **vars = NULL;
    const char *cmd = NULL, *wdir = NULL;
    struct rlimit lim = {0};
    struct stat sb = {0};
    gid_t gid = (gid_t) -1;
    int rc = 0;

    if (!is_owner()) {
        return PRTE_RG_EXIT_USAGE;
    }
    if (!get_number(PRTE_RG_GID, &val)) {
        fprintf(stderr, "%s: this is run by PRRTE's daemons, and is of no use on its own\n",
                argv[0]);
        return PRTE_RG_EXIT_USAGE;
    }
    gid = (gid_t) val;
    if (2 == argc && 0 == strcmp(argv[1], PRTE_RG_CHECK)) {
        return (0 == take_group(gid)) ? 0 : PRTE_RG_EXIT_NO_GROUP;
    }

    if (!get_number(PRTE_RG_FD, &val)) {
        return PRTE_RG_EXIT_USAGE;
    }
    report_fd = (int) val;
    /* it is the closing of this that tells the daemon the application was
     * executed */
    if (0 > fcntl(report_fd, F_SETFD, FD_CLOEXEC)) {
        return PRTE_RG_EXIT_USAGE;
    }
    rc = take_group(gid);
    if (0 != rc) {
        fail(PRTE_ODLS_CHILD_ERR_GROUP, rc);
    }

    /* Linux cuts the soft stack limit to 8 MB when a program that changes
     * group is executed, and the application would inherit that */
    if (get_number(PRTE_RG_STACK, &val) && 0 == getrlimit(RLIMIT_STACK, &lim) &&
        lim.rlim_cur != (rlim_t) val) {
        lim.rlim_cur = (rlim_t) val;
        if (0 != setrlimit(RLIMIT_STACK, &lim)) {
            fail(PRTE_ODLS_CHILD_ERR_GROUP, errno);
        }
    }

    cmd = getenv(PRTE_RG_CMD);
    wdir = getenv(PRTE_RG_WDIR);
    if (NULL == cmd || !get_number(PRTE_RG_NA, &na) || !get_number(PRTE_RG_NE, &ne)) {
        fail(PRTE_ODLS_CHILD_ERR_GROUP, EINVAL);
    }
    args = collect(PRTE_RG_ARG, na);
    vars = collect(PRTE_RG_ENV, ne);
    if (NULL == args || NULL == vars) {
        fail(PRTE_ODLS_CHILD_ERR_GROUP, EINVAL);
    }

    if (NULL != wdir && 0 != chdir(wdir)) {
        fail(PRTE_ODLS_CHILD_ERR_WDIR, errno);
    }

#if PRTE_HAVE_STOP_ON_EXEC
    /* asked for here and not before: the system does not change the group
     * of a process that is being traced. Our parent becomes the tracer, so
     * it has to be the daemon - some versions of sg run us as their own
     * child */
    if (get_number(PRTE_RG_TRACE, &val)) {
        if ((pid_t) val != getppid()) {
            fail(PRTE_ODLS_CHILD_ERR_STOP_ON_EXEC, EPERM);
        }
        errno = 0;
        (void) ptrace(PRTE_TRACEME, 0, 0, 0);
        if (0 != errno) {
            fail(PRTE_ODLS_CHILD_ERR_STOP_ON_EXEC, errno);
        }
    }
#endif

    if (NULL != getenv(PRTE_RG_SAY)) {
        report(false, PRTE_ODLS_CHILD_EXECING, 0);
    }
    execve(cmd, args, vars);
    rc = errno;
    if (NULL != getenv(PRTE_RG_SAY)) {
        /* the daemon has stopped listening */
        fprintf(stderr, "PRRTE could not execute %s: %s\n", cmd, strerror(rc));
        _exit(1);
    }
    /* as do_child() tells these apart */
    if (0 == stat(cmd, &sb)) {
        if (S_ISDIR(sb.st_mode)) {
            fail(PRTE_ODLS_CHILD_ERR_EXEC_ISDIR, rc);
        } else if (ENOENT == rc) {
            fail(PRTE_ODLS_CHILD_ERR_EXEC_INTERP, rc);
        }
    }
    fail(PRTE_ODLS_CHILD_ERR_EXEC, rc);
    return 1;
}
