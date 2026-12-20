/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the filem framework.
 *
 * The substantive work of filem -- staging bytes across a live DVM
 * (raw_preposition_files / send_chunk) and placing them in the apps'
 * working directories (raw_link_local_files) -- is asynchronous,
 * multi-node I/O and cannot run without a live DVM; it is covered by the
 * integration harnesses.
 *
 * What *can* be exercised in isolation are the three pieces the base owns
 * with no I/O, and - where filem/raw is built into libprrte - its receive
 * side, driven through the handler a broadcast chunk is delivered to:
 *
 *   1. The three reference-counted request classes
 *      (prte_filem_base_process_set_t / _file_set_t / _request_t): their
 *      constructors must establish the documented defaults and their
 *      destructors must drain their lists and free their strings without
 *      crashing.
 *
 *   2. The default "none" module that filem_base_frame.c installs into
 *      the global prte_filem when no component is selected.  Every one of
 *      its entry points must be a safe no-op that returns PRTE_SUCCESS,
 *      preposition must still fire its completion callback (or the job
 *      would wedge forever at VM_READY), and -- the point of a recent
 *      fix -- the fault_handler slot must be non-NULL and callable, since
 *      routed_radix.c invokes prte_filem.fault_handler() unconditionally
 *      on every daemon-fault recovery even when filem is "none".
 *
 *   3. The naming rules that keep a preloaded file inside the directory it
 *      is meant to land in -- what gets stripped, what gets refused, and
 *      what a dot-file must survive.  These are the whole of filem's path-safety
 *      property and they are pure functions, so nothing about them needs a
 *      DVM to check.
 */

#include "prte_config.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "constants.h"
#include "src/runtime/runtime.h"
#include "src/runtime/prte_globals.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/proc_info.h"

#include "src/mca/filem/base/base.h"
#include "src/mca/filem/filem.h"
#if PRTE_TEST_FILEM_RAW
#include "src/event/event-internal.h"
#include "src/mca/filem/raw/filem_raw.h"
#include "src/rml/rml.h"
#include "src/runtime/prte_wait.h"
#include "src/util/prte_child.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_os_path.h"
#endif

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* completion-callback bookkeeping for the preposition no-op test */
static bool cb_fired = false;
static int cb_status = -1;
static void completion_cb(int status, void *cbdata)
{
    cb_fired = true;
    cb_status = status;
    *((bool *) cbdata) = true;
}

/*
 * The request classes must construct to their documented defaults and
 * tear down cleanly.  A file_set owns its two path strings; the
 * destructor must free them (run under a leak checker to confirm).  A
 * request owns two lists; appending to them and releasing the request
 * must drain and release every member.
 */
static int test_classes(void)
{
    int failures = 0;
    prte_filem_base_process_set_t *pset;
    prte_filem_base_file_set_t *fset;
    prte_filem_base_request_t *req;

    /* process_set: source and sink both start INVALID */
    pset = PMIX_NEW(prte_filem_base_process_set_t);
    CHECK("process_set source rank invalid", PMIX_RANK_INVALID == pset->source.rank);
    CHECK("process_set sink rank invalid", PMIX_RANK_INVALID == pset->sink.rank);
    PMIX_RELEASE(pset);

    /* file_set: NULL targets, NONE hints, UNKNOWN type; destructor frees
     * the strings we hand it */
    fset = PMIX_NEW(prte_filem_base_file_set_t);
    CHECK("file_set local_target NULL", NULL == fset->local_target);
    CHECK("file_set remote_target NULL", NULL == fset->remote_target);
    CHECK("file_set local hint NONE", PRTE_FILEM_HINT_NONE == fset->local_hint);
    CHECK("file_set remote hint NONE", PRTE_FILEM_HINT_NONE == fset->remote_hint);
    CHECK("file_set type UNKNOWN", PRTE_FILEM_TYPE_UNKNOWN == fset->target_flag);
    fset->local_target = strdup("/some/local/path");
    fset->remote_target = strdup("some/remote/path");
    PMIX_RELEASE(fset);

    /* request: empty lists, UNKNOWN movement type; appending members and
     * releasing must drain both lists */
    req = PMIX_NEW(prte_filem_base_request_t);
    CHECK("request process_sets empty", 0 == pmix_list_get_size(&req->process_sets));
    CHECK("request file_sets empty", 0 == pmix_list_get_size(&req->file_sets));
    CHECK("request movement UNKNOWN", PRTE_FILEM_MOVE_TYPE_UNKNOWN == req->movement_type);

    pset = PMIX_NEW(prte_filem_base_process_set_t);
    pmix_list_append(&req->process_sets, &pset->super);
    fset = PMIX_NEW(prte_filem_base_file_set_t);
    fset->local_target = strdup("f");
    pmix_list_append(&req->file_sets, &fset->super);
    CHECK("request holds one process_set", 1 == pmix_list_get_size(&req->process_sets));
    CHECK("request holds one file_set", 1 == pmix_list_get_size(&req->file_sets));
    /* releasing the request must drain and release both members */
    PMIX_RELEASE(req);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_classes\n");
    }
    return failures;
}

/*
 * With no component selected, the global prte_filem is the "none" module
 * from filem_base_frame.c.  Every slot must be a safe no-op.  Most
 * importantly the fault_handler must be present and callable -- a NULL
 * there is a crash on daemon-fault recovery -- and preposition must fire
 * its completion callback so the state machine can advance.
 */
static int test_none_module(void)
{
    int failures = 0;
    bool done = false;

    /* every function pointer must be wired */
    CHECK("none init set", NULL != prte_filem.filem_init);
    CHECK("none finalize set", NULL != prte_filem.filem_finalize);
    CHECK("none fault_handler set", NULL != prte_filem.fault_handler);
    CHECK("none put set", NULL != prte_filem.put);
    CHECK("none get set", NULL != prte_filem.get);
    CHECK("none rm set", NULL != prte_filem.rm);
    CHECK("none wait set", NULL != prte_filem.wait);
    CHECK("none wait_all set", NULL != prte_filem.wait_all);
    CHECK("none preposition set", NULL != prte_filem.preposition_files);
    CHECK("none link_local set", NULL != prte_filem.link_local_files);

    /* the no-op transfer slots all return success */
    CHECK("none put succeeds", PRTE_SUCCESS == prte_filem.put(NULL));
    CHECK("none put_nb succeeds", PRTE_SUCCESS == prte_filem.put_nb(NULL));
    CHECK("none get succeeds", PRTE_SUCCESS == prte_filem.get(NULL));
    CHECK("none get_nb succeeds", PRTE_SUCCESS == prte_filem.get_nb(NULL));
    CHECK("none rm succeeds", PRTE_SUCCESS == prte_filem.rm(NULL));
    CHECK("none rm_nb succeeds", PRTE_SUCCESS == prte_filem.rm_nb(NULL));
    CHECK("none wait succeeds", PRTE_SUCCESS == prte_filem.wait(NULL));
    CHECK("none wait_all succeeds", PRTE_SUCCESS == prte_filem.wait_all(NULL));
    CHECK("none link_local succeeds", PRTE_SUCCESS == prte_filem.link_local_files(NULL, NULL));

    /* the fault handler must be safe to invoke (it is a no-op for none) */
    prte_filem.fault_handler(NULL);
    CHECK("none fault_handler returns", true);

    /* preposition must fire the completion callback with SUCCESS even
     * though it stages nothing -- otherwise the DVM hangs at VM_READY */
    cb_fired = false;
    cb_status = -1;
    CHECK("none preposition succeeds",
          PRTE_SUCCESS == prte_filem.preposition_files(NULL, completion_cb, &done));
    CHECK("none preposition fired callback", cb_fired);
    CHECK("none preposition callback status SUCCESS", PRTE_SUCCESS == cb_status);
    CHECK("none preposition passed cbdata", done);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_none_module\n");
    }
    return failures;
}

/*
 * The naming rules that keep a preloaded file inside the directory it is
 * meant to land in.
 */
static int test_path_rules(void)
{
    int failures = 0;

    /* leading dot directories are what a user types and what the app does
     * NOT open the file by -- they come off */
    CHECK("strip ./f", 0 == strcmp("f", prte_filem_base_strip_leading_dots("./f")));
    CHECK("strip ../f", 0 == strcmp("f", prte_filem_base_strip_leading_dots("../f")));
    CHECK("strip ../../a/b", 0 == strcmp("a/b", prte_filem_base_strip_leading_dots("../../a/b")));
    CHECK("strip /a/b", 0 == strcmp("a/b", prte_filem_base_strip_leading_dots("/a/b")));
    /* a name that merely begins with a dot is a dot-FILE and is left be */
    CHECK("keep .bashrc", 0 == strcmp(".bashrc", prte_filem_base_strip_leading_dots(".bashrc")));
    CHECK("keep ./.bashrc", 0 == strcmp(".bashrc", prte_filem_base_strip_leading_dots("./.bashrc")));
    /* an ordinary relative path is untouched -- that is the name the app
     * will open it by */
    CHECK("keep sub/f.dat", 0 == strcmp("sub/f.dat", prte_filem_base_strip_leading_dots("sub/f.dat")));
    CHECK("strip empty", 0 == strcmp("", prte_filem_base_strip_leading_dots("")));

    /* ".." anywhere else is the case stripping does not cover: these all
     * resolve outside the directory the file is placed in */
    CHECK("dotdot a/../../f", prte_filem_base_has_dotdot("a/../../f"));
    CHECK("dotdot leading", prte_filem_base_has_dotdot("../f"));
    CHECK("dotdot trailing", prte_filem_base_has_dotdot("a/.."));
    CHECK("dotdot alone", prte_filem_base_has_dotdot(".."));
    /* ... and these do not, however dot-heavy they look */
    CHECK("no dotdot in ..f", !prte_filem_base_has_dotdot("..f"));
    CHECK("no dotdot in a/..f/b", !prte_filem_base_has_dotdot("a/..f/b"));
    CHECK("no dotdot in a..b", !prte_filem_base_has_dotdot("a..b"));
    CHECK("no dotdot in plain", !prte_filem_base_has_dotdot("sub/dir/f.dat"));
    CHECK("no dotdot in dotfile", !prte_filem_base_has_dotdot(".bashrc"));
    CHECK("no dotdot in empty", !prte_filem_base_has_dotdot(""));
    CHECK("no dotdot in dot", !prte_filem_base_has_dotdot("."));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_path_rules\n");
    }
    return failures;
}

/*
 * An archive is extracted only if its listing keeps every member below the
 * directory it is unpacked in: no absolute name, no "..", and nothing
 * beneath a member that is not a directory, which is how a member is
 * written through a symbolic link the same archive made.
 */
static int members_ok(const char *list, const char *expect_bad)
{
    char **members = PMIx_Argv_split(list, ',');
    const char *bad = NULL;
    bool ok;
    int failures = 0;

    ok = prte_filem_base_archive_members_ok(members, &bad);
    if (NULL == expect_bad) {
        if (!ok) {
            fprintf(stderr, "FAIL [archive %s]: refused at %s\n", list,
                    (NULL == bad) ? "(null)" : bad);
            failures++;
        }
    } else if (ok || NULL == bad || 0 != strcmp(bad, expect_bad)) {
        fprintf(stderr, "FAIL [archive %s]: expected refusal at %s, got %s\n", list,
                expect_bad, ok ? "accepted" : (NULL == bad ? "(null)" : bad));
        failures++;
    }
    PMIx_Argv_free(members);
    return failures;
}

static int test_archive_members(void)
{
    int failures = 0;
    const char *bad = NULL;
    char dir[] = "/tmp/prte-filem-ar-XXXXXX";
    char *cmd = NULL, *line;
    char **listed = NULL;
    FILE *fp;
    bool failed = false;

    /* ordinary archives */
    failures += members_ok("a,b/,b/c,b/d/,b/d/e", NULL);
    failures += members_ok("./,./a,./b/,./b/c", NULL);
    failures += members_ok("x-y,x/,x/y", NULL);
    failures += members_ok("x,x-y/z,x.d/z", NULL);
    failures += members_ok(".bashrc,..f,a..b/c", NULL);
    CHECK("archive: no members", prte_filem_base_archive_members_ok(NULL, &bad));

    /* names that leave the directory themselves */
    failures += members_ok("a,/etc/f", "/etc/f");
    failures += members_ok("a,../f", "../f");
    failures += members_ok("a,b/../../f", "b/../../f");

    /* a name beneath a member that is not a directory: whatever that
     * member is - a link, say - the second is written through it */
    failures += members_ok("link,link/f", "link/f");
    failures += members_ok("d/,d/link,d/link/sub/f", "d/link/sub/f");
    /* the order does not matter, nor how the names are spelled */
    failures += members_ok("link/f,link", "link/f");
    failures += members_ok("./link,link/f", "link/f");
    failures += members_ok("link,.//link/./f", ".//link/./f");

    /* and the listing that check is made on is the one tar really gives:
     * an archive holding a symbolic link and a file beneath it is refused,
     * an ordinary one is not. Skipped where there is no tar to ask */
    if (NULL == mkdtemp(dir)) {
        CHECK("archive: mkdtemp", false);
        return failures;
    }
    pmix_asprintf(&cmd,
                  "cd %s && mkdir -p tree/sub && echo x > tree/sub/f && "
                  "tar cf ok.tar tree 2>/dev/null && "
                  "mkdir -p bad && ln -s /nonexistent-prte-dir bad/link && "
                  "tar cf a1.tar -C bad link 2>/dev/null && "
                  "mkdir -p bad2/link && echo x > bad2/link/f && "
                  "tar cf a2.tar -C bad2 link/f 2>/dev/null", dir);
    if (0 != system(cmd)) {
        fprintf(stdout, "SKIP test_archive_members (tar): could not build archives\n");
    } else {
        free(cmd);
        /* the ordinary archive */
        pmix_asprintf(&cmd, "tar tf %s/ok.tar", dir);
        fp = popen(cmd, "r");
        while (NULL != fp && NULL != (line = pmix_getline(fp, &failed))) {
            PMIx_Argv_append_nosize(&listed, line);
            free(line);
        }
        CHECK("archive: tar lists the ordinary archive", NULL != fp && 0 == pclose(fp));
        CHECK("archive: ... and it is accepted",
              prte_filem_base_archive_members_ok(listed, &bad));
        PMIx_Argv_free(listed);
        listed = NULL;
        free(cmd);
        /* the link, then a file beneath it: two archives' listings joined,
         * as one archive holding both would list them */
        pmix_asprintf(&cmd, "tar tf %s/a1.tar; tar tf %s/a2.tar", dir, dir);
        fp = popen(cmd, "r");
        while (NULL != fp && NULL != (line = pmix_getline(fp, &failed))) {
            PMIx_Argv_append_nosize(&listed, line);
            free(line);
        }
        CHECK("archive: tar lists the link archive", NULL != fp && 0 == pclose(fp));
        CHECK("archive: a link then a file beneath it is refused",
              !prte_filem_base_archive_members_ok(listed, &bad));
        PMIx_Argv_free(listed);
    }
    free(cmd);
    pmix_asprintf(&cmd, "rm -rf %s", dir);
    if (0 != system(cmd)) {
        fprintf(stderr, "note: could not remove %s\n", dir);
    }
    free(cmd);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_archive_members\n");
    }
    return failures;
}

/*
 * The directory a placed file goes into is reached one component at a time,
 * never through a symlink, and only through directories that are ours or
 * our group's.
 */
static int test_open_dir_under(void)
{
    int failures = 0, fd;
    char base[] = "/tmp/prte_filem_dir_XXXXXX";
    char *p = NULL;
    struct stat st;

    if (NULL == mkdtemp(base)) {
        fprintf(stderr, "FAIL [mkdtemp]: %s\n", strerror(errno));
        return 1;
    }

    fd = prte_filem_base_open_dir_under(base, NULL, 0755);
    CHECK("no subdirectory opens the root", 0 <= fd);
    if (0 <= fd) {
        close(fd);
    }

    fd = prte_filem_base_open_dir_under(base, "a/b", 0755);
    CHECK("missing directories are created", 0 <= fd);
    if (0 <= fd) {
        close(fd);
    }
    CHECK("asprintf", 0 <= pmix_asprintf(&p, "%s/a/b", base));
    CHECK("...where the name says", 0 == lstat(p, &st) && S_ISDIR(st.st_mode));
    free(p);

    fd = prte_filem_base_open_dir_under(base, "./a/b", 0755);
    CHECK("an existing directory of ours is used", 0 <= fd);
    if (0 <= fd) {
        close(fd);
    }

    /* a symlink anywhere in the path is not followed */
    CHECK("asprintf", 0 <= pmix_asprintf(&p, "%s/link", base));
    CHECK("symlink", 0 == symlink("a", p));
    free(p);
    fd = prte_filem_base_open_dir_under(base, "link/c", 0755);
    /* how the refusal is reported varies: Linux checks O_DIRECTORY first and says ENOTDIR,
     * O_NOFOLLOW itself says ELOOP, and FreeBSD reports O_NOFOLLOW on a symlink as EMLINK */
    CHECK("a symlink in the path is refused",
          0 > fd && (ELOOP == errno || EMLINK == errno || ENOTDIR == errno));
    CHECK("asprintf", 0 <= pmix_asprintf(&p, "%s/a/c", base));
    CHECK("...and nothing is made through it", 0 != lstat(p, &st));
    free(p);

    /* nor is a file */
    CHECK("asprintf", 0 <= pmix_asprintf(&p, "%s/file", base));
    fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK("create file", 0 <= fd);
    if (0 <= fd) {
        close(fd);
    }
    free(p);
    fd = prte_filem_base_open_dir_under(base, "file/c", 0755);
    CHECK("a file in the path is refused", 0 > fd && ENOTDIR == errno);

    fd = prte_filem_base_open_dir_under(base, "a/../a", 0755);
    CHECK("'..' is refused", 0 > fd && EINVAL == errno);

    /* a directory someone else owns: refused unless its group is ours.
     * Only root can make one. */
    if (0 == geteuid()) {
        CHECK("asprintf", 0 <= pmix_asprintf(&p, "%s/theirs", base));
        CHECK("mkdir theirs", 0 == mkdir(p, 0777));
        CHECK("chown theirs", 0 == chown(p, 65534, 65534));
        fd = prte_filem_base_open_dir_under(base, "theirs/c", 0755);
        CHECK("another user's directory in another group is refused", 0 > fd && EACCES == errno);
        CHECK("chgrp theirs", 0 == chown(p, 65534, getegid()));
        fd = prte_filem_base_open_dir_under(base, "theirs/c", 0755);
        CHECK("another user's directory in our group is used", 0 <= fd);
        if (0 <= fd) {
            close(fd);
        }
        free(p);
    }

    CHECK("asprintf", 0 <= pmix_asprintf(&p, "rm -rf '%s'", base));
    CHECK("cleanup", 0 == system(p));
    free(p);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_open_dir_under\n");
    }
    return failures;
}

/*
 * The temporary a placed file is written to before it is renamed into
 * place: always a new file, under a name of its own, with the mode it was
 * asked for whatever the umask, and not inherited by anything this process
 * starts.
 */
static int test_open_temp(void)
{
    int failures = 0, dfd, fd1, fd2, fl;
    char base[] = "/tmp/prte_filem_test_XXXXXX";
    char *t1 = NULL, *t2 = NULL;
    struct stat st;
    mode_t old;

    if (NULL == mkdtemp(base)) {
        fprintf(stderr, "FAIL [mkdtemp]: %s\n", strerror(errno));
        return 1;
    }
    dfd = open(base, O_RDONLY | O_DIRECTORY);
    CHECK("open dir", 0 <= dfd);

    old = umask(077);
    fd1 = prte_filem_base_open_temp_at(dfd, "data.bin", 0755, &t1);
    fd2 = prte_filem_base_open_temp_at(dfd, "data.bin", 0644, &t2);
    umask(old);
    CHECK("a temporary is created", 0 <= fd1 && NULL != t1);
    CHECK("named for the destination",
          NULL != t1 && 0 == strncmp(t1, "data.bin.prte-tmp.", 18) && 24 == strlen(t1));
    CHECK("a second is created", 0 <= fd2 && NULL != t2);
    CHECK("under a different name", NULL != t1 && NULL != t2 && 0 != strcmp(t1, t2));
    CHECK("the mode asked for, whatever the umask",
          NULL != t1 && 0 == fstatat(dfd, t1, &st, AT_SYMLINK_NOFOLLOW)
              && 0755 == (st.st_mode & 07777) && 0 == st.st_size);
    fl = (0 <= fd1) ? fcntl(fd1, F_GETFD) : -1;
    CHECK("close-on-exec", 0 <= fl && 0 != (fl & FD_CLOEXEC));
    if (0 <= fd1) {
        close(fd1);
    }
    if (0 <= fd2) {
        close(fd2);
    }
    if (NULL != t1) {
        unlinkat(dfd, t1, 0);
    }
    if (NULL != t2) {
        unlinkat(dfd, t2, 0);
    }
    free(t1);
    free(t2);

    /* nowhere to put it: an error, and nothing to clean up */
    t1 = (char *) 1;
    fd1 = prte_filem_base_open_temp_at(-1, "data.bin", 0644, &t1);
    CHECK("no directory is an error", 0 > fd1 && NULL == t1);

    close(dfd);
    rmdir(base);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_open_temp\n");
    }
    return failures;
}

#if PRTE_TEST_FILEM_RAW
/*
 * filem/raw's receive side, driven through its handler.
 *
 * Chunks are handed to prte_filem_raw_recv_files() as a broadcast is: from
 * this daemon itself. The daemon's acks travel to the HNP, which the test
 * makes this process, so they come back here as messages to self and are
 * caught on PRTE_RML_TAG_FILEM_BASE_RESP. Only the pieces of the RML that
 * a send to self touches are set up.
 */
#define RAW_JOB_A "filem-test@1"
#define RAW_JOB_B "filem-test@2"

static int raw_nacks = 0;
static int raw_ack_status = 0;
static char raw_ack_file[256];
static pmix_nspace_t raw_ack_ns;
static char raw_top[] = "/tmp/prte_filem_raw_XXXXXX";
/* the raw cases started a PMIx server, which main() finalizes */
static bool raw_server_up = false;

static void raw_ack_cb(int status, pmix_proc_t *sender, pmix_data_buffer_t *buffer,
                       prte_rml_tag_t tag, void *cbdata)
{
    char *file = NULL;
    int32_t n, st = 0;
    PRTE_HIDE_UNUSED_PARAMS(status, sender, tag, cbdata);

    n = 1;
    if (PMIX_SUCCESS != PMIx_Data_unpack(NULL, buffer, &file, &n, PMIX_STRING)) {
        return;
    }
    n = 1;
    (void) PMIx_Data_unpack(NULL, buffer, &raw_ack_ns, &n, PMIX_PROC_NSPACE);
    n = 1;
    (void) PMIx_Data_unpack(NULL, buffer, &st, &n, PMIX_INT32);
    pmix_string_copy(raw_ack_file, (NULL == file) ? "" : file, sizeof(raw_ack_file));
    raw_ack_status = st;
    raw_nacks++;
    free(file);
}

static void raw_spin(void)
{
    int i;

    for (i = 0; i < 50; i++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
    }
}

/* one chunk, packed as send_chunk() packs it */
static void raw_chunk_of(const pmix_proc_t *from, const char *job, const char *file,
                         int32_t nchunk, const char *bytes, int32_t nbytes, int32_t type)
{
    pmix_data_buffer_t buf;
    pmix_nspace_t ns;
    pmix_proc_t sender;
    uint32_t mode = 0644;
    char *f = (char *) file;

    PMIX_LOAD_NSPACE(ns, job);
    PMIX_XFER_PROCID(&sender, (NULL == from) ? PRTE_PROC_MY_NAME : from);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    (void) PMIx_Data_pack(NULL, &buf, &f, 1, PMIX_STRING);
    (void) PMIx_Data_pack(NULL, &buf, &ns, 1, PMIX_PROC_NSPACE);
    (void) PMIx_Data_pack(NULL, &buf, &nchunk, 1, PMIX_INT32);
    (void) PMIx_Data_pack(NULL, &buf, &nbytes, 1, PMIX_INT32);
    if (0 < nbytes) {
        (void) PMIx_Data_pack(NULL, &buf, (void *) bytes, nbytes, PMIX_BYTE);
    }
    if (0 == nchunk) {
        (void) PMIx_Data_pack(NULL, &buf, &type, 1, PMIX_INT32);
        (void) PMIx_Data_pack(NULL, &buf, &mode, 1, PMIX_UINT32);
    }
    prte_filem_raw_recv_files(PRTE_SUCCESS, &sender, &buf, PRTE_RML_TAG_FILEM_BASE, NULL);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    raw_spin();
}

static void raw_chunk(const pmix_proc_t *from, const char *job, const char *file, int32_t nchunk,
                      const char *bytes)
{
    raw_chunk_of(from, job, file, nchunk, bytes, (NULL == bytes) ? 0 : (int32_t) strlen(bytes),
                 PRTE_FILEM_TYPE_FILE);
}

/* Run the event loop until the count of acks passes n, for up to secs
 * seconds: an archive is acked once tar has finished with it */
static bool raw_wait_acks_for(int n, int secs)
{
    struct timespec start, now, tp = {0, 1000000};

    clock_gettime(CLOCK_MONOTONIC, &start);
    while (raw_nacks <= n) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (secs <= now.tv_sec - start.tv_sec) {
            return false;
        }
        nanosleep(&tp, NULL);
    }
    return true;
}

static bool raw_wait_acks(int n)
{
    return raw_wait_acks_for(n, 10);
}

/* what is staged for a job's file, or NULL */
static char *raw_staged(const char *job, const char *file)
{
    pmix_nspace_t ns;
    char *dir, *path, *out = NULL;
    char data[256];
    ssize_t n;
    int fd;

    PMIX_LOAD_NSPACE(ns, job);
    dir = prte_filem_raw_stage_dir(ns);
    if (NULL == dir) {
        return NULL;
    }
    path = pmix_os_path(false, dir, file, NULL);
    free(dir);
    fd = open(path, O_RDONLY);
    free(path);
    if (0 > fd) {
        return NULL;
    }
    n = read(fd, data, sizeof(data) - 1);
    close(fd);
    if (0 <= n) {
        data[n] = '\0';
        out = strdup(data);
    }
    return out;
}

static bool raw_is(const char *job, const char *file, const char *want)
{
    char *got = raw_staged(job, file);
    bool ok = (NULL != got && 0 == strcmp(got, want));

    free(got);
    return ok;
}

static prte_filem_raw_incoming_t *raw_find(const char *job, const char *file)
{
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, job);
    return prte_filem_raw_find_incoming(ns, file);
}

static int raw_open_fds(void)
{
    int fd, n = 0;

    for (fd = 0; fd < 1024; fd++) {
        if (0 <= fcntl(fd, F_GETFD)) {
            n++;
        }
    }
    return n;
}

static int test_raw_per_job(void)
{
    int failures = 0;
    pmix_nspace_t ns;
    char *dir;

    /* two jobs send a file of the same name at once, their chunks
     * interleaved: each is staged for its own job */
    raw_chunk(NULL, RAW_JOB_A, "in.dat", 0, "AA");
    raw_chunk(NULL, RAW_JOB_B, "in.dat", 0, "BB");
    raw_chunk(NULL, RAW_JOB_A, "in.dat", 1, "aa");
    raw_chunk(NULL, RAW_JOB_B, "in.dat", 1, "bb");
    raw_nacks = 0;
    raw_chunk(NULL, RAW_JOB_A, "in.dat", 2, NULL);
    CHECK("the first job's file is acked for that job",
          1 == raw_nacks && PRTE_SUCCESS == raw_ack_status &&
              PMIX_CHECK_NSPACE_STRICT(raw_ack_ns, RAW_JOB_A));
    raw_chunk(NULL, RAW_JOB_B, "in.dat", 2, NULL);
    CHECK("and the second job's for that one",
          2 == raw_nacks && PMIX_CHECK_NSPACE_STRICT(raw_ack_ns, RAW_JOB_B));
    CHECK("each job's copy holds its own bytes",
          raw_is(RAW_JOB_A, "in.dat", "AAaa") && raw_is(RAW_JOB_B, "in.dat", "BBbb"));
    CHECK("each has a record of its own",
          NULL != raw_find(RAW_JOB_A, "in.dat") && NULL != raw_find(RAW_JOB_B, "in.dat") &&
              raw_find(RAW_JOB_A, "in.dat") != raw_find(RAW_JOB_B, "in.dat"));

    /* a job that ends takes its staged files with it, and only its own */
    PMIX_LOAD_NSPACE(ns, RAW_JOB_A);
    prte_filem_raw_module.job_complete(ns);
    CHECK("the ended job's record is gone", NULL == raw_find(RAW_JOB_A, "in.dat"));
    dir = prte_filem_raw_stage_dir(ns);
    CHECK("and its directory", NULL != dir && 0 != access(dir, F_OK));
    free(dir);
    CHECK("the other job's file stays",
          NULL != raw_find(RAW_JOB_B, "in.dat") && raw_is(RAW_JOB_B, "in.dat", "BBbb"));
    PMIX_LOAD_NSPACE(ns, RAW_JOB_B);
    prte_filem_raw_module.job_complete(ns);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_raw_per_job\n");
    }
    return failures;
}

static int test_raw_stray_chunks(void)
{
    int failures = 0;
    pmix_proc_t peer;
    prte_filem_raw_incoming_t *in;
    pmix_nspace_t ns;

    /* sent directly, not broadcast: nothing is staged */
    PMIX_LOAD_PROCID(&peer, PRTE_PROC_MY_NAME->nspace, 3);
    raw_chunk(&peer, RAW_JOB_A, "direct.dat", 0, "xx");
    CHECK("a chunk not delivered by the broadcast is dropped",
          NULL == raw_find(RAW_JOB_A, "direct.dat") && NULL == raw_staged(RAW_JOB_A, "direct.dat"));

    /* a later chunk with no first chunk before it starts nothing */
    raw_chunk(NULL, RAW_JOB_A, "orphan.dat", 3, "zz");
    CHECK("a later chunk with no transfer under way is dropped",
          NULL == raw_find(RAW_JOB_A, "orphan.dat"));

    /* nor does one after the end of a transfer touch the staged file */
    raw_nacks = 0;
    raw_chunk(NULL, RAW_JOB_A, "done.dat", 0, "ok");
    raw_chunk(NULL, RAW_JOB_A, "done.dat", 1, NULL);
    raw_chunk(NULL, RAW_JOB_A, "done.dat", 2, "late");
    in = raw_find(RAW_JOB_A, "done.dat");
    CHECK("a chunk after the end is dropped",
          NULL != in && !in->failed && raw_is(RAW_JOB_A, "done.dat", "ok") && 1 == raw_nacks &&
              PRTE_SUCCESS == raw_ack_status);
    CHECK("and the file is still there to place",
          NULL != in && NULL != in->link_pts && 0 == strcmp("done.dat", in->link_pts[0]));

    /* a job name that is not one directory entry stages nothing */
    raw_nacks = 0;
    raw_chunk(NULL, "filem-test@..", "up.dat", 0, "no");
    in = raw_find("filem-test@..", "up.dat");
    CHECK("a job name that is not a single entry is refused",
          1 == raw_nacks && PRTE_ERR_BAD_PARAM == raw_ack_status && NULL != in && in->failed);
    PMIX_LOAD_NSPACE(ns, "filem-test@..");
    prte_filem_raw_module.job_complete(ns);
    PMIX_LOAD_NSPACE(ns, RAW_JOB_A);
    prte_filem_raw_module.job_complete(ns);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_raw_stray_chunks\n");
    }
    return failures;
}

static int test_raw_restage(void)
{
    int failures = 0, before;
    prte_filem_raw_incoming_t *in;
    pmix_nspace_t ns;
    char *dir, *block;

    /* a first chunk in the middle of a transfer starts it again, and the
     * descriptor of the one it replaces is closed */
    before = raw_open_fds();
    raw_chunk(NULL, RAW_JOB_A, "re.dat", 0, "11");
    raw_chunk(NULL, RAW_JOB_A, "re.dat", 1, "22");
    raw_chunk(NULL, RAW_JOB_A, "re.dat", 0, "33");
    raw_chunk(NULL, RAW_JOB_A, "re.dat", 1, NULL);
    CHECK("a restaged file holds the new bytes", raw_is(RAW_JOB_A, "re.dat", "33"));
    CHECK("and no descriptor is left open", before == raw_open_fds());

    /* a file this daemon cannot create: refused, and remembered as such, so
     * the rest of its chunks find the refusal rather than starting anew */
    PMIX_LOAD_NSPACE(ns, RAW_JOB_A);
    dir = prte_filem_raw_stage_dir(ns);
    block = pmix_os_path(false, dir, "sub", NULL);
    close(open(block, O_CREAT | O_WRONLY, 0600));
    raw_nacks = 0;
    raw_chunk(NULL, RAW_JOB_A, "sub/f.dat", 0, "aa");
    in = raw_find(RAW_JOB_A, "sub/f.dat");
    CHECK("a file that cannot be created is refused",
          1 == raw_nacks && PRTE_ERR_FILE_WRITE_FAILURE == raw_ack_status && NULL != in &&
              in->failed && !in->receiving);
    raw_chunk(NULL, RAW_JOB_A, "sub/f.dat", 1, "bb");
    raw_chunk(NULL, RAW_JOB_A, "sub/f.dat", 2, NULL);
    CHECK("its later chunks are dropped against the refusal",
          raw_find(RAW_JOB_A, "sub/f.dat") == in && in->failed && 1 == raw_nacks);
    /* and a first chunk stages it afresh once it can be */
    unlink(block);
    raw_chunk(NULL, RAW_JOB_A, "sub/f.dat", 0, "cc");
    raw_chunk(NULL, RAW_JOB_A, "sub/f.dat", 1, NULL);
    in = raw_find(RAW_JOB_A, "sub/f.dat");
    CHECK("a refused file can be staged again",
          NULL != in && !in->failed && raw_is(RAW_JOB_A, "sub/f.dat", "cc") && 2 == raw_nacks &&
              PRTE_SUCCESS == raw_ack_status);
    free(block);
    free(dir);
    prte_filem_raw_module.job_complete(ns);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_raw_restage\n");
    }
    return failures;
}

/* The bytes of a tar archive holding name with content, made by tar */
static char *raw_make_tar(const char *name, const char *content, int32_t *len)
{
    char dir[] = "/tmp/prte_filem_tar_XXXXXX";
    char *path, *tarpath, *data = NULL;
    char *argv[] = {"tar", "cf", NULL, NULL, NULL};
    prte_child_opts_t opts;
    prte_child_t *c = NULL;
    struct stat st;
    int fd;
    bool written = false;

    if (NULL == mkdtemp(dir)) {
        return NULL;
    }
    path = pmix_os_path(false, dir, name, NULL);
    tarpath = pmix_os_path(false, dir, "out.tar", NULL);
    fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (0 <= fd) {
        /* an archive of a member short of its content would test nothing */
        written = (ssize_t) strlen(content) == write(fd, content, strlen(content));
        close(fd);
    }
    argv[2] = tarpath;
    argv[3] = (char *) name;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.cwd = dir;
    if (written && PRTE_SUCCESS == prte_child_run(&opts, &c) && prte_child_succeeded(c->status) &&
        0 == stat(tarpath, &st) && 0 < st.st_size &&
        NULL != (data = malloc(st.st_size)) && 0 <= (fd = open(tarpath, O_RDONLY))) {
        *len = (int32_t) read(fd, data, st.st_size);
        close(fd);
    }
    if (NULL != c) {
        PMIX_RELEASE(c);
    }
    (void) pmix_os_dirpath_destroy(dir, true, NULL);
    free(path);
    free(tarpath);
    return data;
}

static int test_raw_archive(void)
{
    int failures = 0, before;
    char cwd[PRTE_PATH_MAX], after[PRTE_PATH_MAX];
    prte_filem_raw_incoming_t *in;
    pmix_nspace_t ns;
    int32_t len = 0;
    char *tar;

    PMIX_LOAD_NSPACE(ns, RAW_JOB_A);
    tar = raw_make_tar("one.txt", "hello", &len);
    CHECK("a test archive was made", NULL != tar && 0 < len);
    if (NULL == tar) {
        return failures;
    }
    if (NULL == getcwd(cwd, sizeof(cwd))) {
        cwd[0] = '\0';
    }

    /* an archive is listed, then unpacked in the job's staging directory,
     * by tar - its name one argument, spaces and all - and acked when tar
     * is done */
    before = raw_nacks;
    raw_chunk_of(NULL, RAW_JOB_A, "my arc.tar", 0, tar, len, PRTE_FILEM_TYPE_TAR);
    raw_chunk_of(NULL, RAW_JOB_A, "my arc.tar", 1, NULL, 0, PRTE_FILEM_TYPE_TAR);
    CHECK("an archive is acked once unpacked", raw_wait_acks(before));
    CHECK("successfully", PRTE_SUCCESS == raw_ack_status &&
                              0 == strcmp("my arc.tar", raw_ack_file));
    CHECK("its member is staged", raw_is(RAW_JOB_A, "one.txt", "hello"));
    in = raw_find(RAW_JOB_A, "my arc.tar");
    CHECK("and is the link point", NULL != in && NULL != in->link_pts &&
                                       0 == strcmp("one.txt", in->link_pts[0]) &&
                                       NULL == in->unpack);
    CHECK("this daemon's own directory is not changed",
          NULL != getcwd(after, sizeof(after)) && 0 == strcmp(cwd, after));

    /* an archive tar cannot read is refused */
    before = raw_nacks;
    raw_chunk_of(NULL, RAW_JOB_A, "bad.tar", 0, "this is not a tar archive", 25,
                 PRTE_FILEM_TYPE_TAR);
    raw_chunk_of(NULL, RAW_JOB_A, "bad.tar", 1, NULL, 0, PRTE_FILEM_TYPE_TAR);
    CHECK("an unreadable archive is answered", raw_wait_acks(before));
    CHECK("with a refusal", PRTE_ERR_FILE_WRITE_FAILURE == raw_ack_status &&
                                0 == strcmp("bad.tar", raw_ack_file));
    prte_filem_raw_module.job_complete(ns);

    /* a job that ends while its archive is being unpacked stops the tar,
     * and nothing is acked for it after */
    before = raw_nacks;
    raw_chunk_of(NULL, RAW_JOB_A, "late.tar", 0, tar, len, PRTE_FILEM_TYPE_TAR);
    raw_chunk_of(NULL, RAW_JOB_A, "late.tar", 1, NULL, 0, PRTE_FILEM_TYPE_TAR);
    in = raw_find(RAW_JOB_A, "late.tar");
    CHECK("tar is running for it", NULL != in && NULL != in->unpack);
    prte_filem_raw_module.job_complete(ns);
    CHECK("no ack once the job has ended", !raw_wait_acks_for(before, 2) && before == raw_nacks);

    free(tar);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_raw_archive\n");
    }
    return failures;
}

static int test_raw_acks(void)
{
    int failures = 0;
    prte_filem_raw_xfer_t *xfer;
    pmix_proc_t dmn, other;
    pmix_nspace_t a, b;

    PMIX_LOAD_NSPACE(a, RAW_JOB_A);
    PMIX_LOAD_NSPACE(b, RAW_JOB_B);
    xfer = PMIX_NEW(prte_filem_raw_xfer_t);
    PMIX_LOAD_NSPACE(xfer->nspace, RAW_JOB_A);
    xfer->file = strdup("in.dat");
    xfer->nexpected = 4;
    xfer->horizon = 4;

    PMIX_LOAD_PROCID(&dmn, PRTE_PROC_MY_NAME->nspace, 2);
    CHECK("an ack for another job's file of that name is not this one's",
          0 == prte_filem_raw_take_ack(xfer, &dmn, b, "in.dat", PRTE_SUCCESS) &&
              0 == xfer->nrecvd);
    CHECK("nor one for another file", 0 == prte_filem_raw_take_ack(xfer, &dmn, a, "x", 0));
    PMIX_LOAD_PROCID(&other, "some-other-job", 1);
    CHECK("one from outside the DVM is not counted",
          -1 == prte_filem_raw_take_ack(xfer, &other, a, "in.dat", PRTE_ERROR) &&
              0 == xfer->nrecvd && PRTE_SUCCESS == xfer->status);
    PMIX_LOAD_PROCID(&other, PRTE_PROC_MY_NAME->nspace, 4);
    CHECK("nor one from a daemon it was not sent to",
          -1 == prte_filem_raw_take_ack(xfer, &other, a, "in.dat", 0) && 0 == xfer->nrecvd);
    other.rank = 0x7ffffff0;
    CHECK("however high its rank",
          -1 == prte_filem_raw_take_ack(xfer, &other, a, "in.dat", 0) && 0 == xfer->nrecvd &&
              pmix_bitmap_size(&xfer->acked) < 1024);
    CHECK("a daemon it was sent to is counted",
          1 == prte_filem_raw_take_ack(xfer, &dmn, a, "in.dat", PRTE_SUCCESS) &&
              1 == xfer->nrecvd);
    CHECK("once", 1 == prte_filem_raw_take_ack(xfer, &dmn, a, "in.dat", PRTE_SUCCESS) &&
                      1 == xfer->nrecvd);
    PMIX_RELEASE(xfer);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_raw_acks\n");
    }
    return failures;
}

static int test_filem_raw(void)
{
    int failures = 0;
    pmix_proc_t saved_hnp;
    char *saved_top;
    prte_proc_type_t saved_type;
    pmix_status_t prc;

    if (NULL == mkdtemp(raw_top)) {
        fprintf(stderr, "FAIL [raw]: mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "FAIL [raw]: PMIx_server_init: %s\n", PMIx_Error_string(prc));
        return 1;
    }
    raw_server_up = true;
    saved_top = prte_process_info.top_session_dir;
    prte_process_info.top_session_dir = raw_top;
    PMIX_XFER_PROCID(&saved_hnp, PRTE_PROC_MY_HNP);
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "filem-test@0", 0);
    PMIX_XFER_PROCID(PRTE_PROC_MY_HNP, PRTE_PROC_MY_NAME);

    /* what a send to self passes through */
    PMIX_CONSTRUCT(&prte_rml_base.posted_recvs, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.unmatched_msgs, pmix_list_t);
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 64);
    prte_rml_base.n_dmns = 4;
    PRTE_RML_RECV(PRTE_NAME_WILDCARD, PRTE_RML_TAG_FILEM_BASE_RESP, PRTE_RML_PERSISTENT,
                  raw_ack_cb, NULL);

    /* a daemon's module: the HNP's would take the acks for itself */
    saved_type = prte_process_info.proc_type;
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    /* an archive is unpacked by tar, reaped as a daemon reaps */
    (void) prte_wait_init();
    (void) prte_filem_raw_module.filem_init();
    raw_spin();

    failures += test_raw_per_job();
    failures += test_raw_stray_chunks();
    failures += test_raw_restage();
    failures += test_raw_archive();
    failures += test_raw_acks();

    (void) prte_filem_raw_module.filem_finalize();
    (void) prte_wait_finalize();
    prte_process_info.proc_type = saved_type;
    PRTE_RML_CANCEL(PRTE_NAME_WILDCARD, PRTE_RML_TAG_FILEM_BASE_RESP);
    raw_spin();
    PMIX_LIST_DESTRUCT(&prte_rml_base.posted_recvs);
    PMIX_LIST_DESTRUCT(&prte_rml_base.unmatched_msgs);
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    PMIX_XFER_PROCID(PRTE_PROC_MY_HNP, &saved_hnp);
    (void) pmix_os_dirpath_destroy(raw_top, true, NULL);
    prte_process_info.top_session_dir = saved_top;
    /* PMIx_server_finalize waits for main(): see there */
    return failures;
}
#endif

int main(void)
{
    int rc, failures = 0;

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }

    /* open the framework so its verbosity channel is valid and the
     * request classes are registered.  We deliberately do NOT run
     * prte_filem_base_select(), so the global prte_filem remains the
     * default "none" module that frame.c installs.
     */
    rc = pmix_mca_base_framework_open(&prte_filem_base_framework,
                                      PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "filem framework open failed: %d\n", rc);
        prte_finalize();
        return 1;
    }

    failures += test_classes();
    failures += test_none_module();
    failures += test_path_rules();
    failures += test_archive_members();
    failures += test_open_dir_under();
    failures += test_open_temp();
#if PRTE_TEST_FILEM_RAW
    /* the module's handlers set their events on the progress base */
    rc = prte_event_base_open();
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_event_base_open failed: %d\n", rc);
        failures++;
    } else {
        failures += test_filem_raw();
    }
#endif

    (void) pmix_mca_base_framework_close(&prte_filem_base_framework);
#if PRTE_TEST_FILEM_RAW
    /* Frameworks first, PMIx second.  PMIx_server_finalize finalizes PMIx's
     * runtime - its MCA base and variable system, and its class system -
     * which closing the filem framework still uses, so closing it after the
     * raw cases had finalized the server read freed state. */
    if (raw_server_up) {
        PMIx_server_finalize();
    }
#endif

    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all filem unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d filem unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
