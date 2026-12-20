/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Run an external command - salloc, scontrol, tar, a launch helper - without
 * a shell and without holding up the progress thread while it runs.
 *
 * The command is started with fork() and execve() of argv as given: there
 * is no shell, so nothing in an argument is ever read as syntax. A bare
 * argv[0] is looked up in the PATH of the environment the command gets
 * before the fork, so the child does nothing between fork() and execve()
 * that is not async-signal-safe. Its output comes back through a
 * non-blocking pipe read from an event on prte_event_base, and its end
 * through prte_wait_cb(), so the caller is called back when there is
 * something to act on rather than waiting for it.
 *
 * prte_child_start() and everything it calls back run on the thread that
 * drives prte_event_base, and must be called from it: the child is forked
 * there, the same thread the reaper runs on, so it cannot be reaped before
 * it is registered. prte_child_run() is the blocking form, for where no
 * event loop runs: component selection, and finalize.
 */

#ifndef PRTE_UTIL_CHILD_H
#define PRTE_UTIL_CHILD_H

#include "prte_config.h"

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "src/class/pmix_object.h"
#include "src/event/event-internal.h"

BEGIN_C_DECLS

typedef struct prte_child_s prte_child_t;

/* What becomes of the command's standard output */
typedef enum {
    /* sent to /dev/null */
    PRTE_CHILD_OUTPUT_NONE,
    /* ours: the command writes where we do. Not for prte_child_run(). */
    PRTE_CHILD_OUTPUT_INHERIT,
    /* kept, up to max_output bytes, for the exit callback to read in
     * child->output; whatever comes after that is read and dropped */
    PRTE_CHILD_OUTPUT_COLLECT,
    /* handed to line_fn a line at a time, as it arrives, without its
     * newline. A line longer than max_output is handed over cut to that
     * length. A last line with no newline is handed over at the end. */
    PRTE_CHILD_OUTPUT_LINES,
    /* handed to stream_fn once the first of it can be read - or the
     * command has ended without writing any - for stream_fn to read
     * through prte_child_read() to its end */
    PRTE_CHILD_OUTPUT_STREAM
} prte_child_output_t;

/* What becomes of the command's standard error */
typedef enum {
    PRTE_CHILD_STDERR_NULL,    /* /dev/null */
    PRTE_CHILD_STDERR_OUTPUT,  /* wherever its standard output goes */
    PRTE_CHILD_STDERR_INHERIT  /* ours */
} prte_child_stderr_t;

typedef void (*prte_child_line_fn_t)(prte_child_t *child, const char *line, void *cbdata);
typedef void (*prte_child_stream_fn_t)(prte_child_t *child, void *cbdata);
typedef void (*prte_child_exit_fn_t)(prte_child_t *child, void *cbdata);

typedef struct {
    /* the command: argv[0] a path, or a name to look up in env's PATH */
    char *const *argv;
    /* the program to run, when it is not argv[0]: one already found, run
     * under the name argv[0] gives it. NULL to go by argv[0]. */
    const char *path;
    /* its environment; NULL for ours */
    char *const *env;
    /* the directory it starts in; NULL for ours */
    const char *cwd;
    /* what it reads on its standard input, which ends after that; NULL
     * for /dev/null. Copied by prte_child_start(), and the copy is zeroed
     * when it has been written or the command has ended. */
    const void *input;
    size_t input_len;
    prte_child_output_t output;
    prte_child_stderr_t stderr_to;
    /* PRTE_CHILD_OUTPUT_COLLECT: the most kept. PRTE_CHILD_OUTPUT_LINES:
     * the longest line handed over. 0 is taken as 4096. */
    size_t max_output;
    /* put the command in a process group of its own, so that a signal to
     * ours - a Ctrl-C at the terminal - does not reach it */
    bool own_pgrp;
    /* start it with SIGHUP ignored, so that the end of our session does
     * not end it */
    bool ignore_hup;
    prte_child_line_fn_t line_fn;
    prte_child_stream_fn_t stream_fn;
    /* called once, when the command has been reaped and its output read:
     * child->status and, for PRTE_CHILD_OUTPUT_COLLECT, child->output are
     * set. Not called for a child disowned before then. */
    prte_child_exit_fn_t exit_fn;
    void *cbdata;
} prte_child_opts_t;

struct prte_child_s {
    pmix_object_t super;
    /* the command's pid */
    pid_t pid;
    /* its raw wait status, valid once it has been reaped */
    int status;
    /* PRTE_CHILD_OUTPUT_COLLECT: what it wrote, NUL-terminated, and
     * whether more was written than max_output */
    char *output;
    size_t output_len;
    bool truncated;
    /* PRTE_CHILD_OUTPUT_LINES, in line_fn: whether the line handed over
     * was longer than max_output, and so has been cut */
    bool line_was_cut;

    /* the rest is the helper's own */
    char *path;
    prte_child_output_t mode;
    size_t max_output;
    prte_child_line_fn_t line_fn;
    prte_child_stream_fn_t stream_fn;
    prte_child_exit_fn_t exit_fn;
    void *cbdata;
    bool own_pgrp;
    bool reaped;
    bool disowned;
    bool finished;
    bool streaming;
    int out_fd;
    prte_event_t out_ev;
    bool out_ev_active;
    char *line;
    size_t line_len;
    bool line_cut;
    int in_fd;
    int in_rfd;
    prte_event_t in_ev;
    bool in_ev_active;
    char *in_buf;
    size_t in_len;
    size_t in_sent;
    void *proc;
};
PRTE_EXPORT PMIX_CLASS_DECLARATION(prte_child_t);

/* Start the command opts describes. PRTE_SUCCESS once it has been forked;
 * PRTE_ERR_NOT_FOUND if path, or else argv[0], names no command that can
 * be run; another error, with errno set where it applies, if it could not
 * be started. The callbacks are never called from within this call.
 *
 * With child non-NULL, *child is a reference for the caller, who releases
 * it with PMIX_RELEASE; the helper holds its own until the exit callback
 * has returned. PMIX_RELEASE sets the pointer it is given to NULL only when
 * it frees the object, which it does not while the helper's reference
 * stands - so a caller that keeps the reference in a record clears that
 * field itself. With child NULL the caller can still find the child as the
 * first argument of each callback. */
PRTE_EXPORT int prte_child_start(const prte_child_opts_t *opts, prte_child_t **child);

/* Send sig to the command, if it has not been reaped yet. To its process
 * group if it has one of its own. */
PRTE_EXPORT void prte_child_signal(prte_child_t *child, int sig);

/* Want nothing more of the command: no callback is made from here on. It
 * is still reaped, and its output is still read and dropped, so it is not
 * stopped by a pipe nobody reads. */
PRTE_EXPORT void prte_child_disown(prte_child_t *child);

/* For finalize, when the event loop will not run again: kill the command
 * if it is still running, wait a little for it to end, and disown it. */
PRTE_EXPORT void prte_child_terminate(prte_child_t *child);

/* For stream_fn: read up to len bytes of the command's output. Returns the
 * number read, 0 at the end of it, -1 with errno set on an error. Waits
 * for the command while it is running. */
PRTE_EXPORT ssize_t prte_child_read(prte_child_t *child, void *buf, size_t len);

/* The blocking form, for where no event loop runs. Runs the command and
 * waits for it to end; the output must be PRTE_CHILD_OUTPUT_NONE or
 * PRTE_CHILD_OUTPUT_COLLECT, and no callback is used. On PRTE_SUCCESS,
 * *child holds its status and output for the caller to read and release.
 * Errors as for prte_child_start(). */
PRTE_EXPORT int prte_child_run(const prte_child_opts_t *opts, prte_child_t **child);

/* Whether a wait status is that of a command that exited with 0 */
PRTE_EXPORT bool prte_child_succeeded(int status);

END_C_DECLS

#endif /* PRTE_UTIL_CHILD_H */
