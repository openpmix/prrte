/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      IBM Corporation.  All rights reserved.
 * Copyright (c) 2020      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"

#include <ctype.h>

#include "src/class/pmix_list.h"

#include "src/include/pmix_frameworks.h"
#include "src/mca/pinstalldirs/pinstalldirs_types.h"
#include "src/include/prte_frameworks.h"
#include "src/mca/errmgr/errmgr.h"
#include "src/mca/pmdl/base/base.h"
#include "src/mca/schizo/base/base.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/util/pmix_argv.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/prte_show_help.h"
#include "src/util/prte_cmd_line.h"

prte_schizo_base_module_t *prte_schizo_base_detect_proxy(char *cmdpath)
{
    prte_schizo_base_active_module_t *mod;
    prte_schizo_base_module_t *md = NULL;
    int pri = 0, p;

    /* A confidence of zero means "this is not me" - every component returns
     * it for a personality list that does not name it.  So the bar for being
     * selected is a STRICTLY POSITIVE bid, not merely the highest one.  Seeded
     * at -1, the first component queried won a field of all-zero bids, which
     * made a personality nobody claims select whichever component happens to
     * carry the highest static priority - so a typo in "--personality" ran the
     * command line in the ompi dialect, complete with its own option table and
     * MCA translation, rather than the native one. */
    PMIX_LIST_FOREACH(mod, &prte_schizo_base.active_modules, prte_schizo_base_active_module_t)
    {
        if (NULL != mod->module->detect_proxy) {
            p = mod->module->detect_proxy(cmdpath);
            if (pri < p) {
                pri = p;
                md = mod->module;
            }
        }
    }

    /* Nobody claimed it.  Fall back to the DEFAULT personality - which is
     * what a component tells us it would be when asked with no hint at all -
     * rather than refusing outright.  A name we do not recognize is not
     * necessarily a mistake: Open MPI starts a singleton's DVM with
     * "--prtemca schizo prte", so only the native component is even loaded,
     * and then spawns with PMIX_PERSONALITY="ompi5".  Refusing that fails
     * every MPI_Comm_spawn from a singleton.  The catch-all is the right
     * answer there, and remains the right answer for a typo - what was wrong
     * before was landing on some *other* personality's dialect, not the
     * falling back itself. */
    if (NULL == md && NULL != cmdpath) {
        md = prte_schizo_base_detect_proxy(NULL);
    }
    return md;
}

/* the deprecated hyphenated spelling of each option whose canonical key is
 * un-hyphenated, paired with the key the option tables actually carry */
static struct {
    const char *deprecated;
    const char *canonical;
} normalized_opts[] = {
    {.deprecated = "--map-by",          .canonical = "--mapby"},
    {.deprecated = "--rank-by",         .canonical = "--rankby"},
    {.deprecated = "--bind-to",         .canonical = "--bindto"},
    {.deprecated = "--runtime-options", .canonical = "--rtos"},
    /* PMIx's parser gives two values to any option whose name ends in "mca",
     * and this one takes the name of a file */
    {.deprecated = "--amca",            .canonical = "--am"},
    {.deprecated = NULL,                .canonical = NULL}
};

/* the options, of any tool and any personality, that take no value from the
 * argument following them. Those whose value is optional are here as well,
 * since getopt_long accepts that value only in the "--opt=value" form */
static const char *flag_opts[] = {
    "all", "allow-run-as-root", "arch", "bind-to-core", "bootstrap", "bycore",
    "bynode", "byslot", "config", "continuous", "daemonize", "debug",
    "debug-daemons", "debug-daemons-file", "disable-recovery",
    "display-allocation", "display-comm", "display-comm-finalize",
    "display-devel-allocation", "display-devel-map", "display-map",
    "display-topo", "do-not-connect", "do-not-launch", "enable-recovery",
    "fwd-environment", "get-stack-traces", "help", "hetero-nodes", "hostname",
    "internal", "leave-session-attached", "merge-stderr-to-stdout",
    "no-aggregate-help", "no-app-prefix", "no-ready-msg", "nolocal",
    "nooversubscribe", "noprefix", "output-proctable", "oversubscribe",
    "parsable", "parseable", "pernode", "preload-binary", "pretty-print",
    "report-bindings", "report-child-jobs-separately",
    "report-state-on-timeout", "selected-only", "set-cwd-to-session-dir",
    "set-sid", "show-failed", "show-progress", "show-version", "soft",
    "stop-in-app", "stop-in-init", "stop-on-exec", "system-server",
    "system-server-first", "system-server-only", "tag-output",
    "timestamp-output", "tree-spawn", "uniform-nodes", "use-hwthread-cpus",
    "verbose", "version", "xml",
    NULL
};

/* How many of the arguments that follow this option are its values? */
static int count_values(const char *opt)
{
    const char *name = NULL;
    size_t len = 0;
    int n;

    if (NULL != strchr(opt, '=')) {
        return 0;
    }
    if ('-' != opt[1] && '\0' != opt[1] && '\0' == opt[2]) {
        // a single letter
        return (NULL == strchr("hvVpsa", opt[1])) ? 1 : 0;
    }
    if ('-' != opt[1] && NULL != strchr("ncN", opt[1]) && isdigit((unsigned char) opt[2])) {
        // a single letter with its value attached, as in "-n4"
        return 0;
    }
    /* some personalities accept a long option with a single dash */
    name = ('-' == opt[1]) ? &opt[2] : &opt[1];
    len = strlen(name);
    if ((3 <= len && 0 == strcmp(&name[len - 3], "mca") && 0 != strcmp(name, "amca")) ||
        0 == strcmp(name, PMIX_CLI_PREPEND_ENVAR) ||
        0 == strcmp(name, PMIX_CLI_APPEND_ENVAR)) {
        return 2;
    }
    for (n = 0; NULL != flag_opts[n]; n++) {
        if (0 == strcmp(name, flag_opts[n])) {
            return 0;
        }
    }
    return 1;
}

/*
 * Step through the options on a tool's command line, passing over each
 * application and its arguments. Given the index of an option, or -1 to
 * start, returns the index of the next one, or -1 when there are no more.
 * The first argument is the name of the tool, unless it is an option.
 *
 * The first argument that is neither an option nor the value of one names
 * the application, and it and everything after it, up to a ":" that starts
 * another application, belongs to that application. A "--" ends the options
 * in the same way.
 *
 * This runs before the personality is known, and so before there is an
 * option table to consult. An option that is not in flag_opts is taken to
 * have a value if what follows it does not itself look like an option.
 */
int prte_schizo_base_next_option(char **argv, int current)
{
    int i, nvals = 0;

    if (NULL == argv || NULL == argv[0]) {
        return -1;
    }
    if (0 > current) {
        i = ('-' == argv[0][0]) ? 0 : 1;
    } else {
        i = current + 1;
        nvals = count_values(argv[current]);
        if (2 == nvals) {
            for (; 0 < nvals && NULL != argv[i]; nvals--) {
                ++i;
            }
        } else if (1 == nvals && NULL != argv[i] && '-' != argv[i][0] &&
                   0 != strcmp(argv[i], ":")) {
            ++i;
        }
    }
    while (NULL != argv[i]) {
        if (0 == strcmp(argv[i], ":")) {
            ++i;
            continue;
        }
        if ('-' == argv[i][0] && '\0' != argv[i][1] && 0 != strcmp(argv[i], "--")) {
            return i;
        }
        /* the application - pass over it and its arguments */
        while (NULL != argv[i] && 0 != strcmp(argv[i], ":")) {
            ++i;
        }
    }
    return -1;
}

char *prte_schizo_base_normalize_argv(char **argv)
{
    char *personality = NULL, *value, *tmp;
    size_t len;
    int i, n;

    /* Normalize the deprecated hyphenated option spellings to their canonical
     * forms and capture any personality specification.  --rank-by and --bind-to
     * may legitimately appear more than once in a command line - once per app
     * context in an MPMD invocation - so, exactly like --map-by, they are
     * renamed unconditionally on every occurrence.  Detecting an erroneous
     * duplicate (e.g. two job-level --rank-by with no intervening MPMD
     * separator) is the schizo MPMD parser's responsibility, since it has the
     * app-context boundaries that this flat argv scan lacks.
     *
     * Both spellings getopt_long accepts have to be handled here - "--opt value"
     * AND "--opt=value".  Only recognizing the space-separated form leaves the
     * "=" form to be rejected later as an unrecognized option (for the renamed
     * options) or, worse, silently ignored (for --personality, which would then
     * drop the invocation onto the default personality).
     *
     * Only the tool's own options are looked at: the application may have an
     * option of the same name, and its arguments are not ours to change. */
    for (i = prte_schizo_base_next_option(argv, -1); 0 <= i;
         i = prte_schizo_base_next_option(argv, i)) {
        if (0 == strcmp(argv[i], "--personality")) {
            personality = argv[i + 1];
            continue;
        }
        if (0 == strncmp(argv[i], "--personality=", strlen("--personality="))) {
            value = argv[i] + strlen("--personality=");
            personality = ('\0' == value[0]) ? NULL : value;
            continue;
        }
        for (n = 0; NULL != normalized_opts[n].deprecated; n++) {
            len = strlen(normalized_opts[n].deprecated);
            if (0 == strcmp(argv[i], normalized_opts[n].deprecated)) {
                free(argv[i]);
                argv[i] = strdup(normalized_opts[n].canonical);
                break;
            }
            if (0 == strncmp(argv[i], normalized_opts[n].deprecated, len) &&
                '=' == argv[i][len]) {
                pmix_asprintf(&tmp, "%s%s", normalized_opts[n].canonical, &argv[i][len]);
                free(argv[i]);
                argv[i] = tmp;
                break;
            }
        }
    }
    return personality;
}

PRTE_EXPORT void prte_schizo_base_root_error_msg(void)
{
    fprintf(stderr, "%s has detected an attempt to run as root.\n\n", prte_tool_basename);
    fprintf(stderr, "Running as root is *strongly* discouraged as any mistake (e.g., in\n");
    fprintf(stderr, "defining TMPDIR) or bug can result in catastrophic damage to the OS\n");
    fprintf(stderr, "file system, leaving your system in an unusable state.\n\n");

    fprintf(stderr, "We strongly suggest that you run %s as a non-root user.\n\n",
            prte_tool_basename);

    fprintf(stderr, "You can override this protection by adding the --allow-run-as-root\n");
    fprintf(stderr, "option to your command line.  However, we reiterate our strong advice\n");
    fprintf(stderr, "against doing so - please do so at your own risk.\n");
    fprintf(stderr, "--------------------------------------------------------------------------\n");
    exit(1);
}

static bool check_multi(const char *target)
{
    char *multi_dirs[] = {
        PRTE_CLI_DISPLAY,
        PRTE_CLI_OUTPUT,
        PRTE_CLI_TUNE,
        PRTE_CLI_RTOS,
        NULL
    };
    int n;

    for (n=0; NULL != multi_dirs[n]; n++) {
        if (0 == strcmp(target, multi_dirs[n])) {
            return true;
        }
    }
    return false;
}

/* add directive to a PRRTE option that takes a single value */
int prte_schizo_base_add_directive(pmix_cli_result_t *results,
                                   const char *deprecated, const char *target,
                                   char *directive, bool report)
{
    pmix_cli_item_t *opt;
    char *ptr, *tmp;

    /* does the matching key already exist? */
    opt = pmix_cmd_line_get_param(results, target);
    if (NULL != opt) {
        // does it already have a value?
        if (NULL == opt->values) {
            // technically this should never happen, but...
            PMIx_Argv_append_nosize(&opt->values, directive);
        } else if (1 < PMIx_Argv_count(opt->values)) {
            // cannot use this function
            ptr = pmix_show_help_string("help-schizo-base.txt", "too-many-values",
                                        true, target);
            fprintf(stderr, "%s\n", ptr);
            free(ptr);
            return PRTE_ERR_SILENT;
        } else {
            // does this contain only a qualifier?
            if (':' == opt->values[0][0]) {
                // prepend it with the directive
                pmix_asprintf(&tmp, "%s%s", directive, opt->values[0]);
                free(opt->values[0]);
                opt->values[0] = tmp;
            } else {
                // do we allow multiple directives?
                if (!check_multi(target)) {
                    // report the error
                    tmp = PMIx_Argv_join(opt->values, ',');
                    ptr = pmix_show_help_string("help-schizo-base.txt", "too-many-directives",
                                                true, target, tmp, deprecated, directive);
                    free(tmp);
                    fprintf(stderr, "%s\n", ptr);
                    free(ptr);
                    return PRTE_ERR_SILENT;
                }
                // does the value contain a qualifier?
                if (NULL != (ptr = strchr(opt->values[0], ':'))) {
                    // split the value at the qualifier
                    *ptr = '\0';
                    ++ptr;
                    // form the new value
                    pmix_asprintf(&tmp, "%s,%s:%s", opt->values[0], directive, ptr);
                    free(opt->values[0]);
                    opt->values[0] = tmp;
                } else {
                    // append the directive to the pre-existing ones
                    pmix_asprintf(&tmp, "%s,%s", opt->values[0], directive);
                    free(opt->values[0]);
                    opt->values[0] = tmp;
                }
            }
        }
    } else {
        // add the new option
        opt = PMIX_NEW(pmix_cli_item_t);
        opt->key = strdup(target);
        PMIx_Argv_append_nosize(&opt->values, directive);
        pmix_list_append(&results->instances, &opt->super);
    }

    if (report) {
        pmix_asprintf(&tmp, "--%s %s", target, directive);
        /* can't just call show_help as we want every instance to be reported */
        ptr = pmix_show_help_string("help-schizo-base.txt", "deprecated-converted",
                                    true, deprecated, tmp);
        fprintf(stderr, "%s\n", ptr);
        free(tmp);
        free(ptr);
    }
    return PRTE_SUCCESS;
}

/* add qualifier to a PRRTE option that takes a single value */
int prte_schizo_base_add_qualifier(pmix_cli_result_t *results,
                                   char *deprecated, char *target,
                                   char *qualifier, bool report)
{
    pmix_cli_item_t *opt;
    char *ptr, *tmp;

    /* does the matching key already exist? */
    opt = pmix_cmd_line_get_param(results, target);
    if (NULL != opt) {
        // does it already have a value?
        if (NULL == opt->values) {
            // technically this should never happen, but...
            pmix_asprintf(&tmp, ":%s", qualifier);
            PMIx_Argv_append_nosize(&opt->values, tmp);
            free(tmp);
        } else if (1 < PMIx_Argv_count(opt->values)) {
            // cannot use this function
            ptr = pmix_show_help_string("help-schizo-base.txt", "too-many-values",
                                        true, target);
            fprintf(stderr, "%s\n", ptr);
            free(ptr);
            return PRTE_ERR_SILENT;
        } else {
            // append with a colon delimiter
            pmix_asprintf(&tmp, "%s:%s", opt->values[0], qualifier);
            free(opt->values[0]);
            opt->values[0] = tmp;
        }
    } else {
        // add the new option
        opt = PMIX_NEW(pmix_cli_item_t);
        opt->key = strdup(target);
        pmix_asprintf(&tmp, ":%s", qualifier);
        PMIx_Argv_append_nosize(&opt->values, tmp);
        free(tmp);
        pmix_list_append(&results->instances, &opt->super);
    }

    if (report) {
        pmix_asprintf(&tmp, "--%s :%s", target, qualifier);
        /* can't just call show_help as we want every instance to be reported */
        ptr = pmix_show_help_string("help-schizo-base.txt", "deprecated-converted",
                                    true, deprecated, tmp);
        fprintf(stderr, "%s\n", ptr);
        free(tmp);
        free(ptr);
    }
    return PRTE_SUCCESS;
}

char *prte_schizo_base_strip_quotes(char *p)
{
    char *pout;
    size_t len;

    /* strip any quotes around the args */
    if ('\"' == p[0]) {
        pout = strdup(&p[1]);
    } else {
        pout = strdup(p);
    }
    /* an empty string has no trailing character to inspect - reading (and
     * writing) pout[-1] here walks off the front of the allocation */
    len = strlen(pout);
    if (0 < len && '\"' == pout[len - 1]) {
        pout[len - 1] = '\0';
    }
    return pout;
}

/* Does this generic parameter name the "if" framework - "if" alone or
 * "if_<anything>"?  No PRRTE framework has that name; it is the one PMIx
 * calls pif (and Open MPI calls if) */
bool prte_schizo_base_is_if_param(const char *name)
{
    return (0 == strcmp(name, "if") || 0 == strncmp(name, "if_", 3));
}

/*
 * prte_schizo_base_parse_prte and _parse_pmix are the tools' argv
 * pre-scans, and they run before prte_init_minimum() - they have to, as
 * an MCA variable reads the environment only when first registered. That
 * is also before the show_help content is registered, so a message
 * printed from here comes out as "couldn't find that help reference"
 * instead of the message itself. An option missing its values is
 * therefore passed over in silence: the tool's parse_cli sees the same
 * command line moments later, with the option table and the help content
 * both in place, and reports it properly.
 */
int prte_schizo_base_parse_prte(int argc, int start, char **argv, char ***target)
{
    int i;
    bool use;
    char *p1, *p2, *param;
    PRTE_HIDE_UNUSED_PARAMS(argc, start);

    /* the PRRTE check below fixes its list on first use */
    prte_publish_mca_prefixes();

    for (i = prte_schizo_base_next_option(argv, -1); 0 <= i;
         i = prte_schizo_base_next_option(argv, i)) {
        if (0 == strcmp("--prtemca", argv[i])) {
            if (NULL == argv[i + 1] || NULL == argv[i + 2]) {
                /* left for parse_cli to report - see above */
                return PRTE_SUCCESS;
            }
            p1 = prte_schizo_base_strip_quotes(argv[i + 1]);
            p2 = prte_schizo_base_strip_quotes(argv[i + 2]);
            if (NULL == target) {
                /* push it into our environment */
                pmix_asprintf(&param, "PRTE_MCA_%s", p1);
                pmix_output_verbose(1, prte_schizo_base_framework.framework_output,
                                    "%s schizo:prte:parse_cli pushing %s=%s into environment",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), param, p2);
                setenv(param, p2, true);
                free(param);
            } else {
                PMIx_Argv_append_nosize(target, "--prtemca");
                PMIx_Argv_append_nosize(target, p1);
                PMIx_Argv_append_nosize(target, p2);
            }
            free(p1);
            free(p2);
            continue;
        }
        if (0 == strcmp("--mca", argv[i])) {
            if (NULL == argv[i + 1] || NULL == argv[i + 2]) {
                /* left for parse_cli to report - see above */
                return PRTE_SUCCESS;
            }
            p1 = prte_schizo_base_strip_quotes(argv[i + 1]);
            p2 = prte_schizo_base_strip_quotes(argv[i + 2]);

            /* this is a generic MCA designation, so see if the parameter it
             * refers to belongs to one of our frameworks */
            use = pmix_pmdl_base_check_prte_param(p1);
            if (use) {
                /* replace the generic directive with a PRRTE specific
                 * one so we know this has been processed */
                free(argv[i]);
                argv[i] = strdup("--prtemca");
                /* rename the framework, or a parameter of it - the bare
                 * name selects components, so it has no '_' to step over */
                if (0 == strncasecmp(p1, "reachable", strlen("reachable")) &&
                    ('\0' == p1[strlen("reachable")] || '_' == p1[strlen("reachable")])) {
                    pmix_asprintf(&param, "prtereachable%s", &p1[strlen("reachable")]);
                    free(p1);
                    p1 = param;
                } else if (0 == strncasecmp(p1, "plm_rsh", strlen("plm_rsh")) &&
                           ('\0' == p1[strlen("plm_rsh")] || '_' == p1[strlen("plm_rsh")])) {
                    pmix_asprintf(&param, "plm_ssh%s", &p1[strlen("plm_rsh")]);
                    free(p1);
                    p1 = param;
                }
                if (NULL == target) {
                    /* push it into our environment */
                    pmix_asprintf(&param, "PRTE_MCA_%s", p1);
                    pmix_output_verbose(1, prte_schizo_base_framework.framework_output,
                                        "%s schizo:prte:parse_cli pushing %s into environment",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), p1);
                    setenv(param, p2, true);
                    free(param);
                } else {
                    pmix_output_verbose(1, prte_schizo_base_framework.framework_output,
                                        "%s schizo:prte:parse_cli adding %s to target",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), p1);
                    PMIx_Argv_append_nosize(target, "--prtemca");
                    PMIx_Argv_append_nosize(target, p1);
                    PMIx_Argv_append_nosize(target, p2);
                }
            }
            free(p1);
            free(p2);
        }
    }
    return PRTE_SUCCESS;
}

int prte_schizo_base_parse_pmix(int argc, int start, char **argv, char ***target)
{
    int i;
    bool use;
    char *p1, *p2, *param;
    PRTE_HIDE_UNUSED_PARAMS(argc, start);

    for (i = prte_schizo_base_next_option(argv, -1); 0 <= i;
         i = prte_schizo_base_next_option(argv, i)) {
        if (0 == strcmp("--pmixmca", argv[i]) || 0 == strcmp("--gpmixmca", argv[i])) {
            if (NULL == argv[i + 1] || NULL == argv[i + 2]) {
                /* left for parse_cli to report - see parse_prte */
                return PRTE_SUCCESS;
            }
            /* strip any quotes around the args */
            p1 = prte_schizo_base_strip_quotes(argv[i + 1]);
            p2 = prte_schizo_base_strip_quotes(argv[i + 2]);
            if (NULL == target) {
                /* push it into our environment */
                pmix_asprintf(&param, "PMIX_MCA_%s", p1);
                pmix_output_verbose(1, prte_schizo_base_framework.framework_output,
                                    "%s schizo:pmix:parse_cli pushing %s into environment",
                                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), param);
                setenv(param, p2, true);
                free(param);
            } else {
                PMIx_Argv_append_nosize(target, argv[i]);
                PMIx_Argv_append_nosize(target, p1);
                PMIx_Argv_append_nosize(target, p2);
            }
            free(p1);
            free(p2);
            continue;
        }
        if (0 == strcmp("--mca", argv[i]) || 0 == strcmp("--gmca", argv[i])) {
            if (NULL == argv[i + 1] || NULL == argv[i + 2]) {
                /* left for parse_cli to report - see parse_prte. This
                 * one used to fail outright, so the tool exited with
                 * nothing said at all */
                return PRTE_SUCCESS;
            }
            /* strip any quotes around the args */
            p1 = prte_schizo_base_strip_quotes(argv[i + 1]);
            p2 = prte_schizo_base_strip_quotes(argv[i + 2]);

            // see if this param references the MCA "base"
            if (0 == strncmp(p1, "mca_base_", strlen("mca_base_"))) {
                /* we have multiple projects that utilize the MCA
                 * framework system. Since this was given as a generic
                 * parameter, we cannot tell which of those projects
                 * are being targeted. So we have no choice but to
                 * apply the param to ALL of them
                 */
                if (NULL == target) {
                    pmix_asprintf(&param, "PMIX_MCA_%s", p1);
                    setenv(param, p2, true);
                    free(param);
                    // PRRTE shares the MCA base with PMIx, so no
                    // need to cover that project
                    pmix_asprintf(&param, "OMPI_MCA_%s", p1);
                    setenv(param, p2, true);
                    free(param);
                } else {
                    PMIx_Argv_append_nosize(target, "--pmixmca");
                    PMIx_Argv_append_nosize(target, p1);
                    PMIx_Argv_append_nosize(target, p2);
                    PMIx_Argv_append_nosize(target, "--omca");
                    PMIx_Argv_append_nosize(target, p1);
                    PMIx_Argv_append_nosize(target, p2);
                }
                free(p1);
                free(p2);
                continue;
            }

            /* "if" is not a framework of PRRTE's.  It is PMIx's pif, so
             * apply it there - but it is also Open MPI's own if framework, so
             * leave the generic option where it is for the ompi personality
             * to forward too */
            if (prte_schizo_base_is_if_param(p1)) {
                pmix_asprintf(&param, "pif%s", &p1[2]);
                free(p1);
                if (NULL == target) {
                    pmix_asprintf(&p1, "PMIX_MCA_%s", param);
                    setenv(p1, p2, true);
                    free(p1);
                } else {
                    PMIx_Argv_append_nosize(target, "--pmixmca");
                    PMIx_Argv_append_nosize(target, param);
                    PMIx_Argv_append_nosize(target, p2);
                }
                free(param);
                free(p2);
                continue;
            }

            /* this is a generic MCA designation, so see if the parameter it
             * refers to belongs to one of our frameworks */
            use = pmix_pmdl_base_check_pmix_param(p1);
            if (use) {
                /* replace the generic directive with a PMIx specific
                 * one so we know this has been processed */
                free(argv[i]);
                argv[i] = strdup("--pmixmca");
                if (NULL == target) {
                    /* push it into our environment */
                    pmix_asprintf(&param, "PMIX_MCA_%s", p1);
                    pmix_output_verbose(1, prte_schizo_base_framework.framework_output,
                                        "%s schizo:pmix:parse_cli pushing %s into environment",
                                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), param);
                    setenv(param, p2, true);
                    free(param);
                } else {
                    PMIx_Argv_append_nosize(target, "--pmixmca");
                    PMIx_Argv_append_nosize(target, p1);
                    PMIx_Argv_append_nosize(target, p2);
                }
            }
            free(p1);
            free(p2);
            continue;
        }
    }
    return PRTE_SUCCESS;
}

FILE *prte_schizo_base_open_tune_file(const char *name)
{
    FILE *fp;
    char *path;

    fp = fopen(name, "r");
    if (NULL != fp) {
        return fp;
    }
    if (pmix_path_is_absolute(name)) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-schizo-base.txt",
                       "missing-param-file", true, name);
        return NULL;
    }
    /* a relative name that is not in the cwd may name one of the
     * parameter sets installed with PRRTE */
    path = pmix_os_path(false, PRTE_SCHIZO_PARAM_SETS_DIR, name, NULL);
    fp = fopen(path, "r");
    if (NULL == fp) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-schizo-base.txt",
                       "missing-param-file-def", true, name, path);
    }
    free(path);
    return fp;
}

/* trim leading and trailing whitespace in place, returning the start */
static char *trim(char *s)
{
    char *end;

    while (isspace((unsigned char) *s)) {
        ++s;
    }
    end = s + strlen(s);
    while (end > s && isspace((unsigned char) end[-1])) {
        --end;
    }
    *end = '\0';
    return s;
}

/*
 * Walk the "param = value" entries of a comma-delimited list of tune
 * files.
 *
 * A tune file entry is a *generic* MCA parameter - it names no project -
 * so it is given exactly the treatment a generic "--mca param value" on
 * the command line gets: prte_schizo_base_parse_prte() claims it for
 * PRRTE if it belongs to a PRRTE framework, and failing that
 * prte_schizo_base_parse_pmix() claims it for PMIx. Routing it through
 * those two, rather than repeating their tests here, keeps the framework
 * renames (if -> pif, reachable -> prtereachable and so on) in one place.
 *
 * The pre-scan (strict == false) runs before any personality has been
 * chosen, and the ompi personality reads the same files with a richer
 * grammar of its own ("-x", "--mca", several "k=v" tokens to a line). So
 * the pre-scan applies the entries it understands and passes over the
 * rest, including a file it cannot find. The personality that owns the
 * grammar reports those.
 *
 * With strict == true nothing is applied; every entry is checked, and a
 * line that is not "param = value", a file that cannot be opened, a
 * parameter no PRRTE or PMIx framework claims, or a parameter given twice
 * with different values (there is no telling which was meant) is an
 * error. The prte personality's parse_cli uses this, since under it these
 * files can hold nothing else.
 *
 * The pre-scan reports nothing at all, and not only because the grammar
 * may not be ours: it runs before prte_init_minimum() has registered the
 * show_help content, so any message it tried to print would come out as
 * "couldn't find that help reference". Of two conflicting values it
 * applies the first and leaves the conflict for the strict pass (or the
 * ompi personality's own) to report.
 */
static int process_tune_files(const char *files, bool strict)
{
    char **names, *line, *entry, *eq, *name, *value, *argv[4];
    char **cache = NULL, **cachevals = NULL;
    bool claimed, failed = false;
    FILE *fp;
    int i, k, rc = PRTE_SUCCESS;

    names = PMIx_Argv_split(files, ',');
    if (NULL == names) {
        return PRTE_SUCCESS;
    }
    for (i = 0; PRTE_SUCCESS == rc && NULL != names[i]; i++) {
        if (strict) {
            fp = prte_schizo_base_open_tune_file(names[i]);
            if (NULL == fp) {
                rc = PRTE_ERR_SILENT;
                break;
            }
        } else {
            fp = fopen(names[i], "r");
            if (NULL == fp && !pmix_path_is_absolute(names[i])) {
                entry = pmix_os_path(false, PRTE_SCHIZO_PARAM_SETS_DIR, names[i], NULL);
                fp = fopen(entry, "r");
                free(entry);
            }
            if (NULL == fp) {
                continue;
            }
        }
        while (PRTE_SUCCESS == rc && NULL != (line = pmix_getline(fp, &failed))) {
            entry = trim(line);
            if ('\0' == entry[0] || '#' == entry[0]) {
                free(line);
                continue;
            }
            eq = strchr(entry, '=');
            if ('-' == entry[0] || NULL == eq) {
                /* not ours - somebody else's grammar, or a mistake */
                if (strict) {
                    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-schizo-base.txt",
                                   "bad-param-line", true, names[i], line);
                    rc = PRTE_ERR_SILENT;
                }
                free(line);
                continue;
            }
            *eq = '\0';
            name = trim(entry);
            value = prte_schizo_base_strip_quotes(trim(eq + 1));
            if ('\0' == name[0]) {
                if (strict) {
                    *eq = '=';
                    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-schizo-base.txt",
                                   "bad-param-line", true, names[i], entry);
                    rc = PRTE_ERR_SILENT;
                }
                free(value);
                free(line);
                continue;
            }
            /* the same parameter may appear more than once, but only
             * ever with the one value */
            for (k = 0; NULL != cache && NULL != cache[k]; k++) {
                if (0 == strcmp(cache[k], name)) {
                    break;
                }
            }
            if (NULL != cache && NULL != cache[k]) {
                if (strict && 0 != strcmp(cachevals[k], value)) {
                    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-schizo-base.txt",
                                   "duplicate-mca-value", true, name, value, cachevals[k]);
                    rc = PRTE_ERR_SILENT;
                }
                free(value);
                free(line);
                continue;
            }
            PMIx_Argv_append_nosize(&cache, name);
            PMIx_Argv_append_nosize(&cachevals, value);

            if (strict) {
                claimed = (0 == strncmp(name, "mca_base_", strlen("mca_base_")) ||
                           prte_schizo_base_is_if_param(name) ||
                           pmix_pmdl_base_check_prte_param(name) ||
                           pmix_pmdl_base_check_pmix_param(name));
                if (!claimed) {
                    prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-schizo-base.txt",
                                   "unknown-tune-param", true, names[i], name, value);
                    rc = PRTE_ERR_SILENT;
                }
            } else {
                /* hand it over exactly as "--mca name value" */
                argv[0] = strdup("--mca");
                argv[1] = strdup(name);
                argv[2] = strdup(value);
                argv[3] = NULL;
                rc = prte_schizo_base_parse_prte(3, 0, argv, NULL);
                if (PRTE_SUCCESS == rc) {
                    rc = prte_schizo_base_parse_pmix(3, 0, argv, NULL);
                }
                for (k = 0; k < 3; k++) {
                    free(argv[k]);
                }
            }
            free(value);
            free(line);
        }
        if (PRTE_SUCCESS == rc && failed) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-util.txt", "file-read-failed", true,
                           names[i]);
            rc = PRTE_ERR_SILENT;
        }
        fclose(fp);
    }
    PMIx_Argv_free(names);
    PMIx_Argv_free(cache);
    PMIx_Argv_free(cachevals);
    return rc;
}

int prte_schizo_base_parse_tune(int argc, int start, char **argv)
{
    int i, rc;
    size_t len = strlen("--" PRTE_CLI_TUNE);
    char *files = NULL, *tmp;
    PRTE_HIDE_UNUSED_PARAMS(argc, start);

    /* the entries are routed by the PRRTE check, which fixes its list on
     * first use */
    prte_publish_mca_prefixes();

    /* gather every --tune on the line, in order, so a parameter
     * given different values in two of them is caught */
    for (i = prte_schizo_base_next_option(argv, -1); 0 <= i;
         i = prte_schizo_base_next_option(argv, i)) {
        tmp = NULL;
        if (0 == strcmp("--" PRTE_CLI_TUNE, argv[i])) {
            if (NULL == argv[i + 1]) {
                break;
            }
            tmp = argv[i + 1];
        } else if (0 == strncmp("--" PRTE_CLI_TUNE, argv[i], len) &&
                   '=' == argv[i][len]) {
            tmp = &argv[i][len + 1];
        }
        if (NULL != tmp && '\0' != tmp[0]) {
            if (NULL == files) {
                files = strdup(tmp);
            } else {
                char *joined;
                pmix_asprintf(&joined, "%s,%s", files, tmp);
                free(files);
                files = joined;
            }
        }
    }
    if (NULL == files) {
        return PRTE_SUCCESS;
    }
    rc = process_tune_files(files, false);
    free(files);
    return rc;
}

int prte_schizo_base_check_tune(pmix_cli_result_t *results)
{
    pmix_cli_item_t *opt;
    char *files;
    int rc;

    opt = pmix_cmd_line_get_param(results, PRTE_CLI_TUNE);
    if (NULL == opt || NULL == opt->values) {
        return PRTE_SUCCESS;
    }
    files = PMIx_Argv_join(opt->values, ',');
    rc = process_tune_files(files, true);
    free(files);
    return rc;
}

int prte_schizo_base_setup_fork(prte_job_t *jdata, prte_app_context_t *app)
{
    prte_attribute_t *attr;
    bool exists, prefix_defined = false;
    char *param, *p2, *saveptr, *p, *defprefix, *bkpt;
    int i;
    prte_job_t *daemons;

    /* flag that we started this job */
    PMIx_Setenv("PRTE_LAUNCHED", "1", true, &app->env);

    /* if the user named the place they want the application to stop at,
     * hand that name down to the application.  The runtime cannot know
     * where any given breakpoint lives - only the application can - so all
     * we can do is tell it which one was asked for and then wait for the
     * "ready for debug" event it fires when it gets there.  An application
     * that stops at a breakpoint of its own choosing (STOP-IN-APP with no
     * name) sees no envar and stops at the first one it comes to. */
    if (prte_get_attribute(&jdata->attributes, PRTE_JOB_BREAKPOINT,
                           (void **) &bkpt, PMIX_STRING)) {
        PMIx_Setenv("PMIX_BREAKPOINT", bkpt, true, &app->env);
        free(bkpt);
    }

    /* NOTE: the generic envar directives (SET/ADD/UNSET/PREPEND/APPEND, at
     * both job and app level) are NOT applied here.  odls' process_envars()
     * applies all of them to app->env immediately before calling this hook,
     * and applying them a second time is not a no-op: PREPEND and APPEND
     * edit the existing value, so doing it twice yields "head:head:middle"
     * and duplicates every entry a user prepends onto PATH or
     * LD_LIBRARY_PATH.  process_envars() is also the more complete of the
     * two (it supports the '*' wildcard on UNSET) and it runs for every
     * personality, whatever that personality's setup_fork does - which is
     * why it, and not this hook, owns those directives.
     *
     * What remains here is what only this hook does: the PMIx prefix. */

    PMIX_LIST_FOREACH(attr, &app->attributes, prte_attribute_t)
    {
        if (PRTE_APP_PMIX_PREFIX == attr->key) {
            prefix_defined = true;
            /* if the prefix string is NULL, then the user doesn't
             * want any prefix applied to this application */
            if (NULL == attr->data.data.string) {
                continue;
            }
            // need to set the prefix into the environment
            PMIx_Setenv("PMIX_PREFIX",
                               attr->data.data.string,
                               true, &app->env);
            // and need to set LD_LIBRARY_PATH
            exists = false;
            for (i = 0; NULL != app->env[i]; i++) {
                saveptr = strchr(app->env[i], '=');
                if (NULL == saveptr) {
                    /* not an assignment - nothing to match */
                    continue;
                }
                *saveptr = '\0';
                if (0 == strcmp(app->env[i], "LD_LIBRARY_PATH")) {
                    /* we have the var - prepend it */
                    param = saveptr;
                    ++param; // move past where the '=' sign was
                    p = pmix_basename(pmix_pinstall_dirs.libdir);
                    pmix_asprintf(&p2, "%s/%s:%s", attr->data.data.string, p, param);
                    *saveptr = '='; // restore the current envar setting
                    PMIx_Setenv("LD_LIBRARY_PATH", p2, true, &app->env);
                    free(p2);
                    free(p);
                    exists = true;
                    break;
                } else {
                    *saveptr = '='; // restore the current envar setting
                }
            }
            if (!exists) {
                /* just insert it */
                param = pmix_basename(pmix_pinstall_dirs.libdir);
                pmix_asprintf(&p2, "%s/%s", attr->data.data.string, param);
                PMIx_Setenv("LD_LIBRARY_PATH",
                                   p2,
                                   true, &app->env);
                free(p2);
                free(param);
            }
        }
    }

    /* if the app's prefix wasn't defined, then check for presence
     * of a default one */
    if (!prefix_defined) {
        daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
        if (NULL != daemons &&
            prte_get_attribute(&daemons->attributes, PRTE_JOB_PMIX_PREFIX, (void **)&defprefix, PMIX_STRING)) {
            PMIx_Setenv("PMIX_PREFIX",
                               defprefix,
                               true, &app->env);
            // and need to set LD_LIBRARY_PATH
            exists = false;
            for (i = 0; NULL != app->env[i]; i++) {
                saveptr = strchr(app->env[i], '=');
                if (NULL == saveptr) {
                    /* not an assignment - nothing to match */
                    continue;
                }
                *saveptr = '\0';
                if (0 == strcmp(app->env[i], "LD_LIBRARY_PATH")) {
                    /* we have the var - prepend it */
                    param = saveptr;
                    ++param; // move past where the '=' sign was
                    p = pmix_basename(pmix_pinstall_dirs.libdir);
                    pmix_asprintf(&p2, "%s/%s:%s", defprefix, p, param);
                    *saveptr = '='; // restore the current envar setting
                    PMIx_Setenv("LD_LIBRARY_PATH", p2, true, &app->env);
                    free(p2);
                    free(p);
                    exists = true;
                    break;
                } else {
                    *saveptr = '='; // restore the current envar setting
                }
            }
            if (!exists) {
                /* just insert it */
                param = pmix_basename(pmix_pinstall_dirs.libdir);
                pmix_asprintf(&p2, "%s/%s", defprefix, param);
                PMIx_Setenv("LD_LIBRARY_PATH",
                                   p2,
                                   true, &app->env);
                free(p2);
                free(param);
            }
            free(defprefix);
        }
    }

    return PRTE_SUCCESS;
}
