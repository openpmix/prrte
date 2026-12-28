/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2012      Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"
#include "constants.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <ctype.h>
#if defined(__APPLE__) || defined(__FreeBSD__)
#    include <sys/sysctl.h>
#    if defined(__FreeBSD__)
#        include <sys/user.h>
#    endif
#endif

#include "src/mca/base/pmix_base.h"
#include "src/mca/base/pmix_mca_base_var.h"
#include "src/pmix/pmix-internal.h"
#include "src/runtime/prte_globals.h"
#include "src/util/pmix_argv.h"
#include "src/util/attr.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/proc_info.h"

#include "src/util/proc_info.h"

/* provide a connection to a reqd variable */
extern bool prte_keep_fqdn_hostnames;

PRTE_EXPORT prte_process_info_t prte_process_info = {
    .myproc = PMIX_PROC_STATIC_INIT,
    .my_hnp = PMIX_PROC_STATIC_INIT,
    .my_hnp_uri = NULL,
    .my_parent = PMIX_PROC_STATIC_INIT,
    .hnp_pid = 0,
    .num_daemons = 1,
    .num_nodes = 1,
    .nodename = NULL,
    .aliases = NULL,
    .euid = 0,
    .egid = 0,
    .pid = 0,
    .proc_type = PRTE_PROC_TYPE_NONE,
    .my_uri = NULL,
    .my_port = 0,
    .tmpdir_base = NULL,
    .sessdir_prefix = NULL,
    .top_session_dir = NULL,
    .cpuset = NULL,
    .shared_fs = false
};

static bool init = false;
static char *prte_strip_prefix;

void prte_setup_hostname(void)
{
    char *ptr;
    char hostname[PRTE_MAXHOSTNAMELEN];
    char **prefixes;
    bool match;
    int i, idx;

    /* whether or not to keep FQDN hostnames */
    prte_keep_fqdn_hostnames = false;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "keep_fqdn_hostnames",
                                      "Whether or not to keep FQDN hostnames [default: no]",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &prte_keep_fqdn_hostnames);

    /* get the nodename. POSIX does not require gethostname() to terminate
     * the buffer when the name does not fit, so leave room and terminate it
     * ourselves - and fall back to something usable if the call fails, since
     * every session directory and node name downstream is built from this */
    memset(hostname, 0, sizeof(hostname));
    if (0 != gethostname(hostname, sizeof(hostname) - 1)) {
        pmix_string_copy(hostname, "localhost", sizeof(hostname));
    }

    prte_strip_prefix = NULL;
    (void) pmix_mca_base_var_register(
        "prte", "prte", NULL, "strip_prefix",
        "Prefix(es) to match when deciding whether to strip leading characters and zeroes from "
        "node names returned by daemons",
        PMIX_MCA_BASE_VAR_TYPE_STRING, &prte_strip_prefix);

    /* we have to strip node names here, if user directs, to ensure that
     * the names exchanged in the modex match the names found locally
     */
    if (NULL != prte_strip_prefix && !pmix_net_isaddr(hostname)) {
        prefixes = PMIx_Argv_split(prte_strip_prefix, ',');
        match = false;
        for (i = 0; NULL != prefixes && NULL != prefixes[i]; i++) {
            if (0 == strncmp(hostname, prefixes[i], strlen(prefixes[i]))) {
                /* remove the prefix and leading zeroes */
                idx = strlen(prefixes[i]);
                while (idx < (int) strlen(hostname)
                       && (hostname[idx] <= '0' || '9' < hostname[idx])) {
                    idx++;
                }
                if ((int) strlen(hostname) <= idx) {
                    /* there were no non-zero numbers in the name */
                    prte_process_info.nodename = strdup(&hostname[strlen(prefixes[i])]);
                } else {
                    prte_process_info.nodename = strdup(&hostname[idx]);
                }
                /* add this to our list of aliases */
                PMIx_Argv_append_unique_nosize(&prte_process_info.aliases, prte_process_info.nodename);
                match = true;
                break;
            }
        }
        /* if we didn't find a match, then just use the hostname as-is */
        if (!match) {
            prte_process_info.nodename = strdup(hostname);
        }
        PMIx_Argv_free(prefixes);
    } else {
        prte_process_info.nodename = strdup(hostname);
    }

    /* our own name enters here: keep the qualified name as an alias and
     * go by the short one (or keep the name whole, if there is nowhere to
     * keep the qualified form) */
    ptr = strdup(prte_process_info.nodename);
    if (NULL != ptr && prte_hostname_strip_domain(prte_process_info.nodename)) {
        PMIx_Argv_append_unique_nosize(&prte_process_info.aliases, ptr);
    }
    free(ptr);

    // add the localhost names
    PMIx_Argv_append_unique_nosize(&prte_process_info.aliases, "localhost");
    PMIx_Argv_append_unique_nosize(&prte_process_info.aliases, "127.0.0.1");
}

bool prte_hostname_strip_domain(char *name)
{
    char *dot;

    if (NULL == name || prte_keep_fqdn_hostnames) {
        return false;
    }
    dot = strchr(name, '.');
    /* a leading dot is no name with a domain, and an address keeps its
     * dots - this asks only about names that have any */
    if (NULL == dot || dot == name || pmix_net_isaddr(name)) {
        return false;
    }
    *dot = '\0';
    return true;
}

bool prte_check_host_is_local(const char *name)
{
    int i;

    /* the hostfile and dash-host parsers call this on every name they see,
     * and both can run before prte_setup_hostname() has filled these in */
    if (NULL == name || NULL == prte_process_info.nodename) {
        return false;
    }
    if (0 == strcmp(name, prte_process_info.nodename)) {
        return true;
    }

    for (i = 0; NULL != prte_process_info.aliases && NULL != prte_process_info.aliases[i]; i++) {
        if (0 == strcmp(name, prte_process_info.aliases[i])) {
            return true;
        }
    }
    /* if it wasn't one of those and we are allowed
     * to resolve addresses, then try that too */
    if (!prte_do_not_resolve) {
        if (pmix_ifislocal(name)) {
            /* add to our aliases */
            PMIx_Argv_append_nosize(&prte_process_info.aliases, name);
            return true;
        }
    }
    return false;
}

int prte_proc_info(void)
{

    char *ptr;

    if (init) {
        return PRTE_SUCCESS;
    }

    init = true;

    prte_process_info.my_hnp_uri = NULL;
    pmix_mca_base_var_register("prte", "prte", NULL, "hnp_uri", "HNP contact info",
                               PMIX_MCA_BASE_VAR_TYPE_STRING,
                               &prte_process_info.my_hnp_uri);

    if (NULL != prte_process_info.my_hnp_uri) {
        ptr = prte_process_info.my_hnp_uri;
        /* the uri value passed to us will have quote marks around it to protect
         * the value if passed on the command line. We must remove those
         * to have a correct uri string
         */
        if ('"' == ptr[0]) {
            /* if the first char is a quote, then so will the last one be */
            ptr[strlen(ptr) - 1] = '\0';
            memmove(ptr, ptr + 1, strlen(ptr));
        }
    }

    /* get the real uid */
    prte_process_info.uid = getuid();

    /* get the effective uid */
    prte_process_info.euid = geteuid();

    /* get the real gid */
    prte_process_info.gid = getgid();

    /* get the effective gid */
    prte_process_info.egid = getegid();

    /* get the process id */
    prte_process_info.pid = getpid();

    /* get the number of nodes in the job */
    prte_process_info.num_nodes = 1;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "num_nodes",
                                      "Number of nodes in the job",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &prte_process_info.num_nodes);

    return PRTE_SUCCESS;
}

int prte_proc_info_finalize(void)
{
    if (!init) {
        return PRTE_SUCCESS;
    }

    if (NULL != prte_process_info.tmpdir_base) {
        free(prte_process_info.tmpdir_base);
        prte_process_info.tmpdir_base = NULL;
    }

    if (NULL != prte_process_info.sessdir_prefix) {
        free(prte_process_info.sessdir_prefix);
        prte_process_info.sessdir_prefix = NULL;
    }

    if (NULL != prte_process_info.top_session_dir) {
        free(prte_process_info.top_session_dir);
        prte_process_info.top_session_dir = NULL;
    }

    if (NULL != prte_process_info.nodename) {
        free(prte_process_info.nodename);
        prte_process_info.nodename = NULL;
    }

    if (NULL != prte_process_info.cpuset) {
        free(prte_process_info.cpuset);
        prte_process_info.cpuset = NULL;
    }

    prte_process_info.proc_type = PRTE_PROC_TYPE_NONE;

    PMIx_Argv_free(prte_process_info.aliases);

    init = false;
    return PRTE_SUCCESS;
}

/* The parent of a process on this node, or 0 if it has none or there is no
 * finding out */
static pid_t parent_of(pid_t pid)
{
#if defined(__APPLE__) || defined(__FreeBSD__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int) pid};
    struct kinfo_proc kp;
    size_t len = sizeof(kp);

    /* for no such process, the call succeeds and returns nothing */
    if (0 != sysctl(mib, 4, &kp, &len, NULL, 0) || sizeof(kp) != len) {
        return 0;
    }
#    if defined(__APPLE__)
    return kp.kp_eproc.e_ppid;
#    else
    return kp.ki_ppid;
#    endif
#else
    char path[64], line[512], *ptr;
    FILE *fp;
    size_t len;
    long ppid;

    snprintf(path, sizeof(path), "/proc/%ld/stat", (long) pid);
    fp = fopen(path, "re");
    if (NULL == fp) {
        return 0;
    }
    len = fread(line, 1, sizeof(line) - 1, fp);
    fclose(fp);
    line[len] = '\0';
    /* "pid (command) state ppid ..." - the command may itself hold spaces
     * and parentheses, so the fields are counted from the last one */
    ptr = strrchr(line, ')');
    if (NULL == ptr || 1 != sscanf(ptr + 1, " %*c %ld", &ppid)) {
        return 0;
    }
    return (pid_t) ppid;
#endif
}

bool prte_pid_descends_from(pid_t pid, pid_t ancestor)
{
    int depth;

    if (0 >= pid || 0 >= ancestor) {
        return false;
    }
    /* bounded, as pids can be reused while we look */
    for (depth = 0; 0 < pid && depth < 1024; depth++) {
        if (pid == ancestor) {
            return true;
        }
        pid = parent_of(pid);
    }
    return false;
}
