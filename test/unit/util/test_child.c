/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * prte_child: external commands run without a shell, read from events.
 *
 * Each case runs a real command - printf, cat, sleep, ls - through the
 * event loop and the SIGCHLD reaper, the way the HNP and the daemons run
 * salloc, scontrol and tar.
 */

#include "prte_config.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "constants.h"
#include "src/event/event-internal.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/util/prte_child.h"

int test_child(void);

static int failures = 0;

#define CHECK(name, cond)                                   \
    do {                                                    \
        if (!(cond)) {                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", (name),   \
                    __FILE__, __LINE__);                    \
            failures++;                                     \
        }                                                   \
    } while (0)

/* What one command left */
typedef struct {
    bool done;
    int status;
    char *output;
    size_t output_len;
    bool truncated;
    char **lines;
    bool *cut;
    int nlines;
    char *streamed;
    size_t streamed_len;
    bool stream_called;
    bool stream_was_blocking;
} result_t;

static void result_clear(result_t *r)
{
    int i;

    free(r->output);
    for (i = 0; i < r->nlines; i++) {
        free(r->lines[i]);
    }
    free(r->lines);
    free(r->cut);
    free(r->streamed);
    memset(r, 0, sizeof(*r));
}

static void on_exit_cb(prte_child_t *c, void *cbdata)
{
    result_t *r = (result_t *) cbdata;

    r->status = c->status;
    if (NULL != c->output) {
        r->output = malloc(c->output_len + 1);
        memcpy(r->output, c->output, c->output_len + 1);
        r->output_len = c->output_len;
    }
    r->truncated = c->truncated;
    r->done = true;
}

static void on_line(prte_child_t *c, const char *line, void *cbdata)
{
    result_t *r = (result_t *) cbdata;

    r->lines = realloc(r->lines, (r->nlines + 1) * sizeof(char *));
    r->cut = realloc(r->cut, (r->nlines + 1) * sizeof(bool));
    r->cut[r->nlines] = c->line_was_cut;
    r->lines[r->nlines++] = strdup(line);
}

static void on_stream(prte_child_t *c, void *cbdata)
{
    result_t *r = (result_t *) cbdata;
    char buf[8192];
    ssize_t n;

    r->stream_called = true;
    r->stream_was_blocking = (0 <= c->out_fd) &&
                             (0 == (fcntl(c->out_fd, F_GETFL) & O_NONBLOCK));
    while (0 < (n = prte_child_read(c, buf, sizeof(buf)))) {
        r->streamed = realloc(r->streamed, r->streamed_len + (size_t) n + 1);
        memcpy(r->streamed + r->streamed_len, buf, (size_t) n);
        r->streamed_len += (size_t) n;
        r->streamed[r->streamed_len] = '\0';
    }
}

/* Run the event loop until *flag is set, for up to 10 seconds */
static bool wait_for(bool *flag)
{
    struct timespec start, now;

    clock_gettime(CLOCK_MONOTONIC, &start);
    while (!*flag) {
        struct timespec tp = {0, 1000000};

        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (10 < now.tv_sec - start.tv_sec) {
            return false;
        }
        nanosleep(&tp, NULL);
    }
    return true;
}

static int start_and_wait(prte_child_opts_t *o, result_t *r)
{
    int rc;

    o->exit_fn = on_exit_cb;
    o->cbdata = r;
    rc = prte_child_start(o, NULL);
    if (PRTE_SUCCESS != rc) {
        return rc;
    }
    if (!wait_for(&r->done)) {
        return PRTE_ERR_TIMEOUT;
    }
    return PRTE_SUCCESS;
}

static void test_collect(void)
{
    char *argv[] = {"printf", "a\\nb", NULL};
    char *literal[] = {"printf", "%s", "$(echo hi);`x`|y>z", NULL};
    char *cut[] = {"printf", "abcdef", NULL};
    prte_child_opts_t o;
    result_t r;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_COLLECT;
    CHECK("collect: started and ended", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("collect: exit 0", prte_child_succeeded(r.status));
    CHECK("collect: output", NULL != r.output && 0 == strcmp("a\nb", r.output));
    CHECK("collect: not truncated", !r.truncated);
    result_clear(&r);

    /* nothing is read as shell syntax */
    o.argv = literal;
    CHECK("literal: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("literal: argument passed as is",
          NULL != r.output && 0 == strcmp("$(echo hi);`x`|y>z", r.output));
    result_clear(&r);

    o.argv = cut;
    o.max_output = 3;
    CHECK("cap: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("cap: kept the first bytes", NULL != r.output && 0 == strcmp("abc", r.output));
    CHECK("cap: says it was cut", r.truncated);
    CHECK("cap: command not stopped by it", prte_child_succeeded(r.status));
    result_clear(&r);
}

static void test_lines(void)
{
    char *argv[] = {"printf", "one\\ntwo\\n\\nthree", NULL};
    char *longer[] = {"printf", "abcdefgh\\nxy\\n", NULL};
    prte_child_opts_t o;
    result_t r;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_LINES;
    o.line_fn = on_line;
    CHECK("lines: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("lines: four, the last without a newline", 4 == r.nlines);
    if (4 == r.nlines) {
        CHECK("lines: first", 0 == strcmp("one", r.lines[0]));
        CHECK("lines: second", 0 == strcmp("two", r.lines[1]));
        CHECK("lines: empty one kept", 0 == strcmp("", r.lines[2]));
        CHECK("lines: unterminated last", 0 == strcmp("three", r.lines[3]));
        CHECK("lines: none cut", !r.cut[0] && !r.cut[1] && !r.cut[2] && !r.cut[3]);
    }
    result_clear(&r);

    o.argv = longer;
    o.max_output = 4;
    CHECK("long line: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("long line: two lines", 2 == r.nlines);
    if (2 == r.nlines) {
        CHECK("long line: cut to the limit", 0 == strcmp("abcd", r.lines[0]));
        CHECK("long line: and says so", r.cut[0]);
        CHECK("long line: next line whole", 0 == strcmp("xy", r.lines[1]));
        CHECK("long line: and not marked cut", !r.cut[1]);
    }
    result_clear(&r);

    /* no line callback for a line mode is refused */
    o.line_fn = NULL;
    CHECK("lines: refused without line_fn", PRTE_ERR_BAD_PARAM == prte_child_start(&o, NULL));
}

static void test_input(void)
{
    char *argv[] = {"cat", NULL};
    const size_t big = 1024 * 1024 + 17;
    prte_child_opts_t o;
    result_t r;
    char *data;
    size_t i;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_COLLECT;
    o.input = "secret\n";
    o.input_len = 7;
    CHECK("input: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("input: read back", NULL != r.output && 0 == strcmp("secret\n", r.output));
    result_clear(&r);

    /* more than a pipe holds: written from the event as the command reads */
    data = malloc(big);
    for (i = 0; i < big; i++) {
        data[i] = 'a' + (char) (i % 26);
    }
    o.input = data;
    o.input_len = big;
    o.max_output = big + 1;
    CHECK("big input: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("big input: all of it", big == r.output_len && NULL != r.output &&
                                      0 == memcmp(data, r.output, big));
    result_clear(&r);
    free(data);
}

static void test_place(const char *dir)
{
    char *pwd[] = {"pwd", NULL};
    char *penv[] = {"printenv", "PRTE_CHILD_TEST", NULL};
    char *env[] = {"PATH=/usr/bin:/bin", "PRTE_CHILD_TEST=xyz", NULL};
    char *nopath[] = {"PATH=/nonexistent", NULL};
    char *expect;
    prte_child_opts_t o;
    result_t r;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = pwd;
    o.cwd = dir;
    o.output = PRTE_CHILD_OUTPUT_COLLECT;
    CHECK("cwd: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    expect = realpath(dir, NULL);
    CHECK("cwd: started there", NULL != expect && NULL != r.output &&
                                    0 == strncmp(expect, r.output, strlen(expect)) &&
                                    '\n' == r.output[strlen(expect)]);
    free(expect);
    result_clear(&r);

    o.cwd = "/nonexistent/prte-child-test";
    CHECK("bad cwd: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("bad cwd: exits 127", WIFEXITED(r.status) && 127 == WEXITSTATUS(r.status));
    result_clear(&r);
    o.cwd = NULL;

    o.argv = penv;
    o.env = env;
    CHECK("env: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("env: given environment", NULL != r.output && 0 == strcmp("xyz\n", r.output));
    result_clear(&r);

    /* the command is looked up in the PATH it is given */
    o.env = nopath;
    CHECK("env: PATH searched is the command's", PRTE_ERR_NOT_FOUND == prte_child_start(&o, NULL));
    o.env = NULL;
}

static void test_not_found(void)
{
    char *name[] = {"prte-child-test-no-such-command", NULL};
    char *path[] = {"/nonexistent/prte-child-test", NULL};
    char *empty[] = {"", NULL};
    prte_child_opts_t o;
    prte_child_t *c = NULL;

    memset(&o, 0, sizeof(o));
    o.argv = name;
    CHECK("missing name refused", PRTE_ERR_NOT_FOUND == prte_child_start(&o, &c));
    CHECK("missing name: no child", NULL == c);
    o.argv = path;
    CHECK("missing path refused", PRTE_ERR_NOT_FOUND == prte_child_start(&o, NULL));
    o.argv = empty;
    CHECK("empty name refused", PRTE_ERR_BAD_PARAM == prte_child_start(&o, NULL));
    o.argv = NULL;
    CHECK("no argv refused", PRTE_ERR_BAD_PARAM == prte_child_start(&o, NULL));
    /* a path given is what is run, argv[0] or no argv[0] */
    o.argv = name;
    o.path = "/nonexistent/prte-child-test";
    CHECK("missing given path refused", PRTE_ERR_NOT_FOUND == prte_child_start(&o, NULL));
}

/* A program given by path runs under the name argv[0] gives it, and
 * argv[0] is not looked up */
static void test_given_path(void)
{
    char *argv[] = {"prte-child-test-no-such-command", "-c", "printf '%s' \"$0\"", NULL};
    prte_child_opts_t o;
    result_t r;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.path = "/bin/sh";
    o.output = PRTE_CHILD_OUTPUT_COLLECT;
    CHECK("given path: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("given path: exit 0", prte_child_succeeded(r.status));
    CHECK("given path: argv[0] as given",
          NULL != r.output && 0 == strcmp("prte-child-test-no-such-command", r.output));
    result_clear(&r);
}

static void test_status_and_stderr(void)
{
    char *fail[] = {"false", NULL};
    char *ls[] = {"ls", "/nonexistent/prte-child-test", NULL};
    prte_child_opts_t o;
    result_t r;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = fail;
    CHECK("false: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("false: not a success", !prte_child_succeeded(r.status));
    CHECK("false: exit 1", WIFEXITED(r.status) && 1 == WEXITSTATUS(r.status));
    result_clear(&r);

    o.argv = ls;
    o.output = PRTE_CHILD_OUTPUT_COLLECT;
    o.stderr_to = PRTE_CHILD_STDERR_OUTPUT;
    CHECK("stderr merged: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("stderr merged: in the output", NULL != r.output && 0 < r.output_len);
    result_clear(&r);

    o.stderr_to = PRTE_CHILD_STDERR_NULL;
    CHECK("stderr dropped: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("stderr dropped: not in the output", 0 == r.output_len);
    result_clear(&r);
}

/* Output left to the command goes where ours goes - and to /dev/null
 * when we have none, rather than the command failing for it */
static void test_inherit(const char *dir)
{
    char *argv[] = {"printf", "INHERITED", NULL};
    char path[PRTE_PATH_MAX], buf[64];
    prte_child_opts_t o;
    result_t r;
    int fd, save;
    ssize_t n;

    snprintf(path, sizeof(path), "%s/inherit.out", dir);
    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_INHERIT;

    fflush(stdout);
    save = dup(STDOUT_FILENO);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK("inherit: set up", 0 <= save && 0 <= fd);
    if (0 > save || 0 > fd) {
        return;
    }
    dup2(fd, STDOUT_FILENO);
    close(fd);
    CHECK("inherit: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("inherit: exit 0", prte_child_succeeded(r.status));
    CHECK("inherit: nothing kept", NULL == r.output || 0 == r.output_len);
    result_clear(&r);

    /* with our stdout closed */
    close(STDOUT_FILENO);
    CHECK("inherit, none of ours: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("inherit, none of ours: exit 0", prte_child_succeeded(r.status));
    result_clear(&r);
    dup2(save, STDOUT_FILENO);
    close(save);

    fd = open(path, O_RDONLY);
    n = (0 <= fd) ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (0 <= fd) {
        close(fd);
    }
    buf[(0 > n) ? 0 : n] = '\0';
    CHECK("inherit: written where ours goes", 0 == strcmp("INHERITED", buf));
    unlink(path);

    o.output = PRTE_CHILD_OUTPUT_INHERIT;
    {
        prte_child_t *c = NULL;
        CHECK("run: refuses inherit", PRTE_ERR_BAD_PARAM == prte_child_run(&o, &c));
    }
}

static void test_stream(void)
{
    char *argv[] = {"printf", "{\"job\": 42}", NULL};
    char *quiet[] = {"true", NULL};
    prte_child_opts_t o;
    result_t r;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_STREAM;
    o.stream_fn = on_stream;
    CHECK("stream: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("stream: called", r.stream_called);
    CHECK("stream: read it all", NULL != r.streamed && 0 == strcmp("{\"job\": 42}", r.streamed));
    CHECK("stream: exit 0", prte_child_succeeded(r.status));
    result_clear(&r);

    /* a command that says nothing still gets its stream_fn, at its end */
    o.argv = quiet;
    CHECK("empty stream: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("empty stream: called", r.stream_called);
    CHECK("empty stream: nothing read", 0 == r.streamed_len);
    result_clear(&r);

    o.stream_fn = NULL;
    CHECK("stream: refused without stream_fn", PRTE_ERR_BAD_PARAM == prte_child_start(&o, NULL));
}

/* A command that is still running when its output starts is read as it
 * comes: the descriptor handed to stream_fn blocks */
static void test_stream_blocking(void)
{
    char *argv[] = {"sh", "-c", "printf x; sleep 1; printf y", NULL};
    prte_child_opts_t o;
    result_t r;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_STREAM;
    o.stream_fn = on_stream;
    CHECK("slow stream: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    CHECK("slow stream: handed over while running", r.stream_was_blocking);
    CHECK("slow stream: read to the end", NULL != r.streamed && 0 == strcmp("xy", r.streamed));
    result_clear(&r);
}

/* Give a command time to reach its exec: a signal that lands before the
 * child has put its handlers back is handled as ours would be */
static void let_it_start(void)
{
    struct timespec tp = {0, 300000000};

    nanosleep(&tp, NULL);
}

static void test_signals(void)
{
    char *argv[] = {"sleep", "30", NULL};
    prte_child_opts_t o;
    prte_child_t *c = NULL;
    result_t r;
    void (*old)(int);

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.own_pgrp = true;
    o.exit_fn = on_exit_cb;
    o.cbdata = &r;
    CHECK("pgrp: started", PRTE_SUCCESS == prte_child_start(&o, &c));
    if (NULL != c) {
        CHECK("pgrp: a group of its own", getpgid(c->pid) == c->pid);
        prte_child_signal(c, SIGTERM);
        CHECK("pgrp: ended", wait_for(&r.done));
        CHECK("pgrp: by the signal", WIFSIGNALED(r.status) && SIGTERM == WTERMSIG(r.status));
        PMIX_RELEASE(c);
    }
    result_clear(&r);

    /* a signal we ignore is not ignored by the command */
    old = signal(SIGUSR1, SIG_IGN);
    o.own_pgrp = false;
    o.cbdata = &r;
    CHECK("dispositions: started", PRTE_SUCCESS == prte_child_start(&o, &c));
    if (NULL != c) {
        let_it_start();
        prte_child_signal(c, SIGUSR1);
        CHECK("dispositions: ended", wait_for(&r.done));
        CHECK("dispositions: SIGUSR1 at its default",
              WIFSIGNALED(r.status) && SIGUSR1 == WTERMSIG(r.status));
        PMIX_RELEASE(c);
    }
    signal(SIGUSR1, old);
    result_clear(&r);

    /* ignore_hup: a hangup does not end it */
    o.ignore_hup = true;
    o.cbdata = &r;
    CHECK("hup: started", PRTE_SUCCESS == prte_child_start(&o, &c));
    if (NULL != c) {
        struct timespec tp = {0, 200000000};

        let_it_start();
        prte_child_signal(c, SIGHUP);
        nanosleep(&tp, NULL);
        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
        CHECK("hup: still running", !r.done);
        prte_child_signal(c, SIGTERM);
        CHECK("hup: ended", wait_for(&r.done));
        CHECK("hup: by SIGTERM, not SIGHUP", WIFSIGNALED(r.status) && SIGTERM == WTERMSIG(r.status));
        PMIX_RELEASE(c);
    }
    result_clear(&r);
}

static void test_descriptors(void)
{
    char *argv[] = {"ls", "/dev/fd", NULL};
    prte_child_opts_t o;
    result_t r;
    char *tok, *save;
    int fd, high = -1;
    bool seen77 = false;

    /* one of ours, left inheritable, well above what ls opens */
    fd = open("/dev/null", O_RDONLY);
    if (0 <= fd && 0 <= dup2(fd, 77)) {
        close(fd);
        fd = 77;
    }
    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_COLLECT;
    CHECK("fds: ran", PRTE_SUCCESS == start_and_wait(&o, &r));
    for (tok = strtok_r(r.output, " \t\n", &save); NULL != tok; tok = strtok_r(NULL, " \t\n", &save)) {
        if (atoi(tok) > high) {
            high = atoi(tok);
        }
        if (77 == atoi(tok)) {
            seen77 = true;
        }
    }
    /* 0-2, and what ls opens itself: one on Linux, two on macOS */
    CHECK("fds: none of ours reached the command", 2 <= high && 4 >= high && !seen77);
    result_clear(&r);
    if (0 <= fd) {
        close(fd);
    }
}

static void test_disown_and_terminate(void)
{
    char *brief[] = {"sleep", "0.2", NULL};
    char *longer[] = {"sleep", "30", NULL};
    prte_child_opts_t o;
    prte_child_t *c = NULL;
    result_t r;
    pid_t pid;

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.argv = brief;
    o.exit_fn = on_exit_cb;
    o.cbdata = &r;
    CHECK("disown: started", PRTE_SUCCESS == prte_child_start(&o, &c));
    if (NULL != c) {
        prte_child_disown(c);
        CHECK("disown: still reaped", wait_for(&c->reaped));
        CHECK("disown: no callback", !r.done);
        PMIX_RELEASE(c);
    }

    o.argv = longer;
    CHECK("terminate: started", PRTE_SUCCESS == prte_child_start(&o, &c));
    if (NULL != c) {
        pid = c->pid;
        prte_child_terminate(c);
        CHECK("terminate: gone and reaped", 0 != kill(pid, 0) && ESRCH == errno);
        PMIX_RELEASE(c);
    }
    CHECK("terminate: no callback", !r.done);
}

static void test_run(void)
{
    char *argv[] = {"printf", "sync", NULL};
    char *cat[] = {"cat", NULL};
    char *quiet[] = {"true", NULL};
    char *fail[] = {"false", NULL};
    prte_child_opts_t o;
    prte_child_t *c = NULL;

    memset(&o, 0, sizeof(o));
    o.argv = argv;
    o.output = PRTE_CHILD_OUTPUT_COLLECT;
    CHECK("run: ran", PRTE_SUCCESS == prte_child_run(&o, &c));
    if (NULL != c) {
        CHECK("run: output", NULL != c->output && 0 == strcmp("sync", c->output));
        CHECK("run: exit 0", prte_child_succeeded(c->status));
        PMIX_RELEASE(c);
    }

    o.argv = cat;
    o.input = "fed\n";
    o.input_len = 4;
    CHECK("run input: ran", PRTE_SUCCESS == prte_child_run(&o, &c));
    if (NULL != c) {
        CHECK("run input: read back", NULL != c->output && 0 == strcmp("fed\n", c->output));
        PMIX_RELEASE(c);
    }
    o.input = NULL;
    o.input_len = 0;

    /* no output wanted: the wait still waits for the end */
    o.argv = fail;
    o.output = PRTE_CHILD_OUTPUT_NONE;
    CHECK("run none: ran", PRTE_SUCCESS == prte_child_run(&o, &c));
    if (NULL != c) {
        CHECK("run none: its real status", WIFEXITED(c->status) && 1 == WEXITSTATUS(c->status));
        PMIX_RELEASE(c);
    }
    o.argv = quiet;
    CHECK("run none: true", PRTE_SUCCESS == prte_child_run(&o, &c));
    if (NULL != c) {
        CHECK("run none: exit 0", prte_child_succeeded(c->status));
        PMIX_RELEASE(c);
    }

    o.output = PRTE_CHILD_OUTPUT_LINES;
    o.line_fn = on_line;
    CHECK("run: refuses a callback mode", PRTE_ERR_BAD_PARAM == prte_child_run(&o, &c));
}

int test_child(void)
{
    char dir[] = "/tmp/prte-child-test-XXXXXX";

    failures = 0;
    /* prte_init_util() stops short of the event library */
    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "FAIL: prte_event_base_open\n");
        return 1;
    }
    if (PRTE_SUCCESS != prte_wait_init()) {
        fprintf(stderr, "FAIL: prte_wait_init\n");
        return 1;
    }
    if (NULL == mkdtemp(dir)) {
        fprintf(stderr, "FAIL: mkdtemp\n");
        prte_wait_finalize();
        return 1;
    }

    test_collect();
    test_lines();
    test_input();
    test_place(dir);
    test_not_found();
    test_given_path();
    test_status_and_stderr();
    test_inherit(dir);
    test_stream();
    test_stream_blocking();
    test_signals();
    test_descriptors();
    test_disown_and_terminate();
    test_run();

    rmdir(dir);
    prte_wait_finalize();
    return failures;
}
