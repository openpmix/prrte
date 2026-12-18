/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2009-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#include "prte_config.h"
#include "types.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <fcntl.h>
#ifdef HAVE_NET_IF_H
#    include <net/if.h>
#endif
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#    include <arpa/inet.h>
#endif
#ifdef HAVE_NETDB_H
#    include <netdb.h>
#endif
#include <ctype.h>
#include <limits.h>
#include <sys/resource.h>

#include "src/include/prte_socket_errno.h"
#include "src/util/pmix_argv.h"
#include "src/util/error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"
#include "src/util/proc_info.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/ess.h"
#include "src/runtime/prte_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/name_fns.h"
#include "src/util/pmix_parse_options.h"

#include "src/rml/oob/oob_tcp.h"
#include "src/rml/oob/oob_tcp_common.h"
#include "src/rml/oob/oob_tcp_connection.h"
#include "src/rml/oob/oob_tcp_listener.h"
#include "src/rml/oob/oob_tcp_peer.h"
#include "src/rml/oob/oob_tcp_sendrecv.h"

prte_oob_base_t prte_oob_base = {
    .output = -1,
    .max_retries = 0,
    .max_uri_length = -1,
    .events = PMIX_LIST_STATIC_INIT(prte_oob_base.events),
    .peer_limit = 0,
    .peers = PMIX_LIST_STATIC_INIT(prte_oob_base.peers),

    .tcp_sndbuf = 0,
    .tcp_rcvbuf = 0,

    .disable_ipv4_family = false,
    .tcp_static_ports = NULL,
    .tcp_dyn_ports = NULL,
    .ipv4conns = NULL,
    .ipv4ports = NULL,

    .disable_ipv6_family = true,
    .tcp6_static_ports = NULL,
    .tcp6_dyn_ports = NULL,
    .ipv6conns = NULL,
    .ipv6ports = NULL,

    .local_ifs = PMIX_LIST_STATIC_INIT(prte_oob_base.local_ifs),
    .ipv4masks = NULL,
    .ipv6masks = NULL,
    .num_hnp_ports = 1,
    .listeners = PMIX_LIST_STATIC_INIT(prte_oob_base.listeners),
    .listen_thread_active = false,
    .listen_thread_tv = {3600, 0},
    .stop_thread = {-1, -1},
    .keepalive_probes = 0,
    .keepalive_time = 0,
    .keepalive_intvl = 0,
    .retry_delay = 0,
    .max_recon_attempts = 0,
    .handshake_timeout = 30,
    .max_pending = 0,
    .max_pending_per_host = 64,
    .pending_ipv6_prefix = 64,
    .num_pending = 0,
    .pending_hosts = PMIX_LIST_STATIC_INIT(prte_oob_base.pending_hosts)
};

/* Does @c intf survive the address-family, virtual-interface and
 * include/exclude filters?  Returns PRTE_SUCCESS if it does,
 * PRTE_ERR_TAKE_NEXT_OPTION if it does not, and PRTE_ERR_BAD_PARAM (having
 * said why) if one of the user's network specifications cannot be parsed. */
static int interface_selected(pmix_pif_t *intf, char **interfaces, bool including)
{
    int rc;

    /* ignore non-ip4/6 interfaces */
    if (AF_INET != intf->if_addr.ss_family
#if PRTE_ENABLE_IPV6
        && AF_INET6 != intf->if_addr.ss_family
#endif
        ) {
        return PRTE_ERR_TAKE_NEXT_OPTION;
    }

    /* ignore any virtual interfaces */
    if (0 == strncmp(intf->if_name, "vir", 3)) {
        return PRTE_ERR_TAKE_NEXT_OPTION;
    }

    if (NULL == interfaces) {
        return PRTE_SUCCESS;
    }

    /* pmix_ifmatches speaks PMIx status codes: a match, no match, or a
     * specification it could not parse (which it has already reported) */
    rc = pmix_ifmatches(intf->if_kernel_index, interfaces);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "not-parseable", true);
        return PRTE_ERR_BAD_PARAM;
    }
    if (including && PMIX_SUCCESS != rc) {
        pmix_output_verbose(20, prte_oob_base.output,
                            "%s oob:tcp:init rejecting interface %s (not in include list)",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), intf->if_name);
        return PRTE_ERR_TAKE_NEXT_OPTION;
    }
    if (!including && PMIX_SUCCESS == rc) {
        pmix_output_verbose(20, prte_oob_base.output,
                            "%s oob:tcp:init rejecting interface %s (in exclude list)",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), intf->if_name);
        return PRTE_ERR_TAKE_NEXT_OPTION;
    }
    return PRTE_SUCCESS;
}

int prte_oob_open(void)
{
    pmix_pif_t *copied_interface, *selected_interface;
    struct sockaddr_storage my_ss;
    /* Larger than necessary, used for copying mask */
    char string[50], **interfaces = NULL;
    int kindex;
    int i, rc;
    bool keeploopback = false;
    bool have_nonloopback = false;
    bool host_has_nonloopback = false;
    bool including = false;

    pmix_output_verbose(5, prte_oob_base.output,
                        "oob:tcp: component_available called");

     PMIX_CONSTRUCT(&prte_oob_base.listeners, pmix_list_t);
    if (PRTE_PROC_IS_MASTER) {
        PMIX_CONSTRUCT(&prte_oob_base.listen_thread, pmix_thread_t);
        prte_oob_base.listen_thread_active = false;
        prte_oob_base.listen_thread_tv.tv_sec = 3600;
        prte_oob_base.listen_thread_tv.tv_usec = 0;
    }
    prte_oob_base.ipv4conns = NULL;
    prte_oob_base.ipv4ports = NULL;
    prte_oob_base.ipv6conns = NULL;
    prte_oob_base.ipv6ports = NULL;
    prte_oob_base.ipv4masks = NULL;
    prte_oob_base.ipv6masks = NULL;

    PMIX_CONSTRUCT(&prte_oob_base.local_ifs, pmix_list_t);
        PMIX_CONSTRUCT(&prte_oob_base.peers, pmix_list_t);

   /* if interface include was given, construct a list
     * of those interfaces which match the specifications - remember,
     * the includes could be given as named interfaces, IP addrs, or
     * subnet+mask
     */
    if (NULL != prte_if_include) {
        prte_oob_split_and_resolve(&prte_if_include,
                                   "include", &interfaces);
        including = true;
    } else if (NULL != prte_if_exclude) {
        prte_oob_split_and_resolve(&prte_if_exclude,
                                   "exclude", &interfaces);
    }

    /* A loopback address is useless to any daemon but the DVM master, and to
     * the master only when no daemon on another node will need to reach it.
     * So the master keeps loopback in two cases: the user's include list
     * selected it and nothing else, or the host has nothing else at all.
     *
     * The first case has to be decided after the include list is applied.
     * Deciding over every interface on the host threw away a loopback the
     * user had explicitly included, as the only interface wanted, whenever the
     * host also had a real one - so confining a single-node job to loopback
     * was impossible.  An exclude list is not such a request: one that
     * removes every real interface leaves nothing a remote daemon could use,
     * and falling back to loopback would only move the failure to the first
     * daemon launched. */
    PMIX_LIST_FOREACH(selected_interface, &pmix_if_list, pmix_pif_t)
    {
        if (selected_interface->if_flags & IFF_LOOPBACK) {
            continue;
        }
        rc = interface_selected(selected_interface, NULL, false);
        if (PRTE_SUCCESS != rc) {
            continue;
        }
        host_has_nonloopback = true;
        rc = interface_selected(selected_interface, interfaces, including);
        if (PRTE_ERR_BAD_PARAM == rc) {
            PMIx_Argv_free(interfaces);
            return rc;
        }
        if (PRTE_SUCCESS == rc) {
            have_nonloopback = true;
            break;
        }
    }
    keeploopback = PRTE_PROC_IS_MASTER && !have_nonloopback &&
                   (including || !host_has_nonloopback);

    /* look at all available interfaces */
    PMIX_LIST_FOREACH(selected_interface, &pmix_if_list, pmix_pif_t)
    {
        rc = interface_selected(selected_interface, interfaces, including);
        if (PRTE_ERR_BAD_PARAM == rc) {
            PMIx_Argv_free(interfaces);
            return rc;
        }
        if (PRTE_SUCCESS != rc) {
            continue;
        }
        if ((selected_interface->if_flags & IFF_LOOPBACK) &&
            !keeploopback) {
            pmix_output_verbose(20, prte_oob_base.output,
                                "%s oob:tcp:init rejecting loopback interface %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), selected_interface->if_name);
            continue;
        }

        i = selected_interface->if_index;
        kindex = selected_interface->if_kernel_index;
        memcpy((struct sockaddr *) &my_ss, &selected_interface->if_addr,
               MIN(sizeof(struct sockaddr_storage), sizeof(selected_interface->if_addr)));

        /* Refs ticket #3019
         * it would probably be worthwhile to print out a warning if PRRTE detects multiple
         * IP interfaces that are "up" on the same subnet (because that's a Bad Idea). Note
         * that we should only check for this after applying the relevant include/exclude
         * list MCA params. If we detect redundant ports, we can also automatically ignore
         * them so that applications won't hang.
         */

        /* add this address to our connections - each family keeps its own
         * masks, because each family's URI carries its own mask list, indexed
         * like its own address list */
        snprintf(string, 50, "%d", selected_interface->if_mask);
        if (AF_INET == my_ss.ss_family) {
            pmix_output_verbose(10, prte_oob_base.output,
                                "%s oob:tcp:init adding %s to our list of V4 connections",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                pmix_net_get_hostname((struct sockaddr *) &my_ss));
            PMIx_Argv_append_nosize(&prte_oob_base.ipv4conns,
                                    pmix_net_get_hostname((struct sockaddr *) &my_ss));
            PMIx_Argv_append_nosize(&prte_oob_base.ipv4masks, string);
        } else {
#if PRTE_ENABLE_IPV6
            pmix_output_verbose(10, prte_oob_base.output,
                                "%s oob:tcp:init adding %s to our list of V6 connections",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                pmix_net_get_hostname((struct sockaddr *) &my_ss));
            PMIx_Argv_append_nosize(&prte_oob_base.ipv6conns,
                                    pmix_net_get_hostname((struct sockaddr *) &my_ss));
            PMIx_Argv_append_nosize(&prte_oob_base.ipv6masks, string);
#endif // PRTE_ENABLE_IPV6
        }
        copied_interface = PMIX_NEW(pmix_pif_t);
        if (NULL == copied_interface) {
            PMIx_Argv_free(interfaces);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        pmix_string_copy(copied_interface->if_name, selected_interface->if_name, PMIX_IF_NAMESIZE);
        copied_interface->if_index = i;
        copied_interface->if_kernel_index = kindex;
        copied_interface->af_family = my_ss.ss_family;
        copied_interface->if_flags = selected_interface->if_flags;
        copied_interface->if_speed = selected_interface->if_speed;
        memcpy(&copied_interface->if_addr, &selected_interface->if_addr,
               sizeof(struct sockaddr_storage));
        copied_interface->if_mask = selected_interface->if_mask;
        /* If bandwidth is not found, set to arbitrary non zero value */
        copied_interface->if_bandwidth = selected_interface->if_bandwidth > 0
                                             ? selected_interface->if_bandwidth
                                             : 1;
        memcpy(&copied_interface->if_mac, &selected_interface->if_mac,
               sizeof(copied_interface->if_mac));
        copied_interface->ifmtu = selected_interface->ifmtu;
        pmix_list_append(&prte_oob_base.local_ifs, &(copied_interface->super));
    }
    if (NULL != interfaces) {
        PMIx_Argv_free(interfaces);
    }

    if (0 == PMIx_Argv_count(prte_oob_base.ipv4conns)
#if PRTE_ENABLE_IPV6
        && 0 == PMIx_Argv_count(prte_oob_base.ipv6conns)
#endif
    ) {
        /* say so: this is reachable straight from user input (an if_include or
         * if_exclude that leaves nothing), and the caller can only turn the
         * bare error code into an abort */
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "no-interfaces", true,
                       prte_process_info.nodename);
        return PRTE_ERR_NOT_AVAILABLE;
    }

    // start the listeners - which says for itself why none could be opened
    if (PRTE_SUCCESS != (rc = prte_oob_tcp_start_listening())) {
        PRTE_ERROR_LOG(rc);
    }
    return rc;
}

void prte_oob_close(void)
{
    int i = 0, rc;

    if (PRTE_PROC_IS_MASTER && prte_oob_base.listen_thread_active) {
        prte_oob_base.listen_thread_active = false;
        /* tell the thread to exit */
        rc = write(prte_oob_base.stop_thread[1], &i, sizeof(int));
        if (0 < rc) {
            pmix_thread_join(&prte_oob_base.listen_thread, NULL);
        }

        close(prte_oob_base.stop_thread[0]);
        close(prte_oob_base.stop_thread[1]);

    }

    /* Peer sockets are serviced on the process-wide worker pool, which we do
     * not own and therefore do not harvest here.  Nothing is running on it by
     * now either: prte_finalize stops every progress thread before it calls
     * prte_ess.finalize(), which is the only path that reaches this
     * function - so no worker is inside a send handler reading a peer we are
     * about to destruct. */
    PMIX_LIST_DESTRUCT(&prte_oob_base.local_ifs);
    PMIX_LIST_DESTRUCT(&prte_oob_base.peers);
    /* the listener objects and the parsed port ranges are ours too - this tree
     * is kept valgrind-clean, so tear down everything prte_oob_open and
     * prte_oob_register built */
    PMIX_LIST_DESTRUCT(&prte_oob_base.listeners);
    /* the per-address handshake counts; an accept still in flight (there
     * should be none by now) finds no entry and decrements nothing */
    {
        prte_oob_tcp_pending_host_t *ph, *next;
        PMIX_LIST_FOREACH_SAFE(ph, next, &prte_oob_base.pending_hosts,
                               prte_oob_tcp_pending_host_t) {
            pmix_list_remove_item(&prte_oob_base.pending_hosts, &ph->super);
            PMIX_RELEASE(ph);
        }
    }
    prte_oob_base.num_pending = 0;

    if (NULL != prte_oob_base.tcp_static_ports) {
        PMIx_Argv_free(prte_oob_base.tcp_static_ports);
        prte_oob_base.tcp_static_ports = NULL;
    }
    if (NULL != prte_oob_base.tcp_dyn_ports) {
        PMIx_Argv_free(prte_oob_base.tcp_dyn_ports);
        prte_oob_base.tcp_dyn_ports = NULL;
    }
#if PRTE_ENABLE_IPV6
    if (NULL != prte_oob_base.tcp6_static_ports) {
        PMIx_Argv_free(prte_oob_base.tcp6_static_ports);
        prte_oob_base.tcp6_static_ports = NULL;
    }
    if (NULL != prte_oob_base.tcp6_dyn_ports) {
        PMIx_Argv_free(prte_oob_base.tcp6_dyn_ports);
        prte_oob_base.tcp6_dyn_ports = NULL;
    }
#endif

    /* each cleared as it is freed: get_addr() reads them, and a second
     * close would free them again */
    if (NULL != prte_oob_base.ipv4conns) {
        PMIx_Argv_free(prte_oob_base.ipv4conns);
        prte_oob_base.ipv4conns = NULL;
    }
    if (NULL != prte_oob_base.ipv4ports) {
        PMIx_Argv_free(prte_oob_base.ipv4ports);
        prte_oob_base.ipv4ports = NULL;
    }

#if PRTE_ENABLE_IPV6
    if (NULL != prte_oob_base.ipv6conns) {
        PMIx_Argv_free(prte_oob_base.ipv6conns);
        prte_oob_base.ipv6conns = NULL;
    }
    if (NULL != prte_oob_base.ipv6ports) {
        PMIx_Argv_free(prte_oob_base.ipv6ports);
        prte_oob_base.ipv6ports = NULL;
    }
#endif
    if (NULL != prte_oob_base.ipv4masks) {
        PMIx_Argv_free(prte_oob_base.ipv4masks);
        prte_oob_base.ipv4masks = NULL;
    }
    if (NULL != prte_oob_base.ipv6masks) {
        PMIx_Argv_free(prte_oob_base.ipv6masks);
        prte_oob_base.ipv6masks = NULL;
    }

    if (0 <= prte_oob_base.output) {
        pmix_output_close(prte_oob_base.output);
    }
}

static char *static_port_string;
#if PRTE_ENABLE_IPV6
static char *static_port_string6;
#endif // PRTE_ENABLE_IPV6

static char *dyn_port_string;
#if PRTE_ENABLE_IPV6
static char *dyn_port_string6;
#endif

/* prte_max_msg_size in bytes: 0 when it is not set, SIZE_MAX when it is too
 * large to state in bytes */
static size_t set_limit(void)
{
    size_t mib = prte_oob_base.max_msg_size;

    if (SIZE_MAX / ((size_t) 1024 * 1024) < mib) {
        return SIZE_MAX;
    }
    return mib * 1024 * 1024;
}

size_t prte_oob_tcp_msg_limit(void)
{
    size_t lim = set_limit();

    if (SIZE_MAX == lim) {
        /* a limit too large to state in bytes is no limit */
        lim = 0;
    } else if (0 == lim) {
        /* unset, the limit is PMIx's unpack ceiling, if that is set */
        lim = prte_oob_base.unpack_ceiling;
    }
    /* and never more than the ceiling: nothing else bounds a message
     * reassembled from fragments, or a broadcast's decompressed payload,
     * by default */
    if (0 < prte_oob_base.msg_ceiling && (0 == lim || lim > prte_oob_base.msg_ceiling)) {
        lim = prte_oob_base.msg_ceiling;
    }
    return lim;
}

int prte_oob_tcp_coordinate_limits(void)
{
    size_t *ceiling = NULL, lim;
    int idx;

    /* still applied, whether or not there is a ceiling to agree with */
    if (0 < prte_oob_base.max_msg_size) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "max-msg-size-deprecated",
                       true, prte_process_info.nodename,
                       (unsigned long) prte_oob_base.max_msg_size,
                       (unsigned long) prte_oob_base.max_msg_size,
                       (unsigned long) prte_oob_base.max_msg_size);
    }
    prte_oob_base.unpack_ceiling = 0;
    idx = pmix_mca_base_var_find("pmix", "bfrops", "base", "max_unpack_size");
    if (0 > idx || PMIX_SUCCESS != pmix_mca_base_var_get_value(idx, &ceiling, NULL, NULL) ||
        NULL == ceiling || 0 == *ceiling) {
        /* no ceiling: nothing to agree with */
        return PRTE_SUCCESS;
    }
    lim = set_limit();
    if (0 < lim && lim > *ceiling) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "limits-conflict", true,
                       prte_process_info.nodename, (unsigned long) prte_oob_base.max_msg_size,
                       (unsigned long) *ceiling);
        return PRTE_ERR_SILENT;
    }
    prte_oob_base.unpack_ceiling = *ceiling;
    return PRTE_SUCCESS;
}

int prte_oob_register(void)
{
    prte_oob_base.peer_limit = -1;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "peer_limit",
                                        "Maximum number of peer connections to simultaneously maintain (-1 = infinite)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.peer_limit);

    prte_oob_base.max_retries = 2;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "peer_retries",
                                        "Number of times to try shutting down a connection before giving up",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.max_retries);

    prte_oob_base.tcp_sndbuf = 0;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "sndbuf",
                                        "TCP socket send buffering size (in bytes, 0 => leave system default)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.tcp_sndbuf);

    prte_oob_base.tcp_rcvbuf = 0;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "rcvbuf",
                                        "TCP socket receive buffering size (in bytes, 0 => leave system default)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.tcp_rcvbuf);


    static_port_string = NULL;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "static_ipv4_ports",
                                        "Static ports for daemons and procs (IPv4)",
                                        PMIX_MCA_BASE_VAR_TYPE_STRING,
                                        &static_port_string);

    /* if ports were provided, parse the provided range */
    if (NULL != static_port_string) {
        pmix_util_parse_range_options(static_port_string, &prte_oob_base.tcp_static_ports);
        if (0 == strcmp(prte_oob_base.tcp_static_ports[0], "-1")) {
            PMIx_Argv_free(prte_oob_base.tcp_static_ports);
            prte_oob_base.tcp_static_ports = NULL;
        }
    } else {
        prte_oob_base.tcp_static_ports = NULL;
    }

#if PRTE_ENABLE_IPV6
    static_port_string6 = NULL;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "static_ipv6_ports",
                                        "Static ports for daemons and procs (IPv6)",
                                        PMIX_MCA_BASE_VAR_TYPE_STRING,
                                        &static_port_string6);

    /* if ports were provided, parse the provided range */
    if (NULL != static_port_string6) {
        pmix_util_parse_range_options(static_port_string6,
                                      &prte_oob_base.tcp6_static_ports);
        if (0 == strcmp(prte_oob_base.tcp6_static_ports[0], "-1")) {
            PMIx_Argv_free(prte_oob_base.tcp6_static_ports);
            prte_oob_base.tcp6_static_ports = NULL;
        }
    } else {
        prte_oob_base.tcp6_static_ports = NULL;
    }
#endif // PRTE_ENABLE_IPV6

    if (NULL != prte_oob_base.tcp_static_ports
        || NULL != prte_oob_base.tcp6_static_ports) {
        prte_static_ports = true;
    }

    dyn_port_string = NULL;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "dynamic_ipv4_ports",
                                        "Range of ports to be dynamically used by daemons and procs (IPv4)",
                                        PMIX_MCA_BASE_VAR_TYPE_STRING,
                                        &dyn_port_string);
    /* if ports were provided, parse the provided range */
    if (NULL != dyn_port_string) {
        /* can't have both static and dynamic ports! */
        if (prte_static_ports) {
            char *err = PMIx_Argv_join(prte_oob_base.tcp_static_ports, ',');
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "static-and-dynamic", true, err, dyn_port_string);
            free(err);
            return PRTE_ERROR;
        }
        pmix_util_parse_range_options(dyn_port_string, &prte_oob_base.tcp_dyn_ports);
        if (0 == strcmp(prte_oob_base.tcp_dyn_ports[0], "-1")) {
            PMIx_Argv_free(prte_oob_base.tcp_dyn_ports);
            prte_oob_base.tcp_dyn_ports = NULL;
        }
    } else {
        prte_oob_base.tcp_dyn_ports = NULL;
    }

#if PRTE_ENABLE_IPV6
    dyn_port_string6 = NULL;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "dynamic_ipv6_ports",
                                        "Range of ports to be dynamically used by daemons and procs (IPv6)",
                                        PMIX_MCA_BASE_VAR_TYPE_STRING,
                                        &dyn_port_string6);
    /* if ports were provided, parse the provided range */
    if (NULL != dyn_port_string6) {
        /* can't have both static and dynamic ports! */
        if (prte_static_ports) {
            char *err4 = NULL, *err6 = NULL;
            if (NULL != prte_oob_base.tcp_static_ports) {
                err4 = PMIx_Argv_join(prte_oob_base.tcp_static_ports, ',');
            }
            if (NULL != prte_oob_base.tcp6_static_ports) {
                err6 = PMIx_Argv_join(prte_oob_base.tcp6_static_ports, ',');
            }
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "static-and-dynamic-ipv6", true,
                           (NULL == err4) ? "N/A" : err4, (NULL == err6) ? "N/A" : err6,
                           dyn_port_string6);
            if (NULL != err4) {
                free(err4);
            }
            if (NULL != err6) {
                free(err6);
            }
            return PRTE_ERROR;
        }
        pmix_util_parse_range_options(dyn_port_string6, &prte_oob_base.tcp6_dyn_ports);
        if (0 == strcmp(prte_oob_base.tcp6_dyn_ports[0], "-1")) {
            PMIx_Argv_free(prte_oob_base.tcp6_dyn_ports);
            prte_oob_base.tcp6_dyn_ports = NULL;
        }
    } else {
        prte_oob_base.tcp6_dyn_ports = NULL;
    }
#endif // PRTE_ENABLE_IPV6

    prte_oob_base.disable_ipv4_family = false;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "disable_ipv4_family",
                                        "Disable the IPv4 interfaces",
                                        PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                        &prte_oob_base.disable_ipv4_family);

#if PRTE_ENABLE_IPV6
    prte_oob_base.disable_ipv6_family = false;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "disable_ipv6_family",
                                        "Disable the IPv6 interfaces",
                                        PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                        &prte_oob_base.disable_ipv6_family);
#endif // PRTE_ENABLE_IPV6

    // Wait for this amount of time before sending the first keepalive probe
    prte_oob_base.keepalive_time = 300;
    (void)pmix_mca_base_var_register("prte", "prte", NULL, "keepalive_time",
                                        "Idle time in seconds before starting to send keepalives (keepalive_time <= 0 disables "
                                        "keepalive functionality)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.keepalive_time);

    // Resend keepalive probe every INT seconds
    prte_oob_base.keepalive_intvl = 20;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "keepalive_intvl",
                                        "Time between successive keepalive pings when peer has not responded, in seconds (ignored "
                                        "if keepalive_time <= 0)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.keepalive_intvl);

    // After sending PR probes every INT seconds consider the connection dead
    prte_oob_base.keepalive_probes = 9;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "keepalive_probes",
                                        "Number of keepalives that can be missed before "
                                        "declaring error (ignored if keepalive_time <= 0)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.keepalive_probes);

    prte_oob_base.retry_delay = 0;
    (void) pmix_mca_base_var_register("prte","prte", NULL,  "retry_delay",
                                        "Time (in sec) to wait before trying to connect to peer again",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.retry_delay);

    prte_oob_base.max_recon_attempts = 10;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "max_recon_attempts",
                                        "Max number of times to attempt connection before giving up (-1 -> never give up)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.max_recon_attempts);

    prte_oob_base.retry_max_delay = 0;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "retry_max_delay",
                                        "Maximum delay (in sec) between connection retries. When larger than retry_delay, the delay backs off exponentially up to this cap; 0 keeps the delay fixed at retry_delay",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.retry_max_delay);

    prte_oob_base.connect_max_time = 0;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "connect_max_time",
                                        "Maximum time (in sec) to keep retrying a connection to a non-lifeline peer before giving up so the routing tree can heal to an ancestor; 0 means retry forever",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.connect_max_time);

    /* Fault injection, and deliberately NOT restricted to a debug build - the
     * behavior it exists to reach is in the build that ships, and a hook that
     * only exists elsewhere cannot demonstrate it.  It costs one comparison
     * on a path that runs when a connection is already being torn down.
     *
     * Losing a daemon has two shapes, and only one of them is easy to arrange.
     * Normally this process sees the socket close, reports the loss, the node
     * is marked down, and every later message for it is refused before it
     * reaches the oob at all.  The other shape is a daemon that has gone away
     * while this process still believes in it: the next message then has to
     * open a fresh connection, and it is that attempt failing which tells the
     * user their daemon is unreachable.  Reaching it by timing alone is a race
     * nobody wins reliably, so this names a vpid whose departure is to be
     * ignored, and the race disappears. */
    prte_oob_base.silent_loss_vpid = -1;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "oob_silent_loss_vpid",
                                        "Fault injection: pretend not to notice the departure of "
                                        "this daemon vpid, so the next message for it must open a "
                                        "fresh connection [default: -1 => notice every departure]",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.silent_loss_vpid);

    /* A connection is given this long to complete its handshake: an
     * inbound one to prove it belongs to the DVM, and one we opened for the
     * far end to answer.  A daemon's own handshake takes a few round trips;
     * the bound is generous because the handshake is serviced by the
     * progress thread, which may be busy with a launch when a connection
     * arrives. */
    prte_oob_base.handshake_timeout = 30;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "oob_handshake_timeout",
                                        "Seconds a daemon connection has to complete its connect "
                                        "handshake: an inbound one is then dropped, and one this "
                                        "daemon opened is given up on and the peer's next address "
                                        "tried (default: 30)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.handshake_timeout);

    prte_oob_base.max_pending = 0;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "oob_max_pending",
                                        "Maximum number of inbound daemon connections that may be "
                                        "part way through their connect handshake at once "
                                        "(default: 0 => half the process's file-descriptor limit)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.max_pending);

    prte_oob_base.max_pending_per_host = 64;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "oob_max_pending_per_host",
                                        "Maximum number of inbound daemon connections from any one "
                                        "address that may be part way through their connect "
                                        "handshake at once (default: 64; 0 => no per-address limit)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.max_pending_per_host);

    /* One host may own a whole IPv6 prefix - a /64 is what an interface is
     * normally given - so counting IPv6 sources by full address would let
     * one host take every place prte_oob_max_pending allows. */
    prte_oob_base.pending_ipv6_prefix = 64;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "oob_pending_ipv6_prefix",
                                        "Number of leading bits of an IPv6 source address that "
                                        "are counted as one host by prte_oob_max_pending_per_host "
                                        "(1-128, default: 64)",
                                        PMIX_MCA_BASE_VAR_TYPE_INT,
                                        &prte_oob_base.pending_ipv6_prefix);

    prte_oob_base.max_msg_size = 0;
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "max_msg_size",
                                        "Deprecated: PMIx's bfrops_base_max_unpack_size is the "
                                        "one size limit, and PRRTE holds its messages to it "
                                        "(give it as, e.g., 100M for a setting of 100 here). "
                                        "Largest message, in MBytes, a daemon sends to or takes "
                                        "from another (default: 0, no limit of its own). A larger "
                                        "message is refused - by its sender, or by the receiver, "
                                        "which closes the connection it came on",
                                        PMIX_MCA_BASE_VAR_TYPE_SIZE_T,
                                        &prte_oob_base.max_msg_size);

    /* 4 GiB, or as near as a size_t comes */
    prte_oob_base.msg_ceiling = ((uint64_t) 4 << 30 > (uint64_t) SIZE_MAX)
                                    ? SIZE_MAX : (size_t) ((uint64_t) 4 << 30);
    (void) pmix_mca_base_var_register("prte", "prte", NULL, "msg_size_ceiling",
                                        "Largest message, in bytes, a daemon sends to or takes "
                                        "from another, whatever PMIx's "
                                        "bfrops_base_max_unpack_size allows - including one "
                                        "reassembled from fragments, and a broadcast's payload "
                                        "once decompressed. Give it with an M or G suffix, such "
                                        "as 512M or 32G (default: 4G; 0 for no ceiling)",
                                        PMIX_MCA_BASE_VAR_TYPE_SIZE_T,
                                        &prte_oob_base.msg_ceiling);

    return PRTE_SUCCESS;
}

void prte_oob_simulate_node_failure(void)
{
    /* We're about to raise SIGKILL, so no cleanup necessary. Just ungracefully
     * close the sockets */
    prte_oob_tcp_peer_t *peer;
    PMIX_LIST_FOREACH(peer, &prte_oob_base.peers, prte_oob_tcp_peer_t){
        if(peer->state == MCA_OOB_TCP_FAILED) continue;
        if(peer->state == MCA_OOB_TCP_CLOSED) continue;
        if(peer->state == MCA_OOB_TCP_UNCONNECTED) continue;

        /* Close TCP connection with an rst instead of a fin, i.e. don't send
         * an EOF, finish sending queued data, continue ACKS/resends, etc.
         * Slightly better simulation of a node failure than just killing the
         * daemon - it will be interpreted by the remote as a communication
         * failure, not just a closed socket.
         */
        struct linger opt = {
            /* sychronously close the socket */
            .l_onoff = 1,
            /* but with RST timeout immediately */
            .l_linger = 0
        };
        setsockopt(peer->sd, SOL_SOCKET, SO_LINGER, &opt, sizeof(opt));
        close(peer->sd);
        peer->state = MCA_OOB_TCP_FAILED;
    }
}

/*
 * Local utility functions
 */
static void recv_handler(int sd, short flags, void *user);

#if PRTE_ENABLE_IPV6
/* Do two IPv6 addresses share their first `bits` bits? */
static bool same_prefix6(const struct in6_addr *a, const struct in6_addr *b, int bits)
{
    int whole = bits / 8, rest = bits % 8;
    uint8_t mask;

    if (0 != memcmp(a->s6_addr, b->s6_addr, whole)) {
        return false;
    }
    if (0 == rest) {
        return true;
    }
    mask = (uint8_t) (0xff << (8 - rest));
    return (a->s6_addr[whole] & mask) == (b->s6_addr[whole] & mask);
}
#endif

/* Do two socket addresses name the same host?  The port is not part of the
 * question: every connection from a host comes from a different one.  Nor,
 * for IPv6, is the interface identifier: one host may hold any address in
 * its prefix (prte_oob_pending_ipv6_prefix, default a /64), so the per-host
 * count compares only that.  An IPv4 address mapped into IPv6 is still one
 * IPv4 host, and all of 127.0.0.0/8 is one host: this one. */
static bool same_host(const struct sockaddr_storage *a, const struct sockaddr_storage *b)
{
    if (a->ss_family != b->ss_family) {
        return false;
    }
    if (AF_INET == a->ss_family) {
        const struct in_addr *a4 = &((const struct sockaddr_in *) a)->sin_addr;
        const struct in_addr *b4 = &((const struct sockaddr_in *) b)->sin_addr;

        /* every address in 127.0.0.0/8 is this host, and a local process may
         * connect from any of them - counted apart, each was a host of its
         * own to prte_oob_max_pending_per_host */
        if (127 == (ntohl(a4->s_addr) >> 24) && 127 == (ntohl(b4->s_addr) >> 24)) {
            return true;
        }
        return 0 == memcmp(a4, b4, sizeof(struct in_addr));
    }
#if PRTE_ENABLE_IPV6
    if (AF_INET6 == a->ss_family) {
        const struct in6_addr *a6 = &((const struct sockaddr_in6 *) a)->sin6_addr;
        const struct in6_addr *b6 = &((const struct sockaddr_in6 *) b)->sin6_addr;
        int bits = prte_oob_base.pending_ipv6_prefix;

        if (IN6_IS_ADDR_V4MAPPED(a6) || IN6_IS_ADDR_V4MAPPED(b6) || 0 >= bits || 128 < bits) {
            bits = 128;
        }
        return same_prefix6(a6, b6, bits);
    }
#endif
    return false;
}

/* The most inbound handshakes held at once.  Each holds a descriptor, and
 * running out of descriptors breaks everything else the daemon does, so the
 * default leaves half the process's allowance for everything else. */
static int max_pending(void)
{
    struct rlimit rl;

    if (0 < prte_oob_base.max_pending) {
        return prte_oob_base.max_pending;
    }
    if (0 == getrlimit(RLIMIT_NOFILE, &rl) && RLIM_INFINITY != rl.rlim_cur
        && 0 < rl.rlim_cur) {
        if ((rlim_t) INT_MAX < rl.rlim_cur / 2) {
            return INT_MAX;
        }
        return (rl.rlim_cur < 128) ? 64 : (int) (rl.rlim_cur / 2);
    }
    return 4096;
}

/* Running out of room is reported once per episode, not once per
 * connection: a backlog is exactly when there would be a great many of them.
 * Either thread may be the one to refuse, so the flag is atomic; it is
 * re-armed when the last held connection is given back. */
static prte_atomic_bool_t pending_warned = false;

static void report_pending_full(const struct sockaddr *addr, int per_host)
{
    if (atomic_exchange(&pending_warned, true)) {
        return;
    }
    pmix_output(0, "%s refusing connections: too many are part way through their "
                "handshake (%d in all, at most %d allowed; at most %d from one "
                "host, latest from %s). The next refusal is reported only once "
                "this has cleared.",
                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), (int) prte_oob_base.num_pending,
                max_pending(), per_host, pmix_net_get_hostname(addr));
}

/* Take a place for an inbound connection against the overall limit, or say
 * there is none.  The listener thread calls this the moment accept() returns,
 * before it queues the descriptor for the main thread: counting only once the
 * main thread took the connection up let any number of descriptors pile up
 * in that queue while it was busy - with a launch, say - which is how a burst
 * of connections reached EMFILE regardless of the limit. */
bool prte_oob_tcp_pending_reserve(const struct sockaddr *addr)
{
    if (atomic_fetch_add(&prte_oob_base.num_pending, 1) >= max_pending()) {
        atomic_fetch_sub(&prte_oob_base.num_pending, 1);
        report_pending_full(addr, prte_oob_base.max_pending_per_host);
        return false;
    }
    return true;
}

/* Give back a place taken by prte_oob_tcp_pending_reserve() */
static void pending_unreserve(void)
{
    int was = atomic_fetch_sub(&prte_oob_base.num_pending, 1);

    if (1 >= was) {
        if (0 >= was) {
            /* prte_oob_close() zeroed the count under a connection still
             * in flight - there should be none by then */
            atomic_store(&prte_oob_base.num_pending, 0);
        }
        atomic_store(&pending_warned, false);
    }
}

/* Count an inbound connection against the limits on handshakes in progress,
 * or say it may not be taken on.  `reserved` says the listener thread already
 * holds its place in the overall count; either way it is the op that gives it
 * back, through prte_oob_tcp_pending_release(), once admitted, and this that
 * gives it back if not. */
static bool pending_admit(prte_oob_tcp_conn_op_t *op, const struct sockaddr *addr, bool reserved)
{
    prte_oob_tcp_pending_host_t *ph, *found = NULL;
    size_t alen;

    if (!reserved && !prte_oob_tcp_pending_reserve(addr)) {
        return false;
    }

    alen = (AF_INET6 == addr->sa_family) ? sizeof(struct sockaddr_in6)
                                         : sizeof(struct sockaddr_in);
    memcpy(&op->from, addr, alen);

    PMIX_LIST_FOREACH(ph, &prte_oob_base.pending_hosts, prte_oob_tcp_pending_host_t) {
        if (same_host(&ph->addr, &op->from)) {
            found = ph;
            break;
        }
    }
    if (0 < prte_oob_base.max_pending_per_host && NULL != found
        && found->count >= prte_oob_base.max_pending_per_host) {
        report_pending_full(addr, prte_oob_base.max_pending_per_host);
        pending_unreserve();
        return false;
    }
    if (NULL == found) {
        found = PMIX_NEW(prte_oob_tcp_pending_host_t);
        memcpy(&found->addr, &op->from, sizeof(found->addr));
        pmix_list_append(&prte_oob_base.pending_hosts, &found->super);
    }
    ++found->count;
    op->pending = true;
    return true;
}

void prte_oob_tcp_pending_release(prte_oob_tcp_conn_op_t *op)
{
    prte_oob_tcp_pending_host_t *ph;

    if (!op->pending) {
        return;
    }
    op->pending = false;
    PMIX_LIST_FOREACH(ph, &prte_oob_base.pending_hosts, prte_oob_tcp_pending_host_t) {
        if (same_host(&ph->addr, &op->from)) {
            if (0 >= --ph->count) {
                pmix_list_remove_item(&prte_oob_base.pending_hosts, &ph->super);
                PMIX_RELEASE(ph);
            }
            break;
        }
    }
    pending_unreserve();
}

/* An inbound connection has had its time to complete the handshake and has
 * not.  The handshake is read on the progress thread, as is this, so the
 * read event is not running - take it off the base, then drop the
 * connection. */
static void handshake_expired(int fd, short flags, void *cbdata)
{
    prte_oob_tcp_conn_op_t *op = (prte_oob_tcp_conn_op_t *) cbdata;
    PRTE_HIDE_UNUSED_PARAMS(fd, flags);

    PMIX_ACQUIRE_OBJECT(op);
    op->deadline_active = false;
    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s dropping a connection from %s: its handshake did not complete "
                        "within %d seconds",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        pmix_net_get_hostname((struct sockaddr *) &op->from),
                        prte_oob_base.handshake_timeout);
    prte_event_del(&op->ev);
    CLOSE_THE_SOCKET(op->sd);
    PMIX_RELEASE(op);
}

/* Called by prte_oob_tcp_accept() and connection_handler() on
 * a socket that has been accepted.  This call finishes processing the
 * socket, including setting socket options and registering for the
 * OOB-level connection handshake.  Used in both the threaded and
 * event listen modes.
 */
void prte_oob_accept_connection(const int accepted_fd, const struct sockaddr *addr)
{
    prte_oob_accept_reserved(accepted_fd, addr, false);
}

/* ...for a connection whose place the listener thread may already hold */
void prte_oob_accept_reserved(const int accepted_fd, const struct sockaddr *addr, bool reserved)
{
    prte_oob_tcp_conn_op_t *op;
    struct timeval tv;
    int flags;

    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s accept_connection: %s:%d\n", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        pmix_net_get_hostname(addr), pmix_net_get_port(addr));

    /* Until it has proved it belongs to this DVM, a connection is a
     * descriptor held for something that may never complete.  So there
     * is a bound on how many are held at once - overall, and from any one
     * address - and a deadline for each to finish its handshake.  Without
     * them idle connections alone used up every descriptor, and the listener
     * that met EMFILE shut itself down for good. */
    op = PMIX_NEW(prte_oob_tcp_conn_op_t);
    if (!pending_admit(op, addr, reserved)) {
        PMIX_RELEASE(op);
        shutdown(accepted_fd, 2);
        close(accepted_fd);
        return;
    }

    /* setup socket options */
    prte_oob_tcp_set_socket_options(accepted_fd);

    /* The handshake is read as its bytes arrive, which only works on a
     * socket that says so when it has none - and an accepted socket need not
     * inherit the listener's non-blocking flag (on Linux it never does).  A
     * blocking one would park the progress thread in recv() until the far end
     * sent the rest, which anything able to reach the port could simply never
     * do.  So a socket that cannot be made non-blocking is not used at all.
     * Nor is one that would leak into the programs this daemon starts. */
    flags = fcntl(accepted_fd, F_GETFL, 0);
    if (0 > flags || 0 > fcntl(accepted_fd, F_SETFL, flags | O_NONBLOCK)
        || PMIX_SUCCESS != pmix_fd_set_cloexec(accepted_fd)) {
        pmix_output(0, "%s accept_connection: unable to set up socket %d: %s (%d)",
                    PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), accepted_fd,
                    strerror(prte_socket_errno), prte_socket_errno);
        PMIX_RELEASE(op);
        shutdown(accepted_fd, 2);
        close(accepted_fd);
        return;
    }

    /* use a one-time event to wait for receipt of peer's
     *  process ident message to complete this connection
     */
    op->sd = accepted_fd;
    prte_event_set(prte_event_base, &op->ev, accepted_fd, PRTE_EV_READ, recv_handler, op);
    if (0 < prte_oob_base.handshake_timeout) {
        tv.tv_sec = prte_oob_base.handshake_timeout;
        tv.tv_usec = 0;
        prte_event_evtimer_set(prte_event_base, &op->deadline, handshake_expired, op);
        prte_event_evtimer_add(&op->deadline, &tv);
        op->deadline_active = true;
    }
    PMIX_POST_OBJECT(op);
    prte_event_add(&op->ev, 0);
}

/*
 * Event callback when there is data available on the registered
 * socket to recv.  This is called for the listen sockets to accept an
 * incoming connection, on new sockets trying to complete the software
 * connection process, and for probes.  Data on an established
 * connection is handled elsewhere.
 */
static void recv_handler(int sd, short flg, void *cbdata)
{
    prte_oob_tcp_conn_op_t *op = (prte_oob_tcp_conn_op_t *) cbdata;
    prte_oob_tcp_hdr_t hdr;
    prte_oob_tcp_peer_t *peer;
    int rc;
    PRTE_HIDE_UNUSED_PARAMS(flg);

    PMIX_ACQUIRE_OBJECT(op);

    pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                        "%s:tcp:recv:handler called", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));

    /* get the handshake */
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sd, &op->hshake, &hdr);
    if (PRTE_ERR_WOULD_BLOCK == rc) {
        /* the rest of it has not arrived - the op holds what has, so wait
         * for the socket to become readable again */
        PMIX_POST_OBJECT(op);
        prte_event_add(&op->ev, 0);
        return;
    }
    if (PRTE_SUCCESS != rc) {
        goto cleanup;
    }

    /* finish processing ident */
    if (MCA_OOB_TCP_IDENT == hdr.type) {
        pmix_proc_t sender;

        /* the header carries the sender as a rank plus the nspace it
         * belongs to, so put the two back together */
        PRTE_OOB_TCP_HDR_PROC(&hdr, hdr.origin, &sender);
        if (NULL == (peer = prte_oob_tcp_peer_lookup(&sender))) {
            /* should never happen - the handshake records the peer */
            CLOSE_THE_SOCKET(sd);
            goto cleanup;
        }
        /* the socket was made non-blocking when it was accepted */
        /* is the peer instance willing to accept this connection.  A peer
         * that is already connected is not, and its socket must not be
         * overwritten on the way to finding that out - that would strand the
         * working connection behind a descriptor we are about to close */
        if (MCA_OOB_TCP_CONNECTED == peer->state) {
            pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                "%s-%s prte_oob_tcp_recv_connect: "
                                "rejected connection from %s - already connected",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                PRTE_NAME_PRINT(&(peer->name)), PRTE_NAME_PRINT(&sender));
            CLOSE_THE_SOCKET(sd);
            goto cleanup;
        }
        peer->sd = sd;
        if (!prte_oob_tcp_peer_accept(peer)) {
            /* peer_accept has closed the peer, and this socket with it:
             * closing sd again would close whatever descriptor another
             * thread has been handed that number since */
            pmix_output_verbose(OOB_TCP_DEBUG_CONNECT, prte_oob_base.output,
                                "%s-%s prte_oob_tcp_recv_connect: "
                                "unable to accept connection from %s",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                PRTE_NAME_PRINT(&(peer->name)), PRTE_NAME_PRINT(&sender));
        }
    }

cleanup:
    PMIX_RELEASE(op);
}

/*
 * Go through a list of argv; if there are any subnet specifications
 * (a.b.c.d/e), resolve them to an interface name (Currently only
 * supporting IPv4).  If unresolvable, warn and remove.
 */
void prte_oob_split_and_resolve(char **orig_str, char *name,
                                char ***interfaces)
{
    pmix_pif_t *selected_interface;
    int i, n, ret, match_count;
    bool found;
    char **argv, *str, *tmp;
    char if_name[IF_NAMESIZE];
    struct sockaddr_storage argv_inaddr, if_inaddr;
    uint32_t argv_prefix;

    /* Sanity check */
    if (NULL == orig_str || NULL == *orig_str) {
        return;
    }

    /* If there is no list to collect into, then there is nothing to
     * resolve against and nothing for the caller to consult afterwards -
     * just discard the specification */
    if (NULL == interfaces) {
        free(*orig_str);
        *orig_str = NULL;
        return;
    }

    argv = PMIx_Argv_split(*orig_str, ',');
    if (NULL == argv) {
        return;
    }
    for (i = 0; NULL != argv[i]; ++i) {
        if (isalpha(argv[i][0])) {
            /* This is an interface name. If not already in the interfaces array, add it */
            found = false;
            if (NULL != *interfaces) {
                for (n = 0; NULL != (*interfaces)[n]; n++) {
                    if (0 == strcmp(argv[i], (*interfaces)[n])) {
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                pmix_output_verbose(20,
                                    prte_oob_base.output,
                                    "oob:tcp: Using interface: %s ", argv[i]);
                PMIx_Argv_append_nosize(interfaces, argv[i]);
            }
            continue;
        }

        /* Found a subnet notation.  Convert it to an IP
           address/netmask.  Get the prefix first. */
        argv_prefix = 0;
        tmp = strdup(argv[i]);
        str = strchr(argv[i], '/');
        if (NULL == str) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "invalid if_inexclude",
                           true, name, prte_process_info.nodename,
                           tmp, "Invalid specification (missing \"/\")");
            free(tmp);
            continue;
        }
        *str = '\0';
        argv_prefix = atoi(str + 1);

        /* Now convert the IPv4 address */
        ((struct sockaddr*) &argv_inaddr)->sa_family = AF_INET;
        ret = inet_pton(AF_INET, argv[i],
                        &((struct sockaddr_in*) &argv_inaddr)->sin_addr);

        if (1 != ret) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "invalid if_inexclude",
                           true, name, prte_process_info.nodename, tmp,
                           "Invalid specification (inet_pton() failed)");
            free(tmp);
            continue;
        }
        pmix_output_verbose(20, prte_oob_base.output,
                            "%s oob:tcp: Searching for %s address+prefix: %s / %u",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            name,
                            pmix_net_get_hostname((struct sockaddr*) &argv_inaddr),
                            argv_prefix);

        /* Go through all interfaces and see if we can find a match.
         *
         * Compare against each entry's own address, not the one
         * pmix_ifkindextoaddr() returns for its kernel index: an interface
         * carrying both an IPv4 and an IPv6 address appears in the list
         * once per address, and both entries share a kernel index, so that
         * lookup answers with whichever entry the kernel reported first.
         * On Linux that is routinely the IPv6 one (loopback always), and
         * an IPv4 subnet then fails to match the very interface it names.
         */
        match_count = 0;
        PMIX_LIST_FOREACH(selected_interface, &pmix_if_list, pmix_pif_t) {
            memcpy(&if_inaddr, &selected_interface->if_addr,
                   MIN(sizeof(if_inaddr), sizeof(selected_interface->if_addr)));
            if (pmix_net_samenetwork((struct sockaddr_storage*) &argv_inaddr,
                                     (struct sockaddr_storage*) &if_inaddr,
                                     argv_prefix)) {
                /* We found a match. If it's not already in the interfaces array,
                   add it. If it's already in the array, treat it as a match */
                match_count = match_count + 1;
                pmix_ifkindextoname(selected_interface->if_kernel_index, if_name, sizeof(if_name));
                found = false;
                if (NULL != *interfaces) {
                    for (n = 0; NULL != (*interfaces)[n]; n++) {
                        if (0 == strcmp(if_name, (*interfaces)[n])) {
                            found = true;
                            break;
                        }
                    }
                }
                if (!found) {
                    pmix_output_verbose(20,
                                        prte_oob_base.output,
                                        "oob:tcp: Found match: %s (%s)",
                                        pmix_net_get_hostname((struct sockaddr*) &if_inaddr),
                                        if_name);
                    PMIx_Argv_append_nosize(interfaces, if_name);
                }
            }
        }
        /* If we didn't find a match, keep trying */
        if (0 == match_count) {
            prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-oob-tcp.txt", "invalid if_inexclude",
                           true, name, prte_process_info.nodename, tmp,
                           "Did not find interface matching this subnet");
            free(tmp);
            continue;
        }

        free(tmp);
    }

    // cleanup and construct output string
    PMIx_Argv_free(argv);
    free(*orig_str);
    *orig_str = PMIx_Argv_join(*interfaces, ',');
    return;
}

PMIX_CLASS_INSTANCE(prte_oob_send_t,
                    pmix_object_t,
                    NULL, NULL);
