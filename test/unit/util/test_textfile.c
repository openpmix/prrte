/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the line reader the hostfile and rankfile parsers share.
 *
 * Everything here is about the two jobs it does before its caller sees a
 * thing -- deciding where a line ends and where a comment does -- because
 * those are the decisions that used to belong to a flex scanner, and the
 * ones a caller cannot check for itself.  Each case renders the reader's
 * whole answer for a file as "<lineno>:<field>|<field>;" so that a line
 * skipped, a field split in the wrong place, or a line number that drifts
 * is a visible difference rather than a silent one.
 */

#include "prte_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "constants.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_runas.h"
#include "src/util/textfile.h"

int test_textfile(void);

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [textfile:%s]: %s\n", label, #cond);  \
            failures++;                                                 \
        }                                                               \
    } while (0)

static char *read_all(const char *body, size_t bodylen)
{
    prte_textfile_t tf;
    char path[256];
    char *out = NULL, *tmp;
    char **f;
    FILE *fp;
    int i;

    snprintf(path, sizeof(path), "prte_tf_%lu_%p.txt", (unsigned long) getpid(), (void *) body);
    fp = fopen(path, "w");
    if (NULL == fp) {
        return NULL;
    }
    fwrite(body, 1, bodylen, fp);
    fclose(fp);

    if (PRTE_SUCCESS != prte_textfile_open(&tf, path, geteuid(), getegid())) {
        unlink(path);
        return strdup("<open failed>");
    }

    out = strdup("");
    while (NULL != (f = prte_textfile_next(&tf))) {
        pmix_asprintf(&tmp, "%s%d:", out, tf.lineno);
        free(out);
        out = tmp;
        for (i = 0; NULL != f[i]; i++) {
            pmix_asprintf(&tmp, "%s%s%s", out, (0 == i) ? "" : "|", f[i]);
            free(out);
            out = tmp;
        }
        pmix_asprintf(&tmp, "%s;", out);
        free(out);
        out = tmp;
    }
    prte_textfile_close(&tf);
    unlink(path);
    return out;
}

/* As read_all(), but also reports whether the reader stopped short.  A
 * short read is not visible in the fields -- that is the whole point of the
 * "failed" flag -- so it needs its own way in. */
static char *read_all_status(const char *body, size_t bodylen, bool *failed)
{
    prte_textfile_t tf;
    char path[256];
    char *out = NULL, *tmp;
    char **f;
    FILE *fp;
    int i;

    *failed = false;
    snprintf(path, sizeof(path), "prte_tf_%lu_%p.txt", (unsigned long) getpid(), (void *) body);
    fp = fopen(path, "w");
    if (NULL == fp) {
        return NULL;
    }
    fwrite(body, 1, bodylen, fp);
    fclose(fp);

    if (PRTE_SUCCESS != prte_textfile_open(&tf, path, geteuid(), getegid())) {
        unlink(path);
        return strdup("<open failed>");
    }

    out = strdup("");
    while (NULL != (f = prte_textfile_next(&tf))) {
        pmix_asprintf(&tmp, "%s%d:", out, tf.lineno);
        free(out);
        out = tmp;
        for (i = 0; NULL != f[i]; i++) {
            pmix_asprintf(&tmp, "%s%s%s", out, (0 == i) ? "" : "|", f[i]);
            free(out);
            out = tmp;
        }
        pmix_asprintf(&tmp, "%s;", out);
        free(out);
        out = tmp;
    }
    *failed = tf.failed;
    prte_textfile_close(&tf);
    unlink(path);
    return out;
}

static int expect(const char *label, const char *body, const char *want, int *failures)
{
    char *got = read_all(body, strlen(body));

    if (NULL == got) {
        fprintf(stderr, "FAIL [textfile:%s]: could not write a temp file\n", label);
        (*failures)++;
        return 1;
    }
    if (0 != strcmp(got, want)) {
        fprintf(stderr, "FAIL [textfile:%s]\n  expected: %s\n  actual:   %s\n", label, want, got);
        (*failures)++;
        free(got);
        return 1;
    }
    free(got);
    return 0;
}

int test_textfile(void)
{
    int failures = 0;
    prte_textfile_t tf;
    char *big, *want, *got;
    size_t i;

    /* --- fields and the equals sign ------------------------------- */
    expect("one field", "hostA\n", "1:hostA;", &failures);
    expect("two fields", "hostA hostB\n", "1:hostA|hostB;", &failures);
    expect("an equals binds tight", "slots=4\n", "1:slots|=|4;", &failures);
    expect("an equals with spaces", "slots = 4\n", "1:slots|=|4;", &failures);
    expect("an equals on the left only", "slots= 4\n", "1:slots|=|4;", &failures);
    expect("an equals on the right only", "slots =4\n", "1:slots|=|4;", &failures);
    expect("two equals in one field", "a=b=c\n", "1:a|=|b|=|c;", &failures);
    expect("a bare equals", "=\n", "1:=;", &failures);
    expect("tabs separate", "hostA\tslots=4\n", "1:hostA|slots|=|4;", &failures);
    expect("leading whitespace", "   hostA\n", "1:hostA;", &failures);
    expect("trailing whitespace", "hostA   \n", "1:hostA;", &failures);

    /* --- line endings ---------------------------------------------- */
    expect("no trailing newline", "hostA", "1:hostA;", &failures);
    expect("crlf", "hostA\r\nhostB\r\n", "1:hostA;2:hostB;", &failures);
    expect("a lone carriage return is whitespace", "hostA\rhostB\n", "1:hostA|hostB;", &failures);
    expect("blank lines are skipped but counted", "\n\nhostA\n", "3:hostA;", &failures);
    expect("a whitespace-only line is blank", "   \nhostA\n", "2:hostA;", &failures);
    expect("an empty file", "", "", &failures);

    /* --- comments --------------------------------------------------- */
    expect("hash to end of line", "hostA # and this\n", "1:hostA;", &failures);
    expect("a whole-line hash comment", "# all of it\nhostA\n", "2:hostA;", &failures);
    expect("slash-slash to end of line", "hostA // and this\n", "1:hostA;", &failures);
    expect("a block comment mid-line", "hostA /* x */ slots=4\n", "1:hostA|slots|=|4;", &failures);
    expect("a block comment before a field", "/* x */ hostA\n", "1:hostA;", &failures);
    expect("a block comment does not join fields", "host/* x */A\n", "1:host|A;", &failures);
    expect("a block comment across lines", "/* one\n   two */ hostA\n", "2:hostA;", &failures);
    expect("a block comment swallowing a line", "hostA\n/* x\n   y */\nhostB\n", "1:hostA;4:hostB;",
           &failures);
    expect("an unterminated block comment", "hostA\n/* never closed\nhostB\n", "1:hostA;",
           &failures);
    expect("a hash inside a field", "host#A\n", "1:host;", &failures);
    expect("a hash inside a block comment", "/* # */ hostA\n", "1:hostA;", &failures);
    expect("a block marker inside a line comment", "# /* x\nhostA\n", "2:hostA;", &failures);

    /* --- a line longer than any fixed buffer ------------------------
     * A line read in pieces would have its remainder read as a record of
     * its own.  A rankfile naming a long cpu list is not an absurd thing
     * to write, so a line is read whole, up to PRTE_TEXTFILE_MAX_LINE -
     * far longer than any such list; past it the file is refused, below. */
    big = (char *) malloc(9000);
    want = (char *) malloc(9000);
    if (NULL != big && NULL != want) {
        strcpy(big, "hostA slot=");
        for (i = 0; i < 4000; i++) {
            strcat(big, "9");
        }
        strcpy(want, "1:hostA|slot|=|");
        strcat(want, big + strlen("hostA slot="));
        strcat(want, ";");
        strcat(big, "\n");
        got = read_all(big, strlen(big));
        CHECK("a 4000-character field survives", NULL != got && 0 == strcmp(got, want));
        if (NULL != got) {
            free(got);
        }
    }
    free(big);
    free(want);

    /* --- a byte a text file cannot mean -----------------------------
     * fgets() reports a line as a C string, so it cannot tell a NUL in the
     * file from the end of the line: read that way, everything after the
     * NUL is dropped and the following line is read onto the end of what
     * came before it.  A hostfile saved as UTF-16 is exactly that file --
     * a NUL after every ASCII character -- and it would have produced a
     * node list assembled out of fragments and called it a success. */
    {
        static const char nul_mid[] = "hostA\nhost\0B\nhostC\n";
        static const char utf16[] = "h\0o\0s\0t\0A\0\n\0";
        bool failed = false;

        got = read_all_status(nul_mid, sizeof(nul_mid) - 1, &failed);
        CHECK("a NUL byte stops the read", NULL != got && 0 == strcmp(got, "1:hostA;"));
        CHECK("a NUL byte is reported as a short read", failed);
        if (NULL != got) {
            free(got);
        }

        got = read_all_status(utf16, sizeof(utf16) - 1, &failed);
        CHECK("a UTF-16 file yields no nodes", NULL != got && 0 == strcmp(got, ""));
        CHECK("a UTF-16 file is reported as a short read", failed);
        if (NULL != got) {
            free(got);
        }
    }

    /* and an ordinary file is not reported as a short read */
    {
        bool failed = true;

        got = read_all_status("hostA\nhostB\n", 12, &failed);
        CHECK("a clean file reads clean", NULL != got && 0 == strcmp(got, "1:hostA;2:hostB;"));
        CHECK("a clean file is not a short read", !failed);
        if (NULL != got) {
            free(got);
        }
    }

    /* --- what open() refuses ---------------------------------------- */
    CHECK("a missing file is not found",
          PRTE_ERR_NOT_FOUND == prte_textfile_open(&tf, "prte-no-such-file-anywhere", geteuid(), getegid()));
    prte_textfile_close(&tf);
    CHECK("a directory is refused as a bad path",
          PRTE_ERR_BAD_PARAM == prte_textfile_open(&tf, ".", geteuid(), getegid()));
    prte_textfile_close(&tf);
    /* A FIFO is refused, and refused without waiting for a writer: the open
     * is non-blocking and the type test is made on the descriptor, so a
     * FIFO with nobody at the other end comes straight back as a bad path.
     * If this hangs, the open blocks. */
    {
        char fifo[256];

        snprintf(fifo, sizeof(fifo), "prte_tf_fifo_%lu", (unsigned long) getpid());
        unlink(fifo);
        if (0 == mkfifo(fifo, 0600)) {
            CHECK("a FIFO is refused as a bad path, without blocking",
                  PRTE_ERR_BAD_PARAM == prte_textfile_open(&tf, fifo, geteuid(), getegid()));
            CHECK("a refused FIFO leaves no stream behind", NULL == tf.fp);
            prte_textfile_close(&tf);
            unlink(fifo);
        } else {
            fprintf(stdout, "  SKIP textfile FIFO case (mkfifo failed)\n");
        }
    }
    /* ...and closing a file that was never opened, twice, is harmless */
    prte_textfile_close(&tf);

    /* --- what a file may hold ---------------------------------------
     * These files are read on the DVM master's progress thread, so what
     * one may hold is bounded: a line past PRTE_TEXTFILE_MAX_LINE, or a
     * file past PRTE_TEXTFILE_MAX_BYTES, stops the read with "failed" and
     * says which ("limit"), and no line is held whole on the way. */
    {
        char path[256];
        FILE *fp;
        size_t k;
        char **f;

        snprintf(path, sizeof(path), "prte_tf_limit_%lu.txt", (unsigned long) getpid());

        /* a line of exactly the limit is read */
        fp = fopen(path, "w");
        if (NULL != fp) {
            for (k = 0; k < PRTE_TEXTFILE_MAX_LINE; k++) {
                fputc('a', fp);
            }
            fputs("\nhostB\n", fp);
            fclose(fp);
            CHECK("a line at the limit opens",
                  PRTE_SUCCESS == prte_textfile_open(&tf, path, geteuid(), getegid()));
            f = prte_textfile_next(&tf);
            CHECK("a line at the limit is read whole",
                  NULL != f && PRTE_TEXTFILE_MAX_LINE == strlen(f[0]));
            f = prte_textfile_next(&tf);
            CHECK("...and the next line after it",
                  NULL != f && 0 == strcmp(f[0], "hostB") && !tf.failed);
            prte_textfile_close(&tf);
        }

        /* one byte more is refused, at that line */
        fp = fopen(path, "w");
        if (NULL != fp) {
            fputs("hostA\n", fp);
            for (k = 0; k <= PRTE_TEXTFILE_MAX_LINE; k++) {
                fputc('a', fp);
            }
            fputs("\nhostB\n", fp);
            fclose(fp);
            CHECK("a long line's file opens",
                  PRTE_SUCCESS == prte_textfile_open(&tf, path, geteuid(), getegid()));
            f = prte_textfile_next(&tf);
            CHECK("the line before a long one is read", NULL != f && 0 == strcmp(f[0], "hostA"));
            CHECK("a line past the limit stops the read", NULL == prte_textfile_next(&tf));
            CHECK("...as a failure", tf.failed);
            CHECK("...at the line limit, on its line",
                  PRTE_TEXTFILE_LIMIT_LINE == tf.limit && 2 == tf.lineno);
            prte_textfile_close(&tf);
            CHECK("...which survives the close", PRTE_TEXTFILE_LIMIT_LINE == tf.limit);
        }

        /* a file larger than the limit is refused before a byte is read */
        fp = fopen(path, "w");
        if (NULL != fp) {
            fclose(fp);
            if (0 == truncate(path, (off_t) PRTE_TEXTFILE_MAX_BYTES + 1)) {
                CHECK("a file past the size limit opens",
                      PRTE_SUCCESS == prte_textfile_open(&tf, path, geteuid(), getegid()));
                CHECK("...and reads nothing", NULL == prte_textfile_next(&tf));
                CHECK("...as a failure, at the size limit",
                      tf.failed && PRTE_TEXTFILE_LIMIT_SIZE == tf.limit);
                prte_textfile_close(&tf);
            } else {
                fprintf(stdout, "  SKIP textfile size-limit case (truncate failed)\n");
            }
        }

        /* and a file of more than PRTE_TEXTFILE_MAX_ENTRIES entries is
         * refused at the first one past it. Blank lines and comments are
         * not entries, so a file of exactly the limit, with them between,
         * reads to its end. */
        for (k = 0; k < 2; k++) {
            size_t n, nread = 0;
            int lines = 0;

            fp = fopen(path, "w");
            if (NULL == fp) {
                break;
            }
            for (n = 0; n < (size_t) PRTE_TEXTFILE_MAX_ENTRIES + k; n++) {
                if (0 == n % 100000) {
                    fputs("\n# not an entry\n", fp);
                    lines += 2;
                }
                fputs("a\n", fp);
                lines++;
            }
            fclose(fp);
            CHECK("a file of many entries opens",
                  PRTE_SUCCESS == prte_textfile_open(&tf, path, geteuid(), getegid()));
            while (NULL != prte_textfile_next(&tf)) {
                nread++;
            }
            if (0 == k) {
                CHECK("a file of exactly the entry limit reads whole",
                      !tf.failed && (size_t) PRTE_TEXTFILE_MAX_ENTRIES == nread);
            } else {
                CHECK("one entry more is refused, at that entry",
                      tf.failed && PRTE_TEXTFILE_LIMIT_ENTRIES == tf.limit &&
                          (size_t) PRTE_TEXTFILE_MAX_ENTRIES == nread && lines == tf.lineno);
            }
            prte_textfile_close(&tf);
        }
        /* the raw reader's caller counts its own entries the same way */
        {
            size_t n;
            bool ok = true;

            memset(&tf, 0, sizeof(tf));
            for (n = 0; n < (size_t) PRTE_TEXTFILE_MAX_ENTRIES && ok; n++) {
                ok = prte_textfile_count_entry(&tf);
            }
            CHECK("counting to the entry limit is allowed", ok && !tf.failed);
            CHECK("one more is not", !prte_textfile_count_entry(&tf) && tf.failed &&
                                         PRTE_TEXTFILE_LIMIT_ENTRIES == tf.limit);
        }

        /* the raw reader, for a reader with a syntax of its own */
        fp = fopen(path, "w");
        if (NULL != fp) {
            char *line;

            fputs("hostA # kept\n\nhostB", fp);
            fclose(fp);
            CHECK("the raw reader opens",
                  PRTE_SUCCESS == prte_textfile_open(&tf, path, geteuid(), getegid()));
            line = prte_textfile_getline(&tf);
            CHECK("a raw line keeps its comment", NULL != line && 0 == strcmp(line, "hostA # kept"));
            free(line);
            line = prte_textfile_getline(&tf);
            CHECK("an empty raw line is a line", NULL != line && 0 == strcmp(line, ""));
            free(line);
            line = prte_textfile_getline(&tf);
            CHECK("a last raw line needs no newline", NULL != line && 0 == strcmp(line, "hostB"));
            free(line);
            CHECK("...and then the end, clean", NULL == prte_textfile_getline(&tf) && !tf.failed);
            CHECK("...having counted its lines", 3 == tf.lineno);
            prte_textfile_close(&tf);
        }
        unlink(path);
    }

    /* --- what a file may cost in time --------------------------------
     * The open and the read are made in a child the master waits for no
     * longer than pmix_runas_timeout, whoever the file is read for - our
     * own user included, which used to open and read in place, with no
     * bound. PMIx's test hook makes the child stall as one does on a
     * filesystem that has stopped answering. */
    {
        char path[256];
        struct timeval t0, t1;
        double took;
        int saved = pmix_util_runas_timeout;
        FILE *fp;

        snprintf(path, sizeof(path), "prte_tf_stall_%lu.txt", (unsigned long) getpid());
        fp = fopen(path, "w");
        if (NULL != fp) {
            fputs("hostA\n", fp);
            fclose(fp);
            pmix_util_runas_timeout = 1;
            pmix_util_runas_test_stall = true;
            gettimeofday(&t0, NULL);
            CHECK("a read that does not finish still opens, to fail at the first read",
                  PRTE_SUCCESS == prte_textfile_open(&tf, path, geteuid(), getegid()));
            gettimeofday(&t1, NULL);
            pmix_util_runas_test_stall = false;
            pmix_util_runas_timeout = saved;
            took = (double) (t1.tv_sec - t0.tv_sec) + (double) (t1.tv_usec - t0.tv_usec) / 1e6;
            CHECK("...given up at the timeout", 0.9 <= took && took < 4.0);
            CHECK("...with nothing read", NULL == prte_textfile_next(&tf) && tf.failed);
            CHECK("...and the limit named", PRTE_TEXTFILE_LIMIT_TIME == tf.limit);
            prte_textfile_close(&tf);
            /* and with the child answering again, the same file reads */
            CHECK("the same file reads once the child answers",
                  PRTE_SUCCESS == prte_textfile_open(&tf, path, geteuid(), getegid()));
            {
                char **f = prte_textfile_next(&tf);

                CHECK("...whole", NULL != f && 0 == strcmp(f[0], "hostA") &&
                                      NULL == prte_textfile_next(&tf) && !tf.failed);
            }
            prte_textfile_close(&tf);
            unlink(path);
        } else {
            fprintf(stdout, "  SKIP textfile stall case (could not write %s)\n", path);
        }
    }

    if (0 == failures) {
        fprintf(stdout, "  PASS test_textfile\n");
    }
    return failures;
}
