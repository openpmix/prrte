/*
 * Copyright (c) 2011-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"
#include "types.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "src/util/pmix_argv.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/prte_config_file.h"

#include "src/mca/prteinstalldirs/prteinstalldirs.h"
#include "src/runtime/prte_globals.h"
#include "src/util/proc_info.h"

#include "src/util/prte_bootstrap.h"

/* the widest field a node number can be padded to - the digits of the
 * largest unsigned long - and the most names one range may produce */
#define PRTE_BOOTSTRAP_MAX_DIGITS 20
#define PRTE_BOOTSTRAP_MAX_RANGE  (1UL << 20)

/*
 * Local functions
 */
static pmix_status_t regex_extract_nodes(char *regexp, char ***names);
static pmix_status_t regex_parse_value_ranges(char *base, char *ranges, int num_digits,
                                              char *suffix, char ***names);
static pmix_status_t regex_parse_value_range(char *base, char *range, int num_digits,
                                             char *suffix, char ***names);
static pmix_status_t read_file(char *regexp, char ***names);

static bool parse_bool(const char *value)
{
    if (NULL == value) {
        return false;
    }
    if (0 == strcasecmp(value, "true") || 0 == strcasecmp(value, "yes")
        || 0 == strcasecmp(value, "on") || 0 == strcmp(value, "1")) {
        return true;
    }
    return false;
}

/* A numeric value is the whole string, a decimal number from lo to hi.
 * strtoul() alone read "abc" as 0 and "80x" as 80, and took "-1" as a huge
 * number; each value goes on to an int MCA parameter (or, for DVMPort, to
 * a 16-bit port), where any of those becomes something nobody wrote. */
static bool parse_number(const char *value, unsigned long lo, unsigned long hi,
                         unsigned long *out)
{
    char *end;
    unsigned long v;

    if (!isdigit((unsigned char) value[0])) {
        return false;
    }
    errno = 0;
    v = strtoul(value, &end, 10);
    if ('\0' != *end || 0 != errno || v < lo || v > hi) {
        return false;
    }
    *out = v;
    return true;
}

/* return a normalized (short-form unless FQDN is kept, or an IP address)
 * malloc'd copy of a host name for comparison */
static char *normalize_host(const char *name, bool keep_fqdn)
{
    char *s = strdup(name);
    char *dot;

    if (NULL == s) {
        return NULL;
    }
    if (!keep_fqdn && !pmix_net_isaddr(name)) {
        dot = strchr(s, '.');
        if (NULL != dot) {
            *dot = '\0';
        }
    }
    return s;
}

static bool host_match(const char *a, const char *b, bool keep_fqdn)
{
    char *na, *nb;
    bool match = false;

    if (NULL == a || NULL == b) {
        return false;
    }
    na = normalize_host(a, keep_fqdn);
    nb = normalize_host(b, keep_fqdn);
    if (NULL != na && NULL != nb) {
        match = (0 == strcasecmp(na, nb));
    }
    if (NULL != na) {
        free(na);
    }
    if (NULL != nb) {
        free(nb);
    }
    return match;
}

/* does the candidate name refer to the local node? */
static bool is_local(prte_bootstrap_config_t *cfg, const char *candidate)
{
    int i;

    if (NULL != prte_process_info.nodename
        && host_match(candidate, prte_process_info.nodename, cfg->keep_fqdn)) {
        return true;
    }
    if (NULL != prte_process_info.aliases) {
        for (i = 0; NULL != prte_process_info.aliases[i]; i++) {
            if (host_match(candidate, prte_process_info.aliases[i], cfg->keep_fqdn)) {
                return true;
            }
        }
    }
    return false;
}

int prte_bootstrap_parse(prte_bootstrap_config_t *cfg)
{
    char *path, *line, *ptr;
    const char *why;
    FILE *fp;
    char *dvmnodes = NULL;
    int rc = PRTE_ERR_SILENT;
    int i, j;
    pmix_status_t ret;
    bool failed = false, good;
    unsigned long num;

    /* set the defaults */
    memset(cfg, 0, sizeof(*cfg));
    cfg->cluster = strdup("cluster");
    cfg->port = 7817;
    cfg->ip_version = 4;
    cfg->radix = 64;
    cfg->connect_max_time = 30;
    cfg->retry_max_delay = 5;

    /* See if we can open a configuration file. It names the DVM's key, its
     * controller and its nodes, so it is read only if nobody but root or
     * the user we run as could have put it there (prte_open_config_file) */
    path = pmix_os_path(false, prte_install_dirs.sysconfdir, "prte.conf", NULL);
    fp = prte_open_config_file(path, &why);
    if (NULL == fp) {
        if (NULL != why) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt",
                           "bootstrap-file-refused", true, prte_process_info.nodename, path, why);
        } else {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt",
                           "bootstrap-not-found", true, prte_process_info.nodename, path);
        }
        free(path);
        return PRTE_ERR_SILENT;
    }

    while (NULL != (line = pmix_getline(fp, &failed))) {
        /* ignore if line is empty or comment */
        if (0 == strlen(line) || '#' == line[0]) {
            free(line);
            continue;
        }
        /* split on the '=' sign */
        if (NULL == (ptr = strchr(line, '='))) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-bad-entry", true,
                           prte_process_info.nodename, path, line);
            free(line);
            fclose(fp);
            goto cleanup;
        }
        *ptr = '\0';
        if (0 == strlen(line)) { // missing the field name
            *ptr = '=';
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-missing-field-name", true,
                           prte_process_info.nodename, path, ptr);
            free(line);
            fclose(fp);
            goto cleanup;
        }
        ++ptr;
        if ('\0' == *ptr) { // missing the value
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-missing-value", true,
                           prte_process_info.nodename, path, line);
            free(line);
            fclose(fp);
            goto cleanup;
        }

        /* identify and cache the option */
        good = true;
        if (0 == strcmp(line, "ClusterName")) {
            free(cfg->cluster);
            cfg->cluster = strdup(ptr);

        } else if (0 == strcmp(line, "DVMControllerHost")) {
            if (NULL != cfg->ctrlhost) {
                free(cfg->ctrlhost);
            }
            cfg->ctrlhost = strdup(ptr);

        } else if (0 == strcmp(line, "DVMPort")) {
            if ((good = parse_number(ptr, 1, UINT16_MAX, &num))) {
                cfg->port = (uint32_t) num;
            }

        } else if (0 == strcmp(line, "DVMIPVersion")) {
            /* which numbers are versions is checked once the file is read */
            if ((good = parse_number(ptr, 0, INT_MAX, &num))) {
                cfg->ip_version = (int) num;
            }

        } else if (0 == strcmp(line, "DVMRadix")) {
            /* a radix below 2 is the rml's to correct, as it is for the
             * MCA parameter this becomes */
            if ((good = parse_number(ptr, 0, INT_MAX, &num))) {
                cfg->radix = (int) num;
            }

        } else if (0 == strcmp(line, "DVMConnectMaxTime")) {
            if ((good = parse_number(ptr, 0, INT_MAX, &num))) {
                cfg->connect_max_time = (uint32_t) num;
            }

        } else if (0 == strcmp(line, "DVMNodes")) {
            if (NULL != dvmnodes) {
                free(dvmnodes);
            }
            dvmnodes = strdup(ptr);

        } else if (0 == strcmp(line, "KeepFQDNHostnames")) {
            cfg->keep_fqdn = parse_bool(ptr);

        } else if (0 == strcmp(line, "DVMNetworks")) {
            if (NULL != cfg->dvm_networks) {
                free(cfg->dvm_networks);
            }
            cfg->dvm_networks = strdup(ptr);

        } else if (0 == strcmp(line, "DVMNetmask")) {
            if (NULL != cfg->dvm_netmask) {
                free(cfg->dvm_netmask);
            }
            cfg->dvm_netmask = strdup(ptr);

        } else if (0 == strcmp(line, "DVMRetryMaxDelay")) {
            if ((good = parse_number(ptr, 0, INT_MAX, &num))) {
                cfg->retry_max_delay = (uint32_t) num;
            }

        } else if (0 == strcmp(line, "DVMTempDir")) {
            if (NULL != cfg->dvmtmpdir) {
                free(cfg->dvmtmpdir);
            }
            cfg->dvmtmpdir = strdup(ptr);

        } else if (0 == strcmp(line, "DVMKeyFile")) {
            if (NULL != cfg->keyfile) {
                free(cfg->keyfile);
            }
            cfg->keyfile = strdup(ptr);

        } else if (0 == strcmp(line, "SessionTmpDir")) {
            if (NULL != cfg->sessiontmpdir) {
                free(cfg->sessiontmpdir);
            }
            cfg->sessiontmpdir = strdup(ptr);

        }
        if (!good) {
            /* put the line back together to show it as it was written */
            ptr[-1] = '=';
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-bad-entry", true,
                           prte_process_info.nodename, path, line);
            free(line);
            fclose(fp);
            goto cleanup;
        }
        /* Unknown keys are silently ignored for forward compatibility.
         * That is also what now happens to the ControllerLog* and PRTEDLog*
         * keys an older prte.conf may carry: DVM-wide state logging proved
         * too easy to leave on and too expensive when it is, so it is no
         * longer a configuration-file key.  The facility itself remains as
         * the state_base_log_* MCA parameters, which are asked for one run
         * at a time. */
        free(line);
    }
    fclose(fp);
    if (failed) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-util.txt", "file-read-failed", true, path);
        goto cleanup;
    }

    /* we require the node list */
    if (NULL == dvmnodes) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-missing-entry", true,
                       prte_process_info.nodename, path, "DVMNodes");
        goto cleanup;
    }
    /* we must be able to parse that list */
    ret = regex_extract_nodes(dvmnodes, &cfg->nodes);
    if (PMIX_SUCCESS != ret) {
        /* a failure that has already said why needs no second message */
        if (PMIX_ERR_SILENT != ret) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-bad-nodelist",
                           true, prte_process_info.nodename, path, dvmnodes, PMIx_Error_string(ret));
        }
        goto cleanup;
    }
    /* we must have the controller host so we can find it */
    if (NULL == cfg->ctrlhost) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-missing-entry", true,
                       prte_process_info.nodename, path, "DVMControllerHost");
        goto cleanup;
    }
    /* the IP version must be sane */
    if (4 != cfg->ip_version && 6 != cfg->ip_version) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-bad-entry", true,
                       prte_process_info.nodename, path, "DVMIPVersion");
        goto cleanup;
    }
    /* Every host may appear in DVMNodes only once.  A node's position in the
     * list IS its DVM rank (see prte_bootstrap_rank_of), and both the
     * controller and each daemon derive ranks from this same file - so the
     * listing has to be a bijection.  A repeated name resolves to the position
     * of its FIRST occurrence, which leaves the position it would otherwise
     * have held unclaimed by anybody while prte_bootstrap_num_daemons() still
     * counts it: the DVM would then wait forever to form, expecting a daemon
     * that no node will ever identify itself as.  Checking here means every
     * daemon rejects the bad file identically and immediately, rather than the
     * controller alone noticing later. */
    for (i = 0; NULL != cfg->nodes[i]; i++) {
        for (j = i + 1; NULL != cfg->nodes[j]; j++) {
            if (host_match(cfg->nodes[i], cfg->nodes[j], cfg->keep_fqdn)) {
                /* no nodename here: this runs before the hostname is
                 * established, which is why the sibling messages in this
                 * function report it as "(null)" */
                prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-duplicate-node", true,
                               path, cfg->nodes[i]);
                goto cleanup;
            }
        }
    }

    free(path);
    if (NULL != dvmnodes) {
        free(dvmnodes);
    }
    return PRTE_SUCCESS;

cleanup:
    free(path);
    if (NULL != dvmnodes) {
        free(dvmnodes);
    }
    prte_bootstrap_config_free(cfg);
    return rc;
}

void prte_bootstrap_config_free(prte_bootstrap_config_t *cfg)
{
    if (NULL == cfg) {
        return;
    }
    if (NULL != cfg->cluster) {
        free(cfg->cluster);
    }
    if (NULL != cfg->ctrlhost) {
        free(cfg->ctrlhost);
    }
    if (NULL != cfg->nodes) {
        PMIx_Argv_free(cfg->nodes);
    }
    if (NULL != cfg->dvm_networks) {
        free(cfg->dvm_networks);
    }
    if (NULL != cfg->dvm_netmask) {
        free(cfg->dvm_netmask);
    }
    if (NULL != cfg->dvmtmpdir) {
        free(cfg->dvmtmpdir);
    }
    if (NULL != cfg->sessiontmpdir) {
        free(cfg->sessiontmpdir);
    }
    if (NULL != cfg->keyfile) {
        free(cfg->keyfile);
    }
    memset(cfg, 0, sizeof(*cfg));
}

pmix_rank_t prte_bootstrap_num_daemons(prte_bootstrap_config_t *cfg)
{
    pmix_rank_t n = 0;
    bool ctrl_in_list = false;
    int i;

    if (NULL == cfg->nodes) {
        return 0;
    }
    for (i = 0; NULL != cfg->nodes[i]; i++) {
        n++;
        if (NULL != cfg->ctrlhost && host_match(cfg->nodes[i], cfg->ctrlhost, cfg->keep_fqdn)) {
            ctrl_in_list = true;
        }
    }
    /* the controller is rank 0 whether or not it appears in the list; if it
     * is not in the list it is an extra (management) node */
    return ctrl_in_list ? n : (n + 1);
}

int prte_bootstrap_rank_of(prte_bootstrap_config_t *cfg, const char *name, pmix_rank_t *rank)
{
    pmix_rank_t r = 1;
    int i;

    if (NULL != cfg->ctrlhost && host_match(name, cfg->ctrlhost, cfg->keep_fqdn)) {
        *rank = 0;
        return PRTE_SUCCESS;
    }
    if (NULL == cfg->nodes) {
        return PRTE_ERR_NOT_FOUND;
    }
    for (i = 0; NULL != cfg->nodes[i]; i++) {
        if (NULL != cfg->ctrlhost && host_match(cfg->nodes[i], cfg->ctrlhost, cfg->keep_fqdn)) {
            /* the controller is rank 0, not a numbered position */
            continue;
        }
        if (host_match(cfg->nodes[i], name, cfg->keep_fqdn)) {
            *rank = r;
            return PRTE_SUCCESS;
        }
        r++;
    }
    return PRTE_ERR_NOT_FOUND;
}

int prte_bootstrap_host_of_rank(prte_bootstrap_config_t *cfg, pmix_rank_t rank,
                                const char **host)
{
    pmix_rank_t r = 1;
    int i;

    if (0 == rank) {
        if (NULL == cfg->ctrlhost) {
            return PRTE_ERR_NOT_FOUND;
        }
        *host = cfg->ctrlhost;
        return PRTE_SUCCESS;
    }
    if (NULL == cfg->nodes) {
        return PRTE_ERR_NOT_FOUND;
    }
    for (i = 0; NULL != cfg->nodes[i]; i++) {
        if (NULL != cfg->ctrlhost && host_match(cfg->nodes[i], cfg->ctrlhost, cfg->keep_fqdn)) {
            /* the controller is rank 0, not a numbered position */
            continue;
        }
        if (r == rank) {
            *host = cfg->nodes[i];
            return PRTE_SUCCESS;
        }
        r++;
    }
    return PRTE_ERR_NOT_FOUND;
}

int prte_bootstrap_my_identity(prte_bootstrap_config_t *cfg, bool *is_controller,
                               pmix_rank_t *rank)
{
    pmix_rank_t r = 1;
    int i;

    if (NULL != cfg->ctrlhost && is_local(cfg, cfg->ctrlhost)) {
        *is_controller = true;
        *rank = 0;
        return PRTE_SUCCESS;
    }
    if (NULL == cfg->nodes) {
        return PRTE_ERR_NOT_FOUND;
    }
    for (i = 0; NULL != cfg->nodes[i]; i++) {
        if (NULL != cfg->ctrlhost && host_match(cfg->nodes[i], cfg->ctrlhost, cfg->keep_fqdn)) {
            continue;
        }
        if (is_local(cfg, cfg->nodes[i])) {
            *is_controller = false;
            *rank = r;
            return PRTE_SUCCESS;
        }
        r++;
    }
    return PRTE_ERR_NOT_FOUND;
}

static pmix_status_t regex_extract_nodes(char *regexp, char ***names)
{
    int i, j, k, len;
    pmix_status_t ret;
    char *base;
    char *orig, *suffix;
    bool found_range = false;
    bool more_to_come = false;
    int num_digits;

    /* set the default */
    *names = NULL;

    if (NULL == regexp) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* see what regex we were given. Supported options:
     *
     * file:<path> - file of names, one per line
     * <regex> - PMIx native regex, which is a comma-delimited
     *                list of ranges or names
     */
    if (0 == strncasecmp(regexp, "file:", 5)) {
        /* skip over the "file:" portion */
        ret = read_file(&regexp[5], names);
        return ret;
    }

    orig = base = strdup(regexp);
    if (NULL == base) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }

    do {
        /* Find the base */
        len = strlen(base);
        for (i = 0; i <= len; ++i) {
            if (base[i] == '[') {
                /* we found a range. this gets dealt with below */
                base[i] = '\0';
                found_range = true;
                break;
            }
            if (base[i] == ',') {
                /* we found a singleton value, and there are more to come */
                base[i] = '\0';
                found_range = false;
                more_to_come = true;
                break;
            }
            if (base[i] == '\0') {
                /* we found a singleton value */
                found_range = false;
                more_to_come = false;
                break;
            }
        }
        if (i == 0 && !found_range) {
            /* we found a special character at the beginning of the string */
            free(orig);
            return PMIX_ERR_BAD_PARAM;
        }

        if (found_range) {
            /* If we found a range, get the number of digits in the numbers */
            i++; /* step over the [ */
            for (j = i; j < len; j++) {
                if (base[j] == ':') {
                    base[j] = '\0';
                    break;
                }
            }
            if (j >= len) {
                /* we didn't find the number of digits */
                free(orig);
                return PMIX_ERR_BAD_PARAM;
            }
            /* a field width: digits only, and a width a number can have */
            {
                char *endp = NULL;
                long nd;

                errno = 0;
                nd = strtol(&base[i], &endp, 10);
                if (0 != errno || endp == &base[i] || '\0' != *endp ||
                    0 > nd || PRTE_BOOTSTRAP_MAX_DIGITS < nd) {
                    free(orig);
                    return PMIX_ERR_BAD_PARAM;
                }
                num_digits = (int) nd;
            }
            i = j + 1; /* step over the : */
            /* now find the end of the range */
            for (j = i; j < len; ++j) {
                if (base[j] == ']') {
                    base[j] = '\0';
                    break;
                }
            }
            if (j >= len) {
                /* we didn't find the end of the range */
                free(orig);
                return PMIX_ERR_BAD_PARAM;
            }
            /* check for a suffix */
            if (j + 1 < len && base[j + 1] != ',') {
                /* find the next comma, if present */
                for (k = j + 1; k < len && base[k] != ','; k++)
                    ;
                if (k < len) {
                    base[k] = '\0';
                }
                suffix = strdup(&base[j + 1]);
                if (k < len) {
                    base[k] = ',';
                }
                j = k - 1;
            } else {
                suffix = NULL;
            }

            ret = regex_parse_value_ranges(base, base + i, num_digits, suffix, names);
            if (NULL != suffix) {
                free(suffix);
            }
            if (PMIX_SUCCESS != ret) {
                free(orig);
                return ret;
            }
            if (j + 1 < len && base[j + 1] == ',') {
                more_to_come = true;
                base = &base[j + 2];
            } else {
                more_to_come = false;
            }
        } else {
            /* If we didn't find a range, just add the value */
            PMIx_Argv_append_nosize(names, base);
            /* step over the comma */
            i++;
            /* set base equal to the (possible) next base to look at */
            base = &base[i];
        }
    } while (more_to_come);

    free(orig);

    /* All done */
    return PRTE_SUCCESS;
}

/*
 * Parse one or more ranges in a set
 */
static pmix_status_t regex_parse_value_ranges(char *base, char *ranges, int num_digits,
                                              char *suffix, char ***names)
{
    int i, len;
    pmix_status_t ret;
    char *start, *orig;

    /* Look for commas, the separator between ranges */
    len = strlen(ranges);
    for (orig = start = ranges, i = 0; i < len; ++i) {
        if (',' == ranges[i]) {
            ranges[i] = '\0';
            ret = regex_parse_value_range(base, start, num_digits, suffix, names);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                return ret;
            }
            start = ranges + i + 1;
        }
    }

    /* Pick up the last range, if it exists */
    if (start < orig + len) {
        ret = regex_parse_value_range(base, start, num_digits, suffix, names);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            return ret;
        }
    }

    /* All done */
    return PMIX_SUCCESS;
}

/*
 * Read one number of a range: digits only, starting at *p, leaving *p just
 * past them
 */
static bool range_number(const char **p, unsigned long *value)
{
    const char *s = *p;
    char *endp = NULL;

    if (!isdigit((unsigned char) *s)) {
        return false;
    }
    errno = 0;
    *value = strtoul(s, &endp, 10);
    if (0 != errno || endp == s) {
        return false;
    }
    *p = endp;
    return true;
}

/*
 * Parse a single range in a set - "N" or "N-M" - and add the full names of
 * the values found to the names argv
 */
static pmix_status_t regex_parse_value_range(char *base, char *range, int num_digits,
                                             char *suffix, char ***names)
{
    const char *p;
    char *str;
    unsigned long start, end, i;

    if (NULL == base || NULL == range) {
        return PMIX_ERROR;
    }

    p = range;
    if (!range_number(&p, &start)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    if ('\0' == *p) {
        end = start;
    } else if ('-' != *p++ || !range_number(&p, &end) || '\0' != *p) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    if (end < start || PRTE_BOOTSTRAP_MAX_RANGE <= end - start) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    /* make a name for each value in the range, zero-padded to the width
     * the regex gave */
    for (i = start;; ++i) {
        if (0 > pmix_asprintf(&str, "%s%0*lu%s", base, num_digits, i,
                              (NULL == suffix) ? "" : suffix) || NULL == str) {
            PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        PMIx_Argv_append_nosize(names, str);
        free(str);
        if (i == end) {
            break;
        }
    }

    /* All done */
    return PMIX_SUCCESS;
}

/* A node list in a file of its own is as much the DVM's configuration as
 * prte.conf, and is held to the same test */
static pmix_status_t read_file(char *regexp, char ***names)
{
    char *line;
    FILE *fp;
    bool failed = false;
    const char *why;

    fp = prte_open_config_file(regexp, &why);
    if (NULL == fp && NULL != why) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-runtime.txt", "bootstrap-file-refused",
                       true, prte_process_info.nodename, regexp, why);
        return PMIX_ERR_SILENT;
    }
    if (NULL == fp) {
        return PMIX_ERR_BAD_PARAM;
    }
    while (NULL != (line = pmix_getline(fp, &failed))) {
        /* ignore if line is empty or comment */
        if (0 == strlen(line) || '#' == line[0]) {
            free(line);
            continue;
        }
        PMIx_Argv_append_nosize(names, line);
        free(line);
    }
    fclose(fp);
    if (failed) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-prte-util.txt", "file-read-failed", true, regexp);
        return PMIX_ERR_SILENT;
    }
    return PMIX_SUCCESS;
}
