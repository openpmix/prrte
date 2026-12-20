/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "constants.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_path.h"
#include "src/util/prte_hmac.h"

#include "src/util/prte_child.h"

extern char **environ;

#ifndef _NSIG
#    define _NSIG 32
#endif

#define PRTE_CHILD_DEFAULT_MAX 4096
/* how long prte_child_terminate waits for a killed command to end */
#define PRTE_CHILD_TERM_WAIT_USEC 1000000
#define PRTE_CHILD_TERM_POLL_USEC 10000

static void child_con(prte_child_t *c)
{
    c->pid = -1;
    c->status = 0;
    c->output = NULL;
    c->output_len = 0;
    c->truncated = false;
    c->line_was_cut = false;
    c->path = NULL;
    c->mode = PRTE_CHILD_OUTPUT_NONE;
    c->max_output = PRTE_CHILD_DEFAULT_MAX;
    c->line_fn = NULL;
    c->stream_fn = NULL;
    c->exit_fn = NULL;
    c->cbdata = NULL;
    c->own_pgrp = false;
    c->reaped = false;
    c->disowned = false;
    c->finished = false;
    c->streaming = false;
    c->out_fd = -1;
    memset(&c->out_ev, 0, sizeof(c->out_ev));
    c->out_ev_active = false;
    c->line = NULL;
    c->line_len = 0;
    c->line_cut = false;
    c->in_fd = -1;
    c->in_rfd = -1;
    memset(&c->in_ev, 0, sizeof(c->in_ev));
    c->in_ev_active = false;
    c->in_buf = NULL;
    c->in_len = 0;
    c->in_sent = 0;
    c->proc = NULL;
}

static void stop_output(prte_child_t *c);
static void finish_input(prte_child_t *c);

static void child_des(prte_child_t *c)
{
    finish_input(c);
    stop_output(c);
    free(c->output);
    free(c->path);
    free(c->line);
    if (NULL != c->proc) {
        prte_proc_t *proc = (prte_proc_t *) c->proc;
        PMIX_RELEASE(proc);
        c->proc = NULL;
    }
}
PMIX_CLASS_INSTANCE(prte_child_t, pmix_object_t, child_con, child_des);

/* What the child needs, worked out before the fork so that it has only to
 * act on it */
typedef struct {
    const char *path;
    char *const *argv;
    char *const *env;
    const char *cwd;
    int in;
    int out;
    int err;
    long fdmax;
    bool own_pgrp;
    bool ignore_hup;
} exec_plan_t;

/* The highest descriptor a close() loop in the child has to reach, where
 * there is no single call that closes them all. Read in the parent, which
 * may allocate; sysconf(_SC_OPEN_MAX) alone is routinely 2^20, which costs
 * a loop of that many system calls per command. */
static long close_limit(void)
{
    long fdmax = sysconf(_SC_OPEN_MAX);
#if !(defined(HAVE_CLOSE_RANGE) && HAVE_DECL_CLOSE_RANGE) && \
    !(defined(HAVE_CLOSEFROM) && HAVE_DECL_CLOSEFROM)
    long high = -1;
    struct dirent *d;
    DIR *dir;

#    if defined(__APPLE__)
    dir = opendir("/dev/fd");
#    else
    dir = opendir("/proc/self/fd");
#    endif
    if (NULL != dir) {
        while (NULL != (d = readdir(dir))) {
            char *end;
            long fd;

            errno = 0;
            fd = strtol(d->d_name, &end, 10);
            if (0 == errno && end != d->d_name && '\0' == *end && fd > high) {
                high = fd;
            }
        }
        closedir(dir);
        /* room for what another thread opens before the fork */
        if (0 <= high && (0 > fdmax || high + 64 < fdmax)) {
            fdmax = high + 64;
        }
    }
#endif
    if (0 >= fdmax) {
        fdmax = 1024;
    }
    return fdmax;
}

static void set_default(int sig, void (*handler)(int))
{
    struct sigaction act;

    act.sa_handler = handler;
    act.sa_flags = 0;
    sigemptyset(&act.sa_mask);
    (void) sigaction(sig, &act, NULL);
}

/* In the child, between fork() and execve(): only async-signal-safe calls,
 * since the parent has other threads whose locks the child inherits held */
static void do_child(const exec_plan_t *plan) __prte_attribute_noreturn__;
static void do_child(const exec_plan_t *plan)
{
    sigset_t sigs;
    int in, out, err, i;

    if (plan->own_pgrp) {
        (void) setpgid(0, 0);
    }

    /* Move each above 2 before any is put in place, so that putting one
     * there cannot close another - a parent run with a standard stream
     * closed can be handed a pipe at 0, 1 or 2 */
    in = fcntl(plan->in, F_DUPFD, 3);
    out = fcntl(plan->out, F_DUPFD, 3);
    err = fcntl(plan->err, F_DUPFD, 3);
    if (0 > in || 0 > out || 0 > err || 0 > dup2(in, 0) || 0 > dup2(out, 1) ||
        0 > dup2(err, 2)) {
        _exit(127);
    }

#if defined(HAVE_CLOSE_RANGE) && HAVE_DECL_CLOSE_RANGE
    if (0 != close_range(3, ~0U, 0)) {
        /* present at build time but not at run time: an older kernel, or a
         * seccomp policy */
        for (long fd = 3; fd < plan->fdmax; fd++) {
            (void) close((int) fd);
        }
    }
#elif defined(HAVE_CLOSEFROM) && HAVE_DECL_CLOSEFROM
    closefrom(3);
#else
    for (long fd = 3; fd < plan->fdmax; fd++) {
        (void) close((int) fd);
    }
#endif

    /* An ignored signal stays ignored across exec, and libevent's kqueue
     * backend ignores every signal it has an event for - see odls */
    for (i = 1; i < _NSIG; i++) {
        set_default(i, SIG_DFL);
    }
    if (plan->ignore_hup) {
        set_default(SIGHUP, SIG_IGN);
    }
    sigprocmask(0, NULL, &sigs);
    sigprocmask(SIG_UNBLOCK, &sigs, NULL);

    if (NULL != plan->cwd && 0 != chdir(plan->cwd)) {
        _exit(127);
    }

    execve(plan->path, plan->argv, plan->env);
    _exit(127);
}

static void close_pair(int *fds)
{
    if (0 <= fds[0]) {
        close(fds[0]);
        fds[0] = -1;
    }
    if (0 <= fds[1]) {
        close(fds[1]);
        fds[1] = -1;
    }
}

static int make_pipe(int *fds)
{
    if (0 != pipe(fds)) {
        fds[0] = fds[1] = -1;
        return PRTE_ERR_IN_ERRNO;
    }
    (void) pmix_fd_set_cloexec(fds[0]);
    (void) pmix_fd_set_cloexec(fds[1]);
    return PRTE_SUCCESS;
}

/* Fork the command opts describes into c. With an output pipe whatever
 * the mode, when the caller is going to wait: its end is how the wait
 * knows the command has gone. */
static int launch(prte_child_t *c, const prte_child_opts_t *opts, bool always_pipe)
{
    char *const *env = (NULL == opts->env) ? environ : opts->env;
    int inpipe[2] = {-1, -1}, outpipe[2] = {-1, -1};
    int devnull = -1, rc, save;
    exec_plan_t plan;
    pid_t pid;

    if (NULL == opts->argv || NULL == opts->argv[0] || '\0' == opts->argv[0][0]) {
        return PRTE_ERR_BAD_PARAM;
    }
    if ((PRTE_CHILD_OUTPUT_LINES == opts->output && NULL == opts->line_fn) ||
        (PRTE_CHILD_OUTPUT_STREAM == opts->output && NULL == opts->stream_fn)) {
        return PRTE_ERR_BAD_PARAM;
    }
    if (NULL == opts->input && 0 < opts->input_len) {
        return PRTE_ERR_BAD_PARAM;
    }

    /* found here, not by the child: a PATH search allocates */
    if (NULL != opts->path) {
        if (0 != access(opts->path, X_OK)) {
            return PRTE_ERR_NOT_FOUND;
        }
        c->path = strdup(opts->path);
    } else if (NULL != strchr(opts->argv[0], '/')) {
        if (0 != access(opts->argv[0], X_OK)) {
            return PRTE_ERR_NOT_FOUND;
        }
        c->path = strdup(opts->argv[0]);
    } else {
        c->path = pmix_path_findv(opts->argv[0], X_OK, (char **) env, NULL);
        if (NULL == c->path) {
            return PRTE_ERR_NOT_FOUND;
        }
    }
    if (NULL == c->path) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }

    c->mode = opts->output;
    c->max_output = (0 == opts->max_output) ? PRTE_CHILD_DEFAULT_MAX : opts->max_output;
    c->line_fn = opts->line_fn;
    c->stream_fn = opts->stream_fn;
    c->exit_fn = opts->exit_fn;
    c->cbdata = opts->cbdata;
    c->own_pgrp = opts->own_pgrp;

    if (NULL != opts->input) {
        c->in_buf = malloc((0 == opts->input_len) ? 1 : opts->input_len);
        if (NULL == c->in_buf) {
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        memcpy(c->in_buf, opts->input, opts->input_len);
        c->in_len = opts->input_len;
    }

    devnull = open("/dev/null", O_RDWR);
    if (0 > devnull) {
        rc = PRTE_ERR_IN_ERRNO;
        goto fail;
    }
    (void) pmix_fd_set_cloexec(devnull);
    if (NULL != opts->input && PRTE_SUCCESS != (rc = make_pipe(inpipe))) {
        goto fail;
    }
    if ((always_pipe || (PRTE_CHILD_OUTPUT_NONE != opts->output &&
                         PRTE_CHILD_OUTPUT_INHERIT != opts->output)) &&
        PRTE_SUCCESS != (rc = make_pipe(outpipe))) {
        goto fail;
    }

    plan.path = c->path;
    plan.argv = opts->argv;
    plan.env = env;
    plan.cwd = opts->cwd;
    plan.in = (0 <= inpipe[0]) ? inpipe[0] : devnull;
    /* a pipe made only so a waiter sees the end gets the output too, which
     * is then read and dropped: the command holds the pipe open by
     * holding its standard output */
    if (0 <= outpipe[1]) {
        plan.out = outpipe[1];
    } else if (PRTE_CHILD_OUTPUT_INHERIT == opts->output && 0 <= fcntl(STDOUT_FILENO, F_GETFD)) {
        /* ours, if we have one: run with it closed, we give it /dev/null */
        plan.out = STDOUT_FILENO;
    } else {
        plan.out = devnull;
    }
    switch (opts->stderr_to) {
    case PRTE_CHILD_STDERR_OUTPUT:
        plan.err = plan.out;
        break;
    case PRTE_CHILD_STDERR_INHERIT:
        plan.err = (0 <= fcntl(STDERR_FILENO, F_GETFD)) ? STDERR_FILENO : devnull;
        break;
    default:
        plan.err = devnull;
        break;
    }
    plan.fdmax = close_limit();
    plan.own_pgrp = opts->own_pgrp;
    plan.ignore_hup = opts->ignore_hup;

    pid = fork();
    if (0 > pid) {
        rc = PRTE_ERR_SYS_LIMITS_CHILDREN;
        goto fail;
    }
    if (0 == pid) {
        do_child(&plan);
    }
    if (opts->own_pgrp) {
        /* both sides set it, so it is in place whichever runs first */
        (void) setpgid(pid, pid);
    }
    c->pid = pid;

    close(devnull);
    if (0 <= inpipe[0]) {
        /* the read end is kept, so a write never meets a closed pipe -
         * which raises SIGPIPE - however soon the command ends */
        c->in_rfd = inpipe[0];
        c->in_fd = inpipe[1];
        (void) fcntl(c->in_fd, F_SETFL, fcntl(c->in_fd, F_GETFL) | O_NONBLOCK);
    }
    if (0 <= outpipe[0]) {
        close(outpipe[1]);
        c->out_fd = outpipe[0];
        (void) fcntl(c->out_fd, F_SETFL, fcntl(c->out_fd, F_GETFL) | O_NONBLOCK);
    }
    return PRTE_SUCCESS;

fail:
    save = errno;
    if (0 <= devnull) {
        close(devnull);
    }
    close_pair(inpipe);
    close_pair(outpipe);
    errno = save;
    return rc;
}

static void finish_input(prte_child_t *c)
{
    if (c->in_ev_active) {
        prte_event_del(&c->in_ev);
        c->in_ev_active = false;
    }
    if (0 <= c->in_fd) {
        close(c->in_fd);
        c->in_fd = -1;
    }
    if (0 <= c->in_rfd) {
        close(c->in_rfd);
        c->in_rfd = -1;
    }
    if (NULL != c->in_buf) {
        /* it may hold a secret - the DVM key, for plm/tm's helper */
        prte_secure_zero(c->in_buf, c->in_len);
        free(c->in_buf);
        c->in_buf = NULL;
    }
}

/* Write what the pipe takes; true once it has all gone, or cannot */
static bool push_input(prte_child_t *c)
{
    ssize_t w;

    while (0 <= c->in_fd && c->in_sent < c->in_len) {
        w = write(c->in_fd, c->in_buf + c->in_sent, c->in_len - c->in_sent);
        if (0 > w) {
            if (EINTR == errno) {
                continue;
            }
            if (EAGAIN == errno || EWOULDBLOCK == errno) {
                return false;
            }
            /* the command will find its input ended early */
            break;
        }
        c->in_sent += w;
    }
    return true;
}

static void write_input(int fd, short args, void *cbdata)
{
    prte_child_t *c = (prte_child_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    if (!push_input(c)) {
        if (!c->in_ev_active) {
            prte_event_set(prte_event_base, &c->in_ev, c->in_fd,
                           PRTE_EV_WRITE | PRTE_EV_PERSIST, write_input, c);
            prte_event_add(&c->in_ev, 0);
            c->in_ev_active = true;
        }
        return;
    }
    finish_input(c);
}

static void stop_output(prte_child_t *c)
{
    if (c->out_ev_active) {
        prte_event_del(&c->out_ev);
        c->out_ev_active = false;
    }
    if (0 <= c->out_fd) {
        close(c->out_fd);
        c->out_fd = -1;
    }
}

static void hand_line(prte_child_t *c)
{
    if (NULL == c->line) {
        return;
    }
    c->line[c->line_len] = '\0';
    c->line_was_cut = c->line_cut;
    c->line_len = 0;
    c->line_cut = false;
    if (!c->disowned) {
        c->line_fn(c, c->line, c->cbdata);
    }
    c->line_was_cut = false;
}

static void take_output(prte_child_t *c, const char *buf, size_t n)
{
    size_t i, room;

    if (c->disowned) {
        return;
    }
    if (PRTE_CHILD_OUTPUT_COLLECT == c->mode) {
        if (NULL == c->output) {
            c->output = malloc(c->max_output + 1);
            if (NULL == c->output) {
                c->truncated = true;
                return;
            }
            c->output[0] = '\0';
        }
        room = c->max_output - c->output_len;
        if (n > room) {
            c->truncated = true;
            n = room;
        }
        memcpy(c->output + c->output_len, buf, n);
        c->output_len += n;
        c->output[c->output_len] = '\0';
        return;
    }
    if (PRTE_CHILD_OUTPUT_LINES != c->mode) {
        return;
    }
    if (NULL == c->line) {
        c->line = malloc(c->max_output + 1);
        if (NULL == c->line) {
            return;
        }
    }
    for (i = 0; i < n && !c->disowned; i++) {
        if ('\n' == buf[i]) {
            hand_line(c);
        } else if (c->line_len < c->max_output) {
            c->line[c->line_len++] = buf[i];
        } else {
            c->line_cut = true;
        }
    }
}

/* Read what there is. True once the output has ended, or cannot be read. */
static bool drain_output(prte_child_t *c)
{
    char buf[4096];
    ssize_t r;

    while (0 <= c->out_fd) {
        r = read(c->out_fd, buf, sizeof(buf));
        if (0 > r) {
            if (EINTR == errno) {
                continue;
            }
            if (EAGAIN == errno || EWOULDBLOCK == errno) {
                return false;
            }
            break;
        }
        if (0 == r) {
            break;
        }
        take_output(c, buf, (size_t) r);
    }
    return true;
}

/* The output is over: hand over a last line that had no newline */
static void end_output(prte_child_t *c)
{
    if (PRTE_CHILD_OUTPUT_LINES == c->mode && (0 < c->line_len || c->line_cut)) {
        hand_line(c);
    }
    stop_output(c);
}

static void run_stream(prte_child_t *c)
{
    if (c->out_ev_active) {
        prte_event_del(&c->out_ev);
        c->out_ev_active = false;
    }
    if (!c->reaped) {
        /* the command is answering: the rest is read as it comes, which
         * is what stream_fn's reader expects */
        (void) fcntl(c->out_fd, F_SETFL, fcntl(c->out_fd, F_GETFL) & ~O_NONBLOCK);
    }
    c->streaming = true;
    c->stream_fn(c, c->cbdata);
    c->streaming = false;
    stop_output(c);
}

static void read_output(int fd, short args, void *cbdata)
{
    prte_child_t *c = (prte_child_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    if (PRTE_CHILD_OUTPUT_STREAM == c->mode && !c->disowned) {
        run_stream(c);
        return;
    }
    if (drain_output(c)) {
        end_output(c);
    }
}

ssize_t prte_child_read(prte_child_t *c, void *buf, size_t len)
{
    ssize_t r;

    if (NULL == c || 0 > c->out_fd) {
        return 0;
    }
    for (;;) {
        r = read(c->out_fd, buf, len);
        if (0 > r && EINTR == errno) {
            continue;
        }
        /* only after the reap, when the descriptor is left non-blocking:
         * whatever still holds the pipe open is not the command */
        if (0 > r && (EAGAIN == errno || EWOULDBLOCK == errno)) {
            return 0;
        }
        return r;
    }
}

/* The command has ended. Read what it left, and say so. */
static void child_reaped(int fd, short args, void *cbdata)
{
    prte_wait_tracker_t *t2 = (prte_wait_tracker_t *) cbdata;
    prte_child_t *c = (prte_child_t *) t2->cbdata;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    c->status = t2->child->exit_code;
    c->reaped = true;
    PMIX_RELEASE(t2);

    finish_input(c);
    if (0 <= c->out_fd) {
        if (PRTE_CHILD_OUTPUT_STREAM == c->mode && !c->disowned) {
            run_stream(c);
        } else {
            /* to its end, or to what something it left behind still holds
             * open - which is not the command's to say */
            (void) drain_output(c);
            end_output(c);
        }
    }
    c->finished = true;
    if (!c->disowned && NULL != c->exit_fn) {
        c->exit_fn(c, c->cbdata);
    }
    /* the helper's own reference */
    PMIX_RELEASE(c);
}

int prte_child_start(const prte_child_opts_t *opts, prte_child_t **child)
{
    prte_child_t *c;
    prte_proc_t *proc;
    int rc;

    if (NULL != child) {
        *child = NULL;
    }
    if (NULL == opts) {
        return PRTE_ERR_BAD_PARAM;
    }
    c = PMIX_NEW(prte_child_t);
    proc = PMIX_NEW(prte_proc_t);
    if (NULL == c || NULL == proc) {
        if (NULL != c) {
            PMIX_RELEASE(c);
        }
        if (NULL != proc) {
            PMIX_RELEASE(proc);
        }
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    rc = launch(c, opts, false);
    if (PRTE_SUCCESS != rc) {
        int save = errno;
        PMIX_RELEASE(proc);
        PMIX_RELEASE(c);
        errno = save;
        return rc;
    }

    /* forked on this thread, the one the reaper runs on, so it cannot have
     * been reaped yet */
    proc->pid = c->pid;
    PRTE_FLAG_SET(proc, PRTE_PROC_FLAG_ALIVE);
    c->proc = proc;
    prte_wait_cb(proc, child_reaped, c);

    if (0 <= c->out_fd) {
        prte_event_set(prte_event_base, &c->out_ev, c->out_fd, PRTE_EV_READ | PRTE_EV_PERSIST,
                       read_output, c);
        prte_event_add(&c->out_ev, 0);
        c->out_ev_active = true;
    }
    if (0 <= c->in_fd) {
        write_input(c->in_fd, 0, c);
    }

    if (NULL != child) {
        PMIX_RETAIN(c);
        *child = c;
    }
    return PRTE_SUCCESS;
}

static void signal_child(prte_child_t *c, int sig)
{
    /* never a pid that would make kill() mean a whole group, or init */
    if (1 >= c->pid || c->reaped) {
        return;
    }
    if (c->own_pgrp) {
        (void) kill(-c->pid, sig);
    } else {
        (void) kill(c->pid, sig);
    }
}

void prte_child_signal(prte_child_t *c, int sig)
{
    if (NULL != c) {
        signal_child(c, sig);
    }
}

void prte_child_disown(prte_child_t *c)
{
    if (NULL != c) {
        c->disowned = true;
    }
}

void prte_child_terminate(prte_child_t *c)
{
    uint64_t waited;
    int status;
    pid_t r;

    if (NULL == c) {
        return;
    }
    c->disowned = true;
    if (!c->reaped && 1 < c->pid) {
        signal_child(c, SIGKILL);
        /* reaped here, since the reaper will not run again - an orphan
         * nobody waits for is a zombie for the life of the machine */
        for (waited = 0; PRTE_CHILD_TERM_WAIT_USEC > waited;
             waited += PRTE_CHILD_TERM_POLL_USEC) {
            struct timespec tp = {0, PRTE_CHILD_TERM_POLL_USEC * 1000};

            r = waitpid(c->pid, &status, WNOHANG);
            if (0 > r && EINTR == errno) {
                continue;
            }
            if (0 != r) {
                break;
            }
            nanosleep(&tp, NULL);
        }
        c->reaped = true;
    }
    finish_input(c);
    stop_output(c);
}

int prte_child_run(const prte_child_opts_t *opts, prte_child_t **child)
{
    struct pollfd pfd[2];
    prte_child_t *c;
    nfds_t n;
    pid_t r;
    int rc;

    if (NULL == opts || NULL == child) {
        return PRTE_ERR_BAD_PARAM;
    }
    *child = NULL;
    if (PRTE_CHILD_OUTPUT_NONE != opts->output && PRTE_CHILD_OUTPUT_COLLECT != opts->output) {
        return PRTE_ERR_BAD_PARAM;
    }
    c = PMIX_NEW(prte_child_t);
    if (NULL == c) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    rc = launch(c, opts, true);
    if (PRTE_SUCCESS != rc) {
        int save = errno;
        PMIX_RELEASE(c);
        errno = save;
        return rc;
    }

    /* to the end of its output, writing its input as it takes it */
    while (0 <= c->out_fd) {
        n = 0;
        pfd[n].fd = c->out_fd;
        pfd[n].events = POLLIN;
        pfd[n++].revents = 0;
        if (0 <= c->in_fd) {
            pfd[n].fd = c->in_fd;
            pfd[n].events = POLLOUT;
            pfd[n++].revents = 0;
        }
        if (0 > poll(pfd, n, -1)) {
            if (EINTR == errno) {
                continue;
            }
            break;
        }
        if (2 == n && 0 != pfd[1].revents && push_input(c)) {
            finish_input(c);
        }
        if (0 != pfd[0].revents && drain_output(c)) {
            break;
        }
    }
    finish_input(c);
    stop_output(c);

    do {
        r = waitpid(c->pid, &c->status, 0);
    } while (0 > r && EINTR == errno);
    c->reaped = true;
    c->finished = true;
    if (0 > r) {
        /* reaped by someone else: nothing says how it ended */
        c->status = -1;
    }
    *child = c;
    return PRTE_SUCCESS;
}

bool prte_child_succeeded(int status)
{
    return (0 <= status && WIFEXITED(status) && 0 == WEXITSTATUS(status));
}
