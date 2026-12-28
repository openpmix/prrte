/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2013-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "prte_config.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#include "constants.h"
#include "types.h"

#include "src/util/pmix_argv.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_net.h"
#include "src/util/proc_info.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/plm/plm_types.h"
#include "src/mca/ras/base/base.h"
#include "src/runtime/prte_globals.h"

#include "dash_host.h"

/* Read a count out of a -host token: all of the string, digits only - with
 * a leading sign only where one means something (":+N"/":-N" adjust a
 * node's slots) - and no larger than an int. strtol alone read "4x" as 4
 * and "x" as 0. */
static bool dash_count(const char *str, bool signed_ok, int *val)
{
    char *end;
    long v;

    if (!signed_ok && !isdigit((unsigned char) str[0])) {
        return false;
    }
    errno = 0;
    v = strtol(str, &end, 10);
    if (end == str || '\0' != *end || 0 != errno || INT_MAX < v || -INT_MAX > v) {
        return false;
    }
    *val = (int) v;
    return true;
}

/* a + b, held at the ends of an int rather than wrapped */
static int add_count(int a, int b)
{
    long long r = (long long) a + b;

    if ((long long) INT_MAX < r) {
        return INT_MAX;
    }
    if ((long long) -INT_MAX > r) {
        return -INT_MAX;
    }
    return (int) r;
}

/*
 * Does this node answer to one -host token?
 *
 * A literal name match always wins. Failing that, a token made only of
 * digits is a launch id rather than a hostname - no real host is called
 * "15" - so it is compared against the number the node name ends in,
 * which is what lets "--host 15" select "nid0015". Deciding this from the
 * shape of the token rather than from the kind of allocation makes the
 * shorthand available wherever such names are used, and costs nothing
 * where they are not: a name ending in no digits simply does not match.
 */
static bool dash_host_match(prte_node_t *node, const char *token)
{
    size_t j, len;
    char *end = NULL;
    unsigned long id;

    if (prte_quickmatch(node, (char *) token)) {
        return true;
    }
    if (NULL == token || '\0' == token[0] || NULL == node->name) {
        return false;
    }
    /* only a token that is entirely digits can be a launch id */
    id = strtoul(token, &end, 10);
    if (NULL == end || '\0' != *end) {
        return false;
    }
    /* find where the node name's trailing run of digits begins */
    len = strlen(node->name);
    j = len;
    while (0 < j && isdigit((unsigned char) node->name[j - 1])) {
        --j;
    }
    if (j == len) {
        /* the name does not end in a digit */
        return false;
    }
    return id == strtoul(&node->name[j], NULL, 10);
}

/* Was the host this token names left out of the DVM by its size limit? */
static bool dash_host_over_vm_size(const char *token)
{
    prte_node_t *node;
    int i;

    for (i = 0; i < prte_node_pool->size; i++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i);
        if (NULL != node && prte_node_over_vm_size(node) && dash_host_match(node, token)) {
            return true;
        }
    }
    return false;
}

/*
 * Does this node answer to one relative-node token ("+n<K>" or "+e[:N]")?
 *
 * This deliberately carries no diagnostics: by the time slots are being
 * computed the token has already been resolved against the node pool by
 * prte_util_filter_dash_host_nodes(), and anything wrong with it was
 * reported there - once, rather than once per node.
 */
static bool relative_token_matches(const char *token, prte_node_t *node)
{
    prte_node_t *nd;
    int nodeidx;

    if ('e' == token[1] || 'E' == token[1]) {
        /* An empty node - which of them were actually taken was settled
         * when the node list was filtered. "Empty" is slots_inuse, the same
         * measure prte_util_filter_dash_host_nodes() and the hostfile parser
         * use. num_procs is the count the mapper is *building* for the job
         * being mapped, so testing it here made a node stop answering to
         * "+e" the moment the mapper placed its first process there - and
         * the slot count computed for the rest of that same map came out as
         * zero. */
        return (0 == node->slots_inuse);
    }
    if ('n' == token[1] || 'N' == token[1]) {
        if (!dash_count(&token[2], false, &nodeidx) ||
            nodeidx >= (int) prte_node_pool->size) {
            return false;
        }
        /* the pool is offset by one when the HNP is not in the allocation */
        if (!prte_hnp_is_allocated) {
            nodeidx++;
        }
        nd = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, nodeidx);
        return (nd == node);
    }
    return false;
}

int prte_util_dash_host_compute_slots(prte_node_t *node, char *hosts)
{
    char **specs, *cptr;
    int slots = 0;
    int n, n_given;

    specs = PMIx_Argv_split(hosts, ',');
    if (NULL == specs) {
        /* a list that names no host names no slots either */
        return 0;
    }

    /* see if this node appears in the list */
    for (n = 0; NULL != specs[n]; n++) {
        /* Relative syntax names nodes without saying anything about them,
         * so it cannot carry a slot count of its own - the colon in
         * "+e:N" is a node count, not a slot count. A node it designates
         * therefore contributes the slots it was discovered to have, the
         * same answer as for a job that named no hosts at all.
         *
         * Without this the token matched no node here, every node came out
         * with zero available slots, and a "--host +n1" launch was refused
         * for lack of resources even though the node list was correct. */
        if ('+' == specs[n][0]) {
            if (relative_token_matches(specs[n], node)) {
                slots += node->slots - node->slots_inuse;
            }
            continue;
        }
        /* check if the #slots was specified */
        if (NULL != (cptr = strchr(specs[n], ':'))) {
            *cptr = '\0';
            ++cptr;
        } else {
            cptr = NULL;
        }
        /* the same name the node list was selected by, in the same form */
        prte_hostname_strip_domain(specs[n]);
        if (dash_host_match(node, specs[n])) {
            if (NULL != cptr) {
                if ('*' == *cptr || 0 == strcmp(cptr, "auto")) {
                    slots = add_count(slots, node->slots - node->slots_inuse);
                } else if (dash_count(cptr, false, &n_given)) {
                    slots = add_count(slots, n_given);
                }
                /* a count that is not one was refused when the nodes
                 * were added, so there is nothing to add for it here */
            } else {
                slots = add_count(slots, 1);
            }
        }
    }
    PMIx_Argv_free(specs);
    return slots;
}

/* Is this a name a host, or the user to reach it as, may have? Letters,
 * digits, '.', '-' and '_', not starting with '-'. Anything else - a quote,
 * a '$', a space - is no name, and the launcher puts these on a command
 * line. */
bool prte_util_host_name_ok(const char *s)
{
    if (NULL == s || '\0' == *s || '-' == *s) {
        return false;
    }
    for (; '\0' != *s; s++) {
        if (!isalnum((unsigned char) *s) && NULL == strchr("._-", *s)) {
            return false;
        }
    }
    return true;
}

/* Is this a name a resource manager, or a daemon reporting in, may give a
 * node? Looser than prte_util_host_name_ok(): what a resource manager or a
 * host's own resolver calls a node is not ours to narrow, and is allowed
 * here unless it is empty, longer than a host name can be (255 bytes),
 * holds a space or control character, or begins with '-' - and so would
 * split a list, break a line, or read as an option where it is handed to
 * a launcher. */
bool prte_util_node_name_ok(const char *s)
{
    size_t n;

    if (NULL == s || '\0' == *s || '-' == *s) {
        return false;
    }
    for (n = 0; '\0' != s[n]; n++) {
        if (PRTE_NODE_NAME_MAX <= n || isspace((unsigned char) s[n]) ||
            iscntrl((unsigned char) s[n])) {
            return false;
        }
    }
    return true;
}

/* "--host ," holds only separators: a user who gave a list meant to name
 * something, so say it named nothing. */
static int no_host_named(const char *hosts, const pmix_info_t *req, size_t nreq)
{
    prte_show_help_info(req, nreq, "help-dash-host.txt", "dash-host:no-host", true, hosts);
    return PRTE_ERR_SILENT;
}

/* Add the nodes named by a -host/--host specification to an allocation
 * being built. Every caller is doing exactly that - selecting nodes for a
 * job from an allocation that already exists goes through
 * prte_util_filter_dash_host_nodes instead.
 */
int prte_util_add_dash_host_nodes(pmix_list_t *nodes, char *hosts, const pmix_info_t *req,
                                  size_t nreq)
{
    pmix_list_item_t *item;
    int32_t i, j, k;
    int rc;
    char **host_argv = NULL;
    char **mapped_nodes = NULL, **mini_map, *ndname;
    prte_node_t *node, *nd;
    pmix_list_t adds;
    bool needcheck;
    int slots;
    bool slots_given;
    char *cptr, *entry, *given, *shortname = NULL;
    bool add_slots;

    PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                         "%s dashhost: parsing args %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         hosts));

    host_argv = PMIx_Argv_split(hosts, ',');
    if (NULL == host_argv) {
        return no_host_named(hosts, req, nreq);
    }
    PMIX_CONSTRUCT(&adds, pmix_list_t);
    if (0 < pmix_list_get_size(nodes)) {
        needcheck = true;
    } else {
        needcheck = false;
    }

    /* Accumulate all of the host name mappings */
    for (j = 0; j < PMIx_Argv_count(host_argv); ++j) {
        mini_map = PMIx_Argv_split(host_argv[j], ',');

        if (mapped_nodes == NULL) {
            mapped_nodes = mini_map;
        } else {
            for (k = 0; NULL != mini_map[k]; ++k) {
                rc = PMIx_Argv_append_nosize(&mapped_nodes, mini_map[k]);
                if (PRTE_SUCCESS != rc) {
                    PMIx_Argv_free(host_argv);
                    PMIx_Argv_free(mini_map);
                    goto cleanup;
                }
            }
            PMIx_Argv_free(mini_map);
        }
    }
    PMIx_Argv_free(host_argv);
    mini_map = NULL;

    /* Did we find anything? If not, then do nothing */
    if (NULL == mapped_nodes) {
        rc = PRTE_SUCCESS;
        goto cleanup;
    }

    for (i = 0; NULL != mapped_nodes[i]; ++i) {
        /* A relative node specification selects from an allocation; it
         * cannot contribute to one, since it says nothing about what any
         * node is. This routine only ever runs while the allocation is
         * being built, so ignore it here - prte_util_filter_dash_host_nodes
         * resolves it when a job picks its nodes.
         */
        if ('+' == mapped_nodes[i][0]) {
            continue;
        }
        PMIx_Argv_append_nosize(&mini_map, mapped_nodes[i]);
    }
    if (NULL == mini_map) {
        rc = PRTE_SUCCESS;
        goto cleanup;
    }

    /*  go through the names found and
        add them to the host list. If they're not unique, then
        bump the slots count for each duplicate */
    for (i = 0; NULL != mini_map[i]; i++) {
        PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                             "%s dashhost: working node %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             mini_map[i]));

        /* see if the node contains the number of slots.
         *
         * Every one of these has to be reset for each token: they describe
         * the token being looked at, not the specification as a whole. Left
         * over from a prior token, "slots" made "--host a:*,b" hand b the
         * a:* auto-detect marker (-1), which the branches below read as
         * "this node has no slots at all" - so b came out with zero, and a
         * job that asked for one process on it was refused. "add_slots"
         * likewise turned "--host a:+2,b" into an increment request against
         * b's discovered slot count. */
        slots = 0;
        add_slots = false;
        slots_given = false;
        /* as given, for a refusal to quote */
        entry = strdup(mini_map[i]);
        if (NULL == entry) {
            PMIx_Argv_free(mini_map);
            rc = PRTE_ERR_OUT_OF_RESOURCE;
            goto cleanup;
        }
        if (NULL != (cptr = strchr(mini_map[i], ':'))) {
            *cptr = '\0';
            ++cptr;
            if ('*' == *cptr || 0 == strcmp(cptr, "auto")) {
                /* auto-detect #slots */
                slots = -1;
                slots_given = false;
            } else {
                if (!dash_count(cptr, true, &slots)) {
                    prte_show_help_info(req, nreq, "help-dash-host.txt",
                                   "dash-host:invalid-slots", true, mini_map[i], cptr);
                    free(entry);
                    PMIx_Argv_free(mini_map);
                    rc = PRTE_ERR_SILENT;
                    goto cleanup;
                }
                if ('+' == *cptr || '-' == *cptr) {
                    // mark that we are being asked to increase/decrease #slots
                    add_slots = true;
                }
                slots_given = true;
            }
        }

        /* "user@host" used to name an account to reach the host as, and the
         * launcher logged in to it as that account, so the daemon there ran
         * as a user other than the DVM's own. Nothing in the DVM is built for
         * that, so an entry naming an account is refused - not reached as our
         * own user instead, which is not what it asked for. */
        ndname = mini_map[i];
        if (NULL != strchr(ndname, '@')) {
            prte_show_help_info(req, nreq, "help-dash-host.txt",
                           "dash-host:user-host", true, entry);
            free(entry);
            PMIx_Argv_free(mini_map);
            rc = PRTE_ERR_SILENT;
            goto cleanup;
        }
        if (!prte_util_host_name_ok(ndname)) {
            prte_show_help_info(req, nreq, "help-dash-host.txt",
                           "dash-host:invalid-name", true, entry);
            free(entry);
            PMIx_Argv_free(mini_map);
            rc = PRTE_ERR_SILENT;
            goto cleanup;
        }
        free(entry);
        given = ndname;

        /* a --host list is where these names enter the system, so this is
         * where they take the form every later comparison expects: without
         * their domain, unless we keep them.  The name as given is kept
         * below as an alias, and as the name to launch to. */
        shortname = strdup(ndname);
        if (NULL == shortname) {
            PMIx_Argv_free(mini_map);
            rc = PRTE_ERR_OUT_OF_RESOURCE;
            goto cleanup;
        }
        if (prte_hostname_strip_domain(shortname)) {
            ndname = shortname;
        }

        /* check for local name */
        if (prte_check_host_is_local(ndname)) {
            ndname = prte_process_info.nodename;
        }

        /* see if a node of this name is already on the list */
        node = prte_node_match(&adds, ndname);
        if (NULL != node) {
            if (slots_given) {
                node->slots = add_count(node->slots, slots);
                PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
                if (add_slots) {
                    prte_set_bool_attribute(&node->attributes, PRTE_NODE_ADD_SLOTS, PRTE_ATTR_GLOBAL, true);
                }
            } else if (slots < 0) {
                node->slots = 0;
                PRTE_FLAG_UNSET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
            } else {
                ++node->slots;
                PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
            }
            PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                                 "%s dashhost: node %s already on list - slots %d",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, node->slots));
        } else {
            /* if we didn't find it, add it to the list */
            node = PMIX_NEW(prte_node_t);
            if (NULL == node) {
                free(shortname);
                PMIx_Argv_free(mini_map);
                rc = PRTE_ERR_OUT_OF_RESOURCE;
                goto cleanup;
            }
            node->name = strdup(ndname);
            if (ndname == shortname) {
                /* the launcher reaches the node by the name it was given */
                node->rawname = strdup(given);
            }
            PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                                 "%s dashhost: added node %s to list - slots %d",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name, slots));
            node->state = PRTE_NODE_STATE_UP;
            node->slots_inuse = 0;
            node->slots_max = 0;
            if (slots_given) {
                node->slots = slots;
                PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
                if (add_slots) {
                    prte_set_bool_attribute(&node->attributes, PRTE_NODE_ADD_SLOTS, PRTE_ATTR_GLOBAL, true);
                }
            } else if (slots < 0) {
                node->slots = 0;
                PRTE_FLAG_UNSET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
            } else {
                node->slots = 1;
                PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
            }
            pmix_list_append(&adds, &node->super);
        }
        if (0 != strcmp(node->name, given)) {
            // add the name as given as an alias if it differs from the resolved name
            PMIx_Argv_append_unique_nosize(&node->aliases, given);
        }
        free(shortname);
        shortname = NULL;
    }
    PMIx_Argv_free(mini_map);

    /* transfer across all unique nodes */
    while (NULL != (item = pmix_list_remove_first(&adds))) {
        nd = (prte_node_t *) item;
        if (needcheck) {
            node = prte_node_match(nodes, nd->name);
            if (NULL != node) {
                PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                     "%s dashhost: found existing node %s on input list - adding slots",
                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
                if (PRTE_FLAG_TEST(nd, PRTE_NODE_FLAG_SLOTS_GIVEN)) {
                    /* transfer across the number of slots */
                    node->slots = add_count(node->slots, nd->slots);
                    PRTE_FLAG_SET(node, PRTE_NODE_FLAG_SLOTS_GIVEN);
                }
                PMIX_RELEASE(item);
           } else {
                PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                                     "%s dashhost: adding node %s with %d slots to final list",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), nd->name, nd->slots));
                pmix_list_append(nodes, &nd->super);
            }
        } else {
            PMIX_OUTPUT_VERBOSE((1, prte_ras_base_framework.framework_output,
                                 "%s dashhost: adding node %s with %d slots to final list",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), nd->name, nd->slots));
            pmix_list_append(nodes, &nd->super);
        }
    }

    /* NOTE: there is deliberately no "is this host in the allocation?" check
     * here. This routine only ever runs while the allocation is being BUILT
     * (every caller passes allocating=true), so there is nothing yet to check
     * against. Selecting nodes for a job goes through
     * prte_util_filter_dash_host_nodes() instead, and that is where a name
     * the allocation does not contain is reported and refused. */

    rc = PRTE_SUCCESS;

cleanup:
    if (NULL != mapped_nodes) {
        PMIx_Argv_free(mapped_nodes);
    }
    PMIX_LIST_DESTRUCT(&adds);

    return rc;
}

/* the -host option can always be used in both absolute
 * and relative mode, so we have to check for pre-existing
 * allocations if we are to use relative node syntax
 */
static int parse_dash_host(char ***mapped_nodes, char *hosts, const pmix_info_t *req,
                           size_t nreq)
{
    int32_t j, k, n, start;
    int rc = PRTE_SUCCESS;
    char **mini_map = NULL, *cptr;
    int nodeidx, nnodes, p;
    prte_node_t *node;
    char **host_argv = NULL;

    host_argv = PMIx_Argv_split(hosts, ',');
    if (NULL == host_argv) {
        return no_host_named(hosts, req, nreq);
    }
    if (prte_hnp_is_allocated) {
        start = 0;
    } else {
        start = 1;
    }

    /* Accumulate all of the host name mappings */
    for (j = 0; j < PMIx_Argv_count(host_argv); ++j) {
        mini_map = PMIx_Argv_split(host_argv[j], ',');

        for (k = 0; NULL != mini_map[k]; ++k) {
            if ('+' == mini_map[k][0]) {
                /* see if we specified empty nodes */
                if ('e' == mini_map[k][1] || 'E' == mini_map[k][1]) {
                    /* request for empty nodes - do they want
                     * all of them?
                     */
                    if (NULL != (cptr = strchr(mini_map[k], ':'))) {
                        /* the colon indicates a specific # are requested */
                        ++cptr;
                        if ('\0' == *cptr) {
                            // missing number of nodes being requested
                            prte_show_help_info(req, nreq, "help-dash-host.txt",
                                           "dash-host:invalid-relative-node-syntax", true,
                                           mini_map[k]);
                            rc = PRTE_ERR_SILENT;
                            goto cleanup;
                        }
                        if (!dash_count(cptr, false, &nnodes)) {
                            prte_show_help_info(req, nreq, "help-dash-host.txt",
                                           "dash-host:invalid-relative-node-syntax", true,
                                           mini_map[k]);
                            rc = PRTE_ERR_SILENT;
                            goto cleanup;
                        }
                        /* scan the pool with its own index: this used to
                         * reuse "j", the index of the outer loop over the
                         * comma-separated tokens, leaving it past the end of
                         * that loop - so every token after a "+e:N" was
                         * silently dropped ("--host +e:2,node07" asked for
                         * two empty nodes and forgot node07 entirely) */
                        for (n=start, p=0; n < (int32_t)prte_node_pool->size && p < nnodes; n++) {
                            node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, n);
                            if (NULL == node) {
                                continue;
                            }
                            // if the node is empty, capture it. "Empty" is
                            // slots_inuse everywhere else this feature is
                            // implemented - the bare "+e" form a few lines
                            // below defers to the filter, which tests
                            // slots_inuse, so "+e" and "+e:N" chose from
                            // different sets of nodes.
                            if (0 == node->slots_inuse) {
                                PMIx_Argv_append_nosize(mapped_nodes, node->name);
                                ++p;
                            }
                        }
                        if (p < nnodes) {
                            // not enough empty nodes
                            prte_show_help_info(req, nreq, "help-dash-host.txt",
                                           "dash-host:not-enough-empty", true,
                                           nnodes-p);
                            rc = PRTE_ERR_SILENT;
                            goto cleanup;
                        }
                    } else {
                        /* add a marker to the list */
                        PMIx_Argv_append_nosize(mapped_nodes, "*");
                    }
                } else if ('n' == mini_map[k][1] || 'N' == mini_map[k][1]) {
                    /* they want a specific relative node #, so
                     * look it up on global pool
                     */
                    if (!dash_count(&mini_map[k][2], false, &nodeidx)) {
                        prte_show_help_info(req, nreq, "help-dash-host.txt",
                                       "dash-host:invalid-relative-node-syntax", true,
                                       mini_map[k]);
                        rc = PRTE_ERR_SILENT;
                        goto cleanup;
                    }
                    if (nodeidx >= (int) prte_node_pool->size) {
                        /* this is an error */
                        prte_show_help_info(req, nreq, "help-dash-host.txt",
                                       "dash-host:relative-node-out-of-bounds", true, nodeidx,
                                       mini_map[k]);
                        rc = PRTE_ERR_SILENT;
                        goto cleanup;
                    }
                    /* if the HNP is not allocated, then we need to
                     * adjust the index as the node pool is offset
                     * by one
                     */
                    if (!prte_hnp_is_allocated) {
                        nodeidx++;
                    }
                    /* see if that location is filled */
                    node = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, nodeidx);
                    if (NULL == node) {
                        /* this is an error */
                        prte_show_help_info(req, nreq, "help-dash-host.txt",
                                            "dash-host:relative-node-not-found", true, nodeidx,
                                            mini_map[k]);
                        rc = PRTE_ERR_SILENT;
                        goto cleanup;
                    }
                    /* add this node to the list */
                    PMIx_Argv_append_nosize(mapped_nodes, node->name);
                } else {
                    /* invalid relative node syntax */
                    prte_show_help_info(req, nreq, "help-dash-host.txt",
                                        "dash-host:invalid-relative-node-syntax", true,
                                        mini_map[k]);
                    rc = PRTE_ERR_SILENT;
                    goto cleanup;
                }
            } else { /* non-relative syntax - add to list */
                /* remove any modifier */
                if (NULL != (cptr = strchr(mini_map[k], ':'))) {
                    *cptr = '\0';
                }
                /* the name enters here, and takes the form the node list
                 * it is matched against already has: no domain, unless we
                 * keep them (our own copy, so it is truncated in place) */
                prte_hostname_strip_domain(mini_map[k]);
                /* check for local alias */
                if (prte_check_host_is_local(mini_map[k])) {
                    PMIx_Argv_append_nosize(mapped_nodes, prte_process_info.nodename);
                } else {
                    PMIx_Argv_append_nosize(mapped_nodes, mini_map[k]);
                }
            }
        }
        PMIx_Argv_free(mini_map);
        mini_map = NULL;
    }

cleanup:
    if (NULL != host_argv) {
        PMIx_Argv_free(host_argv);
    }
    if (NULL != mini_map) {
        PMIx_Argv_free(mini_map);
    }
    return rc;
}

int prte_util_filter_dash_host_nodes(pmix_list_t *nodes, char *hosts, bool remove,
                                     const pmix_info_t *req, size_t nreq)
{
    pmix_list_item_t *item;
    pmix_list_item_t *next;
    int32_t i, j, len_mapped_node = 0;
    int rc;
    char **mapped_nodes = NULL;
    prte_node_t *node;
    int num_empty = 0;
    pmix_list_t keep;
    bool want_all_empty = false;
    bool found_node;
    char *cptr;

    /* if the incoming node list is empty, then there
     * is nothing to filter!
     */
    if (pmix_list_is_empty(nodes)) {
        return PRTE_SUCCESS;
    }

    if (PRTE_SUCCESS != (rc = parse_dash_host(&mapped_nodes, hosts, req, nreq))) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }
    /* Did we find anything? If not, then do nothing */
    if (NULL == mapped_nodes) {
        return PRTE_SUCCESS;
    }

    /* NOTE: The following logic is based on knowing that
     * any node can only be included on the incoming
     * nodes list ONCE.
     */

    len_mapped_node = PMIx_Argv_count(mapped_nodes);
    /* A "*N" entry takes N empty nodes, and N is a count like any other
     * here: strtol alone read "*x" as zero nodes and "*2x" as two. Check
     * them all before any node is moved, so a refusal leaves the list as
     * it was. */
    for (i = 0; i < len_mapped_node; ++i) {
        if ('*' == mapped_nodes[i][0] && '\0' != mapped_nodes[i][1] &&
            !dash_count(&mapped_nodes[i][1], false, &num_empty)) {
            prte_show_help_info(req, nreq, "help-dash-host.txt", "dash-host:invalid-name", true,
                                mapped_nodes[i]);
            rc = PRTE_ERR_SILENT;
            goto cleanup;
        }
    }
    num_empty = 0;
    /* setup a working list so we can put the final list
     * of nodes in order. This way, if the user specifies a
     * set of nodes, we will use them in the order in which
     * they were specifed. Note that empty node requests
     * will always be appended to the end
     */
    PMIX_CONSTRUCT(&keep, pmix_list_t);

    for (i = 0; i < len_mapped_node; ++i) {
        /* check if we are supposed to add some number of empty
         * nodes here
         */
        if ('*' == mapped_nodes[i][0]) {
            /* if there is a number after the '*', then we are
             * to insert a specific # of nodes
             */
            if ('\0' == mapped_nodes[i][1]) {
                /* take all empty nodes from the list */
                num_empty = INT_MAX;
                want_all_empty = true;
            } else {
                /* extract number of nodes to take - checked above */
                (void) dash_count(&mapped_nodes[i][1], false, &num_empty);
            }
            /* search for empty nodes and take them */
            item = pmix_list_get_first(nodes);
            while (0 < num_empty && item != pmix_list_get_end(nodes)) {
                next = pmix_list_get_next(item); /* save this position */
                node = (prte_node_t *) item;
                /* see if this node is empty */
                if (0 == node->slots_inuse) {
                    /* check to see if it is specified later */
                    for (j = i + 1; j < len_mapped_node; j++) {
                        if (0 == strcmp(mapped_nodes[j], node->name)) {
                            /* specified later - skip this one */
                            goto skipnode;
                        }
                    }
                    if (remove) {
                        /* remove item from list */
                        pmix_list_remove_item(nodes, item);
                        /* xfer to keep list */
                        pmix_list_append(&keep, item);
                    } else {
                        /* mark the node as found */
                        PRTE_FLAG_SET(node, PRTE_NODE_FLAG_MAPPED);
                    }
                    --num_empty;
                }
            skipnode:
                item = next;
            }
        } else {
            /* remove any modifier */
            if (NULL != (cptr = strchr(mapped_nodes[i], ':'))) {
                *cptr = '\0';
            }
            found_node = false;
            /* we are looking for a specific node on the list. */
            item = pmix_list_get_first(nodes);
            while (item != pmix_list_get_end(nodes)) {
                next = pmix_list_get_next(item); /* save this position */
                node = (prte_node_t *) item;
                /* search -host list to see if this one is found */
                /* dash_host_match() also accepts a bare launch id, so
                 * "--host 15" selects "nid0015".  This used to be gated on
                 * the allocation being a managed one, and to compare the
                 * scan result against strlen-1 rather than strlen - which
                 * declared a match for any node whose name ended in a
                 * single digit, or in no digit at all, so "--host 15"
                 * matched "node1" and even "node". */
                if (dash_host_match(node, mapped_nodes[i])) {
                    if (remove) {
                        /* remove item from list */
                        pmix_list_remove_item(nodes, item);
                        /* xfer to keep list */
                        pmix_list_append(&keep, item);
                    } else {
                        /* mark the node as found */
                        PRTE_FLAG_SET(node, PRTE_NODE_FLAG_MAPPED);
                    }
                    found_node = true;
                    break;
                }
                item = next;
            }
            if (!found_node && remove) {
                /* a host may be named more than once, each mention adding
                 * a slot, and an earlier one has moved it to "keep" */
                PMIX_LIST_FOREACH(node, &keep, prte_node_t) {
                    if (dash_host_match(node, mapped_nodes[i])) {
                        found_node = true;
                        break;
                    }
                }
            }
            if (!found_node && !dash_host_over_vm_size(mapped_nodes[i])) {
                /* Leave the entry in place: the loop below reports it by
                 * name. Freeing every entry here regardless of whether it
                 * matched left that report unreachable, so a -host naming
                 * a node the job cannot have was silently dropped and the
                 * user got a generic "no resources" complaint instead of
                 * being told which host was the problem. */
                continue;
            }
        }
        /* done with the mapped entry */
        free(mapped_nodes[i]);
        mapped_nodes[i] = NULL;
    }

    /* was something specified that was -not- found? */
    for (i = 0; i < len_mapped_node; i++) {
        if (NULL != mapped_nodes[i]) {
            /* the nodes that were found are off the caller's list */
            PMIX_LIST_DESTRUCT(&keep);
            prte_show_help_info(req, nreq, "help-dash-host.txt", "not-all-mapped-alloc", true,
                                mapped_nodes[i]);
            rc = PRTE_ERR_SILENT;
            goto cleanup;
        }
    }

    if (!remove) {
        /* all done */
        rc = PRTE_SUCCESS;
        goto cleanup;
    }

    /* clear the rest of the nodes list */
    while (NULL != (item = pmix_list_remove_first(nodes))) {
        PMIX_RELEASE(item);
    }

    /* the nodes list has been cleared - rebuild it in order */
    while (NULL != (item = pmix_list_remove_first(&keep))) {
        pmix_list_append(nodes, item);
    }

    /* did they ask for more than we could provide */
    if (!want_all_empty && 0 < num_empty) {
        prte_show_help_info(req, nreq, "help-dash-host.txt", "dash-host:not-enough-empty", true,
                            num_empty);
        rc = PRTE_ERR_SILENT;
        goto cleanup;
    }

    rc = PRTE_SUCCESS;
    /* done filtering existing list */

cleanup:
    for (i = 0; i < len_mapped_node; i++) {
        if (NULL != mapped_nodes[i]) {
            free(mapped_nodes[i]);
            mapped_nodes[i] = NULL;
        }
    }
    if (NULL != mapped_nodes) {
        free(mapped_nodes);
    }

    return rc;
}


int prte_util_get_ordered_dash_host_list(pmix_list_t *nodes, char *hosts,
                                         const pmix_info_t *req, size_t nreq)
{
    int rc, i;
    char **mapped_nodes = NULL;
    prte_node_t *node;

    if (PRTE_SUCCESS != (rc = parse_dash_host(&mapped_nodes, hosts, req, nreq))) {
        PRTE_ERROR_LOG(rc);
        /* the parse failed, so there is no list to walk - and on the
         * failure paths there may be no array at all. Falling through to
         * the loop below dereferenced mapped_nodes[0] of a NULL array. */
        PMIx_Argv_free(mapped_nodes);
        return rc;
    }
    if (NULL == mapped_nodes) {
        /* nothing was named */
        return PRTE_SUCCESS;
    }

    /* for each entry, create a node entry on the list */
    for (i = 0; NULL != mapped_nodes[i]; i++) {
        node = PMIX_NEW(prte_node_t);
        node->name = strdup(mapped_nodes[i]);
        pmix_list_append(nodes, &node->super);
    }

    /* cleanup */
    PMIx_Argv_free(mapped_nodes);
    return rc;
}
