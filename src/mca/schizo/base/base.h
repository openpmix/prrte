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
/** @file:
 * schizo framework base functionality.
 */

#ifndef PRTE_MCA_SCHIZO_BASE_H
#define PRTE_MCA_SCHIZO_BASE_H

/*
 * includes
 */
#include "prte_config.h"
#include "types.h"

#include <stdio.h>

#include "src/class/pmix_list.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/mca.h"
#include "src/util/pmix_cmd_line.h"
#include "src/util/pmix_printf.h"

#include "src/runtime/prte_globals.h"

#include "src/mca/schizo/schizo.h"

BEGIN_C_DECLS

/*
 * MCA Framework
 */
PRTE_EXPORT extern pmix_mca_base_framework_t prte_schizo_base_framework;
/* select all components */
PRTE_EXPORT int prte_schizo_base_select(void);

/* Run each active module's one-time init. The DVM master calls this from
 * prte_init(), before the PMIx server starts, so anything a module must do
 * to the process as a whole - setting environment variables, say - is done
 * while no other thread can be reading it */
PRTE_EXPORT int prte_schizo_base_init_modules(void);

/**
 * Struct to hold data global to the schizo framework
 */
typedef struct {
    /* list of active modules */
    pmix_list_t active_modules;
    bool test_proxy_launch;
    char *default_display_options;
    char *default_runtime_options;
    char *default_output_options;
    char *default_personality;
} prte_schizo_base_t;

/**
 * Global instance of schizo-wide framework data
 */
PRTE_EXPORT extern prte_schizo_base_t prte_schizo_base;

/**
 * Active schizo component / module
 */
typedef struct {
    pmix_list_item_t super;
    int pri;
    prte_schizo_base_module_t *module;
    pmix_mca_base_component_t *component;
} prte_schizo_base_active_module_t;
PMIX_CLASS_DECLARATION(prte_schizo_base_active_module_t);

typedef struct {
    char *name;
    char **conflicts;
} prte_schizo_conflicts_t;

/* base support functions */
PRTE_EXPORT int prte_schizo_base_convert(pmix_cli_result_t *results,
                                         char *deprecated,
                                         char *key, char *option,
                                         prte_schizo_conflicts_t *conflicts,
                                         bool report);

/* the base stub functions */

PRTE_EXPORT prte_schizo_base_module_t *prte_schizo_base_detect_proxy(char *cmdpath);

/* Step through the tool's own options on a command line, passing over each
 * application and its arguments: give -1 to get the index of the first
 * option, and that index to get the next. Returns -1 at the end. */
PRTE_EXPORT int prte_schizo_base_next_option(char **argv, int current);

/* Normalize deprecated hyphenated CLI option spellings in-place (--map-by,
 * --rank-by, --bind-to, --runtime-options) and return any --personality value
 * found (a pointer into argv, not a copy; NULL if none). */
PRTE_EXPORT char *prte_schizo_base_normalize_argv(char **argv);

PRTE_EXPORT void prte_schizo_base_root_error_msg(void);
PRTE_EXPORT char *prte_schizo_base_strip_quotes(char *p);
PRTE_EXPORT int prte_schizo_base_parse_prte(int argc, int start, char **argv, char ***target);
PRTE_EXPORT int prte_schizo_base_parse_pmix(int argc, int start, char **argv, char ***target);
PRTE_EXPORT bool prte_schizo_base_is_if_param(const char *name);
/* Open a --tune file as named, or - for a relative name not found in the
 * cwd - in the directory of parameter sets installed with PRRTE. Reports
 * the failure itself and returns NULL if neither exists. */
PRTE_EXPORT FILE *prte_schizo_base_open_tune_file(const char *name);
/* Pre-scan an argv for --tune files and push their "param = value"
 * entries into the environment as generic MCA params - the same
 * treatment "--mca param value" gets. Must run before the MCA params
 * are registered, alongside prte_schizo_base_parse_prte/_pmix. */
PRTE_EXPORT int prte_schizo_base_parse_tune(int argc, int start, char **argv);
/* Validate the --tune files of a parsed command line strictly: every
 * entry must be "param = value" naming a PRRTE or PMIx parameter */
PRTE_EXPORT int prte_schizo_base_check_tune(pmix_cli_result_t *results);
PRTE_EXPORT int prte_schizo_base_sanity(pmix_cli_result_t *cmd_line);
/* Check one directive of an option - "package:span:pe=2" - against the
 * option's vocabulary of directives and of qualifiers (see
 * src/util/prte_cmd_line.h), explaining any refusal.  A NULL "quals" means
 * the option has no qualifiers, and its values are not split at ':' - the
 * value of "--rtos timeout=1:30:00" contains them. */
PRTE_EXPORT bool prte_schizo_base_check_directives(const char *directive,
                                                   const pmix_cli_choice_t *valid,
                                                   const pmix_cli_choice_t *quals,
                                                   char *dir);
PRTE_EXPORT bool prte_schizo_base_check_qualifiers(const char *directive,
                                                   const pmix_cli_choice_t *valid,
                                                   char *qual);
PRTE_EXPORT void prte_schizo_base_expose(char *param, char *prefix);
PRTE_EXPORT int prte_schizo_base_add_directive(pmix_cli_result_t *results,
                                               const char *deprecated, const char *target,
                                               char *directive, bool report);
PRTE_EXPORT int prte_schizo_base_add_qualifier(pmix_cli_result_t *results,
                                               char *deprecated, char *target,
                                               char *qualifier, bool report);
PRTE_EXPORT int prte_schizo_base_parse_output(pmix_cli_item_t *opt, void *jinfo);
PRTE_EXPORT int prte_schizo_base_parse_display(pmix_cli_item_t *opt, void *jinfo);

/**
 * Does this directive of "--output"/"--display"/"--rtos" carry a value of
 * its own, rather than a truth?
 *
 * "timeout=60" names a length of time; "tag=1" merely says "yes". Two
 * writings of the former differ when their values differ; two writings of
 * the latter differ only when their truths do.
 */
PRTE_EXPORT bool prte_schizo_base_directive_is_valued(const char *directive);

/**
 * Install the job-level directives an MPMD command line spread across its
 * app segments.
 *
 * "--output", "--display" and "--rtos" describe the job, not an app: there
 * is no such thing as one app being displayed, or one app not launching.
 * But the global parse of the command line stops at the first executable,
 * so a directive written in a later segment is never seen there. The app
 * parser collects one contribution per segment and hands them here, in the
 * order they were written.
 *
 * Two segments that name the same directive must agree; a contradiction is
 * refused, because there is no way to honor both. Agreement is enough -
 * segments that say nothing are silent, not dissenting.
 *
 * The merged list REPLACES the option's value in @c results (everything the
 * global parse saw is the first segment's contribution, and so is already
 * among these), and is created there if the global parse saw none at all.
 *
 * @param results        the tool's parse of the whole command line
 * @param key            PRTE_CLI_OUTPUT, PRTE_CLI_DISPLAY or PRTE_CLI_RTOS
 * @param contributions  one directive list per app segment that gave one,
 *                       in command-line order; NULL or empty is a no-op
 *
 * @retval PRTE_SUCCESS
 * @retval PRTE_ERR_SILENT     the segments contradict each other (reported)
 * @retval PRTE_ERR_BAD_PARAM  @c key names no job-level option
 */
PRTE_EXPORT int prte_schizo_base_hoist_job_option(pmix_cli_result_t *results,
                                                  const char *key,
                                                  char **contributions);

PRTE_EXPORT int prte_schizo_base_setup_fork(prte_job_t *jdata, prte_app_context_t *app);


END_C_DECLS

#endif
