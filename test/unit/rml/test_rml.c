/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the RML's OOB interface-selection logic.
 *
 * prte_oob_split_and_resolve() turns an if_include/if_exclude string into
 * the list of interface names the TCP transport will bind to.  It runs
 * once, very early, inside prte_oob_open() -- before any socket exists and
 * before the progress thread is up -- so it is pure, self-contained logic
 * that can be driven directly with no DVM.
 *
 * The behavior worth pinning down:
 *
 *   1. Each comma-separated entry is either an interface *name*, taken
 *      as-is, or an IPv4 *subnet* in a.b.c.d/e notation, which is matched
 *      against the local interfaces and replaced by their names.
 *
 *   2. Both branches dedupe against the list accumulated so far, and the
 *      caller's list is carried across calls.  This is where issue #2553
 *      lived: the dedup loops walked the `char ***` parameter itself
 *      instead of the list it points at, so index 0 worked by accident
 *      while index 1 and beyond read past the caller's stack variable and
 *      handed a wild pointer to strcmp().  Any specification naming two or
 *      more interfaces crashed prte at startup.  The tests below therefore
 *      always push the list past a single element before expecting a match,
 *      and check the *count* rather than just the absence of a crash -- a
 *      dedup that silently stops working would otherwise look fine on a
 *      platform where the bad read happens not to fault.
 *
 *   3. Unresolvable entries (no "/", an unparseable address, a subnet no
 *      local interface sits in) are reported and dropped rather than
 *      propagated.
 *
 *   4. orig_str is freed and rebuilt from the resulting list, since that
 *      string is what the rest of prte_oob_open() consults.
 *
 * The subnet tests derive their CIDR from a real local interface, so they
 * make no assumption about what this host's interfaces are named or
 * addressed; if the host exposes no IPv4 interface at all they are skipped.
 */

#include "prte_config.h"
#include "constants.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#    include <arpa/inet.h>
#endif
#ifdef HAVE_NET_IF_H
#    include <net/if.h>
#endif

#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_worker_pool.h"
#include "src/runtime/runtime.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_if.h"
#include "src/util/prte_dvm_key.h"
#include "src/util/prte_hmac.h"
#include "src/util/prte_poly1305.h"

#include "src/pmix/pmix-internal.h"
#include "src/event/event-internal.h"
#include "src/rml/rml.h"
#include "src/rml/oob/oob.h"
#include "src/rml/oob/oob_tcp.h"
#include "src/rml/oob/oob_tcp_common.h"
#include "src/rml/oob/oob_tcp_hdr.h"
#include "src/rml/oob/oob_tcp_listener.h"
#include "src/rml/oob/oob_tcp_connection.h"
#include "src/rml/oob/oob_tcp_peer.h"
#include "src/rml/oob/oob_tcp_sendrecv.h"
#include "src/mca/prtereachable/base/base.h"

#define CHECK(label, cond)                                    \
    do {                                                      \
        if (!(cond)) {                                        \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond); \
            failures++;                                       \
        }                                                     \
    } while (0)

/* a name no real interface will carry, used to push the accumulated list
 * past index 0 so the dedup loops have to actually iterate */
#define DUMMY_IF "prte-test-dummy0"

static int count_matches(char **argv, const char *needle)
{
    int n, count = 0;

    if (NULL == argv) {
        return 0;
    }
    for (n = 0; NULL != argv[n]; n++) {
        if (0 == strcmp(needle, argv[n])) {
            count++;
        }
    }
    return count;
}

/*
 * Interface names are collected in the order given, and orig_str is
 * rebuilt from the result.
 */
static int test_names_collected(void)
{
    int failures = 0;
    char **interfaces = NULL;
    char *str = strdup("eth0,eth1,eth2");

    prte_oob_split_and_resolve(&str, "include", &interfaces);

    CHECK("three names collected", 3 == PMIx_Argv_count(interfaces));
    if (3 == PMIx_Argv_count(interfaces)) {
        CHECK("first name", 0 == strcmp("eth0", interfaces[0]));
        CHECK("second name", 0 == strcmp("eth1", interfaces[1]));
        CHECK("third name", 0 == strcmp("eth2", interfaces[2]));
    }
    CHECK("orig_str rebuilt", NULL != str && 0 == strcmp("eth0,eth1,eth2", str));

    free(str);
    PMIx_Argv_free(interfaces);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_names_collected\n");
    }
    return failures;
}

/*
 * Repeated names collapse to one entry.  This is the #2553 regression: the
 * duplicates here sit at indices 2 and 4, so the dedup loop must correctly
 * walk a list that is already two or more entries long.  With the broken
 * loop the comparison ran against garbage, never matched, and the
 * duplicates were appended -- so a wrong count fails this test even on a
 * platform where the bad read does not happen to fault.
 */
static int test_duplicate_names_collapse(void)
{
    int failures = 0;
    char **interfaces = NULL;
    char *str = strdup("eth0,eth1,eth0,eth2,eth1");

    prte_oob_split_and_resolve(&str, "include", &interfaces);

    CHECK("duplicates dropped", 3 == PMIx_Argv_count(interfaces));
    CHECK("eth0 appears once", 1 == count_matches(interfaces, "eth0"));
    CHECK("eth1 appears once", 1 == count_matches(interfaces, "eth1"));
    CHECK("eth2 appears once", 1 == count_matches(interfaces, "eth2"));
    CHECK("orig_str deduped", NULL != str && 0 == strcmp("eth0,eth1,eth2", str));

    free(str);
    PMIx_Argv_free(interfaces);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_duplicate_names_collapse\n");
    }
    return failures;
}

/*
 * The caller's list accumulates across calls, and the second call dedupes
 * against what the first one left behind.
 */
static int test_list_accumulates(void)
{
    int failures = 0;
    char **interfaces = NULL;
    char *first = strdup("eth0,eth1");
    char *second = strdup("eth1,eth2");

    prte_oob_split_and_resolve(&first, "include", &interfaces);
    CHECK("first call collected two", 2 == PMIx_Argv_count(interfaces));

    prte_oob_split_and_resolve(&second, "include", &interfaces);
    CHECK("second call added only the new name", 3 == PMIx_Argv_count(interfaces));
    CHECK("carried-over name not duplicated", 1 == count_matches(interfaces, "eth1"));
    CHECK("new name appended", 1 == count_matches(interfaces, "eth2"));

    free(first);
    free(second);
    PMIx_Argv_free(interfaces);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_list_accumulates\n");
    }
    return failures;
}

/*
 * Degenerate inputs must not fault.  A NULL orig_str, a NULL *orig_str, and
 * a NULL interfaces list are all reachable: prte_oob_open() only calls this
 * when one of if_include/if_exclude is set, but the routine guards them all.
 */
static int test_null_inputs(void)
{
    int failures = 0;
    char **interfaces = NULL;
    char *str = NULL;

    /* no orig_str at all */
    prte_oob_split_and_resolve(NULL, "include", &interfaces);
    CHECK("NULL orig_str left list alone", NULL == interfaces);

    /* orig_str present but empty */
    prte_oob_split_and_resolve(&str, "include", &interfaces);
    CHECK("NULL *orig_str left list alone", NULL == interfaces);
    CHECK("NULL *orig_str unchanged", NULL == str);

    /* no list to collect into: orig_str is simply cleared */
    str = strdup("eth0,eth1");
    prte_oob_split_and_resolve(&str, "include", NULL);
    CHECK("no list clears orig_str", NULL == str);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_null_inputs\n");
    }
    return failures;
}

/*
 * Malformed and unmatchable subnet specifications are dropped, leaving the
 * valid entries around them intact.  Each of these emits a show_help
 * warning -- that is the intended behavior, not test noise.
 */
static int test_bad_subnets_dropped(void)
{
    int failures = 0;
    char **interfaces = NULL;
    char *str;

    /* missing the "/" that makes it a subnet */
    str = strdup("eth0,eth1,1.2.3.4");
    prte_oob_split_and_resolve(&str, "include", &interfaces);
    CHECK("no-slash entry dropped", 2 == PMIx_Argv_count(interfaces));
    free(str);
    PMIx_Argv_free(interfaces);
    interfaces = NULL;

    /* not a parseable IPv4 address */
    str = strdup("eth0,eth1,999.999.999.999/24");
    prte_oob_split_and_resolve(&str, "include", &interfaces);
    CHECK("unparseable address dropped", 2 == PMIx_Argv_count(interfaces));
    free(str);
    PMIx_Argv_free(interfaces);
    interfaces = NULL;

    /* well-formed, but TEST-NET-3 (RFC 5737) is reserved for documentation
     * and will not be configured on a real interface */
    str = strdup("eth0,eth1,203.0.113.0/24");
    prte_oob_split_and_resolve(&str, "include", &interfaces);
    CHECK("unmatched subnet dropped", 2 == PMIx_Argv_count(interfaces));
    free(str);
    PMIx_Argv_free(interfaces);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_bad_subnets_dropped\n");
    }
    return failures;
}

/*
 * Pick any local IPv4 interface and report its name plus a /32 CIDR naming
 * its exact address.  A /32 matches that interface and no other, which
 * keeps the subnet tests independent of how this host is addressed.
 */
static bool find_ipv4_interface(char *name, int namelen, char *cidr, size_t cidrlen)
{
    pmix_pif_t *ifp;
    struct sockaddr_in *sin;
    char addr[INET_ADDRSTRLEN];

    PMIX_LIST_FOREACH(ifp, &pmix_if_list, pmix_pif_t)
    {
        if (AF_INET != ((struct sockaddr *) &ifp->if_addr)->sa_family) {
            continue;
        }
        sin = (struct sockaddr_in *) &ifp->if_addr;
        if (NULL == inet_ntop(AF_INET, &sin->sin_addr, addr, sizeof(addr))) {
            continue;
        }
        if (PMIX_SUCCESS != pmix_ifkindextoname(ifp->if_kernel_index, name, namelen)) {
            continue;
        }
        snprintf(cidr, cidrlen, "%s/32", addr);
        return true;
    }
    return false;
}

/*
 * A subnet resolves to the name of the interface it covers, and that name
 * is deduped against the list built so far.  DUMMY_IF occupies index 0 so
 * the real interface sits at index 1 -- the position the broken dedup loop
 * could not read.  A regression there appends the name a second time.
 */
static int test_subnet_resolves_and_dedupes(void)
{
    int failures = 0;
    char **interfaces = NULL;
    char ifname[IF_NAMESIZE], cidr[INET_ADDRSTRLEN + 4], spec[256];
    char *str;

    if (!find_ipv4_interface(ifname, sizeof(ifname), cidr, sizeof(cidr))) {
        fprintf(stdout, "SKIPPED test_subnet_resolves_and_dedupes"
                        " (no local IPv4 interface)\n");
        return 0;
    }

    /* the subnet names an interface already in the list, at index 1 */
    snprintf(spec, sizeof(spec), "%s,%s,%s", DUMMY_IF, ifname, cidr);
    str = strdup(spec);
    prte_oob_split_and_resolve(&str, "include", &interfaces);

    CHECK("named interface kept", 1 == count_matches(interfaces, ifname));
    CHECK("placeholder kept", 1 == count_matches(interfaces, DUMMY_IF));
    CHECK("subnet added nothing new", 2 == PMIx_Argv_count(interfaces));

    free(str);
    PMIx_Argv_free(interfaces);
    interfaces = NULL;

    /* same subnet given twice, with nothing else to resolve it against:
     * the first occurrence adds the name, the second must find it */
    snprintf(spec, sizeof(spec), "%s,%s,%s", DUMMY_IF, cidr, cidr);
    str = strdup(spec);
    prte_oob_split_and_resolve(&str, "include", &interfaces);

    CHECK("subnet resolved to a name", 1 == count_matches(interfaces, ifname));
    CHECK("repeated subnet added once", 2 == PMIx_Argv_count(interfaces));
    CHECK("orig_str rebuilt from names", NULL != str && NULL == strchr(str, '/'));

    free(str);
    PMIx_Argv_free(interfaces);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_subnet_resolves_and_dedupes\n");
    }
    return failures;
}

/*
 * A shared payload outlives the sends that transmit it.
 *
 * This is the one ownership rule in the RML that differs from every other:
 * an ordinary prte_rml_send_t owns its dbuf and frees it in its destructor,
 * while a send carrying a payload owns only a *reference* and must leave the
 * buffer alone.  Getting that backwards is a use-after-free in the middle of
 * a broadcast -- the second child would transmit a buffer the first child's
 * completion had already freed -- and it would show up as corruption on the
 * wire under load rather than as anything a smoke test notices.  So pin it
 * here, where it needs no DVM: build the send by hand, release it, and
 * confirm the payload and its bytes are still there.
 */
static int test_payload_outlives_sends(void)
{
    int failures = 0;
    prte_rml_payload_t *payload;
    prte_rml_send_t *snd;
    pmix_data_buffer_t *dbuf;
    pmix_byte_object_t bo;
    static const char pattern[] = "shared-payload-canary";
    pmix_status_t prc;
    int rc;

    /* PMIx refuses to move bytes into a buffer until it is up, and a daemon
     * reaches that state through PMIx_server_init - so do the same, and only
     * around this test, since nothing else in this binary needs it */
    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "FAIL [payload test]: PMIx_server_init: %s\n",
                PMIx_Error_string(prc));
        return 1;
    }

    payload = PMIX_NEW(prte_rml_payload_t);
    CHECK("payload constructs with no buffer", NULL == payload->dbuf);
    CHECK("payload starts at one reference", 1 == payload->super.obj_reference_count);

    PMIX_DATA_BUFFER_CREATE(dbuf);
    bo.size = sizeof(pattern);
    bo.bytes = malloc(bo.size);
    memcpy(bo.bytes, pattern, bo.size);
    rc = PMIx_Data_load(dbuf, &bo);
    CHECK("payload loads", PMIX_SUCCESS == rc);
    payload->dbuf = dbuf;

    /* what a send does when it accepts the payload */
    snd = PMIX_NEW(prte_rml_send_t);
    CHECK("a send starts with no payload", NULL == snd->payload);
    PMIX_RETAIN(payload);
    snd->payload = payload;
    snd->dbuf = payload->dbuf;
    CHECK("send took a reference", 2 == payload->super.obj_reference_count);

    /* ...and what it must do when it completes */
    PMIX_RELEASE(snd);
    CHECK("send dropped its reference", 1 == payload->super.obj_reference_count);
    CHECK("payload still holds its buffer", dbuf == payload->dbuf);
    CHECK("payload bytes survived the send", sizeof(pattern) == payload->dbuf->bytes_used);
    CHECK("payload contents survived the send",
          NULL != payload->dbuf->base_ptr
              && 0 == memcmp(pattern, payload->dbuf->base_ptr, sizeof(pattern)));

    /* the last reference is the one that frees the buffer */
    PMIX_RELEASE(payload);

    /* a payload with nothing in it is refused rather than sent */
    rc = prte_rml_send_payload_cb_nb(1, NULL, PRTE_RML_TAG_XCAST, NULL, NULL);
    CHECK("NULL payload refused", PRTE_ERR_BAD_PARAM == rc);
    payload = PMIX_NEW(prte_rml_payload_t);
    rc = prte_rml_send_payload_cb_nb(1, payload, PRTE_RML_TAG_XCAST, NULL, NULL);
    CHECK("empty payload refused", PRTE_ERR_BAD_PARAM == rc);
    CHECK("a refused send takes no reference", 1 == payload->super.obj_reference_count);
    PMIX_RELEASE(payload);

    PMIx_server_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_payload_outlives_sends\n");
    }
    return failures;
}

/* Which base a peer's socket handlers run on.
 *
 * peer_cons does not decide - it asks the process-wide worker pool (see
 * src/runtime/prte_worker_pool.h), and what matters here is that it asks at
 * all, and that it copes with the answer in both shapes.  With no pool up -
 * the state a peer built before prte_init stood one up, or after finalize
 * took it down, is in - every peer must land on prte_event_base, because
 * every socket path uses peer->evbase unconditionally.  With a pool up,
 * successive peers must land on different bases, or the pool buys nothing.
 *
 * The rotation itself is tested where it lives, in test_runtime.
 */
static int test_peer_base_assignment(void)
{
    int failures = 0, i, save = prte_num_worker_threads;
    prte_oob_tcp_peer_t *peers[6];

    /* no pool: every peer takes the main base.  (prte_event_base has never
     * been created in this bare test process, so compare against it rather
     * than asserting non-NULL.) */
    prte_num_worker_threads = 0;
    CHECK("empty pool starts", PRTE_SUCCESS == prte_worker_pool_init());
    for (i = 0; i < 3; i++) {
        peers[i] = PMIX_NEW(prte_oob_tcp_peer_t);
        CHECK("peer takes the main base", prte_event_base == peers[i]->evbase);
    }
    for (i = 0; i < 3; i++) {
        PMIX_RELEASE(peers[i]);
    }
    prte_worker_pool_finalize();

    /* three workers, six peers: each peer takes a worker base, and the
     * assignment cycles with the pool's period rather than pinning them all
     * to one thread */
    prte_num_worker_threads = 3;
    CHECK("worker pool starts", PRTE_SUCCESS == prte_worker_pool_init());
    for (i = 0; i < 6; i++) {
        peers[i] = PMIX_NEW(prte_oob_tcp_peer_t);
    }
    for (i = 0; i < 6; i++) {
        CHECK("peer left the main base", prte_event_base != peers[i]->evbase);
        CHECK("peer assignment cycles with the pool",
              peers[i]->evbase == peers[i % 3]->evbase);
    }
    CHECK("consecutive peers get different bases",
          peers[0]->evbase != peers[1]->evbase
          && peers[1]->evbase != peers[2]->evbase
          && peers[0]->evbase != peers[2]->evbase);
    for (i = 0; i < 6; i++) {
        PMIX_RELEASE(peers[i]);
    }
    prte_worker_pool_finalize();
    prte_num_worker_threads = save;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_peer_base_assignment\n");
    }
    return failures;
}


/* The wire header.
 *
 * A DATA message carries no namespace at all: every OOB peer is a daemon of
 * this DVM, so the receiver rebuilds both procids with its own.  The connect
 * HANDSHAKE does carry one, because that is where the claim is checked.
 * Nothing here needs a socket - what matters is how long each of the two is
 * on the wire, that the receiver's read reconstructs exactly the names the
 * sender put in, and that the byte-order conversion is a round trip.  Those
 * are what a reader of oob_tcp_sendrecv.c has to take on trust, and getting
 * any of them wrong delivers a message under the wrong identity rather than
 * failing.
 */
static int test_wire_header(void)
{
    int failures = 0;
    prte_oob_tcp_hdr_t snd, rcv;
    pmix_proc_t origin, dest;
    char wire[sizeof(prte_oob_tcp_hdr_t)];
    size_t len;
    const char *ns = "prterun-somenode-12345@0";

    /* this process stands in for the receiving daemon */
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, ns);

    /* --- a data message ------------------------------------------------ */
    memset(&snd, 0, sizeof(snd));
    snd.epoch = 7;
    snd.origin = 3;
    snd.dst = 11;
    snd.tag = PRTE_RML_TAG_DAEMON;
    snd.seq_num = 42;
    snd.nbytes = 4096;
    snd.type = MCA_OOB_TCP_USER;
    snd.nslen = 0;      /* what the queueing macros do */

    len = PRTE_OOB_TCP_HDR_LEN(&snd);
    CHECK("a data header is exactly the fixed part",
          len == PRTE_OOB_TCP_HDR_FIXED);
    /* the point of the exercise: the struct is much larger than the message */
    CHECK("hdr on the wire is far smaller than the struct", len < sizeof(snd) / 4);

    MCA_OOB_TCP_HDR_HTON(&snd);
    memcpy(wire, &snd, len);

    memset(&rcv, 0xff, sizeof(rcv));
    memcpy(&rcv, wire, PRTE_OOB_TCP_HDR_FIXED);
    CHECK("nslen needs no byte-order conversion to be usable",
          PRTE_OOB_TCP_HDR_LEN(&rcv) == len);
    PRTE_OOB_TCP_HDR_END_NSPACE(&rcv);
    MCA_OOB_TCP_HDR_NTOH(&rcv);

    CHECK("epoch survives the round trip", 7 == rcv.epoch);
    CHECK("tag survives the round trip", PRTE_RML_TAG_DAEMON == rcv.tag);
    CHECK("seq_num survives the round trip", 42 == rcv.seq_num);
    CHECK("nbytes survives the round trip", 4096 == rcv.nbytes);
    CHECK("type survives the round trip", MCA_OOB_TCP_USER == rcv.type);

    /* both names come back in OUR namespace, which is the whole point of
     * leaving it off the wire */
    PRTE_OOB_TCP_HDR_PROC(&rcv, rcv.origin, &origin);
    PRTE_OOB_TCP_HDR_PROC(&rcv, rcv.dst, &dest);
    CHECK("origin rank rebuilt", 3 == origin.rank);
    CHECK("dst rank rebuilt", 11 == dest.rank);
    CHECK("origin nspace is the receiver's own", PMIX_CHECK_NSPACE(origin.nspace, ns));
    CHECK("dst carries the same nspace", PMIX_CHECK_NSPACE(dest.nspace, ns));

    /* --- a handshake --------------------------------------------------- */
    memset(&snd, 0, sizeof(snd));
    snd.origin = 5;
    snd.dst = 0;
    snd.type = MCA_OOB_TCP_IDENT;
    PRTE_OOB_TCP_HDR_LOAD_NSPACE(&snd, ns);

    CHECK("hdr nslen excludes the terminator", strlen(ns) == snd.nslen);
    len = PRTE_OOB_TCP_HDR_LEN(&snd);
    CHECK("a handshake header is the fixed part plus the nspace",
          len == PRTE_OOB_TCP_HDR_FIXED + strlen(ns));

    MCA_OOB_TCP_HDR_HTON(&snd);
    memcpy(wire, &snd, len);

    /* what a receiver does: the fixed part first, then nslen characters,
     * then supply the terminator the sender did not send */
    memset(&rcv, 0xff, sizeof(rcv));
    memcpy(&rcv, wire, PRTE_OOB_TCP_HDR_FIXED);
    CHECK("the handshake's nspace length arrives with the fixed part",
          PRTE_OOB_TCP_HDR_LEN(&rcv) == len);
    memcpy(rcv.nspace, wire + PRTE_OOB_TCP_HDR_FIXED, rcv.nslen);
    PRTE_OOB_TCP_HDR_END_NSPACE(&rcv);
    MCA_OOB_TCP_HDR_NTOH(&rcv);
    CHECK("the nspace arrives terminated and intact", 0 == strcmp(rcv.nspace, ns));
    CHECK("a matching handshake nspace is what the peer check compares",
          PMIX_CHECK_NSPACE(rcv.nspace, PRTE_PROC_MY_NAME->nspace));

    /* a stranger's handshake is distinguishable - this is the comparison
     * tcp_peer_recv_connect_ack makes before adopting a peer */
    PMIX_LOAD_NSPACE(rcv.nspace, "prterun-othernode-999@0");
    CHECK("another DVM's handshake nspace does not match",
          !PMIX_CHECK_NSPACE(rcv.nspace, PRTE_PROC_MY_NAME->nspace));

    /* a maximum-length nspace still fits the single-byte length field */
    memset(&snd, 0, sizeof(snd));
    {
        char big[PMIX_MAX_NSLEN + 1];
        memset(big, 'x', PMIX_MAX_NSLEN);
        big[PMIX_MAX_NSLEN] = '\0';
        PRTE_OOB_TCP_HDR_LOAD_NSPACE(&snd, big);
        CHECK("a full-length nspace is carried whole", PMIX_MAX_NSLEN == snd.nslen);
        PRTE_OOB_TCP_HDR_END_NSPACE(&snd);
        CHECK("a full-length nspace round trips", 0 == strcmp(snd.nspace, big));
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_wire_header\n");
    }
    return failures;
}

/* Giving up on a peer must not take its queued messages with it.
 *
 * A send handed to the OOB is owed a callback: PRTE_RML_SEND_COMPLETE is how
 * the originator learns the message went out or died, and RELM is waiting on
 * exactly that to decide whether to replay.  PMIX_RELEASE on the send frees
 * the buffer and tells nobody, which looks like nothing at all happening.
 *
 * Every path that gives up on a peer therefore has to drain the queue and
 * complete each message with a failure status - the peer teardown here, and
 * the arms of prte_oob_tcp_peer_try_connect that cannot get a socket at all
 * (a create or bind failure spans every interface, so there is no other
 * address to try).  Those arms are a reconnect path as well as a
 * first-connect one, so what is queued can be real work rather than a
 * handshake; they used to drop it.  They share this drain, so exercising it
 * through the one entry point that needs no sockets covers them.
 *
 * The on-deck message is checked as well as the queue: it is held in
 * peer->send_msg rather than on the list, and is the one most easily missed.
 */
static int completed_sends = 0;
static int last_send_status = PRTE_SUCCESS;

static void record_completion(int status, pmix_proc_t *peer,
                              pmix_data_buffer_t *buffer,
                              prte_rml_tag_t tag, void *cbdata)
{
    PRTE_HIDE_UNUSED_PARAMS(peer, tag, cbdata);
    if (NULL != buffer) {
        PMIX_DATA_BUFFER_RELEASE(buffer);
    }
    completed_sends++;
    last_send_status = status;
}

static prte_oob_tcp_send_t *queued_send(prte_oob_tcp_peer_t *peer)
{
    prte_oob_tcp_send_t *snd;
    prte_rml_send_t *msg;

    msg = PMIX_NEW(prte_rml_send_t);
    PMIX_XFER_PROCID(&msg->dst, &peer->name);
    PMIX_XFER_PROCID(&msg->origin, PRTE_PROC_MY_NAME);
    msg->tag = PRTE_RML_TAG_XCAST;
    msg->cbfunc = record_completion;
    PMIX_DATA_BUFFER_CREATE(msg->dbuf);

    snd = PMIX_NEW(prte_oob_tcp_send_t);
    snd->msg = msg;
    return snd;
}

static int test_queued_sends_complete_on_close(void)
{
    int failures = 0, i;
    prte_oob_tcp_peer_t *peer;

    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 1);
    peer->sd = -1;
    /* a peer no attempt to connect to is under way: closing one would move
     * on to the next address, and keep the queue to go out over that.  Nor
     * was it up, so no loss is reported: there is no event base for it yet */
    peer->state = MCA_OOB_TCP_UNCONNECTED;

    completed_sends = 0;
    last_send_status = PRTE_SUCCESS;

    peer->send_msg = queued_send(peer);
    for (i = 0; i < 2; i++) {
        prte_oob_tcp_send_t *snd = queued_send(peer);
        pmix_list_append(&peer->send_queue, &snd->super);
    }

    prte_oob_tcp_peer_close(peer);

    CHECK("every queued send was completed, on-deck message included",
          3 == completed_sends);
    CHECK("and completed as a failure", PRTE_SUCCESS != last_send_status);
    CHECK("the on-deck slot was cleared", NULL == peer->send_msg);
    CHECK("the queue was drained", 0 == pmix_list_get_size(&peer->send_queue));

    PMIX_RELEASE(peer);

    /* The status tells a sender whether the loss is about to be reported to
     * the routing layer, which repairs the tree for it: that is what a
     * broadcast waits for before it decides what became of a child.  A
     * connection that was up is reported, whether or not a caller had already
     * marked it failed; a peer that was never up is not. */
    CHECK("an event base for the report", PRTE_SUCCESS == prte_event_base_open());
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    {
        pmix_rank_t save_dmns = prte_rml_base.n_dmns;
        /* not reported; reported, twice; and of a daemon already known to be
         * down */
        const int want[] = {PRTE_ERR_UNREACH, PRTE_ERR_COMM_FAILURE, PRTE_ERR_COMM_FAILURE,
                            PRTE_ERR_NODE_DOWN};
        const prte_oob_tcp_state_t state[] = {MCA_OOB_TCP_UNCONNECTED, MCA_OOB_TCP_CONNECTED,
                                              MCA_OOB_TCP_FAILED, MCA_OOB_TCP_CONNECTED};

        prte_rml_base.n_dmns = 8;
        for (i = 0; i < 4; i++) {
            peer = PMIX_NEW(prte_oob_tcp_peer_t);
            PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 1);
            peer->sd = -1;
            peer->established = (0 != i);
            peer->state = state[i];
            peer->evbase = prte_event_base;
            peer->send_msg = queued_send(peer);
            if (3 == i) {
                pmix_bitmap_set_bit(&prte_rml_base.failed_dmns, 1);
            }
            prte_oob_tcp_peer_close(peer);
            CHECK("the status says which loss it was", want[i] == last_send_status);
            PMIX_RELEASE(peer);
        }

        /* One that was up and is being replaced, closed by the thread that
         * services it before the replacement has stopped it: nothing fails,
         * and what is queued stays for the new connection. */
        pmix_bitmap_clear_all_bits(&prte_rml_base.failed_dmns);
        peer = PMIX_NEW(prte_oob_tcp_peer_t);
        PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 1);
        peer->sd = -1;
        peer->established = true;
        peer->state = MCA_OOB_TCP_UNCONNECTED;
        peer->evbase = prte_event_base;
        peer->send_msg = queued_send(peer);
        {
            prte_oob_tcp_send_t *snd = queued_send(peer);
            pmix_list_append(&peer->send_queue, &snd->super);
        }
        completed_sends = 0;
        prte_oob_tcp_peer_close(peer);
        CHECK("a connection being replaced is closed",
              MCA_OOB_TCP_CLOSED == peer->state && !peer->established);
        CHECK("and what is queued is kept for the new one",
              0 == completed_sends && NULL != peer->send_msg
                  && 1 == pmix_list_get_size(&peer->send_queue));
        /* it is no longer being replaced: closed now, its sends fail */
        peer->state = MCA_OOB_TCP_UNCONNECTED;
        prte_oob_tcp_peer_close(peer);
        CHECK("which only a replacement does", 2 == completed_sends);
        PMIX_RELEASE(peer);
        prte_rml_base.n_dmns = save_dmns;
    }
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    prte_event_base_close();

    if (0 == failures) {
        fprintf(stdout, "PASSED test_queued_sends_complete_on_close\n");
    }
    return failures;
}

/* A connect handshake is read as its bytes arrive, never by waiting for them.
 *
 * The OOB's listening port accepts anyone, and the handshake is read on the
 * progress thread.  It used to be read with a loop that stayed in recv() until
 * every byte was in, so a single byte sent to the port - by a port scanner, a
 * stray client, anything - parked the progress thread for as long as the
 * sender kept the connection open: blocked in the kernel on Linux, spinning
 * on EAGAIN elsewhere.  A running job could not even finish.
 *
 * Driven over a socketpair: a well-formed IDENT delivered one byte at a time
 * must answer "not yet" after every byte but the last and then complete, and
 * connections that are not ours are turned away on the header alone, before
 * any payload is sized from them.
 */
static size_t build_ident(char *out, const char *nspace, uint32_t nbytes_override)
{
    prte_oob_tcp_hdr_t hdr;
    uint16_t ack = htons(1);
    size_t vlen = strlen(prte_version_string) + 1, hlen, len;

    memset(&hdr, 0, sizeof(hdr));
    hdr.origin = 3;
    hdr.dst = PRTE_PROC_MY_NAME->rank;
    hdr.type = MCA_OOB_TCP_IDENT;
    hdr.epoch = 1;
    PRTE_OOB_TCP_HDR_LOAD_NSPACE(&hdr, nspace);
    hdr.nbytes = (0 < nbytes_override) ? nbytes_override : (uint32_t) (sizeof(ack) + vlen);
    hlen = PRTE_OOB_TCP_HDR_LEN(&hdr);
    MCA_OOB_TCP_HDR_HTON(&hdr);
    memcpy(out, &hdr, hlen);
    len = hlen;
    memcpy(out + len, &ack, sizeof(ack));
    len += sizeof(ack);
    memcpy(out + len, prte_version_string, vlen);
    len += vlen;
    return len;
}

static bool make_pair(int sv[2])
{
    int flags;

    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        return false;
    }
    flags = fcntl(sv[0], F_GETFL, 0);
    return (0 <= flags && 0 == fcntl(sv[0], F_SETFL, flags | O_NONBLOCK));
}

static bool fd_is_open(int fd)
{
    return (-1 != fcntl(fd, F_GETFD) || EBADF != errno);
}

/* an authentication message from `origin`: a header and one or two fields */
static size_t build_auth(char *out, prte_oob_tcp_msg_type_t type, pmix_rank_t origin,
                         pmix_rank_t dst, const uint8_t *first, const uint8_t *second)
{
    prte_oob_tcp_hdr_t hdr;
    size_t hlen, len;

    memset(&hdr, 0, sizeof(hdr));
    hdr.origin = origin;
    hdr.dst = dst;
    hdr.type = type;
    hdr.epoch = 1;
    PRTE_OOB_TCP_HDR_LOAD_NSPACE(&hdr, PRTE_PROC_MY_NAME->nspace);
    hdr.nbytes = (NULL == second) ? PRTE_OOB_TCP_AUTH_LEN : 2 * PRTE_OOB_TCP_AUTH_LEN;
    hlen = PRTE_OOB_TCP_HDR_LEN(&hdr);
    MCA_OOB_TCP_HDR_HTON(&hdr);
    memcpy(out, &hdr, hlen);
    len = hlen;
    memcpy(out + len, first, PRTE_OOB_TCP_AUTH_LEN);
    len += PRTE_OOB_TCP_AUTH_LEN;
    if (NULL != second) {
        memcpy(out + len, second, PRTE_OOB_TCP_AUTH_LEN);
        len += PRTE_OOB_TCP_AUTH_LEN;
    }
    return len;
}

/* read one handshake message off the blocking end of a pair: its header in
 * host order, and its payload into `payload` (at most `max` bytes) */
static bool read_message(int fd, prte_oob_tcp_hdr_t *hdr, uint8_t *payload, size_t max)
{
    size_t have = 0, want;
    ssize_t n;

    memset(hdr, 0, sizeof(*hdr));
    want = PRTE_OOB_TCP_HDR_FIXED;
    while (have < want) {
        n = read(fd, (char *) hdr + have, want - have);
        if (0 >= n) {
            return false;
        }
        have += (size_t) n;
        if (PRTE_OOB_TCP_HDR_FIXED == have) {
            want = PRTE_OOB_TCP_HDR_LEN(hdr);
        }
    }
    MCA_OOB_TCP_HDR_NTOH(hdr);
    if (hdr->nbytes > max) {
        return false;
    }
    for (have = 0; have < hdr->nbytes; have += (size_t) n) {
        n = read(fd, payload + have, hdr->nbytes - have);
        if (0 >= n) {
            return false;
        }
    }
    return true;
}

/* How a test dialer answers the listener's challenge */
#define ANSWER_HONEST  0
#define ANSWER_WRONG   1   // a proof made with the wrong key
#define ANSWER_REFLECT 2   // the listener's own proof, sent back to it

/* Act as a dialer claiming `rank` against the listener reading sv[0]:
 * HELLO, take the CHALLENGE, check the listener's proof, and answer as told.
 * Returns what the listener made of the answer. */
static int authenticate(int sv[2], prte_oob_tcp_handshake_t *hs, pmix_rank_t rank, int how,
                        bool *listener_proved)
{
    uint8_t dnonce[PRTE_OOB_TCP_AUTH_LEN], payload[2 * PRTE_OOB_TCP_AUTH_LEN];
    uint8_t expect[PRTE_SHA256_DIGEST_LEN], proof[PRTE_SHA256_DIGEST_LEN];
    char wire[PMIX_MAX_NSLEN + 512];
    prte_oob_tcp_hdr_t hdr;
    size_t len;
    int rc;

    *listener_proved = false;
    memset(dnonce, 0x5a, sizeof(dnonce));
    len = build_auth(wire, MCA_OOB_TCP_AUTH_HELLO, rank, PRTE_PROC_MY_NAME->rank, dnonce, NULL);
    if ((ssize_t) len != write(sv[1], wire, len)) {
        return PRTE_ERROR;
    }
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], hs, &hdr);
    if (PRTE_ERR_WOULD_BLOCK != rc) {
        return rc;
    }
    if (!read_message(sv[1], &hdr, payload, sizeof(payload))
        || MCA_OOB_TCP_AUTH_CHALLENGE != hdr.type || 2 * PRTE_OOB_TCP_AUTH_LEN != hdr.nbytes) {
        return PRTE_ERROR;
    }
    prte_oob_tcp_auth_mac('L', PRTE_PROC_MY_NAME->nspace, rank, PRTE_PROC_MY_NAME->rank, dnonce,
                          payload, expect);
    *listener_proved = (0 == memcmp(expect, payload + PRTE_OOB_TCP_AUTH_LEN, sizeof(expect)));

    if (ANSWER_REFLECT == how) {
        memcpy(proof, payload + PRTE_OOB_TCP_AUTH_LEN, sizeof(proof));
    } else {
        prte_oob_tcp_auth_mac('D', PRTE_PROC_MY_NAME->nspace, rank, PRTE_PROC_MY_NAME->rank,
                              dnonce, payload, proof);
        if (ANSWER_WRONG == how) {
            proof[0] ^= 0x01;
        }
    }
    len = build_auth(wire, MCA_OOB_TCP_AUTH_RESPONSE, rank, PRTE_PROC_MY_NAME->rank, proof, NULL);
    if ((ssize_t) len != write(sv[1], wire, len)) {
        return PRTE_ERROR;
    }
    return prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], hs, &hdr);
}

static bool peer_recorded(pmix_rank_t rank)
{
    pmix_proc_t p;

    PMIX_LOAD_PROCID(&p, PRTE_PROC_MY_NAME->nspace, rank);
    return (NULL != prte_oob_tcp_peer_lookup(&p));
}

static int test_handshake_never_waits(void)
{
    int failures = 0, sv[2], rc = PRTE_ERROR;
    char wire[PMIX_MAX_NSLEN + 512];
    size_t len, i;
    prte_oob_tcp_handshake_t hs;
    prte_oob_tcp_hdr_t hdr;
    prte_oob_tcp_peer_t *peer;
    bool early = false, proved = false;

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    memset(&hs, 0, sizeof(hs));

    /* a well-formed ident, one byte at a time - once the dialer has proved
     * itself, which is the only time an ident is listened to */
    CHECK("socketpair", make_pair(sv));
    CHECK("the dialer authenticated",
          PRTE_ERR_WOULD_BLOCK == authenticate(sv, &hs, 3, ANSWER_HONEST, &proved));
    CHECK("and so did the listener", proved);
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 0);
    for (i = 0; i < len; i++) {
        CHECK("wrote a byte", 1 == write(sv[1], wire + i, 1));
        memset(&hdr, 0, sizeof(hdr));
        rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
        if (i + 1 < len && PRTE_ERR_WOULD_BLOCK != rc) {
            early = true;
            break;
        }
    }
    CHECK("every partial handshake answered 'not yet'", !early);
    CHECK("the complete handshake was accepted", PRTE_SUCCESS == rc);
    CHECK("and names its sender", 3 == hdr.origin && MCA_OOB_TCP_IDENT == hdr.type);
    CHECK("the record was left ready for another message",
          NULL == hs.payload && 0 == hs.hdr_rcvd && !hs.sized);
    prte_oob_tcp_handshake_clear(&hs);
    peer = prte_oob_tcp_peer_lookup(&(pmix_proc_t){.nspace = "prte-test-dvm", .rank = 3});
    CHECK("a peer was recorded for the sender", NULL != peer);
    if (NULL != peer) {
        pmix_list_remove_item(&prte_oob_base.peers, &peer->super);
        PMIX_RELEASE(peer);
    }
    close(sv[0]);
    close(sv[1]);

    /* one byte and then silence: the call must come straight back */
    CHECK("socketpair", make_pair(sv));
    CHECK("wrote a byte", 1 == write(sv[1], wire, 1));
    CHECK("a lone byte does not hold the caller",
          PRTE_ERR_WOULD_BLOCK == prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr));
    CHECK("nor does a second look with nothing new",
          PRTE_ERR_WOULD_BLOCK == prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[0]);
    close(sv[1]);

    /* another DVM's daemon is refused on its header, and its socket closed */
    CHECK("socketpair", make_pair(sv));
    len = build_ident(wire, "some-other-dvm", 0);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("a foreign namespace is refused", PRTE_ERR_CONNECTION_REFUSED == rc);
    CHECK("and the connection disposed of", !fd_is_open(sv[0]));
    CHECK("with nothing allocated for it", NULL == hs.payload);
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* a payload too short to hold the ack flag is refused, not over-read */
    CHECK("socketpair", make_pair(sv));
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 1);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("a one-byte ident payload is refused", PRTE_SUCCESS != rc && PRTE_ERR_WOULD_BLOCK != rc);
    CHECK("and the connection disposed of", !fd_is_open(sv[0]));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* an ident is an ack flag and a version string, so one that claims a
     * payload far longer than that is refused on its header - well under
     * prte_max_msg_size, which bounds messages, not handshakes */
    CHECK("socketpair", make_pair(sv));
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 4096);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("an overlong ident is refused", PRTE_SUCCESS != rc && PRTE_ERR_WOULD_BLOCK != rc);
    CHECK("and the connection disposed of", !fd_is_open(sv[0]));
    CHECK("with nothing allocated for it", NULL == hs.payload);
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* a namespace that is not text is refused like any other, and the
     * refusal - which quotes it - prints it with '?' for each control byte */
    CHECK("socketpair", make_pair(sv));
    len = build_ident(wire, "\x1b[2J\x07not-a-dvm", 0);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("a namespace of control bytes is refused", PRTE_ERR_CONNECTION_REFUSED == rc);
    CHECK("and the connection disposed of", !fd_is_open(sv[0]));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_handshake_never_waits\n");
    }
    return failures;
}

/* Nothing that cannot prove it holds the DVM key is treated as a daemon.
 *
 * The listening port answers whatever connects to it, and before
 * authentication the only thing that told a daemon of this DVM from any other
 * connection was the DVM's namespace - which is on every prted's command
 * line.  Each case here is a way of not proving it, and each must be refused
 * with the connection closed and no peer recorded: recording one, or letting
 * an unproven IDENT reach the connection-race handling, is what let a foreign
 * connection stand in for a daemon or knock a real one off its connection.
 */
static int test_handshake_authenticates(void)
{
    int failures = 0, sv[2], rc;
    char wire[PMIX_MAX_NSLEN + 512];
    uint8_t nonce[PRTE_OOB_TCP_AUTH_LEN], key[PRTE_DVM_KEY_LEN];
    prte_oob_tcp_handshake_t hs;
    prte_oob_tcp_hdr_t hdr;
    size_t len;
    bool proved;

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    memset(&hs, 0, sizeof(hs));
    memset(nonce, 0x33, sizeof(nonce));

    /* an IDENT straight away - right namespace, right version: everything
     * that used to be enough */
    CHECK("socketpair", make_pair(sv));
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 0);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("an ident before authenticating is refused", PRTE_ERR_AUTHENTICATION_FAILED == rc);
    CHECK("and the connection closed", !fd_is_open(sv[0]));
    CHECK("with no peer recorded", !peer_recorded(3));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* a proof made with some other key */
    CHECK("socketpair", make_pair(sv));
    rc = authenticate(sv, &hs, 3, ANSWER_WRONG, &proved);
    CHECK("the listener proved itself to an honest check", proved);
    CHECK("a wrong proof is refused", PRTE_ERR_AUTHENTICATION_FAILED == rc);
    CHECK("and the connection closed", !fd_is_open(sv[0]));
    CHECK("with no peer recorded", !peer_recorded(3));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* the listener's own proof, handed back as the dialer's */
    CHECK("socketpair", make_pair(sv));
    rc = authenticate(sv, &hs, 3, ANSWER_REFLECT, &proved);
    CHECK("a reflected proof is refused", PRTE_ERR_AUTHENTICATION_FAILED == rc);
    CHECK("and the connection closed", !fd_is_open(sv[0]));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* proved as rank 4, then claims to be rank 5 */
    CHECK("socketpair", make_pair(sv));
    rc = authenticate(sv, &hs, 4, ANSWER_HONEST, &proved);
    CHECK("an honest proof is accepted", PRTE_ERR_WOULD_BLOCK == rc);
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 0);
    ((prte_oob_tcp_hdr_t *) wire)->origin = htonl(5);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("an ident for another rank than the one proved is refused",
          PRTE_ERR_AUTHENTICATION_FAILED == rc);
    CHECK("and the connection closed", !fd_is_open(sv[0]));
    CHECK("with no peer recorded for either rank", !peer_recorded(4) && !peer_recorded(5));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* ranks no daemon of this DVM would claim */
    CHECK("socketpair", make_pair(sv));
    len = build_auth(wire, MCA_OOB_TCP_AUTH_HELLO, PMIX_RANK_WILDCARD, PRTE_PROC_MY_NAME->rank,
                     nonce, NULL);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("the wildcard rank is refused", PRTE_ERR_AUTHENTICATION_FAILED == rc);
    CHECK("and the connection closed", !fd_is_open(sv[0]));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    CHECK("socketpair", make_pair(sv));
    len = build_auth(wire, MCA_OOB_TCP_AUTH_HELLO, PRTE_PROC_MY_NAME->rank,
                     PRTE_PROC_MY_NAME->rank, nonce, NULL);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("our own rank is refused", PRTE_ERR_AUTHENTICATION_FAILED == rc);
    CHECK("and the connection closed", !fd_is_open(sv[0]));
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* an authentication message of the wrong size is turned away on its
     * header, before anything is allocated for it */
    CHECK("socketpair", make_pair(sv));
    len = build_auth(wire, MCA_OOB_TCP_AUTH_HELLO, 3, PRTE_PROC_MY_NAME->rank, nonce, nonce);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("a HELLO of the wrong size is refused",
          PRTE_SUCCESS != rc && PRTE_ERR_WOULD_BLOCK != rc);
    CHECK("and the connection closed", !fd_is_open(sv[0]));
    CHECK("with nothing allocated for it", NULL == hs.payload);
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[1]);

    /* a listener holding a different key cannot prove itself */
    memcpy(key, prte_dvm_key, sizeof(key));
    CHECK("socketpair", make_pair(sv));
    prte_dvm_key[0] ^= 0xff;
    len = build_auth(wire, MCA_OOB_TCP_AUTH_HELLO, 3, PRTE_PROC_MY_NAME->rank, nonce, NULL);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("the listener answered", PRTE_ERR_WOULD_BLOCK == rc);
    memcpy(prte_dvm_key, key, sizeof(key));
    {
        uint8_t payload[2 * PRTE_OOB_TCP_AUTH_LEN], expect[PRTE_SHA256_DIGEST_LEN];
        CHECK("its challenge arrived",
              read_message(sv[1], &hdr, payload, sizeof(payload))
                  && MCA_OOB_TCP_AUTH_CHALLENGE == hdr.type);
        prte_oob_tcp_auth_mac('L', PRTE_PROC_MY_NAME->nspace, 3, PRTE_PROC_MY_NAME->rank, nonce,
                              payload, expect);
        CHECK("and its proof fails against the real key",
              0 != memcmp(expect, payload + PRTE_OOB_TCP_AUTH_LEN, sizeof(expect)));
    }
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[0]);
    close(sv[1]);

    /* a listener holding no key at all answers no HELLO - the dialer
     * already refused to send one; the listener would have made and checked
     * proofs under whatever the key buffer held */
    {
        bool saved_ready = prte_dvm_key_ready;

        CHECK("socketpair", make_pair(sv));
        prte_dvm_key_ready = false;
        len = build_auth(wire, MCA_OOB_TCP_AUTH_HELLO, 3, PRTE_PROC_MY_NAME->rank, nonce, NULL);
        CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
        rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
        prte_dvm_key_ready = saved_ready;
        CHECK("a listener with no key refuses the HELLO", PRTE_ERR_AUTHENTICATION_FAILED == rc);
        CHECK("and the connection closed", !fd_is_open(sv[0]));
        prte_oob_tcp_handshake_clear(&hs);
        close(sv[1]);
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_handshake_authenticates\n");
    }
    return failures;
}

/* A dialer gives its proof only to a listener that has given its own.
 *
 * Whatever answers at a daemon's address - some other process now on a port
 * a dead daemon left behind, say - gets nothing from a dialer that checks the
 * challenge first, and an honest challenge gets the proof and, straight
 * behind it, the IDENT the connection has always opened with.
 */
static int test_dialer_checks_listener(void)
{
    int failures = 0, sv[2], rc;
    char wire[PMIX_MAX_NSLEN + 512];
    uint8_t lnonce[PRTE_OOB_TCP_AUTH_LEN], proof[PRTE_SHA256_DIGEST_LEN];
    uint8_t payload[PMIX_MAX_NSLEN + 256], expect[PRTE_SHA256_DIGEST_LEN];
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_hdr_t hdr;
    size_t len;
    ssize_t n;
    char byte;

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    memset(lnonce, 0x77, sizeof(lnonce));

    /* an honest listener */
    CHECK("socketpair", make_pair(sv));
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 6);
    peer->sd = sv[0];
    peer->state = MCA_OOB_TCP_CONNECT_ACK;
    peer->hshake.auth.phase = PRTE_OOB_TCP_AUTH_HELLO_SENT;
    peer->hshake.auth.rank = 6;
    memset(peer->hshake.auth.dialer_nonce, 0x44, PRTE_OOB_TCP_AUTH_LEN);
    prte_oob_tcp_auth_mac('L', PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank, 6,
                          peer->hshake.auth.dialer_nonce, lnonce, proof);
    len = build_auth(wire, MCA_OOB_TCP_AUTH_CHALLENGE, 6, PRTE_PROC_MY_NAME->rank, lnonce, proof);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(peer, sv[0], &peer->hshake, NULL);
    CHECK("an honest challenge is answered", PRTE_ERR_WOULD_BLOCK == rc);
    CHECK("and authentication is done", PRTE_OOB_TCP_AUTH_DONE == peer->hshake.auth.phase);
    CHECK("the response arrived",
          read_message(sv[1], &hdr, payload, sizeof(payload))
              && MCA_OOB_TCP_AUTH_RESPONSE == hdr.type);
    prte_oob_tcp_auth_mac('D', PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank, 6,
                          peer->hshake.auth.dialer_nonce, lnonce, expect);
    CHECK("carrying the dialer's proof", 0 == memcmp(expect, payload, sizeof(expect)));
    CHECK("followed by the ident",
          read_message(sv[1], &hdr, payload, sizeof(payload)) && MCA_OOB_TCP_IDENT == hdr.type
              && PRTE_PROC_MY_NAME->rank == hdr.origin);
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);

    /* something at the peer's address that does not hold the key */
    CHECK("socketpair", make_pair(sv));
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 6);
    peer->sd = sv[0];
    peer->state = MCA_OOB_TCP_CONNECT_ACK;
    peer->established = true;
    peer->hshake.auth.phase = PRTE_OOB_TCP_AUTH_HELLO_SENT;
    peer->hshake.auth.rank = 6;
    memset(peer->hshake.auth.dialer_nonce, 0x44, PRTE_OOB_TCP_AUTH_LEN);
    memset(proof, 0x99, sizeof(proof));
    len = build_auth(wire, MCA_OOB_TCP_AUTH_CHALLENGE, 6, PRTE_PROC_MY_NAME->rank, lnonce, proof);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(peer, sv[0], &peer->hshake, NULL);
    CHECK("a challenge without a valid proof is refused", PRTE_ERR_AUTHENTICATION_FAILED == rc);
    CHECK("and the connection closed", 0 > peer->sd && !fd_is_open(sv[0]));
    n = read(sv[1], &byte, 1);
    CHECK("having sent it nothing", 0 == n);
    PMIX_RELEASE(peer);
    close(sv[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_dialer_checks_listener\n");
    }
    return failures;
}

/* The keys a connection's messages are tagged under.
 *
 * Each direction has its own key, made from the same endpoints the proofs
 * cover, so a message tagged by one end does not pass the check of the end
 * that sent it, and no two connections share a key.  Each message's tag is
 * under a key of its own, from its place in the sequence, so a message that
 * is not the one expected next does not pass either.
 */
static int test_msg_key_derivation(void)
{
    int failures = 0;
    uint8_t dn[PRTE_OOB_TCP_AUTH_LEN], ln[PRTE_OOB_TCP_AUTH_LEN];
    uint8_t d1[PRTE_OOB_TCP_MSGKEY_LEN], l1[PRTE_OOB_TCP_MSGKEY_LEN];
    uint8_t d2[PRTE_OOB_TCP_MSGKEY_LEN], l2[PRTE_OOB_TCP_MSGKEY_LEN];
    uint8_t proof[PRTE_SHA256_DIGEST_LEN];
    uint8_t t1[PRTE_POLY1305_TAG_LEN], t2[PRTE_POLY1305_TAG_LEN];
    uint8_t hdr[PRTE_OOB_TCP_HDR_FIXED], payload[100];

    memset(dn, 0x11, sizeof(dn));
    memset(ln, 0x22, sizeof(ln));
    memset(hdr, 0x33, sizeof(hdr));
    memset(payload, 0x44, sizeof(payload));

    prte_oob_tcp_msg_keys("prte-test-dvm", 3, 0, dn, ln, d1, l1);
    prte_oob_tcp_msg_keys("prte-test-dvm", 3, 0, dn, ln, d2, l2);
    CHECK("the same endpoints give the same keys",
          0 == memcmp(d1, d2, sizeof(d1)) && 0 == memcmp(l1, l2, sizeof(l1)));
    CHECK("the two directions have different keys", 0 != memcmp(d1, l1, sizeof(d1)));
    prte_oob_tcp_auth_mac('D', "prte-test-dvm", 3, 0, dn, ln, proof);
    CHECK("and neither is the dialer's proof",
          0 != memcmp(d1, proof, sizeof(d1)) && 0 != memcmp(l1, proof, sizeof(l1)));
    prte_oob_tcp_auth_mac('L', "prte-test-dvm", 3, 0, dn, ln, proof);
    CHECK("nor the listener's",
          0 != memcmp(d1, proof, sizeof(d1)) && 0 != memcmp(l1, proof, sizeof(l1)));

    ln[0] ^= 0x01;
    prte_oob_tcp_msg_keys("prte-test-dvm", 3, 0, dn, ln, d2, l2);
    CHECK("a different listener nonce gives different keys",
          0 != memcmp(d1, d2, sizeof(d1)) && 0 != memcmp(l1, l2, sizeof(l1)));
    ln[0] ^= 0x01;
    dn[31] ^= 0x80;
    prte_oob_tcp_msg_keys("prte-test-dvm", 3, 0, dn, ln, d2, l2);
    CHECK("so does a different dialer nonce",
          0 != memcmp(d1, d2, sizeof(d1)) && 0 != memcmp(l1, l2, sizeof(l1)));
    dn[31] ^= 0x80;
    prte_oob_tcp_msg_keys("prte-test-dvm", 0, 3, dn, ln, d2, l2);
    CHECK("and the same two ranks the other way round",
          0 != memcmp(d1, d2, sizeof(d1)) && 0 != memcmp(l1, l2, sizeof(l1)));
    prte_oob_tcp_msg_keys("prte-test-dvm2", 3, 0, dn, ln, d2, l2);
    CHECK("and another namespace", 0 != memcmp(d1, d2, sizeof(d1)));

    prte_oob_tcp_msg_tag(d1, 0, hdr, sizeof(hdr), payload, sizeof(payload), t1);
    prte_oob_tcp_msg_tag(d1, 0, hdr, sizeof(hdr), payload, sizeof(payload), t2);
    CHECK("a tag is a function of its inputs", 0 == memcmp(t1, t2, sizeof(t1)));
    prte_oob_tcp_msg_tag(d1, 1, hdr, sizeof(hdr), payload, sizeof(payload), t2);
    CHECK("the next message in sequence has another tag", 0 != memcmp(t1, t2, sizeof(t1)));
    prte_oob_tcp_msg_tag(l1, 0, hdr, sizeof(hdr), payload, sizeof(payload), t2);
    CHECK("and the other direction another", 0 != memcmp(t1, t2, sizeof(t1)));
    hdr[5] ^= 0x01;
    prte_oob_tcp_msg_tag(d1, 0, hdr, sizeof(hdr), payload, sizeof(payload), t2);
    CHECK("a changed header byte changes the tag", 0 != memcmp(t1, t2, sizeof(t1)));
    hdr[5] ^= 0x01;
    payload[99] ^= 0x01;
    prte_oob_tcp_msg_tag(d1, 0, hdr, sizeof(hdr), payload, sizeof(payload), t2);
    CHECK("and so does a changed payload byte", 0 != memcmp(t1, t2, sizeof(t1)));
    payload[99] ^= 0x01;
    prte_oob_tcp_msg_tag(d1, 0, hdr, sizeof(hdr), NULL, 0, t2);
    CHECK("an empty payload has a tag of its own", 0 != memcmp(t1, t2, sizeof(t1)));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_msg_key_derivation\n");
    }
    return failures;
}

/* A handshake that succeeds with message tagging on leaves the peer holding
 * the keys for its end - its own direction to send with, the far end's to
 * check with - and both sequence numbers at 0. */
static int test_msg_keys_installed(void)
{
    int failures = 0, sv[2], rc;
    char wire[PMIX_MAX_NSLEN + 512];
    uint8_t lnonce[PRTE_OOB_TCP_AUTH_LEN], proof[PRTE_SHA256_DIGEST_LEN];
    uint8_t payload[PMIX_MAX_NSLEN + 256];
    uint8_t dkey[PRTE_OOB_TCP_MSGKEY_LEN], lkey[PRTE_OOB_TCP_MSGKEY_LEN];
    prte_oob_tcp_handshake_t hs;
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_hdr_t hdr;
    pmix_proc_t who;
    size_t len;
    bool proved;

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    memset(&hs, 0, sizeof(hs));
    memset(lnonce, 0x77, sizeof(lnonce));

    /* we are the listener: rank 3 dials us */
    CHECK("socketpair", make_pair(sv));
    rc = authenticate(sv, &hs, 3, ANSWER_HONEST, &proved);
    CHECK("both ends proved themselves", PRTE_ERR_WOULD_BLOCK == rc && proved);
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 0);
    CHECK("wrote the ident", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("the ident was accepted", PRTE_SUCCESS == rc);
    PMIX_LOAD_PROCID(&who, PRTE_PROC_MY_NAME->nspace, 3);
    peer = prte_oob_tcp_peer_lookup(&who);
    CHECK("a peer was recorded", NULL != peer);
    if (NULL != peer) {
        prte_oob_tcp_msg_keys(PRTE_PROC_MY_NAME->nspace, 3, PRTE_PROC_MY_NAME->rank,
                              hs.auth.dialer_nonce, hs.auth.listener_nonce, dkey, lkey);
        CHECK("holding keys for its messages", peer->msgauth.on);
        CHECK("sending with the listener's key",
              0 == memcmp(peer->msgauth.send_key, lkey, sizeof(lkey)));
        CHECK("checking with the dialer's",
              0 == memcmp(peer->msgauth.recv_key, dkey, sizeof(dkey)));
        CHECK("both counts at the start",
              0 == peer->msgauth.send_seq && 0 == peer->msgauth.recv_seq);
        pmix_list_remove_item(&prte_oob_base.peers, &peer->super);
        PMIX_RELEASE(peer);
    }
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[0]);
    close(sv[1]);

    /* we are the dialer: we dialed rank 6 and it answers honestly */
    CHECK("socketpair", make_pair(sv));
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 6);
    peer->sd = sv[0];
    peer->state = MCA_OOB_TCP_CONNECT_ACK;
    peer->hshake.auth.phase = PRTE_OOB_TCP_AUTH_HELLO_SENT;
    peer->hshake.auth.rank = 6;
    memset(peer->hshake.auth.dialer_nonce, 0x44, PRTE_OOB_TCP_AUTH_LEN);
    prte_oob_tcp_auth_mac('L', PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank, 6,
                          peer->hshake.auth.dialer_nonce, lnonce, proof);
    len = build_auth(wire, MCA_OOB_TCP_AUTH_CHALLENGE, 6, PRTE_PROC_MY_NAME->rank, lnonce, proof);
    CHECK("wrote the challenge", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(peer, sv[0], &peer->hshake, &hdr);
    CHECK("the challenge was answered", PRTE_ERR_WOULD_BLOCK == rc);
    CHECK("with our proof",
          read_message(sv[1], &hdr, payload, sizeof(payload))
              && MCA_OOB_TCP_AUTH_RESPONSE == hdr.type);
    CHECK("and our ident",
          read_message(sv[1], &hdr, payload, sizeof(payload)) && MCA_OOB_TCP_IDENT == hdr.type);
    CHECK("and no keys before the listener has answered it", !peer->msgauth.on);
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 0);
    ((prte_oob_tcp_hdr_t *) wire)->origin = htonl(6);
    CHECK("wrote the listener's ident", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(peer, sv[0], &peer->hshake, &hdr);
    CHECK("the listener's ident was accepted", PRTE_SUCCESS == rc);
    prte_oob_tcp_msg_keys(PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank, 6,
                          peer->hshake.auth.dialer_nonce, lnonce, dkey, lkey);
    CHECK("the peer holds keys for its messages", peer->msgauth.on);
    CHECK("sending with the dialer's key", 0 == memcmp(peer->msgauth.send_key, dkey, sizeof(dkey)));
    CHECK("checking with the listener's", 0 == memcmp(peer->msgauth.recv_key, lkey, sizeof(lkey)));
    CHECK("both counts at the start", 0 == peer->msgauth.send_seq && 0 == peer->msgauth.recv_seq);
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_msg_keys_installed\n");
    }
    return failures;
}

/* A send that needs no RML message: a relay's, whose payload the send
 * object owns.  Completing one releases it and calls nobody, which is what
 * lets these tests drive prte_oob_tcp_send_handler() directly. */
static prte_oob_tcp_send_t *relay_send(const uint8_t *payload, size_t plen)
{
    prte_oob_tcp_send_t *snd = PMIX_NEW(prte_oob_tcp_send_t);

    snd->hdr.origin = PRTE_PROC_MY_NAME->rank;
    snd->hdr.dst = 6;
    snd->hdr.type = MCA_OOB_TCP_USER;
    snd->hdr.tag = 7;
    snd->hdr.seq_num = 9;
    snd->hdr.epoch = 1;
    snd->hdr.nbytes = (uint32_t) plen;
    MCA_OOB_TCP_HDR_HTON(&snd->hdr);
    if (0 < plen) {
        snd->data = malloc(plen);
        memcpy(snd->data, payload, plen);
    }
    return snd;
}

/* a peer whose connection to rank 6 is up on `sd`, tagging or not */
static prte_oob_tcp_peer_t *connected_peer(int sd, bool tagging)
{
    prte_oob_tcp_peer_t *peer = PMIX_NEW(prte_oob_tcp_peer_t);

    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 6);
    peer->sd = sd;
    peer->state = MCA_OOB_TCP_CONNECTED;
    if (tagging) {
        memset(peer->msgauth.send_key, 0xa1, PRTE_OOB_TCP_MSGKEY_LEN);
        memset(peer->msgauth.recv_key, 0xb2, PRTE_OOB_TCP_MSGKEY_LEN);
        peer->msgauth.on = true;
    }
    return peer;
}

/* what a message should look like on the wire: its header as sent, its
 * payload, and - when `key` is given - its tag as message number `seq` */
static size_t expected_wire(uint8_t *out, const prte_oob_tcp_send_t *snd, const uint8_t *payload,
                            size_t plen, const uint8_t *key, uint64_t seq)
{
    size_t n = PRTE_OOB_TCP_HDR_FIXED;

    memcpy(out, &snd->hdr, n);
    if (0 < plen) {
        memcpy(out + n, payload, plen);
    }
    if (NULL != key) {
        prte_oob_tcp_msg_tag(key, seq, out, PRTE_OOB_TCP_HDR_FIXED, payload, plen, out + n + plen);
        n += PRTE_POLY1305_TAG_LEN;
    }
    return n + plen;
}

/* everything the far end of the pair has to read right now */
static size_t drain(int fd, uint8_t *buf, size_t max)
{
    size_t have = 0;
    ssize_t n;

    while (have < max) {
        n = recv(fd, buf + have, max - have, MSG_DONTWAIT);
        if (0 >= n) {
            break;
        }
        have += (size_t) n;
    }
    return have;
}

/* A connection that tags its messages puts each one on the wire as header,
 * payload and tag - the tag under the send key and the message's place in
 * the sequence - whether the socket takes it in one write or many, and from
 * wherever a write left off.  One that does not tag sends exactly what it
 * always has. */
static int test_send_tags_messages(void)
{
    int failures = 0, sv[2], i;
    uint8_t payload[100], expect[PRTE_OOB_TCP_HDR_FIXED + 100 + PRTE_POLY1305_TAG_LEN];
    uint8_t got[sizeof(expect) + 64];
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_send_t *snd;
    size_t len, n;

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    for (i = 0; i < (int) sizeof(payload); i++) {
        payload[i] = (uint8_t) i;
    }

    /* two messages in a row: numbers 0 and 1 */
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], true);
    for (i = 0; i < 2; i++) {
        snd = relay_send(payload, sizeof(payload));
        len = expected_wire(expect, snd, payload, sizeof(payload), peer->msgauth.send_key,
                            (uint64_t) i);
        peer->send_msg = snd;
        prte_oob_tcp_send_handler(sv[0], 0, peer);
        CHECK("the message was sent in full", NULL == peer->send_msg);
        n = drain(sv[1], got, sizeof(got));
        CHECK("as header, payload and tag", len == n && 0 == memcmp(expect, got, len));
    }
    CHECK("and each took the next number", 2 == peer->msgauth.send_seq);

    /* an empty message is a header and a tag */
    snd = relay_send(NULL, 0);
    len = expected_wire(expect, snd, NULL, 0, peer->msgauth.send_key, 2);
    peer->send_msg = snd;
    prte_oob_tcp_send_handler(sv[0], 0, peer);
    n = drain(sv[1], got, sizeof(got));
    CHECK("an empty message is a header and a tag",
          PRTE_OOB_TCP_HDR_FIXED + PRTE_POLY1305_TAG_LEN == len && len == n
              && 0 == memcmp(expect, got, len));

    /* a write that stopped anywhere - in the header, at its end, in the
     * payload, at its end, in the tag - carries on from there and sends
     * the rest, without tagging the message again */
    {
        size_t offs[] = {1, PRTE_OOB_TCP_HDR_FIXED - 1, PRTE_OOB_TCP_HDR_FIXED,
                         PRTE_OOB_TCP_HDR_FIXED + 1, PRTE_OOB_TCP_HDR_FIXED + 99,
                         PRTE_OOB_TCP_HDR_FIXED + 100, PRTE_OOB_TCP_HDR_FIXED + 115};
        bool resumed = true;
        uint64_t seq = peer->msgauth.send_seq;

        for (i = 0; i < (int) (sizeof(offs) / sizeof(offs[0])); i++) {
            snd = relay_send(payload, sizeof(payload));
            len = expected_wire(expect, snd, payload, sizeof(payload), peer->msgauth.send_key, 5);
            memcpy(snd->tag, expect + PRTE_OOB_TCP_HDR_FIXED + sizeof(payload),
                   PRTE_POLY1305_TAG_LEN);
            snd->tagged = true;
            snd->sent = offs[i];
            peer->send_msg = snd;
            prte_oob_tcp_send_handler(sv[0], 0, peer);
            n = drain(sv[1], got, sizeof(got));
            if (NULL != peer->send_msg || len - offs[i] != n
                || 0 != memcmp(expect + offs[i], got, n)) {
                fprintf(stderr, "resuming from byte %zu sent %zu bytes\n", offs[i], n);
                resumed = false;
            }
        }
        CHECK("a part-sent message is finished from where it stopped", resumed);
        CHECK("without taking another number", seq == peer->msgauth.send_seq);
    }
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);

    /* a message larger than the socket takes in one write */
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], true);
    {
        size_t big = 256 * 1024, have = 0, total;
        uint8_t *bp = malloc(big), *bexp = malloc(big + 64), *bgot = malloc(big + 64);
        int calls = 0;

        for (n = 0; n < big; n++) {
            bp[n] = (uint8_t) (n * 7);
        }
        snd = relay_send(bp, big);
        total = expected_wire(bexp, snd, bp, big, peer->msgauth.send_key, 0);
        peer->send_msg = snd;
        while (NULL != peer->send_msg && calls < 100000) {
            prte_oob_tcp_send_handler(sv[0], 0, peer);
            ++calls;
            have += drain(sv[1], bgot + have, big + 64 - have);
        }
        have += drain(sv[1], bgot + have, big + 64 - have);
        CHECK("a large message took more than one write", 1 < calls);
        CHECK("and arrived whole, tag and all",
              NULL == peer->send_msg && total == have && 0 == memcmp(bexp, bgot, total));
        CHECK("as one message", 1 == peer->msgauth.send_seq);
        free(bp);
        free(bexp);
        free(bgot);
    }
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);

    /* a connection that does not tag */
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], false);
    snd = relay_send(payload, sizeof(payload));
    len = expected_wire(expect, snd, payload, sizeof(payload), NULL, 0);
    peer->send_msg = snd;
    prte_oob_tcp_send_handler(sv[0], 0, peer);
    n = drain(sv[1], got, sizeof(got));
    CHECK("without tagging, a message is its header and payload",
          len == n && 0 == memcmp(expect, got, len));
    CHECK("and takes no number", 0 == peer->msgauth.send_seq);
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_send_tags_messages\n");
    }
    return failures;
}

/* When a connection that crossed ours wins, the message we were part way
 * through sending on our own is started again on the new one - from its
 * header, and tagged afresh under the new connection's keys, whose sequence
 * starts at 0.  Carried across, its old tag would fail there. */
static int test_adopted_connection_retags(void)
{
    int failures = 0, sv[2], rc;
    char wire[PMIX_MAX_NSLEN + 512];
    uint8_t payload[100], expect[PRTE_OOB_TCP_HDR_FIXED + 100 + PRTE_POLY1305_TAG_LEN];
    uint8_t got[sizeof(expect) + 64];
    uint8_t dkey[PRTE_OOB_TCP_MSGKEY_LEN], lkey[PRTE_OOB_TCP_MSGKEY_LEN];
    prte_oob_tcp_handshake_t hs;
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_send_t *snd;
    prte_oob_tcp_hdr_t hdr;
    size_t len, n;
    bool proved;

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    memset(&hs, 0, sizeof(hs));
    memset(payload, 0x5c, sizeof(payload));

    /* we are dialing rank 3, a message part sent on our attempt */
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 3);
    peer->state = MCA_OOB_TCP_CONNECT_ACK;
    memset(peer->msgauth.send_key, 0xee, PRTE_OOB_TCP_MSGKEY_LEN);
    peer->msgauth.send_seq = 41;
    peer->msgauth.on = true;
    snd = relay_send(payload, sizeof(payload));
    snd->tagged = true;
    memset(snd->tag, 0xdd, sizeof(snd->tag));
    snd->sent = 17;
    peer->send_msg = snd;
    pmix_list_append(&prte_oob_base.peers, &peer->super);

    /* and rank 3, which outranks us, dials us at the same time */
    CHECK("socketpair", make_pair(sv));
    rc = authenticate(sv, &hs, 3, ANSWER_HONEST, &proved);
    CHECK("both ends proved themselves", PRTE_ERR_WOULD_BLOCK == rc && proved);
    len = build_ident(wire, PRTE_PROC_MY_NAME->nspace, 0);
    CHECK("wrote the ident", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    CHECK("its connection was taken", PRTE_SUCCESS == rc && sv[0] == peer->sd);
    CHECK("the message starts again from its header", 0 == snd->sent && !snd->tagged);
    prte_oob_tcp_msg_keys(PRTE_PROC_MY_NAME->nspace, 3, PRTE_PROC_MY_NAME->rank,
                          hs.auth.dialer_nonce, hs.auth.listener_nonce, dkey, lkey);
    CHECK("under the new connection's keys",
          peer->msgauth.on && 0 == memcmp(peer->msgauth.send_key, lkey, sizeof(lkey))
              && 0 == peer->msgauth.send_seq);

    /* and goes out tagged as that connection's first message */
    peer->state = MCA_OOB_TCP_CONNECTED;
    len = expected_wire(expect, snd, payload, sizeof(payload), lkey, 0);
    prte_oob_tcp_send_handler(sv[0], 0, peer);
    n = drain(sv[1], got, sizeof(got));
    CHECK("it is sent whole, tagged as number 0",
          NULL == peer->send_msg && len == n && 0 == memcmp(expect, got, len));

    pmix_list_remove_item(&prte_oob_base.peers, &peer->super);
    peer->sd = -1;
    PMIX_RELEASE(peer);
    prte_oob_tcp_handshake_clear(&hs);
    close(sv[0]);
    close(sv[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_adopted_connection_retags\n");
    }
    return failures;
}

/* A data message from rank 6 to us as it would arrive: the header, the
 * payload, and - when `key` is given - the tag for message number `seq`. */
static size_t tagged_message(uint8_t *out, const uint8_t *key, uint64_t seq,
                             const uint8_t *payload, size_t plen)
{
    prte_oob_tcp_hdr_t hdr;
    size_t n = PRTE_OOB_TCP_HDR_FIXED;

    memset(&hdr, 0, sizeof(hdr));
    hdr.origin = 6;
    hdr.dst = PRTE_PROC_MY_NAME->rank;
    hdr.type = MCA_OOB_TCP_USER;
    hdr.tag = 7;
    hdr.seq_num = (uint32_t) seq;
    hdr.epoch = 1;
    hdr.nbytes = (uint32_t) plen;
    MCA_OOB_TCP_HDR_HTON(&hdr);
    memcpy(out, &hdr, n);
    if (0 < plen) {
        memcpy(out + n, payload, plen);
    }
    n += plen;
    if (NULL != key) {
        prte_oob_tcp_msg_tag(key, seq, out, PRTE_OOB_TCP_HDR_FIXED, payload, plen, out + n);
        n += PRTE_POLY1305_TAG_LEN;
    }
    return n;
}

/* has the peer taken a whole message off the wire and kept the connection? */
static bool took_message(prte_oob_tcp_peer_t *peer, int sd)
{
    return NULL == peer->recv_msg && MCA_OOB_TCP_CONNECTED == peer->state && sd == peer->sd
           && fd_is_open(sd);
}

/* has the peer closed the connection, without acting on what came? */
static bool closed_it(prte_oob_tcp_peer_t *peer, int sd)
{
    return MCA_OOB_TCP_CLOSED == peer->state && 0 > peer->sd && !fd_is_open(sd)
           && NULL == peer->recv_msg;
}

/* Is the close of a peer's connection reported as a loss?  The status that a
 * send queued on it completes with says so (see
 * test_queued_sends_complete_on_close), so give it one before the close... */
static pmix_rank_t loss_save_dmns;
static void watch_for_loss(prte_oob_tcp_peer_t *peer)
{
    loss_save_dmns = prte_rml_base.n_dmns;
    prte_rml_base.n_dmns = 8;
    PMIX_CONSTRUCT(&prte_rml_base.failed_dmns, pmix_bitmap_t);
    pmix_bitmap_init(&prte_rml_base.failed_dmns, 8);
    peer->evbase = prte_event_base;
    peer->send_msg = queued_send(peer);
    last_send_status = PRTE_SUCCESS;
}

/* ...and ask after it.  Call once for each watch_for_loss(). */
static bool loss_reported(void)
{
    PMIX_DESTRUCT(&prte_rml_base.failed_dmns);
    prte_rml_base.n_dmns = loss_save_dmns;
    return PRTE_ERR_COMM_FAILURE == last_send_status;
}

/* Feed one message to a fresh tagging peer after `ahead` good ones, and say
 * whether it closed the connection over it, with its count left alone, and
 * reported the loss. */
static bool refused(const uint8_t *bad, size_t badlen, int ahead)
{
    uint8_t payload[64], good[PRTE_OOB_TCP_HDR_FIXED + 64 + PRTE_POLY1305_TAG_LEN];
    prte_oob_tcp_peer_t *peer;
    int sv[2], i;
    size_t len;
    bool ok;

    memset(payload, 0x3c, sizeof(payload));
    if (!make_pair(sv)) {
        return false;
    }
    peer = connected_peer(sv[0], true);
    peer->established = true;
    for (i = 0; i < ahead; i++) {
        len = tagged_message(good, peer->msgauth.recv_key, (uint64_t) i, payload,
                             sizeof(payload));
        if ((ssize_t) len != write(sv[1], good, len)) {
            return false;
        }
        prte_oob_tcp_recv_handler(sv[0], 0, peer);
    }
    ok = (ahead == (int) peer->msgauth.recv_seq);
    if ((ssize_t) badlen != write(sv[1], bad, badlen)) {
        return false;
    }
    watch_for_loss(peer);
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    ok = loss_reported() && ok && closed_it(peer, sv[0]) && ahead == (int) peer->msgauth.recv_seq;
    PMIX_RELEASE(peer);
    close(sv[1]);
    return ok;
}

/* A connection that tags its messages acts on one only once its tag checks
 * out as the next message from the far end - however the bytes arrive - and
 * closes the connection over any that does not: a changed payload or header,
 * a message repeated, one left out, or one tagged in our own direction.  One
 * that does not tag reads exactly what it always has.
 *
 * Every message here is stamped with an incarnation older than the one this
 * process knows for rank 6, so a good one is dropped by the bootstrap epoch
 * guard once its tag has checked out, and nothing is delivered.  That also
 * shows the order: were the tag checked after the epoch, a bad message would
 * be dropped quietly and the connection left open. */
static int test_recv_checks_tags(void)
{
    int failures = 0, sv[2], i;
    uint8_t payload[100], wire[PRTE_OOB_TCP_HDR_FIXED + 100 + PRTE_POLY1305_TAG_LEN];
    uint8_t wire2[sizeof(wire)];
    prte_event_base_t *save_base = prte_event_base;
    pmix_proc_t save_name = *PRTE_PROC_MY_NAME;
    prte_oob_tcp_peer_t *peer;
    size_t len, len2;

    /* Delivering a message, and reporting a closed connection, both post to
     * prte_event_base.  Give them one of their own that nothing runs. */
    prte_event_base = prte_event_base_create();
    CHECK("event base", NULL != prte_event_base);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    for (i = 0; i < (int) sizeof(payload); i++) {
        payload[i] = (uint8_t) (3 * i);
    }
    prte_bootstrap_setup = true;
    prte_rml_record_epoch(6, 100);

    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], true);
    peer->established = true;

    /* two messages, each arriving whole */
    for (i = 0; i < 2; i++) {
        len = tagged_message(wire, peer->msgauth.recv_key, (uint64_t) i, payload,
                             sizeof(payload));
        CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
        prte_oob_tcp_recv_handler(sv[0], 0, peer);
        CHECK("a correctly tagged message is taken", took_message(peer, sv[0]));
    }
    CHECK("and each counted", 2 == peer->msgauth.recv_seq);

    /* a tag that arrives in two pieces */
    len = tagged_message(wire, peer->msgauth.recv_key, 2, payload, sizeof(payload));
    CHECK("wrote all but part of the tag", (ssize_t) (len - 11) == write(sv[1], wire, len - 11));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("the message waits for the rest of its tag",
          NULL != peer->recv_msg && 2 == peer->msgauth.recv_seq && fd_is_open(sv[0]));
    CHECK("wrote the rest", 11 == write(sv[1], wire + len - 11, 11));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("and is taken once it is in", took_message(peer, sv[0]) && 3 == peer->msgauth.recv_seq);

    /* an empty message: a header and a tag */
    len = tagged_message(wire, peer->msgauth.recv_key, 3, NULL, 0);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("an empty message is taken", took_message(peer, sv[0]) && 4 == peer->msgauth.recv_seq);

    /* a large message, a few hundred bytes at a time */
    {
        size_t big = 64 * 1024, off = 0, step;
        uint8_t *bp = malloc(big), *bw = malloc(big + 64);
        bool waited = true;

        for (len = 0; len < big; len++) {
            bp[len] = (uint8_t) (len * 13);
        }
        len = tagged_message(bw, peer->msgauth.recv_key, 4, bp, big);
        while (off < len) {
            step = (len - off < 700) ? len - off : 700;
            if ((ssize_t) step != write(sv[1], bw + off, step)) {
                break;
            }
            off += step;
            prte_oob_tcp_recv_handler(sv[0], 0, peer);
            if (off < len && (NULL == peer->recv_msg || 4 != peer->msgauth.recv_seq)) {
                waited = false;
            }
        }
        CHECK("a message read in pieces waits for all of them", waited);
        CHECK("and is taken whole", took_message(peer, sv[0]) && 5 == peer->msgauth.recv_seq);
        free(bp);
        free(bw);
    }
    PMIX_RELEASE(peer);
    close(sv[1]);

    /* what is refused, each on a connection that has taken two good ones */
    {
        uint8_t key[PRTE_OOB_TCP_MSGKEY_LEN];

        memset(key, 0xb2, sizeof(key)); // connected_peer's receive key
        len = tagged_message(wire, key, 2, payload, sizeof(payload));
        wire[PRTE_OOB_TCP_HDR_FIXED + 50] ^= 0x01;
        CHECK("a changed payload byte closes the connection", refused(wire, len, 2));
        wire[PRTE_OOB_TCP_HDR_FIXED + 50] ^= 0x01;
        wire[offsetof(prte_oob_tcp_hdr_t, tag) + 3] ^= 0x01;
        CHECK("and so does a changed header byte", refused(wire, len, 2));
        wire[offsetof(prte_oob_tcp_hdr_t, tag) + 3] ^= 0x01;
        wire[len - 1] ^= 0x80;
        CHECK("and a changed tag byte", refused(wire, len, 2));

        len = tagged_message(wire, key, 1, payload, sizeof(payload));
        CHECK("a message repeated closes it", refused(wire, len, 2));
        len = tagged_message(wire, key, 3, payload, sizeof(payload));
        CHECK("and one with another left out before it", refused(wire, len, 2));
        memset(key, 0xa1, sizeof(key)); // the send key: our own direction
        len = tagged_message(wire, key, 2, payload, sizeof(payload));
        CHECK("and one tagged in our own direction", refused(wire, len, 2));
        /* two whole untagged messages, back to back: room for both */
        {
            uint8_t two[2 * sizeof(wire)];

            len = tagged_message(two, NULL, 0, payload, sizeof(payload));
            len2 = tagged_message(two + len, NULL, 1, payload, sizeof(payload));
            CHECK("and two messages with no tags", refused(two, len + len2, 0));
        }
    }

    /* a connection that does not tag reads a message and then the next */
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], false);
    peer->established = true;
    len = tagged_message(wire, NULL, 0, payload, sizeof(payload));
    len2 = tagged_message(wire2, NULL, 1, payload, sizeof(payload));
    CHECK("wrote two", (ssize_t) len == write(sv[1], wire, len)
                           && (ssize_t) len2 == write(sv[1], wire2, len2));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("without tagging, a message is taken as before", took_message(peer, sv[0]));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("and the next one after it", took_message(peer, sv[0]) && 0 == peer->msgauth.recv_seq);
    PMIX_RELEASE(peer);
    close(sv[1]);

    prte_bootstrap_setup = false;
    if (6 < prte_rml_base.peer_epochs_size) {
        prte_rml_base.peer_epochs[6] = 0;
    }
    prte_event_base_free(prte_event_base);
    prte_event_base = save_base;
    *PRTE_PROC_MY_NAME = save_name;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_recv_checks_tags\n");
    }
    return failures;
}

/* An inbound connection cannot hold a descriptor for long, nor can many.
 *
 * Every connection that has not finished its handshake holds a descriptor,
 * and anything able to reach the port can open them.  With nothing to bound
 * that, idle connections used up every descriptor the daemon had - and the
 * listener that met EMFILE closed itself for good.  Now each is counted
 * against a limit overall and per address, and given a deadline.
 */
/* run the event loop until nothing is pending, for at most `secs` */
static void run_until_none_pending(int secs)
{
    int i;

    for (i = 0; i < secs * 100 && 0 < prte_oob_base.num_pending; i++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
        if (0 < prte_oob_base.num_pending) {
            usleep(10000);
        }
    }
}

/* a connected pair of loopback TCP sockets - what accept() really hands
 * over, socket options and all */
static bool tcp_pair(int sv[2])
{
    struct sockaddr_in sa;
    socklen_t slen = sizeof(sa);
    int ls;

    sv[0] = sv[1] = -1;
    ls = socket(AF_INET, SOCK_STREAM, 0);
    if (0 > ls) {
        return false;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (0 != bind(ls, (struct sockaddr *) &sa, sizeof(sa)) || 0 != listen(ls, 4)
        || 0 != getsockname(ls, (struct sockaddr *) &sa, &slen)) {
        close(ls);
        return false;
    }
    sv[1] = socket(AF_INET, SOCK_STREAM, 0);
    if (0 > sv[1] || 0 != connect(sv[1], (struct sockaddr *) &sa, sizeof(sa))) {
        close(ls);
        return false;
    }
    sv[0] = accept(ls, NULL, NULL);
    close(ls);
    return (0 <= sv[0]);
}

/* an ident from `origin`, giving boot epoch `epoch` and version `version` */
static size_t ident_from(char *out, pmix_rank_t origin, uint64_t epoch, const char *version)
{
    prte_oob_tcp_hdr_t hdr;
    uint16_t ack = htons(1);
    size_t vlen = strlen(version) + 1, hlen, len;

    memset(&hdr, 0, sizeof(hdr));
    hdr.origin = origin;
    hdr.dst = PRTE_PROC_MY_NAME->rank;
    hdr.type = MCA_OOB_TCP_IDENT;
    hdr.epoch = epoch;
    PRTE_OOB_TCP_HDR_LOAD_NSPACE(&hdr, PRTE_PROC_MY_NAME->nspace);
    hdr.nbytes = (uint32_t) (sizeof(ack) + vlen);
    hlen = PRTE_OOB_TCP_HDR_LEN(&hdr);
    MCA_OOB_TCP_HDR_HTON(&hdr);
    memcpy(out, &hdr, hlen);
    len = hlen;
    memcpy(out + len, &ack, sizeof(ack));
    len += sizeof(ack);
    memcpy(out + len, version, vlen);
    return len + vlen;
}

/* Dial us on a fresh connection as `rank`, prove it, and send an ident
 * giving `epoch` and `version`.  Returns what the listener made of the
 * ident; sv[0] is the socket it read, sv[1] ours. */
static int dial_as(int sv[2], pmix_rank_t rank, uint64_t epoch, const char *version)
{
    char wire[PMIX_MAX_NSLEN + 512];
    prte_oob_tcp_handshake_t hs;
    prte_oob_tcp_hdr_t hdr;
    bool proved;
    size_t len;
    int rc;

    memset(&hs, 0, sizeof(hs));
    if (!make_pair(sv)) {
        return PRTE_ERROR;
    }
    rc = authenticate(sv, &hs, rank, ANSWER_HONEST, &proved);
    if (PRTE_ERR_WOULD_BLOCK != rc || !proved) {
        prte_oob_tcp_handshake_clear(&hs);
        return PRTE_ERROR;
    }
    len = ident_from(wire, rank, epoch, version);
    if ((ssize_t) len != write(sv[1], wire, len)) {
        prte_oob_tcp_handshake_clear(&hs);
        return PRTE_ERROR;
    }
    rc = prte_oob_tcp_peer_recv_connect_ack(NULL, sv[0], &hs, &hdr);
    prte_oob_tcp_handshake_clear(&hs);
    return rc;
}

/* A rank we hold a working connection to that dials us again is refused,
 * and the working connection is left as it was.  The new connection is
 * taken only from a later instance of the daemon - a later boot epoch than
 * the one the working connection was made with - or once the working
 * connection's socket has failed.  A version mismatch is refused before any
 * of that is decided, so it neither disturbs the connection a rank has nor
 * leaves a peer behind for a rank that had none. */
static int test_live_connection_kept(void)
{
    int failures = 0, old[2], sv[2], rc;
    prte_event_base_t *save_base = prte_event_base;
    prte_oob_tcp_peer_t *peer;
    size_t npeers;

    /* a refusal that closes a peer posts to prte_event_base: give it one of
     * its own that nothing runs */
    prte_event_base = prte_event_base_create();
    CHECK("event base", NULL != prte_event_base);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;

    /* rank 3, which outranks us, is connected, made with epoch 50 */
    CHECK("socketpair", make_pair(old));
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 3);
    peer->sd = old[0];
    peer->state = MCA_OOB_TCP_CONNECTED;
    peer->established = true;
    peer->epoch = 50;
    pmix_list_append(&prte_oob_base.peers, &peer->super);

    rc = dial_as(sv, 3, 50, prte_version_string);
    CHECK("the same instance dialing again is refused",
          PRTE_ERR_CONNECTION_REFUSED == rc && !fd_is_open(sv[0]));
    CHECK("and its working connection kept",
          old[0] == peer->sd && MCA_OOB_TCP_CONNECTED == peer->state && fd_is_open(old[0])
              && 50 == peer->epoch);
    close(sv[1]);

    rc = dial_as(sv, 3, 49, prte_version_string);
    CHECK("so is an earlier instance", PRTE_ERR_CONNECTION_REFUSED == rc && !fd_is_open(sv[0]));
    CHECK("and the connection kept again",
          old[0] == peer->sd && MCA_OOB_TCP_CONNECTED == peer->state && fd_is_open(old[0]));
    close(sv[1]);

    rc = dial_as(sv, 3, 51, "0.0.0-not-this-build");
    CHECK("a later instance of another version is refused",
          PRTE_ERR_CONNECTION_REFUSED == rc && !fd_is_open(sv[0]));
    CHECK("before the connection is touched",
          old[0] == peer->sd && MCA_OOB_TCP_CONNECTED == peer->state && fd_is_open(old[0]));
    close(sv[1]);

    rc = dial_as(sv, 3, 51, prte_version_string);
    CHECK("a later instance replaces the connection",
          PRTE_SUCCESS == rc && sv[0] == peer->sd && 51 == peer->epoch);
    CHECK("whose socket is closed", !fd_is_open(old[0]));
    close(old[1]);

    /* the replacement is working, and then its far end goes away */
    peer->state = MCA_OOB_TCP_CONNECTED;
    old[0] = sv[0];
    old[1] = sv[1];
    close(old[1]);
    rc = dial_as(sv, 3, 51, prte_version_string);
    CHECK("a connection whose far end has closed is replaced",
          PRTE_SUCCESS == rc && sv[0] == peer->sd && !fd_is_open(old[0]));

    /* and the far end of that one goes away before we have answered it: the
     * connection it was to replace was working, so its loss is reported */
    close(sv[1]);
    watch_for_loss(peer);
    CHECK("a replacement that cannot be completed is not accepted",
          !prte_oob_tcp_peer_accept(peer));
    CHECK("and the loss of the connection is reported",
          loss_reported() && closed_it(peer, sv[0]));

    /* a rank we have no peer for, of another version */
    npeers = pmix_list_get_size(&prte_oob_base.peers);
    rc = dial_as(old, 5, 1, "0.0.0-not-this-build");
    CHECK("a new rank of another version is refused",
          PRTE_ERR_CONNECTION_REFUSED == rc && !fd_is_open(old[0]));
    CHECK("and leaves no peer behind",
          !peer_recorded(5) && npeers == pmix_list_get_size(&prte_oob_base.peers));
    close(old[1]);

    pmix_list_remove_item(&prte_oob_base.peers, &peer->super);
    PMIX_RELEASE(peer);
    prte_event_base_free(prte_event_base);
    prte_event_base = save_base;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_live_connection_kept\n");
    }
    return failures;
}

/* A daemon's peer is found by its exact name - a wildcard rank names no
 * peer - and is made from the contact URI fetched for it only if the URI
 * names it: the peer is made under the URI's name, so one naming another
 * rank, or a wildcard, would file this rank's messages under that one. */
static int test_peer_names_strict(void)
{
    int failures = 0;
    prte_oob_tcp_peer_t *two, *pr;
    pmix_proc_t name;
    size_t npeers;
    char other[] = "prte-test-dvm.2;tcp://10.0.0.1:1024";
    char wild[] = "prte-test-dvm.4294967294;tcp://10.0.0.1:1024";
    char mine[] = "prte-test-dvm.4;tcp://10.0.0.1:1024";

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    two = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&two->name, PRTE_PROC_MY_NAME->nspace, 2);
    pmix_list_append(&prte_oob_base.peers, &two->super);

    PMIX_LOAD_PROCID(&name, PRTE_PROC_MY_NAME->nspace, PMIX_RANK_WILDCARD);
    CHECK("a wildcard rank finds no peer", NULL == prte_oob_tcp_peer_lookup(&name));
    name.rank = 2;
    CHECK("an exact one finds its peer", two == prte_oob_tcp_peer_lookup(&name));

    npeers = pmix_list_get_size(&prte_oob_base.peers);
    name.rank = 4;
    CHECK("a URI for rank 4 naming rank 2 is refused",
          NULL == prte_oob_base_process_uri(other, &name));
    CHECK("and gives rank 2 no address", 0 == pmix_list_get_size(&two->addrs));
    CHECK("a URI for rank 4 naming a wildcard is refused",
          NULL == prte_oob_base_process_uri(wild, &name));
    CHECK("and neither makes a peer", npeers == pmix_list_get_size(&prte_oob_base.peers));
    pr = prte_oob_base_process_uri(mine, &name);
    CHECK("a URI naming rank 4 makes its peer",
          NULL != pr && PMIX_CHECK_PROCID_STRICT(&pr->name, &name));
    if (NULL != pr) {
        pmix_list_remove_item(&prte_oob_base.peers, &pr->super);
        PMIX_RELEASE(pr);
    }
    pmix_list_remove_item(&prte_oob_base.peers, &two->super);
    PMIX_RELEASE(two);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_peer_names_strict\n");
    }
    return failures;
}

/* A data message from `origin` to `dst`, untagged, with a few bytes */
static size_t ranked_message(uint8_t *out, pmix_rank_t origin, pmix_rank_t dst)
{
    prte_oob_tcp_hdr_t hdr;
    size_t n = PRTE_OOB_TCP_HDR_FIXED;

    memset(&hdr, 0, sizeof(hdr));
    hdr.origin = origin;
    hdr.dst = dst;
    hdr.type = MCA_OOB_TCP_USER;
    hdr.tag = 7;
    hdr.nbytes = 8;
    MCA_OOB_TCP_HDR_HTON(&hdr);
    memcpy(out, &hdr, n);
    memset(out + n, 0x11, 8);
    return n + 8;
}

/* Every message is from one daemon to another, so a header naming a
 * sentinel rank at either end closes the connection: a wildcard origin
 * would match a receive posted for any one daemon, and a wildcard
 * destination would be taken as addressed to us. */
static int test_recv_refuses_sentinel_ranks(void)
{
    int failures = 0, sv[2], i;
    uint8_t wire[PRTE_OOB_TCP_HDR_FIXED + 8];
    prte_event_base_t *save_base = prte_event_base;
    bool save_boot = prte_bootstrap_setup;
    prte_oob_tcp_peer_t *peer;
    pmix_rank_t ranks[3][2] = {{PMIX_RANK_WILDCARD, 0}, {6, PMIX_RANK_WILDCARD},
                               {PMIX_RANK_INVALID, 0}};
    size_t len;

    prte_event_base = prte_event_base_create();
    CHECK("event base", NULL != prte_event_base);
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    prte_bootstrap_setup = false;

    for (i = 0; i < 3; i++) {
        CHECK("socketpair", make_pair(sv));
        peer = connected_peer(sv[0], false);
        peer->established = true;
        len = ranked_message(wire, ranks[i][0], ranks[i][1]);
        CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
        watch_for_loss(peer);
        prte_oob_tcp_recv_handler(sv[0], 0, peer);
        CHECK("and its loss is reported", loss_reported());
        CHECK(0 == i ? "a wildcard origin closes the connection"
                     : (1 == i ? "a wildcard destination closes the connection"
                               : "an invalid origin closes the connection"),
              closed_it(peer, sv[0]));
        PMIX_RELEASE(peer);
        close(sv[1]);
    }
    /* and an ordinary one is taken */
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], false);
    peer->established = true;
    len = ranked_message(wire, 6, 0);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("a message between two daemons is taken", took_message(peer, sv[0]));
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);

    prte_bootstrap_setup = save_boot;
    prte_event_base_free(prte_event_base);
    prte_event_base = save_base;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_recv_refuses_sentinel_ranks\n");
    }
    return failures;
}

static int test_pending_handshakes_bounded(void)
{
    int failures = 0, sv[4][2], i;
    struct sockaddr_in a, b;
    int save_max = prte_oob_base.max_pending;
    int save_host = prte_oob_base.max_pending_per_host;
    int save_tmo = prte_oob_base.handshake_timeout;
    prte_event_base_t *save_base = prte_event_base;

    /* The accept path arms its events on the main base, and this test runs
     * that base.  Give it one of its own, so that what it runs is only what
     * it armed - not whatever an earlier test left queued there. */
    prte_event_base = prte_event_base_create();
    CHECK("event base", NULL != prte_event_base);

    /* two hosts: loopback addresses are all one host (see the end) */
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x0a000001);
    a.sin_port = htons(40000);
    b = a;
    b.sin_addr.s_addr = htonl(0x0a000002);

    CHECK("nothing pending to begin with", 0 == prte_oob_base.num_pending);

    /* at most three in all, and two from any one address */
    prte_oob_base.max_pending = 3;
    prte_oob_base.max_pending_per_host = 2;
    prte_oob_base.handshake_timeout = 0;
    for (i = 0; i < 4; i++) {
        CHECK("tcp pair", tcp_pair(sv[i]));
    }
    prte_oob_accept_connection(sv[0][0], (struct sockaddr *) &a);
    prte_oob_accept_connection(sv[1][0], (struct sockaddr *) &a);
    CHECK("two from one address are taken", 2 == prte_oob_base.num_pending
          && fd_is_open(sv[0][0]) && fd_is_open(sv[1][0]));
    fprintf(stdout, "-- the next case is refused; the message it prints is expected --\n");
    prte_oob_accept_connection(sv[2][0], (struct sockaddr *) &a);
    CHECK("a third from the same address is not", 2 == prte_oob_base.num_pending
          && !fd_is_open(sv[2][0]));
    prte_oob_accept_connection(sv[3][0], (struct sockaddr *) &b);
    CHECK("one from another address is", 3 == prte_oob_base.num_pending && fd_is_open(sv[3][0]));
    close(sv[2][1]);
    CHECK("tcp pair", tcp_pair(sv[2]));
    prte_oob_accept_connection(sv[2][0], (struct sockaddr *) &b);
    CHECK("and none past the overall limit", 3 == prte_oob_base.num_pending
          && !fd_is_open(sv[2][0]));
    close(sv[2][1]);

    /* a connection that goes away gives its place back */
    for (i = 0; i < 4; i++) {
        if (2 != i) {
            close(sv[i][1]);
        }
    }
    run_until_none_pending(5);
    CHECK("closed connections are released", 0 == prte_oob_base.num_pending
          && 0 == pmix_list_get_size(&prte_oob_base.pending_hosts));

    /* and one that just sits there is dropped at its deadline */
    prte_oob_base.handshake_timeout = 1;
    CHECK("tcp pair", tcp_pair(sv[0]));
    prte_oob_accept_connection(sv[0][0], (struct sockaddr *) &a);
    CHECK("an idle connection is taken", 1 == prte_oob_base.num_pending);
    run_until_none_pending(5);
    CHECK("and dropped at its deadline", 0 == prte_oob_base.num_pending
          && !fd_is_open(sv[0][0]));
    close(sv[0][1]);

    /* The listener thread takes a connection's place as accept() returns,
     * before the descriptor waits for the main thread, and the main thread
     * does not count it again.  Counting only when the main thread took it
     * up let descriptors pile up in between without limit. */
    prte_oob_base.handshake_timeout = 0;
    prte_oob_base.max_pending = 2;
    prte_oob_base.max_pending_per_host = 0;
    CHECK("a place is reserved", prte_oob_tcp_pending_reserve((struct sockaddr *) &a));
    CHECK("and another", prte_oob_tcp_pending_reserve((struct sockaddr *) &b));
    CHECK("both are counted", 2 == prte_oob_base.num_pending);
    fprintf(stdout, "-- the next case is refused; the message it prints is expected --\n");
    CHECK("none past the limit", !prte_oob_tcp_pending_reserve((struct sockaddr *) &a)
          && 2 == prte_oob_base.num_pending);
    CHECK("tcp pair", tcp_pair(sv[0]));
    CHECK("tcp pair", tcp_pair(sv[1]));
    prte_oob_accept_reserved(sv[0][0], (struct sockaddr *) &a, true);
    prte_oob_accept_reserved(sv[1][0], (struct sockaddr *) &b, true);
    CHECK("reserved connections are taken without being counted twice",
          2 == prte_oob_base.num_pending && fd_is_open(sv[0][0]) && fd_is_open(sv[1][0]));
    close(sv[0][1]);
    close(sv[1][1]);
    run_until_none_pending(5);
    CHECK("and give their places back", 0 == prte_oob_base.num_pending);

    /* Every address in 127.0.0.0/8 is this host, and a local process may
     * connect from any of them - so they are one host to the per-host count,
     * which otherwise did not limit a local process at all */
    {
        struct sockaddr_in l1 = a, l2 = a;

        l1.sin_addr.s_addr = htonl(0x7f000001);
        l2.sin_addr.s_addr = htonl(0x7f0a0b0c);
        prte_oob_base.max_pending = 8;
        prte_oob_base.max_pending_per_host = 1;
        CHECK("tcp pair", tcp_pair(sv[0]));
        CHECK("tcp pair", tcp_pair(sv[1]));
        CHECK("tcp pair", tcp_pair(sv[2]));
        prte_oob_accept_connection(sv[0][0], (struct sockaddr *) &l1);
        fprintf(stdout, "-- the next case is refused; the message it prints is expected --\n");
        prte_oob_accept_connection(sv[1][0], (struct sockaddr *) &l2);
        CHECK("another loopback address counts as the same host",
              1 == prte_oob_base.num_pending && !fd_is_open(sv[1][0]));
        prte_oob_accept_connection(sv[2][0], (struct sockaddr *) &a);
        CHECK("an address off this host does not", 2 == prte_oob_base.num_pending
              && fd_is_open(sv[2][0]));
        for (i = 0; i < 3; i++) {
            close(sv[i][1]);
        }
        run_until_none_pending(5);
        CHECK("loopback ones given back", 0 == prte_oob_base.num_pending);
    }

#if PRTE_ENABLE_IPV6
    /* One host may hold any address in its IPv6 prefix, so the per-host
     * count is of the prefix (a /64 unless prte_oob_pending_ipv6_prefix
     * says otherwise), not of the full address. */
    {
        struct sockaddr_in6 c, d, e;
        int save_prefix = prte_oob_base.pending_ipv6_prefix;

        memset(&c, 0, sizeof(c));
        c.sin6_family = AF_INET6;
        c.sin6_port = htons(40000);
        inet_pton(AF_INET6, "2001:db8:1:2::1", &c.sin6_addr);
        d = c;
        inet_pton(AF_INET6, "2001:db8:1:2:ffff::7", &d.sin6_addr);
        e = c;
        inet_pton(AF_INET6, "2001:db8:1:3::1", &e.sin6_addr);
        prte_oob_base.max_pending = 8;
        prte_oob_base.max_pending_per_host = 1;
        prte_oob_base.pending_ipv6_prefix = 64;
        for (i = 0; i < 3; i++) {
            CHECK("tcp pair", tcp_pair(sv[i]));
        }
        prte_oob_accept_connection(sv[0][0], (struct sockaddr *) &c);
        fprintf(stdout, "-- the next case is refused; the message it prints is expected --\n");
        prte_oob_accept_connection(sv[1][0], (struct sockaddr *) &d);
        CHECK("another address in the same /64 counts as the same host",
              1 == prte_oob_base.num_pending && !fd_is_open(sv[1][0]));
        prte_oob_accept_connection(sv[2][0], (struct sockaddr *) &e);
        CHECK("one in another /64 does not", 2 == prte_oob_base.num_pending
              && fd_is_open(sv[2][0]));
        close(sv[1][1]);
        prte_oob_base.pending_ipv6_prefix = 128;
        CHECK("tcp pair", tcp_pair(sv[1]));
        prte_oob_accept_connection(sv[1][0], (struct sockaddr *) &d);
        CHECK("with a /128, each address is its own host", 3 == prte_oob_base.num_pending
              && fd_is_open(sv[1][0]));
        for (i = 0; i < 3; i++) {
            close(sv[i][1]);
        }
        run_until_none_pending(5);
        CHECK("all given back", 0 == prte_oob_base.num_pending
              && 0 == pmix_list_get_size(&prte_oob_base.pending_hosts));
        prte_oob_base.pending_ipv6_prefix = save_prefix;
    }
#endif

    prte_oob_base.max_pending = save_max;
    prte_oob_base.max_pending_per_host = save_host;
    prte_oob_base.handshake_timeout = save_tmo;
    prte_event_base_free(prte_event_base);
    prte_event_base = save_base;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_pending_handshakes_bounded\n");
    }
    return failures;
}

/* A blocking send on a socket that takes nothing more gives up at the
 * handshake deadline. It used to retry send() at once, for as long as the
 * peer did not read, holding the progress thread the whole time. */
static int test_send_blocking_gives_up(void)
{
    int failures = 0, sv[2], flags, sz = 4096;
    int save_tmo = prte_oob_base.handshake_timeout;
    char block[4096], small[64];
    struct timeval t0, t1;
    long ms;
    ssize_t n;

    CHECK("socketpair", 0 == socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    (void) setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    (void) setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    flags = fcntl(sv[0], F_GETFL);
    (void) fcntl(sv[0], F_SETFL, flags | O_NONBLOCK);
    memset(block, 'x', sizeof(block));
    memset(small, 'y', sizeof(small));

    /* room to send: it all goes */
    CHECK("a send with room completes",
          PRTE_SUCCESS == prte_oob_tcp_peer_send_blocking(sv[0], small, sizeof(small)));

    /* fill it until it takes nothing, and nobody reads */
    do {
        n = send(sv[0], block, sizeof(block), 0);
    } while (0 < n);
    prte_oob_base.handshake_timeout = 1;
    fprintf(stdout, "-- the next case gives up; the message it prints is expected --\n");
    gettimeofday(&t0, NULL);
    CHECK("a send to a peer that reads nothing gives up",
          PRTE_ERR_UNREACH == prte_oob_tcp_peer_send_blocking(sv[0], small, sizeof(small)));
    gettimeofday(&t1, NULL);
    ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_usec - t0.tv_usec) / 1000L;
    CHECK("...at its deadline", 900 <= ms && ms < 5000);
    prte_oob_base.handshake_timeout = save_tmo;
    close(sv[0]);
    close(sv[1]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_send_blocking_gives_up\n");
    }
    return failures;
}

/* Fail `n` handshake sends, and count the lines that puts on stderr.  Says in
 * `last` whether one of them was the notice that there will be no more. */
static int failed_send_lines(int n, bool *last)
{
    char line[1024], small[64];
    int sv[2], save, i, lines = 0;
    FILE *fp;

    *last = false;
    memset(small, 'y', sizeof(small));
    fp = tmpfile();
    if (NULL == fp || !tcp_pair(sv)) {
        return -1;
    }
    prte_oob_tcp_set_socket_options(sv[0]);
    /* so that the first send fails, and not only one after a reset is in */
    shutdown(sv[0], SHUT_WR);
    fflush(stderr);
    save = dup(STDERR_FILENO);
    dup2(fileno(fp), STDERR_FILENO);
    for (i = 0; i < n; i++) {
        (void) prte_oob_tcp_peer_send_blocking(sv[0], small, sizeof(small));
    }
    fflush(stderr);
    dup2(save, STDERR_FILENO);
    close(save);
    close(sv[0]);
    close(sv[1]);
    rewind(fp);
    while (NULL != fgets(line, sizeof(line), fp)) {
        if (NULL != strstr(line, "cannot send a connection handshake")) {
            ++lines;
        }
        if (NULL != strstr(line, "any more are reported only at verbose level")) {
            *last = true;
        }
    }
    fclose(fp);
    return lines;
}

/* Whatever connects to the port and leaves makes a handshake send fail, so
 * only the first few are reported, the last of them saying so. */
static int test_failed_sends_go_quiet(void)
{
    int failures = 0, lines;
    bool last;

    lines = failed_send_lines(20, &last);
    CHECK("the first few failures are reported", 0 < lines && 8 >= lines);
    CHECK("and that there will be no more", last);
    CHECK("the rest are not", 0 == failed_send_lines(20, &last));

    if (0 == failures) {
        fprintf(stdout, "PASSED test_failed_sends_go_quiet\n");
    }
    return failures;
}

/* A write to a connection the far end has closed fails, and raises no signal.
 *
 * SIGPIPE names no connection, so nothing useful can be done with one.  The
 * failed write already says everything its caller needs. */
static volatile sig_atomic_t sigpipes = 0;
static void count_sigpipe(int sig)
{
    PRTE_HIDE_UNUSED_PARAMS(sig);
    sigpipes++;
}

static int test_closed_connection_raises_no_signal(void)
{
    int failures = 0, sv[2], i;
    struct sigaction act, save;
    uint8_t payload[100];
    prte_oob_tcp_peer_t *peer;

    memset(&act, 0, sizeof(act));
    act.sa_handler = count_sigpipe;
    sigemptyset(&act.sa_mask);
    sigaction(SIGPIPE, &act, &save);
    memset(payload, 'z', sizeof(payload));

    /* the signal is there to be had on this platform */
    CHECK("socketpair", make_pair(sv));
    close(sv[1]);
    CHECK("a plain write fails", 0 > write(sv[0], payload, sizeof(payload)));
    CHECK("and raises SIGPIPE", 1 == sigpipes);
    close(sv[0]);
    sigpipes = 0;

    /* a handshake message */
    CHECK("socketpair", make_pair(sv));
    prte_oob_tcp_set_socket_options(sv[0]);
    close(sv[1]);
    for (i = 0; i < 2; i++) {
        CHECK("a handshake send to a closed connection fails",
              PRTE_ERR_UNREACH == prte_oob_tcp_peer_send_blocking(sv[0], payload, sizeof(payload)));
    }
    CHECK("and raises nothing", 0 == sigpipes);
    close(sv[0]);

    /* a message on an established connection; the failed write closes it */
    CHECK("socketpair", make_pair(sv));
    prte_oob_tcp_set_socket_options(sv[0]);
    close(sv[1]);
    peer = connected_peer(sv[0], true);
    peer->established = true;
    peer->evbase = prte_event_base;
    peer->send_msg = relay_send(payload, sizeof(payload));
    prte_oob_tcp_send_handler(sv[0], 0, peer);
    CHECK("a failed message send closes the connection", MCA_OOB_TCP_CLOSED == peer->state);
    CHECK("and raises nothing", 0 == sigpipes);
    PMIX_RELEASE(peer);

    sigaction(SIGPIPE, &save, NULL);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_closed_connection_raises_no_signal\n");
    }
    return failures;
}

/* A connection attempt that has been overtaken must not dial.
 *
 * prte_oob_tcp_peer_try_connect can run long after it was scheduled - a retry
 * waits on a timer - and by then the peer may have connected by dialing us.
 * Carrying on closed the socket that live connection was using.  Everything
 * that schedules an attempt sets CONNECTING first, so any other state means
 * the attempt is stale.  (The reachability stub is here so that, were the
 * guard missing, the test would see the socket closed rather than crash on a
 * framework a unit test never opens.)
 */
static prte_reachable_t *no_route(pmix_list_t *local_ifs, pmix_list_t *remote_ifs)
{
    PRTE_HIDE_UNUSED_PARAMS(local_ifs, remote_ifs);
    return NULL;
}

static int test_stale_attempt_does_not_dial(void)
{
    int failures = 0, sv[2];
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_conn_op_t *op;
    prte_reachable_base_module_reachable_fn_t save = prte_reachable.reachable;

    prte_reachable.reachable = no_route;
    CHECK("socketpair", make_pair(sv));

    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 5);
    peer->sd = sv[0];
    peer->state = MCA_OOB_TCP_CONNECTED;
    peer->established = true;

    op = PMIX_NEW(prte_oob_tcp_conn_op_t);
    op->peer = peer;
    prte_oob_tcp_peer_try_connect(-1, 0, op);

    CHECK("the connected peer kept its socket", sv[0] == peer->sd);
    CHECK("which is still open", fd_is_open(sv[0]));
    CHECK("and it is still connected", MCA_OOB_TCP_CONNECTED == peer->state);

    /* the socket is ours to close, not the peer's */
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);
    prte_reachable.reachable = save;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_stale_attempt_does_not_dial\n");
    }
    return failures;
}

/* A message for a peer that is not connected is on the peer when the call that
 * queued it returns.
 *
 * It was posted to the peer's own base, and the attempt to connect runs on the
 * main one.  One that failed at once took back what was queued before the
 * message was there, and the message was neither sent nor failed.
 */
static int test_pending_send_queued_at_once(void)
{
    int failures = 0;
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_send_t *snd;
    prte_rml_send_t *msg;
    prte_event_base_t *worker = prte_event_base_create();

    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 6);
    peer->sd = -1;
    peer->state = MCA_OOB_TCP_UNCONNECTED;
    /* a base of its own that has not run yet */
    peer->evbase = worker;

    snd = queued_send(peer);
    msg = snd->msg;
    snd->msg = NULL;
    PMIX_RELEASE(snd);

    completed_sends = 0;
    last_send_status = PRTE_SUCCESS;
    MCA_OOB_TCP_QUEUE_PENDING(msg, peer);
    CHECK("the message is on the peer at once", NULL != peer->send_msg);

    /* so giving up on the peer finds it. There is no main base here for a
     * completion to be posted to, so have it run in place */
    peer->evbase = prte_event_base;
    prte_oob_tcp_peer_close(peer);
    CHECK("and is failed when the peer is given up on",
          1 == completed_sends && PRTE_SUCCESS != last_send_status);
    prte_event_loop(worker, PRTE_EVLOOP_NONBLOCK);
    CHECK("with nothing left behind", NULL == peer->send_msg);

    PMIX_RELEASE(peer);
    prte_event_base_free(worker);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_pending_send_queued_at_once\n");
    }
    return failures;
}

/* A connection we open has a deadline for its handshake too.
 *
 * Only inbound connections had one.  Whatever accepted a dial we made - at
 * the port of a daemon that had gone, or not yet started - could hold it
 * open and send nothing, and since the read event fires only when bytes or a
 * close arrive, nothing ever gave up on it: the peer's messages queued
 * behind it for good.  Now the dial is a failed address once
 * prte_oob_handshake_timeout runs out, and the peer moves on.
 */
static int test_outbound_handshake_deadline(void)
{
    int failures = 0, sv[2], i;
    int save_tmo = prte_oob_base.handshake_timeout;
    bool save_fin = prte_finalizing;
    prte_event_base_t *save_base = prte_event_base;
    prte_reachable_base_module_reachable_fn_t save = prte_reachable.reachable;
    prte_oob_tcp_peer_t *peer;

    /* what runs is only what this test armed; and giving up on the peer
     * once its last address has failed is not this test's business */
    prte_event_base = prte_event_base_create();
    CHECK("event base", NULL != prte_event_base);
    prte_reachable.reachable = no_route;
    prte_finalizing = true;

    /* no deadline when the timeout is off */
    prte_oob_base.handshake_timeout = 0;
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    prte_oob_tcp_peer_arm_deadline(peer);
    CHECK("a zero timeout arms nothing", !peer->hs_deadline_active);
    PMIX_RELEASE(peer);

    /* a dial answered by silence */
    prte_oob_base.handshake_timeout = 1;
    CHECK("socketpair", make_pair(sv));
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 7);
    peer->sd = sv[0];
    peer->state = MCA_OOB_TCP_CONNECT_ACK;
    prte_oob_tcp_peer_arm_deadline(peer);
    CHECK("the deadline is armed", peer->hs_deadline_active);
    fprintf(stdout, "-- the next case gives up on a peer; the message it prints is expected --\n");
    for (i = 0; i < 500 && fd_is_open(sv[0]); i++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
        if (fd_is_open(sv[0])) {
            usleep(10000);
        }
    }
    CHECK("a dial nobody answers is dropped at its deadline", !fd_is_open(sv[0]));
    CHECK("...as a failed attempt, not a live connection",
          MCA_OOB_TCP_CONNECT_ACK != peer->state && MCA_OOB_TCP_CONNECTED != peer->state);
    CHECK("...and the deadline is spent", !peer->hs_deadline_active);
    close(sv[1]);

    prte_event_base_free(prte_event_base);
    prte_event_base = save_base;
    PMIX_RELEASE(peer);

    /* reaching CONNECTED stops the clock */
    prte_oob_base.handshake_timeout = 30;
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    peer->state = MCA_OOB_TCP_CONNECT_ACK;
    prte_oob_tcp_peer_arm_deadline(peer);
    prte_oob_tcp_peer_disarm_deadline(peer);
    CHECK("disarming stops the clock", !peer->hs_deadline_active);
    PMIX_RELEASE(peer);

    prte_oob_base.handshake_timeout = save_tmo;
    prte_finalizing = save_fin;
    prte_reachable.reachable = save;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_outbound_handshake_deadline\n");
    }
    return failures;
}

/* A nack is a promise to connect, and the promise has a deadline.
 *
 * When two daemons dial each other at once the higher-ranked one answers the
 * other's dial with a nack and finishes its own.  The nacked end closes its
 * socket and waits.  If the far end exits before its dial arrives there is no
 * socket left to report that, and the wait had no end: the peer sat
 * UNCONNECTED with its messages queued.  A daemon whose lifeline that peer was
 * outlived the DVM.
 */
static int test_nacked_dial_deadline(void)
{
    int failures = 0, sv[2], i, rc;
    int save_tmo = prte_oob_base.handshake_timeout;
    bool save_fin = prte_finalizing;
    prte_event_base_t *save_base = prte_event_base;
    prte_reachable_base_module_reachable_fn_t save = prte_reachable.reachable;
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_hdr_t hdr;
    char wire[PMIX_MAX_NSLEN + 512];
    uint16_t nack = htons(0);
    size_t len;

    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    prte_event_base = prte_event_base_create();
    CHECK("event base", NULL != prte_event_base);
    prte_reachable.reachable = no_route;
    prte_finalizing = true;
    prte_oob_base.handshake_timeout = 1;

    /* a dial that has authenticated and sent its IDENT, with a message
     * waiting on it */
    CHECK("socketpair", make_pair(sv));
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 6);
    peer->sd = sv[0];
    peer->state = MCA_OOB_TCP_CONNECT_ACK;
    peer->hshake.auth.phase = PRTE_OOB_TCP_AUTH_DONE;
    peer->hshake.auth.rank = 6;
    peer->send_msg = queued_send(peer);
    completed_sends = 0;
    last_send_status = PRTE_SUCCESS;
    prte_oob_tcp_peer_arm_deadline(peer);

    /* the far end nacks it */
    memset(&hdr, 0, sizeof(hdr));
    hdr.origin = 6;
    hdr.dst = PRTE_PROC_MY_NAME->rank;
    hdr.type = MCA_OOB_TCP_IDENT;
    PRTE_OOB_TCP_HDR_LOAD_NSPACE(&hdr, PRTE_PROC_MY_NAME->nspace);
    hdr.nbytes = sizeof(nack);
    len = PRTE_OOB_TCP_HDR_LEN(&hdr);
    MCA_OOB_TCP_HDR_HTON(&hdr);
    memcpy(wire, &hdr, len);
    memcpy(wire + len, &nack, sizeof(nack));
    len += sizeof(nack);
    CHECK("wrote it", (ssize_t) len == write(sv[1], wire, len));
    rc = prte_oob_tcp_peer_recv_connect_ack(peer, sv[0], &peer->hshake, NULL);
    CHECK("the nack is taken", PRTE_ERR_UNREACH == rc);
    CHECK("our socket is gone", 0 > peer->sd && !fd_is_open(sv[0]));
    CHECK("we wait for the far end's dial", MCA_OOB_TCP_UNCONNECTED == peer->state);
    CHECK("...with the message still queued", 0 == completed_sends && NULL != peer->send_msg);
    CHECK("...and a clock on the wait", peer->hs_deadline_active);

    /* ...which never comes */
    fprintf(stdout, "-- the next case gives up on a peer; the message it prints is expected --\n");
    for (i = 0; i < 500 && 0 == completed_sends; i++) {
        prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
        if (0 == completed_sends) {
            usleep(10000);
        }
    }
    CHECK("the wait ends, and the message is failed",
          1 == completed_sends && PRTE_SUCCESS != last_send_status);
    CHECK("...with the peer reported unreachable", MCA_OOB_TCP_FAILED == peer->state);
    close(sv[1]);

    prte_event_base_free(prte_event_base);
    prte_event_base = save_base;
    PMIX_RELEASE(peer);
    prte_oob_base.handshake_timeout = save_tmo;
    prte_finalizing = save_fin;
    prte_reachable.reachable = save;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_nacked_dial_deadline\n");
    }
    return failures;
}

/*
 * The interfaces prte_oob_open selects, and the sockets it listens on.
 *
 * Two things were wrong here, and a user confining a single-node job to
 * loopback met both.  Loopback was discarded before the include list was
 * consulted, whenever the host had any other interface - so an include list
 * naming only the loopback interface left nothing, and the DVM refused to
 * start.  And the listener was bound to the wildcard address regardless of
 * what had been selected, so an excluded interface - every external one, in
 * that case - still accepted connections.
 *
 * These drive prte_oob_open for real, with real sockets, as the DVM master;
 * prte_oob_close then tears the listen thread down again.
 */
static bool find_loopback_ipv4(char *name, int namelen, char *addr, size_t addrlen)
{
    pmix_pif_t *ifp;

    PMIX_LIST_FOREACH(ifp, &pmix_if_list, pmix_pif_t)
    {
        if (AF_INET != ((struct sockaddr *) &ifp->if_addr)->sa_family ||
            !(ifp->if_flags & IFF_LOOPBACK)) {
            continue;
        }
        if (NULL == inet_ntop(AF_INET, &((struct sockaddr_in *) &ifp->if_addr)->sin_addr,
                              addr, addrlen)) {
            continue;
        }
        if (PMIX_SUCCESS != pmix_ifkindextoname(ifp->if_kernel_index, name, namelen)) {
            continue;
        }
        return true;
    }
    return false;
}

/* every listener is bound to an address we advertise - never the wildcard -
 * and all listeners of a family share the one port the URI carries */
static int check_listeners(const char *label)
{
    int failures = 0;
    prte_oob_tcp_listener_t *listener;
    char addr[INET6_ADDRSTRLEN], lbl[256];
    char **conns;
    int port4 = -1, port6 = -1, *port;

    CHECK(label, 0 < pmix_list_get_size(&prte_oob_base.listeners));
    PMIX_LIST_FOREACH(listener, &prte_oob_base.listeners, prte_oob_tcp_listener_t)
    {
        if (listener->tcp6) {
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *) &listener->addr)->sin6_addr,
                      addr, sizeof(addr));
            conns = prte_oob_base.ipv6conns;
            port = &port6;
        } else {
            inet_ntop(AF_INET, &((struct sockaddr_in *) &listener->addr)->sin_addr,
                      addr, sizeof(addr));
            conns = prte_oob_base.ipv4conns;
            port = &port4;
        }
        snprintf(lbl, sizeof(lbl), "%s: listener on %s is advertised", label, addr);
        CHECK(lbl, 0 < count_matches(conns, addr));
        snprintf(lbl, sizeof(lbl), "%s: listener on %s is not the wildcard", label, addr);
        CHECK(lbl, 0 != strcmp(addr, "0.0.0.0") && 0 != strcmp(addr, "::"));
        if (0 > *port) {
            *port = listener->port;
        }
        snprintf(lbl, sizeof(lbl), "%s: listener on %s shares its family's port", label, addr);
        CHECK(lbl, *port == listener->port);
    }
    if (0 <= port4) {
        snprintf(lbl, sizeof(lbl), "%s: one IPv4 port advertised", label);
        CHECK(lbl, 1 == PMIx_Argv_count(prte_oob_base.ipv4ports) &&
                   port4 == atoi(prte_oob_base.ipv4ports[0]));
    }
    return failures;
}

static int test_listeners_bound_to_selection(void)
{
    int failures = 0, rc;

    rc = prte_oob_open();
    CHECK("default open", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc) {
        failures += check_listeners("default");
    }
    prte_oob_close();
    /* the address lists are freed, and nothing is left pointing at them */
    CHECK("closing clears the address lists",
          NULL == prte_oob_base.ipv4conns && NULL == prte_oob_base.ipv4ports
              && NULL == prte_oob_base.ipv4masks && NULL == prte_oob_base.ipv6masks);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_listeners_bound_to_selection\n");
    }
    return failures;
}

/* is there a non-loopback IPv4 interface, and the names of every
 * non-loopback interface as an exclude list */
static bool have_other_ipv4_interface(void)
{
    pmix_pif_t *ifp;

    PMIX_LIST_FOREACH(ifp, &pmix_if_list, pmix_pif_t)
    {
        if (AF_INET == ((struct sockaddr *) &ifp->if_addr)->sa_family &&
            !(ifp->if_flags & IFF_LOOPBACK)) {
            return true;
        }
    }
    return false;
}

static char *all_but_loopback(void)
{
    pmix_pif_t *ifp;
    char **names = NULL, *str;

    PMIX_LIST_FOREACH(ifp, &pmix_if_list, pmix_pif_t)
    {
        if (!(ifp->if_flags & IFF_LOOPBACK)) {
            PMIx_Argv_append_unique_nosize(&names, ifp->if_name);
        }
    }
    str = PMIx_Argv_join(names, ',');
    PMIx_Argv_free(names);
    return str;
}

static int test_loopback_include_honored(void)
{
    int failures = 0, rc;
    char loname[IF_NAMESIZE], loaddr[INET_ADDRSTRLEN];
    char *save_include = prte_if_include;
    prte_oob_tcp_listener_t *listener;
    char addr[INET_ADDRSTRLEN];
    prte_proc_type_t save_type = prte_process_info.proc_type;

    if (!find_loopback_ipv4(loname, sizeof(loname), loaddr, sizeof(loaddr))) {
        fprintf(stdout, "SKIPPED test_loopback_include_honored (no IPv4 loopback)\n");
        return 0;
    }

    /* the master takes loopback when it is all the user asked for */
    prte_if_include = strdup(loname);
    rc = prte_oob_open();
    CHECK("loopback-only include opens", PRTE_SUCCESS == rc);
    if (PRTE_SUCCESS == rc) {
        CHECK("only loopback advertised", 1 == PMIx_Argv_count(prte_oob_base.ipv4conns) &&
                                          0 == strcmp(loaddr, prte_oob_base.ipv4conns[0]));
        CHECK("masks match addresses", 1 == PMIx_Argv_count(prte_oob_base.ipv4masks));
        failures += check_listeners("loopback");
        /* where IPv6 is enabled, naming the interface selects its IPv6
         * loopback address too - but nothing else */
        PMIX_LIST_FOREACH(listener, &prte_oob_base.listeners, prte_oob_tcp_listener_t)
        {
            if (listener->tcp6) {
                CHECK("IPv6 listener bound to loopback",
                      IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6 *) &listener->addr)->sin6_addr));
            } else {
                inet_ntop(AF_INET, &((struct sockaddr_in *) &listener->addr)->sin_addr,
                          addr, sizeof(addr));
                CHECK("IPv4 listener bound to loopback", 0 == strcmp(loaddr, addr));
            }
        }
    }
    prte_oob_close();
    free(prte_if_include);

    /* an exclude list is not a request for loopback: one that leaves nothing
     * else must still fail here, rather than start a DVM whose remote daemons
     * are handed an address they cannot use */
    if (have_other_ipv4_interface()) {
        fprintf(stdout, "-- the next case excludes every other interface;"
                        " the error it prints is expected --\n");
        prte_if_include = NULL;
        prte_if_exclude = all_but_loopback();
        rc = prte_oob_open();
        CHECK("exclude leaving only loopback refused", PRTE_ERR_NOT_AVAILABLE == rc);
        prte_oob_close();
        free(prte_if_exclude);
        prte_if_exclude = NULL;
    }

    /* ...and a daemon never does: nothing on another node could reach it */
    fprintf(stdout, "-- the next case refuses a loopback-only daemon;"
                    " the error it prints is expected --\n");
    prte_process_info.proc_type = PRTE_PROC_DAEMON;
    prte_if_include = strdup(loname);
    rc = prte_oob_open();
    CHECK("daemon refuses loopback-only", PRTE_ERR_NOT_AVAILABLE == rc);
    CHECK("daemon advertises nothing", NULL == prte_oob_base.ipv4conns);
    prte_oob_close();
    free(prte_if_include);
    prte_process_info.proc_type = save_type;
    prte_if_include = save_include;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_loopback_include_honored\n");
    }
    return failures;
}

/* ---------------------------------------------------------------------
 * Messages longer than a fragment.
 *
 * Each test lowers prte_oob_tcp_frag_size to FRAG_TEST bytes, so that a
 * message of a few KB goes out as a FRAG_START and its FRAGs, and puts it
 * back before returning.
 * --------------------------------------------------------------------- */
#define FRAG_TEST 1000

/* a send of `plen` bytes from us to rank 0 - ourselves, as the receiving
 * end of the pair sees it - sized the way the queueing macros size one */
static prte_oob_tcp_send_t *sized_send(const uint8_t *payload, size_t plen)
{
    prte_oob_tcp_send_t *snd = PMIX_NEW(prte_oob_tcp_send_t);

    snd->hdr.origin = 6;
    snd->hdr.dst = PRTE_PROC_MY_NAME->rank;
    snd->hdr.type = MCA_OOB_TCP_USER;
    snd->hdr.tag = 7;
    snd->hdr.seq_num = 9;
    snd->hdr.epoch = 1;
    prte_oob_tcp_send_size(snd, plen);
    MCA_OOB_TCP_HDR_HTON(&snd->hdr);
    if (0 < plen) {
        snd->data = malloc(plen);
        memcpy(snd->data, payload, plen);
    }
    return snd;
}

/* one raw, untagged wire message from rank 6 to us */
static size_t raw_message(uint8_t *out, prte_oob_tcp_msg_type_t type, prte_rml_tag_t tag,
                          const uint8_t *payload, size_t plen)
{
    prte_oob_tcp_hdr_t hdr;

    memset(&hdr, 0, sizeof(hdr));
    hdr.origin = 6;
    hdr.dst = PRTE_PROC_MY_NAME->rank;
    hdr.type = type;
    hdr.tag = tag;
    hdr.seq_num = 9;
    hdr.epoch = 1;
    hdr.nbytes = (uint32_t) plen;
    MCA_OOB_TCP_HDR_HTON(&hdr);
    memcpy(out, &hdr, PRTE_OOB_TCP_HDR_FIXED);
    if (0 < plen) {
        memcpy(out + PRTE_OOB_TCP_HDR_FIXED, payload, plen);
    }
    return PRTE_OOB_TCP_HDR_FIXED + plen;
}

/* a FRAG_START announcing `total` bytes */
static size_t raw_start(uint8_t *out, uint64_t total)
{
    uint64_t net = prte_hton64(total);

    return raw_message(out, MCA_OOB_TCP_FRAG_START, 7, (uint8_t *) &net, sizeof(net));
}

/* Send `plen` bytes from one end of a socketpair to the other, through the
 * real send and receive handlers, and say whether exactly that payload was
 * delivered - and, when `nwire` is given, how many wire messages it took
 * (counted by the tags, so only on a tagging connection). */
static bool round_trip(size_t plen, bool tagging, uint64_t *nwire)
{
    prte_oob_tcp_peer_t *tx, *rx;
    prte_oob_tcp_send_t *snd;
    prte_rml_recv_t *got;
    uint8_t *payload;
    int sv[2], i;
    bool ok = false;
    size_t n;

    payload = malloc(plen + 1);
    for (n = 0; n < plen; n++) {
        payload[n] = (uint8_t) (n * 7 + n / 251);
    }
    if (!make_pair(sv)) {
        free(payload);
        return false;
    }
    tx = connected_peer(sv[0], tagging);
    rx = connected_peer(sv[1], tagging);
    rx->established = true;
    if (tagging) {
        /* the receiver checks with the key the sender tags with */
        memcpy(rx->msgauth.recv_key, tx->msgauth.send_key, PRTE_OOB_TCP_MSGKEY_LEN);
    }
    snd = sized_send(payload, plen);
    tx->send_msg = snd;
    /* the socket holds only so much: alternate the two ends until the
     * message is through */
    for (i = 0; i < 10000 && (NULL != tx->send_msg || NULL != rx->recv_msg || NULL != rx->reasm);
         i++) {
        if (NULL != tx->send_msg) {
            prte_oob_tcp_send_handler(sv[0], 0, tx);
        }
        prte_oob_tcp_recv_handler(sv[1], 0, rx);
        if (MCA_OOB_TCP_CONNECTED != rx->state) {
            break;
        }
    }
    prte_event_loop(prte_event_base, PRTE_EVLOOP_NONBLOCK);
    got = (prte_rml_recv_t *) pmix_list_remove_first(&prte_rml_base.unmatched_msgs);
    if (NULL != got) {
        ok = NULL == tx->send_msg && MCA_OOB_TCP_CONNECTED == rx->state && NULL == rx->reasm &&
             6 == got->sender.rank && 7 == got->tag && 9 == got->seq_num &&
             plen == got->dbuf->bytes_used &&
             (0 == plen || 0 == memcmp(got->dbuf->base_ptr, payload, plen));
        PMIX_RELEASE(got);
    }
    /* delivered once */
    ok = ok && pmix_list_is_empty(&prte_rml_base.unmatched_msgs);
    if (NULL != nwire) {
        *nwire = rx->msgauth.recv_seq;
        ok = ok && tx->msgauth.send_seq == rx->msgauth.recv_seq;
    }
    PMIX_RELEASE(tx);
    PMIX_RELEASE(rx);
    free(payload);
    return ok;
}

/* the event base and RML lists delivery needs, for the tests below */
static prte_event_base_t *frag_save_base;
static pmix_proc_t frag_save_name;
static bool frag_lists_made;

static void frag_setup(void)
{
    frag_save_base = prte_event_base;
    frag_save_name = *PRTE_PROC_MY_NAME;
    prte_event_base = prte_event_base_create();
    PMIX_LOAD_NSPACE(PRTE_PROC_MY_NAME->nspace, "prte-test-dvm");
    PRTE_PROC_MY_NAME->rank = 0;
    frag_lists_made = (NULL == prte_rml_base.unmatched_msgs.super.obj_class);
    if (frag_lists_made) {
        PMIX_CONSTRUCT(&prte_rml_base.posted_recvs, pmix_list_t);
        PMIX_CONSTRUCT(&prte_rml_base.unmatched_msgs, pmix_list_t);
    }
    prte_oob_tcp_frag_size = FRAG_TEST;
}

static void frag_teardown(void)
{
    prte_oob_tcp_frag_size = PRTE_OOB_TCP_FRAG_SIZE;
    prte_oob_base.max_msg_size = 0;
    if (frag_lists_made) {
        PMIX_LIST_DESTRUCT(&prte_rml_base.unmatched_msgs);
        PMIX_DESTRUCT(&prte_rml_base.posted_recvs);
        memset(&prte_rml_base.unmatched_msgs, 0, sizeof(prte_rml_base.unmatched_msgs));
        memset(&prte_rml_base.posted_recvs, 0, sizeof(prte_rml_base.posted_recvs));
    }
    prte_event_base_free(prte_event_base);
    prte_event_base = frag_save_base;
    *PRTE_PROC_MY_NAME = frag_save_name;
}

/* A message longer than a fragment goes out as a FRAG_START and FRAGs of a
 * fragment each, back to back, and is delivered whole and once - with or
 * without tags, and at the sizes either side of the fragment.  A message
 * that fits a fragment goes out exactly as it always has. */
static int test_fragments_round_trip(void)
{
    int failures = 0, sv[2];
    uint8_t payload[2 * FRAG_TEST + 1], wire[4 * FRAG_TEST];
    prte_oob_tcp_send_t *snd;
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_hdr_t hdr;
    uint64_t nwire = 0, net;
    size_t n, off;

    frag_setup();

    CHECK("a message one byte short of a fragment", round_trip(FRAG_TEST - 1, false, NULL));
    CHECK("a message exactly a fragment", round_trip(FRAG_TEST, true, &nwire));
    CHECK("goes out as one message", 1 == nwire);
    CHECK("a message one byte over a fragment", round_trip(FRAG_TEST + 1, true, &nwire));
    CHECK("goes out as a start and two fragments", 3 == nwire);
    CHECK("a message of several fragments, untagged", round_trip(5 * FRAG_TEST + 17, false, NULL));
    CHECK("and tagged", round_trip(5 * FRAG_TEST + 17, true, &nwire));
    CHECK("a start and six fragments, each tagged in turn", 7 == nwire);
    CHECK("a message of many fragments", round_trip(200 * FRAG_TEST, true, &nwire));
    CHECK("and exactly that many", 201 == nwire);
    CHECK("an empty message", round_trip(0, true, &nwire) && 1 == nwire);

    /* the wire itself: what one of two fragments and a byte looks like */
    for (n = 0; n < sizeof(payload); n++) {
        payload[n] = (uint8_t) n;
    }
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], false);
    snd = sized_send(payload, sizeof(payload));
    peer->send_msg = snd;
    prte_oob_tcp_send_handler(sv[0], 0, peer);
    n = drain(sv[1], wire, sizeof(wire));
    CHECK("all of it is written at once", NULL == peer->send_msg &&
          n == 4 * PRTE_OOB_TCP_HDR_FIXED + sizeof(net) + sizeof(payload));
    off = 0;
    memcpy(&hdr, wire, PRTE_OOB_TCP_HDR_FIXED);
    MCA_OOB_TCP_HDR_NTOH(&hdr);
    memcpy(&net, wire + PRTE_OOB_TCP_HDR_FIXED, sizeof(net));
    CHECK("first a FRAG_START, carrying the length",
          MCA_OOB_TCP_FRAG_START == hdr.type && sizeof(net) == hdr.nbytes &&
              sizeof(payload) == prte_ntoh64(net));
    off = PRTE_OOB_TCP_HDR_FIXED + sizeof(net);
    for (n = 0; n < 3; n++) {
        size_t want = (n < 2) ? FRAG_TEST : 1;

        memcpy(&hdr, wire + off, PRTE_OOB_TCP_HDR_FIXED);
        MCA_OOB_TCP_HDR_NTOH(&hdr);
        CHECK("then FRAGs of a fragment, and the rest",
              MCA_OOB_TCP_FRAG == hdr.type && want == hdr.nbytes &&
                  0 == memcmp(wire + off + PRTE_OOB_TCP_HDR_FIXED, payload + n * FRAG_TEST, want));
        CHECK("each naming the same message",
              6 == hdr.origin && 0 == hdr.dst && 7 == hdr.tag && 9 == hdr.seq_num &&
                  1 == hdr.epoch && 0 == hdr.nslen);
        off += PRTE_OOB_TCP_HDR_FIXED + want;
    }
    peer->sd = -1;
    PMIX_RELEASE(peer);
    close(sv[0]);
    close(sv[1]);

    frag_teardown();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_fragments_round_trip\n");
    }
    return failures;
}

/* Feed `len` bytes to a fresh, untagged peer, a wire message per call of
 * the handler, and say whether it ended with the connection closed, nothing
 * held, and the loss reported. */
static bool frag_refused(const uint8_t *bytes, size_t len)
{
    prte_oob_tcp_peer_t *peer;
    int sv[2], i;
    bool ok;

    if (!make_pair(sv)) {
        return false;
    }
    peer = connected_peer(sv[0], false);
    peer->established = true;
    if ((ssize_t) len != write(sv[1], bytes, len)) {
        return false;
    }
    watch_for_loss(peer);
    for (i = 0; i < 8 && MCA_OOB_TCP_CONNECTED == peer->state; i++) {
        prte_oob_tcp_recv_handler(sv[0], 0, peer);
    }
    ok = loss_reported() && closed_it(peer, sv[0]) && NULL == peer->reasm;
    PMIX_RELEASE(peer);
    close(sv[1]);
    return ok;
}

/* What a fragmented message may not do: come in pieces from nowhere, have
 * something else come in between, run past its length, change which message
 * it is, or claim to be one when it would fit a fragment.  A whole message
 * longer than a fragment is refused too - no sender makes one - and so is a
 * message over prte_max_msg_size, at its FRAG_START. */
static int test_fragment_framing_refused(void)
{
    int failures = 0;
    uint8_t piece[FRAG_TEST + 1], wire[8 * FRAG_TEST];
    size_t len;

    frag_setup();
    memset(piece, 0x6b, sizeof(piece));

    len = raw_message(wire, MCA_OOB_TCP_FRAG, 7, piece, 10);
    CHECK("a FRAG with no FRAG_START before it", frag_refused(wire, len));

    len = raw_start(wire, 3 * FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_USER, 7, piece, 10);
    CHECK("a whole message between a FRAG_START and its FRAGs", frag_refused(wire, len));

    len = raw_start(wire, 3 * FRAG_TEST);
    len += raw_start(wire + len, 3 * FRAG_TEST);
    CHECK("a second FRAG_START", frag_refused(wire, len));

    len = raw_start(wire, 3 * FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 8, piece, 10);
    CHECK("a FRAG of another message", frag_refused(wire, len));

    len = raw_start(wire, FRAG_TEST + 5);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 7, piece, FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 7, piece, 6);
    CHECK("a FRAG running past the message's length", frag_refused(wire, len));

    len = raw_start(wire, 4 * FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 7, piece, FRAG_TEST + 1);
    CHECK("a FRAG longer than a fragment", frag_refused(wire, len));

    len = raw_start(wire, 3 * FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 7, piece, 0);
    CHECK("an empty FRAG", frag_refused(wire, len));

    len = raw_start(wire, FRAG_TEST);
    CHECK("a FRAG_START for a message that fits a fragment", frag_refused(wire, len));

    len = raw_message(wire, MCA_OOB_TCP_FRAG_START, 7, piece, 4);
    CHECK("a FRAG_START whose length is not eight bytes", frag_refused(wire, len));

    len = raw_message(wire, MCA_OOB_TCP_USER, 7, piece, FRAG_TEST + 1);
    CHECK("a whole message longer than a fragment", frag_refused(wire, len));

    len = raw_message(wire, MCA_OOB_TCP_IDENT, 7, piece, 10);
    CHECK("a handshake message on a connection that is up", frag_refused(wire, len));

    /* the limit is checked at the FRAG_START - before anything is
     * allocated for the message */
    prte_oob_base.max_msg_size = 1;
    len = raw_start(wire, 1024 * 1024 + 1);
    CHECK("a message one byte over prte_max_msg_size", frag_refused(wire, len));
    len = raw_start(wire, (uint64_t) 1 << 62);
    CHECK("and one far over it", frag_refused(wire, len));
    prte_oob_base.max_msg_size = 0;

    frag_teardown();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_fragment_framing_refused\n");
    }
    return failures;
}

/* A message part way through being reassembled is thrown away with its
 * connection; and a send part way through its fragments is completed, whole,
 * as a failure when its connection closes - or, on a new connection, starts
 * again from its FRAG_START. */
static int test_fragments_and_closed_connections(void)
{
    int failures = 0, sv[2];
    uint8_t piece[FRAG_TEST], wire[4 * FRAG_TEST];
    prte_oob_tcp_peer_t *peer;
    prte_oob_tcp_send_t *snd;
    size_t len;

    frag_setup();
    memset(piece, 0x2d, sizeof(piece));

    /* the receiving side */
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], false);
    peer->established = true;
    len = raw_start(wire, 3 * FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 7, piece, FRAG_TEST);
    CHECK("wrote a start and a fragment", (ssize_t) len == write(sv[1], wire, len));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("the message is being reassembled",
          NULL != peer->reasm && FRAG_TEST == peer->reasm->got &&
              3 * FRAG_TEST == peer->reasm->total);
    peer->state = MCA_OOB_TCP_FAILED;
    prte_oob_tcp_peer_close(peer);
    CHECK("closing the connection drops it", NULL == peer->reasm && NULL == peer->recv_msg);
    PMIX_RELEASE(peer);
    close(sv[1]);

    /* a fragment part read when the connection goes: its recv object reads
     * into the reassembly's buffer, which it must not free */
    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], false);
    peer->established = true;
    len = raw_start(wire, 3 * FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 7, piece, FRAG_TEST);
    len -= FRAG_TEST / 2;
    CHECK("wrote a start and half a fragment", (ssize_t) len == write(sv[1], wire, len));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("the fragment is part read",
          NULL != peer->reasm && NULL != peer->recv_msg && peer->recv_msg->borrowed);
    peer->state = MCA_OOB_TCP_FAILED;
    prte_oob_tcp_peer_close(peer);
    CHECK("and both are dropped", NULL == peer->reasm && NULL == peer->recv_msg);
    PMIX_RELEASE(peer);
    close(sv[1]);

    /* the sending side: restarted on a new connection */
    {
        uint8_t big[3 * FRAG_TEST];

        memset(big, 0x11, sizeof(big));
        snd = sized_send(big, sizeof(big));
    }
    snd->hdr.type = MCA_OOB_TCP_FRAG;
    snd->hdr.nbytes = htonl(FRAG_TEST);
    snd->done = FRAG_TEST;
    snd->sent = 12;
    snd->tagged = true;
    prte_oob_tcp_send_restart(snd);
    CHECK("a send restarted part way through starts again from its FRAG_START",
          MCA_OOB_TCP_FRAG_START == snd->hdr.type && sizeof(uint64_t) == ntohl(snd->hdr.nbytes) &&
              0 == snd->done && 0 == snd->sent && !snd->tagged);
    PMIX_RELEASE(snd);

    /* and completed as a failure when its connection closes */
    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 1);
    peer->sd = -1;
    peer->established = true;
    peer->state = MCA_OOB_TCP_FAILED;
    completed_sends = 0;
    last_send_status = PRTE_SUCCESS;
    snd = queued_send(peer);
    {
        uint8_t big[3 * FRAG_TEST];

        memset(big, 0x22, sizeof(big));
        PMIx_Data_pack(NULL, snd->msg->dbuf, big, sizeof(big), PMIX_BYTE);
    }
    prte_oob_tcp_send_size(snd, snd->msg->dbuf->bytes_used);
    MCA_OOB_TCP_HDR_HTON(&snd->hdr);
    snd->hdr.type = MCA_OOB_TCP_FRAG;
    snd->hdr.nbytes = htonl(FRAG_TEST);
    snd->done = FRAG_TEST;
    peer->send_msg = snd;
    prte_oob_tcp_peer_close(peer);
    CHECK("a send part way through its fragments is completed once, as a failure",
          1 == completed_sends && PRTE_SUCCESS != last_send_status && NULL == peer->send_msg);
    PMIX_RELEASE(peer);

    frag_teardown();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_fragments_and_closed_connections\n");
    }
    return failures;
}

/* A fragmented message is allocated as its fragments arrive, not to the
 * length its FRAG_START gives: a FRAG_START naming a gigabyte, then two
 * fragments, costs what came; and the buffer grows past its first
 * allocation without losing what it already held (the round trips above
 * deliver every byte of messages of up to 200 fragments). */
static int test_fragments_allocated_as_they_arrive(void)
{
    int failures = 0, sv[2], i;
    uint8_t piece[FRAG_TEST], wire[4 * FRAG_TEST];
    prte_oob_tcp_peer_t *peer;
    size_t len;

    frag_setup();
    memset(piece, 0x3c, sizeof(piece));

    CHECK("socketpair", make_pair(sv));
    peer = connected_peer(sv[0], false);
    peer->established = true;
    len = raw_start(wire, (uint64_t) 1 << 30);
    CHECK("wrote a start naming a gigabyte", (ssize_t) len == write(sv[1], wire, len));
    prte_oob_tcp_recv_handler(sv[0], 0, peer);
    CHECK("the start allocates nothing for the message",
          NULL != peer->reasm && 0 == peer->reasm->alloc && NULL == peer->reasm->data);
    len = raw_message(wire, MCA_OOB_TCP_FRAG, 7, piece, FRAG_TEST);
    len += raw_message(wire + len, MCA_OOB_TCP_FRAG, 7, piece, FRAG_TEST);
    CHECK("wrote two fragments", (ssize_t) len == write(sv[1], wire, len));
    for (i = 0; i < 4 && NULL != peer->reasm && 2 * FRAG_TEST > peer->reasm->got; i++) {
        prte_oob_tcp_recv_handler(sv[0], 0, peer);
    }
    CHECK("two fragments cost two fragments' room",
          MCA_OOB_TCP_CONNECTED == peer->state && NULL != peer->reasm &&
              2 * FRAG_TEST == peer->reasm->got && 2 * FRAG_TEST == peer->reasm->alloc &&
              0x3c == (uint8_t) peer->reasm->data[0] &&
              0x3c == (uint8_t) peer->reasm->data[2 * FRAG_TEST - 1]);
    peer->state = MCA_OOB_TCP_FAILED;
    prte_oob_tcp_peer_close(peer);
    PMIX_RELEASE(peer);
    close(sv[1]);

    frag_teardown();
    if (0 == failures) {
        fprintf(stdout, "PASSED test_fragments_allocated_as_they_arrive\n");
    }
    return failures;
}

/* A message over prte_max_msg_size is refused by its sender, through the
 * send's callback, before anything is queued; and 0 is no limit.  The
 * ceiling, which bounds even that, is set aside here: test_msg_ceiling
 * covers it. */
static int test_sender_refuses_over_limit(void)
{
    int failures = 0;
    prte_oob_tcp_peer_t *peer;
    prte_oob_send_t *cd;
    prte_oob_tcp_send_t *snd;
    size_t ceiling = prte_oob_base.msg_ceiling;

    prte_oob_base.msg_ceiling = 0;
    CHECK("no limit of its own by default", 0 == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = SIZE_MAX;
    CHECK("and none for a limit too large to state in bytes", 0 == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = 1;
    CHECK("a limit is in MBytes", (size_t) 1024 * 1024 == prte_oob_tcp_msg_limit());

    peer = PMIX_NEW(prte_oob_tcp_peer_t);
    PMIX_LOAD_PROCID(&peer->name, PRTE_PROC_MY_NAME->nspace, 1);
    snd = queued_send(peer);
    {
        uint8_t *mb = calloc(1, 1024 * 1024 + 1);

        CHECK("packed a message over the limit",
              PMIX_SUCCESS == PMIx_Data_pack(NULL, snd->msg->dbuf, mb, 1024 * 1024 + 1, PMIX_BYTE));
        free(mb);
    }
    completed_sends = 0;
    last_send_status = PRTE_SUCCESS;
    cd = PMIX_NEW(prte_oob_send_t);
    cd->msg = snd->msg;
    snd->msg = NULL;
    prte_oob_base_send_nb(-1, 0, cd);
    CHECK("a message over the limit is refused by its sender",
          1 == completed_sends && PRTE_ERR_VALUE_OUT_OF_BOUNDS == last_send_status);
    PMIX_RELEASE(snd);
    PMIX_RELEASE(peer);
    prte_oob_base.max_msg_size = 0;
    prte_oob_base.msg_ceiling = ceiling;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_sender_refuses_over_limit\n");
    }
    return failures;
}

/* The message limit agrees with PMIx's unpack ceiling: with no ceiling it
 * is prte_max_msg_size alone; with one and prte_max_msg_size unset, the
 * ceiling is the limit; set no larger than the ceiling, it stands; set
 * larger, the daemon refuses to start.  PRRTE's own ceiling, which bounds
 * all of that, is set aside here: test_msg_ceiling covers it. */
static int set_ceiling(size_t bytes)
{
    int idx = pmix_mca_base_var_find("pmix", "bfrops", "base", "max_unpack_size");
    size_t *storage = NULL;

    /* PMIx offers no setter: write the parameter's own storage, as a
     * value read from the environment at registration would have been */
    if (0 > idx || PMIX_SUCCESS != pmix_mca_base_var_get_value(idx, &storage, NULL, NULL) ||
        NULL == storage) {
        return PRTE_ERR_NOT_FOUND;
    }
    *storage = bytes;
    return PMIX_SUCCESS;
}

static int test_limits_coordinate(void)
{
    int failures = 0;
    const size_t mib = 1024 * 1024;
    size_t ceiling = prte_oob_base.msg_ceiling;

    prte_oob_base.msg_ceiling = 0;
    CHECK("PMIx's ceiling can be found and set", PMIX_SUCCESS == set_ceiling(0));
    prte_oob_base.max_msg_size = 0;
    CHECK("with no ceiling, there is nothing to agree with",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 0 == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = 3;
    CHECK("and prte_max_msg_size stands alone",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 3 * mib == prte_oob_tcp_msg_limit());

    set_ceiling(2 * mib);
    prte_oob_base.max_msg_size = 0;
    CHECK("with a ceiling and prte_max_msg_size unset, the ceiling is the limit",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 2 * mib == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = 1;
    CHECK("set below the ceiling, prte_max_msg_size stands",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && mib == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = 2;
    CHECK("and set equal to it",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 2 * mib == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = 3;
    CHECK("set above it, the daemon refuses to start",
          PRTE_ERR_SILENT == prte_oob_tcp_coordinate_limits());
    prte_oob_base.max_msg_size = SIZE_MAX;
    CHECK("and set too large to state in bytes, too",
          PRTE_ERR_SILENT == prte_oob_tcp_coordinate_limits());

    set_ceiling(0);
    prte_oob_base.max_msg_size = 0;
    CHECK("and with the ceiling gone again, no limit",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 0 == prte_oob_tcp_msg_limit());
    prte_oob_base.msg_ceiling = ceiling;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_limits_coordinate\n");
    }
    return failures;
}

/* Whatever else bounds a message - PMIx's unpack ceiling, the deprecated
 * prte_max_msg_size, or nothing, by default - prte_msg_size_ceiling bounds it
 * too: as registered, it is 4 GiB, so a FRAG_START announcing more than that
 * is refused on a DVM nobody configured. */
static int test_msg_ceiling(void)
{
    int failures = 0;
    const size_t mib = 1024 * 1024;
    uint8_t wire[8 * FRAG_TEST];
    size_t len, gib4 = ((uint64_t) 4 << 30 > (uint64_t) SIZE_MAX)
                           ? SIZE_MAX : (size_t) ((uint64_t) 4 << 30);

    /* registered by prte_init_util(), through prte_rml_register() */
    CHECK("the ceiling defaults to 4 GiB", gib4 == prte_oob_base.msg_ceiling);
    CHECK("and is registered as prte_msg_size_ceiling",
          0 <= pmix_mca_base_var_find("prte", "prte", NULL, "msg_size_ceiling"));

    set_ceiling(0);
    prte_oob_base.max_msg_size = 0;
    CHECK("with nothing else set, the ceiling is the limit",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && gib4 == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = SIZE_MAX;
    CHECK("and with prte_max_msg_size too large to state",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && gib4 == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = 3;
    CHECK("a smaller prte_max_msg_size stands",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 3 * mib == prte_oob_tcp_msg_limit());
    prte_oob_base.max_msg_size = 0;
    set_ceiling(2 * mib);
    CHECK("and so does a smaller PMIx unpack ceiling",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 2 * mib == prte_oob_tcp_msg_limit());
    prte_oob_base.msg_ceiling = mib;
    CHECK("a ceiling below PMIx's is the limit",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && mib == prte_oob_tcp_msg_limit());
    set_ceiling(0);
    (void) prte_oob_tcp_coordinate_limits();

    /* held at the FRAG_START, before anything is allocated */
    frag_setup();
    len = raw_start(wire, mib + 1);
    CHECK("a message one byte over the ceiling is refused", frag_refused(wire, len));
    prte_oob_base.msg_ceiling = gib4;
    len = raw_start(wire, (uint64_t) 1 << 62);
    CHECK("and one far over the default", frag_refused(wire, len));
    frag_teardown();

    prte_oob_base.msg_ceiling = 0;
    CHECK("set to 0, there is no ceiling",
          PRTE_SUCCESS == prte_oob_tcp_coordinate_limits() && 0 == prte_oob_tcp_msg_limit());
    prte_oob_base.msg_ceiling = gib4;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_msg_ceiling\n");
    }
    return failures;
}

/* Delivering a message moves its bytes into a PMIx buffer, which PMIx
 * refuses until it is up - so the tests that deliver one bring it up around
 * themselves, the way test_payload_outlives_sends does. */
static int test_large_messages(void)
{
    int failures = 0;
    pmix_status_t prc;

    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "FAIL [large messages]: PMIx_server_init: %s\n", PMIx_Error_string(prc));
        return 1;
    }
    fprintf(stdout, "-- the next tests refuse fragmented messages; the messages they print "
                    "are expected --\n");
    failures += test_fragments_round_trip();
    failures += test_fragment_framing_refused();
    failures += test_fragments_and_closed_connections();
    failures += test_fragments_allocated_as_they_arrive();
    failures += test_sender_refuses_over_limit();
    failures += test_limits_coordinate();
    failures += test_msg_ceiling();
    PMIx_server_finalize();
    return failures;
}

/*
 * prtereachable/weighted scores a pair of interfaces higher when they are
 * on the same network: when their addresses agree in every bit the local
 * prefix covers. All of the address is compared - an IPv6 one included,
 * whose last 8 bytes a struct sockaddr has no room for, so a prefix longer
 * than /64 must still tell two networks apart. With equal bandwidths b a
 * weight is quality * (b + 1).
 */
static pmix_pif_t *reach_if(pmix_list_t *list, int family, const char *addr, uint32_t mask)
{
    pmix_pif_t *pif = PMIX_NEW(pmix_pif_t);

    pif->af_family = (uint16_t) family;
    pif->if_mask = mask;
    pif->if_bandwidth = 1;
    if (AF_INET == family) {
        struct sockaddr_in *sin = (struct sockaddr_in *) &pif->if_addr;
        sin->sin_family = AF_INET;
        (void) inet_pton(AF_INET, addr, &sin->sin_addr);
    } else {
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *) &pif->if_addr;
        sin6->sin6_family = AF_INET6;
        (void) inet_pton(AF_INET6, addr, &sin6->sin6_addr);
    }
    pmix_list_append(list, &pif->super);
    return pif;
}

static int reach_weight(int family, const char *local, uint32_t mask, const char *remote)
{
    pmix_list_t locals, remotes;
    prte_reachable_t *r;
    int weight = -1;

    PMIX_CONSTRUCT(&locals, pmix_list_t);
    PMIX_CONSTRUCT(&remotes, pmix_list_t);
    reach_if(&locals, family, local, mask);
    reach_if(&remotes, family, remote, mask);
    r = prte_reachable.reachable(&locals, &remotes);
    if (NULL != r) {
        weight = r->weights[0][0];
        PMIX_RELEASE(r);
    }
    PMIX_LIST_DESTRUCT(&locals);
    PMIX_LIST_DESTRUCT(&remotes);
    return weight;
}

static int test_reachable_weighted(void)
{
    int failures = 0, rc;
    prte_reachable_base_module_t save = prte_reachable;

    setenv("PRTE_MCA_prtereachable", "weighted", 1);
    rc = pmix_mca_base_framework_open(&prte_prtereachable_base_framework,
                                      PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS == rc) {
        rc = prte_reachable_base_select();
    }
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "SKIP [reachable weighted]: component not selected (%d)\n", rc);
        unsetenv("PRTE_MCA_prtereachable");
        prte_reachable = save;
        return 0;
    }

    /* which IPv4 addresses are private is PMIx's net layer's to say, once
     * it is initialized; until then every one is public */
    CHECK("reachable: IPv4 public, same /24",
          100 * 2 == reach_weight(AF_INET, "198.51.100.1", 24, "198.51.100.7"));
    CHECK("reachable: IPv4 public, other /24",
          90 * 2 == reach_weight(AF_INET, "198.51.100.1", 24, "198.51.101.7"));
#if PRTE_ENABLE_IPV6
    CHECK("reachable: IPv6, same /112",
          100 * 2 == reach_weight(AF_INET6, "2001:db8:1:2::5", 112, "2001:db8:1:2::1"));
    /* the same first 64 bits, a different /112 */
    CHECK("reachable: IPv6, other /112 past the first 64 bits",
          90 * 2 == reach_weight(AF_INET6, "2001:db8:1:2::5", 112, "2001:db8:1:2::1:1"));
    CHECK("reachable: IPv6, other /64",
          90 * 2 == reach_weight(AF_INET6, "2001:db8:1:2::5", 64, "2001:db8:1:3::5"));
#endif

    (void) pmix_mca_base_framework_close(&prte_prtereachable_base_framework);
    unsetenv("PRTE_MCA_prtereachable");
    prte_reachable = save;
    return failures;
}

int main(void)
{
    int rc, failures = 0;

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }
    /* daemons prove to each other that they hold the DVM key */
    if (PRTE_SUCCESS != prte_dvm_key_generate()) {
        fprintf(stderr, "prte_dvm_key_generate failed\n");
        return 1;
    }

    failures += test_names_collected();
    failures += test_duplicate_names_collapse();
    failures += test_list_accumulates();
    failures += test_null_inputs();
    /* opens a framework, so it has to run while PMIx's MCA layer is up */
    failures += test_reachable_weighted();
    fprintf(stdout, "-- the next test drives invalid specifications;"
                    " the warnings it prints are expected --\n");
    failures += test_bad_subnets_dropped();
    failures += test_subnet_resolves_and_dedupes();
    failures += test_listeners_bound_to_selection();
    failures += test_loopback_include_honored();
    /* reports refusals with pmix_net_get_hostname(), so it too has to run
     * before PMIx is finalized below */
    failures += test_pending_handshakes_bounded();
    failures += test_send_blocking_gives_up();
    failures += test_failed_sends_go_quiet();
    /* delivers messages (PMIx_Data_load) and shows help, so it too has to
     * run while PMIx is up */
    fprintf(stdout, "-- the next test closes connections over messages whose tags do not "
                    "check out; the messages it prints are expected --\n");
    failures += test_recv_checks_tags();
    fprintf(stdout, "-- the next tests refuse connections, contact information and messages "
                    "naming the wrong daemon; the messages they print are expected --\n");
    failures += test_live_connection_kept();
    failures += test_peer_names_strict();
    failures += test_recv_refuses_sentinel_ranks();
    /* deliver messages, so they have to run before PMIx's utility layer
     * goes down below, and bring PMIx up around themselves */
    failures += test_large_messages();
    /* PMIx_server_finalize, at the end of this one, takes PMIx's utility
     * layer down with it - the interface list included - so anything that
     * needs a local interface has to run before it */
    failures += test_payload_outlives_sends();
    failures += test_peer_base_assignment();
    failures += test_queued_sends_complete_on_close();
    failures += test_wire_header();
    failures += test_handshake_never_waits();
    fprintf(stdout, "-- the next tests drive refused connections; the messages they print "
                    "are expected --\n");
    failures += test_handshake_authenticates();
    failures += test_dialer_checks_listener();
    failures += test_msg_key_derivation();
    failures += test_msg_keys_installed();
    failures += test_send_tags_messages();
    failures += test_adopted_connection_retags();
    if (PRTE_SUCCESS != prte_event_base_open()) {
        fprintf(stderr, "prte_event_base_open failed\n");
        return 1;
    }
    failures += test_closed_connection_raises_no_signal();
    prte_event_base_close();
    failures += test_stale_attempt_does_not_dial();
    failures += test_pending_send_queued_at_once();
    failures += test_outbound_handshake_deadline();
    failures += test_nacked_dial_deadline();

    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all rml unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d rml unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
