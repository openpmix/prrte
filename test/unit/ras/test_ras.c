/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the ras (Resource Allocation Subsystem) framework.
 *
 * Most of what ras *does* -- talking to SLURM/PBS/LSF/Flux, growing and
 * shrinking a live DVM -- needs a real resource manager and a running set
 * of daemons, so it is covered by the integration and dockerswarm
 * harnesses. What can be pinned down in isolation is the machinery the
 * whole framework funnels through, which is also where the accounting
 * bugs hide:
 *
 *   1. prte_ras_base_node_insert. Every component's allocate() ends here:
 *      it drains the caller's working list into the global prte_node_pool,
 *      dedups against what is already there, normalizes FQDNs, honors
 *      PRTE_NODE_ADD_SLOTS, and maintains prte_ras_base.total_slots_alloc.
 *      The dedup/accounting path in particular is exercised on every
 *      elastic re-grow of a node that was previously shrunk out, where a
 *      double count silently inflates the DVM's idea of its own size.
 *
 *   2. The module contract. The driver walks selected_modules calling
 *      mod->module->allocate, skipping NULL slots; a component that
 *      forgets to fill in allocate contributes nothing and is invisible.
 *      Check every statically-built component's vtable.
 *
 *   3. prte_ras_base_select. Exactly one module is selected - an allocation
 *      has one owner - and with no RM in the environment that is `hosts`
 *      (priority 1), so the local-host fallback still works.
 *
 *   4. prte_ras_base_flag_string, which renders the node flag bitmask for
 *      --display-allocation.
 *
 *   5. prte_ras_base_activate_hosts, which resolves a --activate
 *      specification against the node pool, and
 *      prte_ras_base_activate_nodes beneath it, which is the same resolver
 *      as a PMIX_ALLOC_ACTIVATE request reaches - with the hostfile as its
 *      own argument rather than folded into the host list. It is the one
 *      operation that may extend the DVM under an allocation PRRTE does not
 *      own, so what it will and will not accept is exactly the safety
 *      property.
 *
 *   6. ras/slurm's "detect and report an allocation" capability, driven
 *      through the framework rather than by calling into the component.
 *      That is everything the component can do when jansson is absent --
 *      every modify entry point declines without it -- and it is the half
 *      that needs no scheduler to exercise. The modify surface belongs to
 *      the multi-node harness in contrib/dockerswarm, which builds
 *      --with-jansson deliberately.
 *
 *   7. prte_ras_base_alloc_owner, which settles whom an allocation request
 *      is for before any module sees it: what a requester may name as
 *      PMIX_ALLOC_UID/GID, and the requester's own where it names none.
 */

#include "prte_config.h"

#include <math.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#ifdef HAVE_DLFCN_H
#    include <dlfcn.h>
#endif

#include "constants.h"
#include "src/class/pmix_pointer_array.h"
#include "src/runtime/prte_globals.h"
#include "src/runtime/runtime.h"
#include "src/util/attr.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_printf.h"
#include "src/util/prte_bootstrap.h"
#include "src/util/prte_config_file.h"
#include "src/util/proc_info.h"

#include "src/mca/base/pmix_mca_base_var.h"
#include "src/mca/ras/base/base.h"
#include "src/mca/ras/ras.h"
#include "src/prted/pmix/pmix_server_internal.h"
#include "src/mca/prteinstalldirs/prteinstalldirs.h"

#define CHECK(label, cond)                                              \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL [%s]: %s\n", label, #cond);           \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* Only the components with NO configure.m4 are guaranteed to be built, and
 * therefore guaranteed to have symbols to link against. pbs, gridengine, lsf
 * and flux are all gated on detecting their resource manager, and slurm is
 * gated on the platform (and removable with --without-slurm) - referencing
 * those unconditionally makes `make check` fail to link on an ordinary
 * machine. Being *built* is not enough either: a component in the default
 * --enable-mca-dso list is a run-time loadable plugin, which puts nothing in
 * libprrte to reference at all. The gated components are covered
 * structurally by test_select(), which walks whatever the framework
 * actually built, and ras/slurm is driven through that same public
 * interface by test_slurm_allocation() below - no component symbol is
 * named anywhere in this file. */

/* A component built into libprrte can have its module named directly, and
 * that is the only way to check the vtable of one that declines to answer
 * a query in this environment -- ras/simulator, ras/testrm and
 * ras/bootstrap all serve situations this test is not running in.  Built
 * as a DSO the same component is a separate object with no symbol to link
 * against, so those checks compile out and the framework lookup below is
 * all that is left.  See this directory's Makefile.am. */
#if PRTE_TEST_RAS_HOSTS
extern prte_ras_base_module_t prte_ras_hosts_module;
#endif
#if PRTE_TEST_RAS_SIMULATOR
extern prte_ras_base_module_t prte_ras_sim_module;
#endif
#if PRTE_TEST_RAS_TESTRM
extern prte_ras_base_module_t prte_ras_testrm_module;
#endif
#if PRTE_TEST_RAS_BOOTSTRAP
extern prte_ras_base_module_t prte_ras_bootstrap_module;
#endif
#if PRTE_TEST_RAS_PMIX
extern prte_ras_base_module_t prte_ras_pmix_module;
#endif

/* the module symbol for a component, where this build has one */
static prte_ras_base_module_t *ras_module_symbol(const char *name)
{
#if PRTE_TEST_RAS_HOSTS
    if (0 == strcmp("hosts", name)) {
        return &prte_ras_hosts_module;
    }
#endif
#if PRTE_TEST_RAS_SIMULATOR
    if (0 == strcmp("simulator", name)) {
        return &prte_ras_sim_module;
    }
#endif
#if PRTE_TEST_RAS_TESTRM
    if (0 == strcmp("testrm", name)) {
        return &prte_ras_testrm_module;
    }
#endif
#if PRTE_TEST_RAS_BOOTSTRAP
    if (0 == strcmp("bootstrap", name)) {
        return &prte_ras_bootstrap_module;
    }
#endif
#if PRTE_TEST_RAS_PMIX
    if (0 == strcmp("pmix", name)) {
        return &prte_ras_pmix_module;
    }
#endif
    (void) name;
    return NULL;
}

/* defined below, next to the ras/slurm case that also uses it */
static pmix_mca_base_component_t *find_ras_component(const char *name);

/*
 * prte_init_util() stops short of building the global job/node/session
 * arrays -- that happens in prte_init(), which also wants a live ESS,
 * session directories and a network stack. Stand up just the pieces
 * node_insert touches, exactly as prte_init does.
 */
static int setup_globals(void)
{
    prte_job_t *djob;
    prte_node_t *hnp;

    prte_job_data = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_job_data, 8, INT_MAX, 8);
    prte_node_pool = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_pool, 8, INT_MAX, 8);
    prte_node_topologies = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_node_topologies, 8, INT_MAX, 8);
    prte_sessions = PMIX_NEW(pmix_pointer_array_t);
    pmix_pointer_array_init(prte_sessions, 8, INT_MAX, 8);

    /* the elastic campaign lists -- constructed by prte_init(), which this
     * test does not reach; prte_finalize() destructs them on the way out */
    PMIX_CONSTRUCT(&prte_shrink_campaigns, pmix_list_t);
    PMIX_CONSTRUCT(&prte_grow_campaigns, pmix_list_t);
    /* the users the access checks look up - constructed by the server's
     * initialization, which this test does not run */
    PMIX_CONSTRUCT(&prte_pmix_server_globals.users, pmix_list_t);

    /* the daemon job -- node_insert looks it up to test DO_NOT_LAUNCH */
    djob = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(djob->nspace, "prte-unit-test-dvm");
    PMIX_LOAD_PROCID(PRTE_PROC_MY_NAME, "prte-unit-test-dvm", 0);
    prte_set_job_data_object(djob);

    /* the HNP's own node always occupies pool index 0 */
    hnp = PMIX_NEW(prte_node_t);
    hnp->name = strdup("prte-unit-test-hnp");
    hnp->state = PRTE_NODE_STATE_UP;
    hnp->slots = 1;
    hnp->index = pmix_pointer_array_add(prte_node_pool, hnp);

    return (0 == hnp->index) ? PRTE_SUCCESS : PRTE_ERROR;
}

/* append a fresh node to a working list */
static prte_node_t *mknode(pmix_list_t *list, const char *name, int slots)
{
    prte_node_t *nd = PMIX_NEW(prte_node_t);

    nd->name = strdup(name);
    nd->state = PRTE_NODE_STATE_UP;
    nd->slots = slots;
    nd->slots_max = 0;
    nd->slots_inuse = 0;
    pmix_list_append(list, &nd->super);
    return nd;
}

/* how many non-NULL entries the pool holds */
static int pool_count(void)
{
    int i, n = 0;

    for (i = 0; i < prte_node_pool->size; i++) {
        if (NULL != pmix_pointer_array_get_item(prte_node_pool, i)) {
            n++;
        }
    }
    return n;
}

static int test_node_insert(void)
{
    int failures = 0;
    pmix_list_t nodes;
    prte_node_t *nd, *found;
    int rc, before;

    /* --- a plain insert of two new nodes --- */
    prte_ras_base.total_slots_alloc = 0;
    before = pool_count();
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, "unittest-n01", 4);
    mknode(&nodes, "unittest-n02", 6);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    CHECK("insert: rc", PRTE_SUCCESS == rc);
    /* node_insert documents that it removes EVERY item from the list --
     * callers destruct the list afterwards and would double-free if not */
    CHECK("insert: list drained", pmix_list_is_empty(&nodes));
    CHECK("insert: pool grew by 2", pool_count() == before + 2);
    CHECK("insert: slots totalled", 10 == prte_ras_base.total_slots_alloc);
    PMIX_DESTRUCT(&nodes);

    found = prte_node_match(NULL, "unittest-n01");
    CHECK("insert: n01 findable", NULL != found);
    if (NULL != found) {
        CHECK("insert: n01 slots", 4 == found->slots);
        CHECK("insert: n01 indexed", 0 < found->index);
    }

    /* --- re-inserting a node the pool already holds ---
     * This is the elastic re-grow case: a shrink removes the daemon but
     * the pool entry survives, so the regrant arrives as a duplicate. The
     * pool entry must be reused, its slots must NOT be counted a second
     * time, and the incoming PRTE_NODE_STATE_ADDED marking must carry
     * across or the DVM extension will skip the node entirely. */
    before = pool_count();
    prte_ras_base.total_slots_alloc = 0;
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    nd = mknode(&nodes, "unittest-n01", 4);
    nd->state = PRTE_NODE_STATE_ADDED;
    rc = prte_ras_base_node_insert(&nodes, NULL);
    CHECK("dedup: rc", PRTE_SUCCESS == rc);
    CHECK("dedup: list drained", pmix_list_is_empty(&nodes));
    CHECK("dedup: no duplicate entry", pool_count() == before);
    CHECK("dedup: slots not double counted", 0 == prte_ras_base.total_slots_alloc);
    PMIX_DESTRUCT(&nodes);

    found = prte_node_match(NULL, "unittest-n01");
    CHECK("dedup: still findable", NULL != found);
    if (NULL != found) {
        CHECK("dedup: ADDED carried across", PRTE_NODE_STATE_ADDED == found->state);
        CHECK("dedup: slots unchanged", 4 == found->slots);
    }

    /* --- PRTE_NODE_ADD_SLOTS adjusts rather than replaces --- */
    found = prte_node_match(NULL, "unittest-n02");
    CHECK("addslots: n02 present", NULL != found);
    if (NULL != found) {
        found->slots_max = 8;
        PMIX_CONSTRUCT(&nodes, pmix_list_t);
        nd = mknode(&nodes, "unittest-n02", 3);
        prte_set_bool_attribute(&nd->attributes, PRTE_NODE_ADD_SLOTS, PRTE_ATTR_LOCAL, true);
        rc = prte_ras_base_node_insert(&nodes, NULL);
        PMIX_DESTRUCT(&nodes);
        CHECK("addslots: rc", PRTE_SUCCESS == rc);
        /* 6 + 3 = 9, clamped to slots_max of 8 */
        CHECK("addslots: clamped to slots_max", 8 == found->slots);
    }

    /* --- FQDN normalization: short name kept, full name preserved --- */
    before = pool_count();
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, "unittest-n03.example.com", 2);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("fqdn: rc", PRTE_SUCCESS == rc);
    CHECK("fqdn: one node added", pool_count() == before + 1);
    found = prte_node_match(NULL, "unittest-n03");
    CHECK("fqdn: short name resolves", NULL != found);
    if (NULL != found) {
        CHECK("fqdn: name truncated", 0 == strcmp(found->name, "unittest-n03"));
        CHECK("fqdn: rawname kept", NULL != found->rawname &&
              0 == strcmp(found->rawname, "unittest-n03.example.com"));
        /* both spellings must resolve, or a later --host using the FQDN
         * would fabricate a second entry for the same machine */
        CHECK("fqdn: long name resolves too",
              found == prte_node_match(NULL, "unittest-n03.example.com"));
    }

    /* --- every resource manager's names are checked here, all before any
     * goes in: a name that is empty, over 255 bytes, holds a space or a
     * control character, or begins with '-' refuses the whole list, and
     * anything else is taken as the resource manager gives it --- */
    {
        char longname[300];
        const char *bad[] = {"", "unittest bad", "unittest\tbad", "unittest\nbad",
                             "-unittest-bad", "unittest\x01" "bad", longname};
        const char *odd[] = {"unittest-odd&<>\"'", "unittest-odd+x:y@z%w"};
        size_t b;

        memset(longname, 'a', 256);
        longname[256] = '\0';
        fprintf(stdout, "-- the next cases are refused; the messages they print are expected --\n");
        for (b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
            before = pool_count();
            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            mknode(&nodes, "unittest-goodfirst", 1);
            mknode(&nodes, bad[b], 1);
            rc = prte_ras_base_node_insert(&nodes, NULL);
            PMIX_LIST_DESTRUCT(&nodes);
            CHECK("badname: refused", PRTE_ERR_SILENT == rc);
            CHECK("badname: nothing inserted", pool_count() == before);
            CHECK("badname: not even the good one before it",
                  NULL == prte_node_match(NULL, "unittest-goodfirst"));
        }
        /* 255 bytes is a name a host may have */
        longname[255] = '\0';
        before = pool_count();
        PMIX_CONSTRUCT(&nodes, pmix_list_t);
        mknode(&nodes, longname, 1);
        for (b = 0; b < sizeof(odd) / sizeof(odd[0]); b++) {
            mknode(&nodes, odd[b], 1);
        }
        rc = prte_ras_base_node_insert(&nodes, NULL);
        PMIX_LIST_DESTRUCT(&nodes);
        CHECK("oddname: taken", PRTE_SUCCESS == rc);
        CHECK("oddname: all three inserted", pool_count() == before + 3);
    }

    /* --- an empty list is a no-op, not an error --- */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    before = pool_count();
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("empty: rc", PRTE_SUCCESS == rc);
    CHECK("empty: pool untouched", pool_count() == before);

    return failures;
}

/*
 * The bootstrap rank contract, on which both ras/bootstrap's pool layout
 * and plm's daemon-vpid assignment depend.
 *
 * A bootstrapped daemon computes its OWN vpid from prte.conf, via
 * prte_bootstrap_my_identity(), before it ever contacts the HNP - and
 * prted_report_launch() then looks it up in daemons->procs by the rank it
 * claims. So the HNP has to reach the same number independently, from the
 * same authority. ras/bootstrap records it as the node's pool index and
 * plm reads it back out as the vpid; what makes that round trip safe is
 * that ranks over a well-formed DVMNodes list are exactly 1..N with no
 * gaps, so the pool slots are contiguous and rank_of/host_of_rank are
 * inverses.
 *
 * A host listed twice breaks precisely that property, which is why
 * ras/bootstrap rejects it rather than letting a permanently unclaimable
 * rank stall DVM formation.
 */
/*
 * The DVMNodes list of prte.conf, expanded: "base[width:ranges]suffix"
 * names one node per number in the ranges, zero-padded to the width. A
 * list that is not well formed is refused, never expanded in part.
 */
static int boot_nodes(const char *dir, const char *nodes, prte_bootstrap_config_t *cfg)
{
    char *path = NULL;
    FILE *fp;
    int rc;

    if (0 > pmix_asprintf(&path, "%s/prte.conf", dir) || NULL == path) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    fp = fopen(path, "w");
    if (NULL == fp) {
        free(path);
        return PRTE_ERROR;
    }
    fprintf(fp, "DVMControllerHost=ctrl\nDVMNodes=%s\n", nodes);
    fclose(fp);
    /* writable by its owner only, whatever the umask: anything more is
     * refused (prte_open_config_file) */
    chmod(path, 0644);
    free(path);
    rc = prte_bootstrap_parse(cfg);
    return rc;
}

/*
 * prte.conf names the DVM's key, its controller and its nodes, and a
 * DVMNodes "file:" list names the nodes too, so each is read only if
 * nobody but root or the user we run as could have written it - the file
 * and the directory holding it. Either was read with a plain fopen(), so
 * whoever could write it decided which key a bootstrapped daemon trusts
 * and which controller it joins.
 */
static bool nodes_are(prte_bootstrap_config_t *cfg, const char *expected);

/* The first owner, from the file holding the PRRTE library this test runs
 * upward, who is not root - found the way prte_open_config_file() finds
 * it - or 0 if there is none or the library cannot be found. */
static uid_t library_owner(void)
{
    char lib[PRTE_PATH_MAX];
    struct stat st;
    char *slash;
    uid_t owner = 0;
    bool found = false;
#if defined(__linux__)
    FILE *fp = fopen("/proc/self/maps", "r");
    char line[PATH_MAX + 128];
    unsigned long start, end, inode;
    uintptr_t addr = (uintptr_t) &prte_open_config_file;
    char *name, *nl;
    int n;

    if (NULL == fp) {
        return 0;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        n = 0;
        if (3 != sscanf(line, "%lx-%lx %*s %*s %*s %lu %n", &start, &end, &inode, &n) ||
            0 == n || addr < start || addr >= end) {
            continue;
        }
        name = line + n;
        if (NULL != (nl = strchr(name, '\n'))) {
            *nl = '\0';
        }
        if (0 != inode && '/' == name[0] && sizeof(lib) > strlen(name)) {
            strcpy(lib, name);
            found = true;
        }
        break;
    }
    fclose(fp);
#elif defined(HAVE_DLFCN_H) && defined(HAVE_DLADDR)
    Dl_info info;
    char *real;

    if (0 != dladdr((const void *) (uintptr_t) &prte_open_config_file, &info) &&
        NULL != info.dli_fname && NULL != (real = realpath(info.dli_fname, NULL))) {
        if (sizeof(lib) > strlen(real)) {
            strcpy(lib, real);
            found = true;
        }
        free(real);
    }
#endif
    if (!found) {
        return 0;
    }
    while (0 == owner && 0 == lstat(lib, &st)) {
        owner = st.st_uid;
        if (NULL == (slash = strrchr(lib, '/')) || slash == lib) {
            break;
        }
        *slash = '\0';
    }
    return owner;
}

static int test_bootstrap_file_refused(void)
{
    int failures = 0;
    char dir[] = "/tmp/prte_boot_file_XXXXXX";
    char *savedir = prte_install_dirs.sysconfdir;
    char *conf = NULL, *list = NULL, *spec = NULL, *real = NULL;
    prte_bootstrap_config_t cfg;
    FILE *fp;

    if (NULL == mkdtemp(dir)) {
        fprintf(stderr, "FAIL [bootfile]: mkdtemp\n");
        return 1;
    }
    prte_install_dirs.sysconfdir = dir;
    pmix_asprintf(&conf, "%s/prte.conf", dir);
    pmix_asprintf(&list, "%s/nodes.txt", dir);
    pmix_asprintf(&spec, "file:%s", list);
    pmix_asprintf(&real, "%s/real.conf", dir);
    fprintf(stdout, "-- the next cases refuse configuration files; the messages they print "
                    "are expected --\n");

    CHECK("bootfile: a file only its owner can write is read",
          PRTE_SUCCESS == boot_nodes(dir, "bn[2:1-2]", &cfg) && nodes_are(&cfg, "bn01,bn02"));
    prte_bootstrap_config_free(&cfg);

    /* our own group may write it - unless we are root, which takes no
     * group write. Given our group explicitly: on the BSDs a new file
     * takes its directory's, and /tmp's is wheel */
    CHECK("bootfile: our group given", 0 == chown(conf, (uid_t) -1, getegid()));
    chmod(conf, 0664);
    if (0 == geteuid()) {
        CHECK("bootfile: as root, one its group can write is refused",
              PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
    } else {
        CHECK("bootfile: one a group we are in can write is read",
              PRTE_SUCCESS == prte_bootstrap_parse(&cfg));
    }
    prte_bootstrap_config_free(&cfg);
    chmod(conf, 0646);
    CHECK("bootfile: one others can write is refused", PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
    prte_bootstrap_config_free(&cfg);
    chmod(conf, 0644);

    /* a symbolic link at the name, to a file that would pass */
    rename(conf, real);
    CHECK("bootfile: a symlink is refused",
          0 == symlink(real, conf) && PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
    prte_bootstrap_config_free(&cfg);
    unlink(conf);
    /* ...and a second name for it */
    CHECK("bootfile: a file with another name is refused",
          0 == link(real, conf) && PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
    prte_bootstrap_config_free(&cfg);
    unlink(real);

    /* the directory holding it */
    chmod(dir, 0777);
    CHECK("bootfile: a directory anyone can write is refused",
          PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
    prte_bootstrap_config_free(&cfg);
    CHECK("bootfile: our group given to the directory", 0 == chown(dir, (uid_t) -1, getegid()));
    chmod(dir, 0770);
    if (0 == geteuid()) {
        CHECK("bootfile: as root, a directory its group can write is refused",
              PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
    } else {
        CHECK("bootfile: a directory a group we are in can write is read",
              PRTE_SUCCESS == prte_bootstrap_parse(&cfg));
    }
    prte_bootstrap_config_free(&cfg);
    chmod(dir, 01777);
    CHECK("bootfile: ...unless it is sticky", PRTE_SUCCESS == prte_bootstrap_parse(&cfg));
    prte_bootstrap_config_free(&cfg);
    chmod(dir, 0700);

    /* a node list in a file of its own */
    fp = fopen(list, "w");
    if (NULL != fp) {
        fprintf(fp, "ln1\nln2\n");
        fclose(fp);
    }
    chmod(list, 0644);
    CHECK("bootfile: a node list file only its owner can write is read",
          PRTE_SUCCESS == boot_nodes(dir, spec, &cfg) && nodes_are(&cfg, "ln1,ln2"));
    prte_bootstrap_config_free(&cfg);
    chmod(list, 0666);
    CHECK("bootfile: one anyone can write is refused", PRTE_SUCCESS != boot_nodes(dir, spec, &cfg));
    prte_bootstrap_config_free(&cfg);
    chmod(list, 0644);

    /* owned by another user - only root can make one */
    if (0 == geteuid()) {
        CHECK("bootfile: prte.conf owned by another user is refused",
              0 == chown(conf, 1, 1) && PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
        prte_bootstrap_config_free(&cfg);
        CHECK("bootfile: prte.conf given back", 0 == chown(conf, 0, 0));
        CHECK("bootfile: a directory owned by another user is refused",
              0 == chown(dir, 1, 1) && PRTE_SUCCESS != prte_bootstrap_parse(&cfg));
        prte_bootstrap_config_free(&cfg);
        CHECK("bootfile: the directory given back", 0 == chown(dir, 0, 0));
        /* the owner of the library we run, or of a directory above it,
         * could have replaced it: an install one user made for others, a
         * build tree root runs */
        {
            uid_t lowner = library_owner();

            if (0 != lowner) {
                CHECK("bootfile: as root, prte.conf and its directory owned by the library's "
                      "owner are read",
                      0 == chown(conf, lowner, (gid_t) -1) &&
                          0 == chown(dir, lowner, (gid_t) -1) &&
                          PRTE_SUCCESS == prte_bootstrap_parse(&cfg));
                prte_bootstrap_config_free(&cfg);
                CHECK("bootfile: given back to root",
                      0 == chown(conf, 0, 0) && 0 == chown(dir, 0, 0));
            } else {
                fprintf(stdout, "  SKIP bootfile: the library owner's files (everything above "
                                "the library is root's)\n");
            }
        }
    } else {
        fprintf(stdout, "  SKIP bootfile: another user's files (needs root)\n");
    }

    prte_install_dirs.sysconfdir = savedir;
    unlink(conf);
    unlink(list);
    rmdir(dir);
    free(conf);
    free(list);
    free(spec);
    free(real);
    if (0 == failures) {
        fprintf(stdout, "PASSED test_bootstrap_file_refused\n");
    }
    return failures;
}

static bool nodes_are(prte_bootstrap_config_t *cfg, const char *expected)
{
    char *got = PMIx_Argv_join(cfg->nodes, ',');
    bool same = (NULL != got && 0 == strcmp(got, expected));

    if (!same) {
        fprintf(stderr, "    nodes: got \"%s\", expected \"%s\"\n",
                (NULL == got) ? "(none)" : got, expected);
    }
    free(got);
    return same;
}

static int test_bootstrap_nodelist(void)
{
    int failures = 0;
    char dir[] = "/tmp/prte_boot_test_XXXXXX";
    char *savedir = prte_install_dirs.sysconfdir, *conf = NULL;
    prte_bootstrap_config_t cfg;
    const struct {
        const char *nodes;
        const char *expected;   /* NULL: must be refused */
    } cases[] = {
        {"bn[2:1-3]", "bn01,bn02,bn03"},
        {"bn[3:5]", "bn005"},
        {"bn[2:8-11]-ib", "bn08-ib,bn09-ib,bn10-ib,bn11-ib"},
        {"head,bn[2:1,3]", "head,bn01,bn03"},
        {"bn[0:7-8]", "bn7,bn8"},
        /* a number wider than its field is written in full */
        {"bn[1:9-10]", "bn9,bn10"},
        {"bn[-5:1-3]", NULL},
        {"bn[21:1-2]", NULL},
        {"bn[x:1-2]", NULL},
        {"bn[2x:1-2]", NULL},
        {"bn[2:5-3]", NULL},
        {"bn[2:1-2000000]", NULL},
        {"bn[2:1-2x]", NULL},
        {"bn[2:-3]", NULL},
    };
    size_t n;

    if (NULL == mkdtemp(dir)) {
        fprintf(stderr, "FAIL [bootnodes]: mkdtemp\n");
        return 1;
    }
    prte_install_dirs.sysconfdir = dir;
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        char label[96];
        int rc = boot_nodes(dir, cases[n].nodes, &cfg);

        snprintf(label, sizeof(label), "bootnodes: %s", cases[n].nodes);
        if (NULL == cases[n].expected) {
            CHECK(label, PRTE_SUCCESS != rc);
        } else {
            CHECK(label, PRTE_SUCCESS == rc && nodes_are(&cfg, cases[n].expected));
        }
        prte_bootstrap_config_free(&cfg);
    }
    prte_install_dirs.sysconfdir = savedir;
    if (0 <= pmix_asprintf(&conf, "%s/prte.conf", dir) && NULL != conf) {
        unlink(conf);
        free(conf);
    }
    rmdir(dir);
    return failures;
}

static int test_bootstrap_ranks(void)
{
    int failures = 0;
    prte_bootstrap_config_t cfg;
    pmix_rank_t rank;
    const char *host;
    int rc;

    /* --- controller separate from the node list --- */
    memset(&cfg, 0, sizeof(cfg));
    cfg.cluster = strdup("test");
    cfg.ctrlhost = strdup("ctrl");
    cfg.keep_fqdn = false;
    PMIx_Argv_append_nosize(&cfg.nodes, "bn01");
    PMIx_Argv_append_nosize(&cfg.nodes, "bn02");
    PMIx_Argv_append_nosize(&cfg.nodes, "bn03");

    CHECK("bootranks: controller is rank 0",
          PRTE_SUCCESS == prte_bootstrap_rank_of(&cfg, "ctrl", &rank) && 0 == rank);
    /* contiguous 1..N is what lets the pool slot double as the rank */
    rc = prte_bootstrap_rank_of(&cfg, "bn01", &rank);
    CHECK("bootranks: first entry is rank 1", PRTE_SUCCESS == rc && 1 == rank);
    rc = prte_bootstrap_rank_of(&cfg, "bn02", &rank);
    CHECK("bootranks: second entry is rank 2", PRTE_SUCCESS == rc && 2 == rank);
    rc = prte_bootstrap_rank_of(&cfg, "bn03", &rank);
    CHECK("bootranks: third entry is rank 3", PRTE_SUCCESS == rc && 3 == rank);
    CHECK("bootranks: a stranger is not a member",
          PRTE_SUCCESS != prte_bootstrap_rank_of(&cfg, "bn99", &rank));
    /* controller not in the list => N+1 daemons */
    CHECK("bootranks: daemon count", 4 == prte_bootstrap_num_daemons(&cfg));

    /* rank_of and host_of_rank must be inverses, or the HNP and the daemons
     * disagree about who holds which vpid */
    for (rank = 1; rank <= 3; rank++) {
        pmix_rank_t back;

        host = NULL;
        rc = prte_bootstrap_host_of_rank(&cfg, rank, &host);
        CHECK("bootranks: rank resolves to a host", PRTE_SUCCESS == rc && NULL != host);
        if (PRTE_SUCCESS != rc || NULL == host) {
            continue;
        }
        rc = prte_bootstrap_rank_of(&cfg, host, &back);
        CHECK("bootranks: round trip", PRTE_SUCCESS == rc && back == rank);
    }
    prte_bootstrap_config_free(&cfg);

    /* --- controller listed among the nodes: its entry consumes no rank --- */
    memset(&cfg, 0, sizeof(cfg));
    cfg.cluster = strdup("test");
    cfg.ctrlhost = strdup("bn02");
    PMIx_Argv_append_nosize(&cfg.nodes, "bn01");
    PMIx_Argv_append_nosize(&cfg.nodes, "bn02");   /* the controller, mid-list */
    PMIx_Argv_append_nosize(&cfg.nodes, "bn03");

    rc = prte_bootstrap_rank_of(&cfg, "bn02", &rank);
    CHECK("bootranks(ctrl-in-list): controller still rank 0",
          PRTE_SUCCESS == rc && 0 == rank);
    rc = prte_bootstrap_rank_of(&cfg, "bn01", &rank);
    CHECK("bootranks(ctrl-in-list): rank 1", PRTE_SUCCESS == rc && 1 == rank);
    /* the skipped controller entry must NOT leave a gap */
    rc = prte_bootstrap_rank_of(&cfg, "bn03", &rank);
    CHECK("bootranks(ctrl-in-list): still contiguous", PRTE_SUCCESS == rc && 2 == rank);
    CHECK("bootranks(ctrl-in-list): daemon count", 3 == prte_bootstrap_num_daemons(&cfg));
    prte_bootstrap_config_free(&cfg);

    /* --- a duplicated host is what ras/bootstrap must reject --- */
    memset(&cfg, 0, sizeof(cfg));
    cfg.cluster = strdup("test");
    cfg.ctrlhost = strdup("ctrl");
    PMIx_Argv_append_nosize(&cfg.nodes, "bn01");
    PMIx_Argv_append_nosize(&cfg.nodes, "bn02");
    PMIx_Argv_append_nosize(&cfg.nodes, "bn01");   /* duplicate */
    PMIx_Argv_append_nosize(&cfg.nodes, "bn03");

    /* both occurrences resolve to the FIRST one's rank... */
    rc = prte_bootstrap_rank_of(&cfg, "bn01", &rank);
    CHECK("bootranks(dup): duplicate collapses to one rank",
          PRTE_SUCCESS == rc && 1 == rank);
    /* ...so the position it would have held is never handed to anybody, and
     * the last entry's rank runs past the number of distinct hosts */
    rc = prte_bootstrap_rank_of(&cfg, "bn03", &rank);
    CHECK("bootranks(dup): later ranks are pushed out", PRTE_SUCCESS == rc && 4 == rank);
    host = NULL;
    rc = prte_bootstrap_host_of_rank(&cfg, 3, &host);
    CHECK("bootranks(dup): rank 3 maps back to a host that is not rank 3",
          PRTE_SUCCESS == rc && NULL != host &&
          PRTE_SUCCESS == prte_bootstrap_rank_of(&cfg, host, &rank) && 3 != rank);
    prte_bootstrap_config_free(&cfg);

    return failures;
}

/*
 * A component may pre-assign a node's pool slot by setting node->index
 * before handing it over. ras/bootstrap depends on this: a bootstrapped
 * daemon computes its own vpid from the config file, so the HNP has to
 * land the node at the slot matching that canonical rank rather than at
 * whatever slot the append order happens to produce.
 */
static int test_preassigned_index(void)
{
    int failures = 0;
    pmix_list_t nodes;
    prte_node_t *nd, *found;
    int rc, slot;

    /* pick a slot well clear of anything already in the pool */
    slot = prte_node_pool->size + 16;

    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    nd = mknode(&nodes, "unittest-boot01", 1);
    nd->index = slot;
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("preindex: rc", PRTE_SUCCESS == rc);

    found = prte_node_match(NULL, "unittest-boot01");
    CHECK("preindex: findable", NULL != found);
    if (NULL != found) {
        /* the whole point: the assignment survives the insert */
        CHECK("preindex: landed at the requested slot", slot == found->index);
        CHECK("preindex: pool agrees",
              found == (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, slot));
    }

    /* a slot that is already occupied is a malformed request: fall back to
     * an append rather than clobbering the node that is already there */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    nd = mknode(&nodes, "unittest-boot02", 1);
    nd->index = slot;                       /* same slot as boot01 */
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("preindex: collision rc", PRTE_SUCCESS == rc);
    CHECK("preindex: occupant untouched",
          found == (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, slot));
    nd = prte_node_match(NULL, "unittest-boot02");
    CHECK("preindex: collider still inserted", NULL != nd);
    if (NULL != nd) {
        CHECK("preindex: collider moved elsewhere", slot != nd->index);
    }

    /* the default (-1) still means "append to the lowest free slot" */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, "unittest-boot03", 1);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("preindex: default rc", PRTE_SUCCESS == rc);
    nd = prte_node_match(NULL, "unittest-boot03");
    CHECK("preindex: appended node indexed", NULL != nd && 0 < nd->index);

    return failures;
}

/*
 * The HNP's node is pre-entered at pool index 0 before any component runs,
 * so an incoming entry for the local host must update that entry in place
 * rather than adding a second one -- otherwise the DVM would try to launch
 * a daemon on itself.
 */
static int test_hnp_dedup(void)
{
    int failures = 0;
    pmix_list_t nodes;
    prte_node_t *hnp, *nd;
    bool established;
    int before, rc;

    hnp = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, 0);
    CHECK("hnp: node at index 0", NULL != hnp);
    if (NULL == hnp) {
        return failures;
    }

    before = pool_count();
    prte_ras_base.total_slots_alloc = 0;
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, prte_process_info.nodename, 12);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("hnp: rc", PRTE_SUCCESS == rc);
    CHECK("hnp: no duplicate local node", pool_count() == before);
    CHECK("hnp: slots adopted", 12 == hnp->slots);
    CHECK("hnp: counted once", 12 == prte_ras_base.total_slots_alloc);
    CHECK("hnp: marked allocated", prte_hnp_is_allocated);

    /* Once the DVM's first allocation is made, the count stands. A session
     * naming this node without one ("localhost", which reads as one slot)
     * left it at a single slot for every job after. */
    established = prte_ras_base.allocation_established;
    prte_ras_base.allocation_established = true;
    PRTE_FLAG_UNSET(hnp, PRTE_NODE_FLAG_SLOTS_GIVEN);
    hnp->slots_max = 14;
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    nd = mknode(&nodes, prte_process_info.nodename, 1);
    PRTE_FLAG_SET(nd, PRTE_NODE_FLAG_SLOTS_GIVEN);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("hnp: named again rc", PRTE_SUCCESS == rc);
    CHECK("hnp: named again, no duplicate", pool_count() == before);
    CHECK("hnp: named again, slots kept", 12 == hnp->slots);
    CHECK("hnp: named again, limit kept", 14 == hnp->slots_max);
    CHECK("hnp: named again, whose count it is kept",
          !PRTE_FLAG_TEST(hnp, PRTE_NODE_FLAG_SLOTS_GIVEN));
    CHECK("hnp: named again, not counted again", 12 == prte_ras_base.total_slots_alloc);

    /* ...except to a request that adjusts it, within its limit */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    nd = mknode(&nodes, prte_process_info.nodename, 1);
    prte_set_bool_attribute(&nd->attributes, PRTE_NODE_ADD_SLOTS, PRTE_ATTR_LOCAL, true);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("hnp: adjusted rc", PRTE_SUCCESS == rc);
    CHECK("hnp: adjusted by the request", 13 == hnp->slots);
    CHECK("hnp: adjustment counted", 13 == prte_ras_base.total_slots_alloc);
    prte_remove_attribute(&hnp->attributes, PRTE_NODE_ADD_SLOTS);

    /* a DVM whose first allocation left this node out has given it no
     * count, so the first request to name it does */
    prte_hnp_is_allocated = false;
    hnp->slots = 0;
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, prte_process_info.nodename, 5);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("hnp: first named later rc", PRTE_SUCCESS == rc);
    CHECK("hnp: first named later, slots adopted", 5 == hnp->slots);
    CHECK("hnp: first named later, marked allocated", prte_hnp_is_allocated);

    prte_ras_base.allocation_established = established;
    return failures;
}

/*
 * An allocation is where a resource manager's names enter the system, so
 * node_insert puts them in the form every comparison expects - without
 * their domain, unless prte_keep_fqdn_hostnames - BEFORE it compares any.
 * It used to shorten a name only once it had decided the node was new:
 *
 *  - a PBS node file naming the HNP's node "n01.cluster.org", on a host
 *    whose gethostname() says "n01", was not taken for the HNP's node, went
 *    into the pool a second time, and had a daemon started beside the HNP
 *    that nothing was ever launched through;
 *  - "--add-host n02.cluster.org" on a DVM that already held "n02" missed
 *    the pool entry the same way and added a second "n02".
 *
 * Neither needs a name resolved: prte_do_not_resolve is on here.
 */
static int test_insert_fqdn_at_entry(void)
{
    int failures = 0;
    pmix_list_t nodes;
    prte_node_t *hnp, *nd;
    char *save;
    char **save_aliases;
    bool save_resolve, save_keep;
    int before, rc;

    hnp = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, 0);
    CHECK("entry: node at index 0", NULL != hnp);
    if (NULL == hnp) {
        return failures;
    }

    /* this node goes by its short name and has no qualified alias - as on
     * a host whose gethostname() returns the short one - and the pool's
     * entry for it is named that way */
    save = prte_process_info.nodename;
    save_aliases = prte_process_info.aliases;
    save_resolve = prte_do_not_resolve;
    save_keep = prte_keep_fqdn_hostnames;
    prte_process_info.nodename = strdup(hnp->name);
    prte_process_info.aliases = NULL;
    prte_do_not_resolve = true;
    prte_keep_fqdn_hostnames = false;

    /* the allocation names this node with its domain */
    before = pool_count();
    prte_ras_base.total_slots_alloc = 0;
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    nd = mknode(&nodes, "x", 7);
    free(nd->name);
    pmix_asprintf(&nd->name, "%s.cluster.test", hnp->name);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("entry: hnp rc", PRTE_SUCCESS == rc);
    CHECK("entry: the qualified hnp entry is the hnp's node", pool_count() == before);
    CHECK("entry: the hnp's node takes its slots", 7 == hnp->slots);
    CHECK("entry: and counts them once", 7 == prte_ras_base.total_slots_alloc);

    /* a node the pool holds by its short name, named again with a domain */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, "unittest-entry-n02", 2);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("entry: short node rc", PRTE_SUCCESS == rc);
    before = pool_count();
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, "unittest-entry-n02.cluster.test", 2);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("entry: qualified duplicate rc", PRTE_SUCCESS == rc);
    CHECK("entry: the qualified name is the node the pool holds", pool_count() == before);

    /* kept whole, the two are different names - and different nodes */
    prte_keep_fqdn_hostnames = true;
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    mknode(&nodes, "unittest-entry-n02.other.test", 2);
    rc = prte_ras_base_node_insert(&nodes, NULL);
    PMIX_DESTRUCT(&nodes);
    CHECK("entry: kept rc", PRTE_SUCCESS == rc);
    CHECK("entry: a kept qualified name is a node of its own", pool_count() == before + 1);
    nd = prte_node_match(NULL, "unittest-entry-n02.other.test");
    CHECK("entry: and keeps its name whole",
          NULL != nd && 0 == strcmp(nd->name, "unittest-entry-n02.other.test"));

    PMIx_Argv_free(prte_process_info.aliases);
    free(prte_process_info.nodename);
    prte_process_info.nodename = save;
    prte_process_info.aliases = save_aliases;
    prte_do_not_resolve = save_resolve;
    prte_keep_fqdn_hostnames = save_keep;
    return failures;
}

/*
 * Every component fills in the same vtable and the driver dereferences the
 * slots it uses without further checks beyond a NULL test on allocate.
 */
static int test_module_contract(void)
{
    int failures = 0;
    size_t i;
    struct {
        const char *name;
        bool needs_allocate;
    } mods[] = {
        {"hosts",      true},
        {"simulator",  true},
        {"testrm",     true},
        {"bootstrap",  true},
        /* ras/slurm is covered the same way by test_slurm_allocation() */
        /* ras/pmix contributes nothing to initial discovery -- its
         * allocate is a deliberate TAKE_NEXT_OPTION stub -- but the slot
         * must still be filled so the driver has something to call */
        {"pmix",       true},
    };

    /* Ask each component for its module rather than naming the module
     * symbol.  Those symbols live in libprrte only while the component is
     * built into it; with --enable-mca-dso the component is a separate
     * object and the symbol is not there to link against, which is what
     * this file's own find_ras_component() was already written for. */
    for (i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
        pmix_mca_base_component_t *comp = find_ras_component(mods[i].name);
        pmix_mca_base_module_t *module = NULL;
        prte_ras_base_module_t *mod;
        int pri = 0;

        if (NULL != comp && NULL != comp->pmix_mca_query_component &&
            PRTE_SUCCESS == comp->pmix_mca_query_component(&module, &pri) &&
            NULL != module) {
            mod = (prte_ras_base_module_t *) module;
        } else {
            /* the component is absent, or declines to serve this
             * environment; its module is still worth checking if this
             * build put it somewhere we can see */
            mod = ras_module_symbol(mods[i].name);
        }
        if (NULL == mod) {
            fprintf(stdout, "  SKIP module contract for %s (%s)\n", mods[i].name,
                    NULL == comp ? "not built" : "component declined, module not linkable");
            continue;
        }
        if (mods[i].needs_allocate && NULL == mod->allocate) {
            fprintf(stderr, "FAIL [module contract]: %s has no allocate\n", mods[i].name);
            failures++;
        }
    }

    /* the modify path is what serves PMIx_Allocation_request */
    for (i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
        pmix_mca_base_component_t *comp;
        pmix_mca_base_module_t *module = NULL;
        int pri = 0;

        if (0 != strcmp("hosts", mods[i].name) && 0 != strcmp("pmix", mods[i].name)) {
            continue;
        }
        prte_ras_base_module_t *m;

        comp = find_ras_component(mods[i].name);
        if (NULL != comp && NULL != comp->pmix_mca_query_component &&
            PRTE_SUCCESS == comp->pmix_mca_query_component(&module, &pri) &&
            NULL != module) {
            m = (prte_ras_base_module_t *) module;
        } else {
            m = ras_module_symbol(mods[i].name);
        }
        if (NULL == m) {
            continue;
        }
        if (NULL == m->modify) {
            fprintf(stderr, "FAIL [module contract]: %s has no modify\n", mods[i].name);
            failures++;
        }
    }

    return failures;
}

/*
 * An allocation has exactly one owner: ras selects a single module, the
 * highest-priority candidate whose init() succeeds.
 *
 * It used to keep every module that answered and walk the list, and that is
 * what made a PMIX_ALLOC_NEW the real allocator had declined fall through to
 * ras/hosts, which added nodes the scheduler had never granted.  So "exactly
 * one" is the property under test, not an implementation detail.
 *
 * This runs with every RM environment variable unset, so the only component
 * that can answer is `hosts` -- which is also the assertion that ras/pmix
 * stays out of the way: it is priority 20 against hosts' 1 and would win if
 * it still answered unconditionally, and since its allocate() only ever
 * returns TAKE_NEXT_OPTION there would then be nothing left to read a
 * hostfile.
 */
static int test_select(void)
{
    int failures = 0;
    prte_ras_base_selected_module_t *mod;
    int rc;

    /* keep a developer's own allocation out of the result */
    unsetenv("SLURM_JOBID");
    unsetenv("PBS_ENVIRONMENT");
    unsetenv("PBS_JOBID");
    unsetenv("COBALT_JOBID");
    unsetenv("PE_HOSTFILE");
    unsetenv("JOB_ID");
    unsetenv("SGE_ROOT");

    rc = pmix_mca_base_framework_open(&prte_ras_base_framework,
                                      PMIX_MCA_BASE_OPEN_DEFAULT);
    CHECK("select: framework opened", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        return failures;
    }

    rc = prte_ras_base_select();
    CHECK("select: rc", PRTE_SUCCESS == rc);
    CHECK("select: exactly one module selected",
          1 == pmix_list_get_size(&prte_ras_base.selected_modules));

    mod = (prte_ras_base_selected_module_t *)
              pmix_list_get_first(&prte_ras_base.selected_modules);
    if (NULL == mod) {
        fprintf(stderr, "FAIL [select]: nothing selected\n");
        return failures + 1;
    }
    CHECK("select: module present", NULL != mod->module);
    CHECK("select: component present", NULL != mod->component);
    /* hosts is the catch-all: without it there is no --host/--hostfile
     * handling and no local-host fallback */
    CHECK("select: hosts is the owner with no RM in the environment",
          NULL != mod->component &&
          0 == strcmp("hosts", mod->component->pmix_mca_component_name));
    CHECK("select: hosts is priority 1", 1 == mod->pri);

    /* ...and PRRTE is its own authority over a hostfile allocation, so
     * add-host may grow the pool */
    CHECK("select: a hostfile allocation is not scheduler-owned",
          !prte_ras_base.scheduler_owned);
    CHECK("select: the flag came from the module",
          NULL != mod->module &&
          mod->module->scheduler_owned == prte_ras_base.scheduler_owned);

    /* select() latches -- a second call must be a harmless no-op rather
     * than selecting a second time */
    rc = prte_ras_base_select();
    CHECK("select: idempotent rc", PRTE_SUCCESS == rc);
    CHECK("select: still exactly one module",
          1 == pmix_list_get_size(&prte_ras_base.selected_modules));

    return failures;
}

static int test_flag_string(void)
{
    int failures = 0;
    prte_node_t *nd;
    char *s;

    nd = PMIX_NEW(prte_node_t);

    s = prte_ras_base_flag_string(nd);
    CHECK("flags: none", NULL != s && NULL != strstr(s, "NONE"));
    free(s);

    PRTE_FLAG_SET(nd, PRTE_NODE_FLAG_DAEMON_LAUNCHED);
    s = prte_ras_base_flag_string(nd);
    CHECK("flags: daemon launched", NULL != s && NULL != strstr(s, "DAEMON_LAUNCHED"));
    free(s);

    PRTE_FLAG_SET(nd, PRTE_NODE_FLAG_SLOTS_GIVEN);
    PRTE_FLAG_SET(nd, PRTE_NODE_FLAG_OVERSUBSCRIBED);
    s = prte_ras_base_flag_string(nd);
    CHECK("flags: multiple rendered", NULL != s &&
          NULL != strstr(s, "DAEMON_LAUNCHED") &&
          NULL != strstr(s, "SLOTS_GIVEN") &&
          NULL != strstr(s, "OVERSUBSCRIBED"));
    free(s);

    PMIX_RELEASE(nd);
    return failures;
}

/* locate a component by name in whatever the framework opened, static or
 * dlopened -- the same list prte_ras_base_select() walks */
static pmix_mca_base_component_t *find_ras_component(const char *name)
{
    pmix_mca_base_component_list_item_t *cli;

    PMIX_LIST_FOREACH(cli, &prte_ras_base_framework.framework_components,
                      pmix_mca_base_component_list_item_t) {
        if (NULL != cli->cli_component &&
            0 == strcmp(name, cli->cli_component->pmix_mca_component_name)) {
            return (pmix_mca_base_component_t *) cli->cli_component;
        }
    }
    return NULL;
}

/*
 * ras/pmix must not answer a query unless someone has pointed it at a
 * scheduler.
 *
 * It used to answer unconditionally, "in case the system includes a scheduler
 * that supports PMIx operations".  That was survivable only while the
 * framework kept every module that answered, because this component's
 * allocate() always returns TAKE_NEXT_OPTION - it forwards requests to a
 * scheduler, it never discovers nodes - so the next module down did the
 * allocating.  With one module selected, an unconditional answer at priority
 * 20 beats ras/hosts at 1 and there is nothing left to read a hostfile.
 *
 * Driven through the framework rather than by naming the component's symbols:
 * ras-pmix may be a plugin, in which case it has none in libprrte, and naming
 * prte_mca_ras_pmix_component here fails the --enable-mca-dso link outright.
 * The switch is reached the same way anything else reaches another
 * component's parameter - look the MCA variable up by name, and write through
 * the pointer to the registering code's own storage that get_value returns.
 */
static int test_pmix_gate(void)
{
    int failures = 0;
    pmix_mca_base_component_t *comp;
    pmix_mca_base_module_t *module = NULL;
    bool *sched_switch = NULL;
    int pri = -1, rc, vari;

    comp = find_ras_component("pmix");
    if (NULL == comp) {
        fprintf(stdout, "SKIP test_pmix_gate: ras/pmix component not found\n");
        return 0;
    }
    vari = pmix_mca_base_var_find("prte", "ras", "pmix", "system_scheduler");
    if (0 > vari ||
        PMIX_SUCCESS != pmix_mca_base_var_get_value(vari, &sched_switch, NULL, NULL) ||
        NULL == sched_switch) {
        fprintf(stdout, "SKIP test_pmix_gate: ras_pmix_system_scheduler not registered\n");
        return 0;
    }
    CHECK("pmix: has a query function", NULL != comp->pmix_mca_query_component);
    if (NULL == comp->pmix_mca_query_component) {
        return failures;
    }

    /* nothing configured: no scheduler to forward to, so no module */
    rc = comp->pmix_mca_query_component(&module, &pri);
    CHECK("pmix: refuses when not pointed at a scheduler",
          PRTE_SUCCESS != rc || NULL == module);

    /* point it at one - any one of the connection parameters is the
     * statement of intent, and the system-scheduler switch is the one with
     * no string to free afterwards */
    *sched_switch = true;
    module = NULL;
    pri = -1;
    rc = comp->pmix_mca_query_component(&module, &pri);
    *sched_switch = false;

    CHECK("pmix: answers once pointed at a scheduler", PRTE_SUCCESS == rc);
    CHECK("pmix: returns a module", NULL != module);
    CHECK("pmix: at priority 20", 20 == pri);
    /* and what it allocates belongs to that scheduler, so add-host may not
     * grow it */
    CHECK("pmix: is scheduler-owned",
          NULL == module ||
          ((prte_ras_base_module_t *) module)->scheduler_owned);

    if (NULL != module) {
        prte_ras_base_module_t *mod = (prte_ras_base_module_t *) module;
        pmix_list_t nodes;

        /* Ordinarily it discovers nothing: this component forwards runtime
         * requests to a scheduler and contributes no node to initial
         * discovery - not even hosts the command line named, which it
         * reports rather than reads.  Worth pinning because the query gate
         * above makes it the sole selected module whenever anyone points it
         * at a scheduler, so this return is what sends the base to its
         * local-node fallback rather than to another allocator.
         *
         * ras_pmix_seed_pool is the exception: the DVM then starts on the
         * hosts named, as ras/hosts would read them, for the scheduler to
         * allocate. */
        CHECK("pmix: has an allocate", NULL != mod->allocate);
        if (NULL != mod->allocate) {
            prte_job_t *jdata;
            prte_app_context_t *app;
            prte_node_t *nd;
            bool *seed = NULL;
            int seedvar;

            jdata = PMIX_NEW(prte_job_t);
            app = PMIX_NEW(prte_app_context_t);
            app->idx = pmix_pointer_array_add(jdata->apps, app);
            jdata->num_apps = 1;

            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            CHECK("pmix: allocate with no hosts contributes nothing",
                  PRTE_ERR_TAKE_NEXT_OPTION == mod->allocate(jdata, &nodes));
            CHECK("pmix: ... and leaves the list empty",
                  0 == pmix_list_get_size(&nodes));

            prte_set_attribute(&app->attributes, PRTE_APP_DASH_HOST, PRTE_ATTR_GLOBAL,
                               "seed-a:2,seed-b:2", PMIX_STRING);
            CHECK("pmix: allocate does not read --host unless seeding",
                  PRTE_ERR_TAKE_NEXT_OPTION == mod->allocate(jdata, &nodes));
            CHECK("pmix: ... and leaves the list empty",
                  0 == pmix_list_get_size(&nodes));

            seedvar = pmix_mca_base_var_find("prte", "ras", "pmix", "seed_pool");
            if (0 > seedvar ||
                PMIX_SUCCESS != pmix_mca_base_var_get_value(seedvar, &seed, NULL, NULL) ||
                NULL == seed) {
                CHECK("pmix: ras_pmix_seed_pool is registered", false);
            } else {
                *seed = true;
                rc = mod->allocate(jdata, &nodes);
                *seed = false;
                CHECK("pmix: seeding reads --host", PRTE_SUCCESS == rc);
                CHECK("pmix: ... every host named", 2 == pmix_list_get_size(&nodes));
                PMIX_LIST_FOREACH(nd, &nodes, prte_node_t) {
                    CHECK("pmix: ... by name",
                          0 == strcmp(nd->name, "seed-a") || 0 == strcmp(nd->name, "seed-b"));
                    CHECK("pmix: ... with its slots", 2 == nd->slots);
                }
            }
            PMIX_LIST_DESTRUCT(&nodes);
            PMIX_RELEASE(jdata);
        }

        /* init() must hand the component's connection parameters to the code
         * that goes looking for the scheduler.
         *
         * Every ras_pmix_* connection parameter is the name of a PMIx attach
         * attribute - ras_pmix_uri is PMIX_SERVER_URI, the retry pair is
         * PMIX_CONNECT_MAX_RETRIES/PMIX_CONNECT_RETRY_DELAY - and not one of
         * them was ever handed to anything: the attach passed only
         * PMIX_CONNECT_TO_SCHEDULER and PMIX_TOOL_CONNECT_OPTIONAL, so PRRTE
         * scanned for a rendezvous and took whatever it found while the
         * parameter naming the scheduler the site meant was accepted,
         * reported by prte_info, used to decide that this component is the
         * allocator - and then ignored.
         *
         * The retry pair is what this checks because it is the half that is
         * always published (the parameters document defaults, so a user who
         * reads that is entitled to get them) and because it needs no string
         * MCA variable to be written from the test. */
        CHECK("pmix: has an init", NULL != mod->init);
        if (NULL != mod->init) {
            bool sawmax = false, sawdelay = false;
            size_t d;

            CHECK("pmix: init succeeds", PRTE_SUCCESS == mod->init());
            for (d = 0; d < prte_pmix_server_globals.nscheddirs; d++) {
                if (PMIx_Check_key(prte_pmix_server_globals.scheduler_directives[d].key,
                                   PMIX_CONNECT_MAX_RETRIES)) {
                    sawmax = true;
                } else if (PMIx_Check_key(prte_pmix_server_globals.scheduler_directives[d].key,
                                          PMIX_CONNECT_RETRY_DELAY)) {
                    sawdelay = true;
                }
            }
            CHECK("pmix: init publishes the retry count", sawmax);
            CHECK("pmix: init publishes the retry delay", sawdelay);
            /* leave nothing behind for the rest of the suite */
            prte_pmix_set_scheduler_directives(NULL, 0);
        }

        /* With no scheduler reachable, modify() must say UNREACH.
         *
         * It used to say PMIX_ERR_TAKE_NEXT_OPTION, from a time when the
         * framework kept every module that answered and ras/hosts could
         * serve the request locally further down the list.  Selection keeps
         * exactly one module now, so there is no next option: the driver's
         * loop simply ends and req->pstatus is left holding the
         * PMIX_ERR_NOT_SUPPORTED it was seeded with, telling the requester
         * the operation is unsupported when the truth is that the scheduler
         * is out of touch - "give up" where "try again" was meant.
         *
         * scheduler_lookup_done is what makes this deterministic and cheap:
         * prte_pmix_set_scheduler() looks for a scheduler exactly once, and
         * with the search already marked done it answers UNREACH without
         * going near PMIx_tool_attach_to_server (a blocking rendezvous scan
         * this test has no business performing). */
        CHECK("pmix: has a modify", NULL != mod->modify);
        if (NULL != mod->modify) {
            prte_pmix_server_req_t *req;
            bool saved = prte_pmix_server_globals.scheduler_lookup_done;

            prte_pmix_server_globals.scheduler_lookup_done = true;
            req = PMIX_NEW(prte_pmix_server_req_t);
            req->allocdir = PMIX_ALLOC_EXTEND;
            CHECK("pmix: modify reports UNREACH with no scheduler",
                  PMIX_ERR_UNREACH == mod->modify(req));
            PMIX_RELEASE(req);
            prte_pmix_server_globals.scheduler_lookup_done = saved;
        }

        /* With a scheduler, modify() sends it a relay copy of the request -
         * the requester's PMIX_USERID and PMIX_GRPID as PMIx gave them, and
         * PMIX_REQUESTOR added - and the request itself must keep its own
         * info. The request is completed here once
         * the scheduler answers, and a release by allocation id checks the
         * requester's PMIX_USERID there: when modify() pointed the request
         * at the copy, that check found none, and the release was refused
         * PMIX_ERR_NO_PERMISSIONS after the scheduler had made it.
         *
         * A scheduler that is connected and already the primary server lets
         * prte_pmix_set_scheduler() succeed without going near PMIx; the
         * send itself then fails, since this process is connected to
         * nothing, and that is the point at which the old code had already
         * repointed the request. */
        if (NULL != mod->modify) {
            prte_pmix_server_req_t *req;
            bool saved_connected = prte_pmix_server_globals.scheduler_connected;
            bool saved_primary_set = prte_pmix_server_globals.primary_server_set;
            pmix_proc_t saved_sched, saved_primary;
            pmix_info_t *info;
            uint32_t uid = 4242, gid = 4343, got = 0;
            bool sawuid = false, sawreq = false;
            size_t n;

            PMIX_XFER_PROCID(&saved_sched, &prte_pmix_server_globals.scheduler);
            PMIX_XFER_PROCID(&saved_primary, &prte_pmix_server_globals.primary_server);
            PMIX_LOAD_PROCID(&prte_pmix_server_globals.scheduler, "test-scheduler", 0);
            PMIX_XFER_PROCID(&prte_pmix_server_globals.primary_server,
                             &prte_pmix_server_globals.scheduler);
            prte_pmix_server_globals.scheduler_connected = true;
            prte_pmix_server_globals.primary_server_set = true;

            PMIX_INFO_CREATE(info, 3);
            PMIX_INFO_LOAD(&info[0], PMIX_ALLOC_ID, "test-alloc", PMIX_STRING);
            PMIX_INFO_LOAD(&info[1], PMIX_USERID, &uid, PMIX_UINT32);
            PMIX_INFO_LOAD(&info[2], PMIX_GRPID, &gid, PMIX_UINT32);
            req = PMIX_NEW(prte_pmix_server_req_t);
            req->allocdir = PMIX_ALLOC_RELEASE;
            req->info = info;
            req->ninfo = 3;
            req->copy = true;

            CHECK("pmix: modify does not report a send that failed",
                  PMIX_SUCCESS != mod->modify(req));
            CHECK("pmix: modify leaves the request its own info",
                  info == req->info && 3 == req->ninfo);
            for (n = 0; NULL != req->info && n < req->ninfo; n++) {
                if (PMIx_Check_key(req->info[n].key, PMIX_USERID) &&
                    PMIX_SUCCESS == PMIx_Value_get_number(&req->info[n].value, &got,
                                                          PMIX_UINT32)) {
                    sawuid = (uid == got);
                } else if (PMIx_Check_key(req->info[n].key, PMIX_REQUESTOR)) {
                    sawreq = true;
                }
            }
            CHECK("pmix: the request keeps the requester's PMIX_USERID", sawuid);
            CHECK("pmix: the request is not given the scheduler's PMIX_REQUESTOR", !sawreq);
            PMIX_RELEASE(req);

            prte_pmix_server_globals.scheduler_connected = saved_connected;
            prte_pmix_server_globals.primary_server_set = saved_primary_set;
            PMIX_XFER_PROCID(&prte_pmix_server_globals.scheduler, &saved_sched);
            PMIX_XFER_PROCID(&prte_pmix_server_globals.primary_server, &saved_primary);
        }
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_pmix_gate\n");
    }
    return failures;
}

/*
 * ras/hosts allocate(): a hostfile specification naming no file must be
 * refused, not indexed.
 *
 * PMIx_Argv_split answers "nothing" with NULL rather than with an empty
 * array, so "" and "," both split to NULL and the loop walking the result
 * dereferenced address zero.  The command line reaches this: the persistent
 * branch of prte.c joins --hostfile's values raw (the prterun branch
 * absolutizes each one first, which is why only prte gets here with an empty
 * string), so `prte --hostfile ''` and `prte --hostfile ,` both segfaulted
 * the DVM master inside prte_ras_base_allocate - before there was a node
 * pool, a daemon or an errmgr to fail over.
 *
 * Driven through the module vtable rather than by naming allocate(): it is
 * static, and reaching the component the way the base does is also the only
 * spelling that works whether it was linked statically or loaded as a
 * plugin.
 */
static int test_hosts_empty_hostfile(void)
{
    int failures = 0;
    pmix_mca_base_component_t *comp;
    pmix_mca_base_module_t *module = NULL;
    prte_ras_base_module_t *mod;
    int pri = -1, rc;
    size_t n;
    const char *specs[] = {"", ",", ",,", NULL};

    comp = find_ras_component("hosts");
    if (NULL == comp) {
        fprintf(stdout, "SKIP test_hosts_empty_hostfile: ras/hosts not found\n");
        return 0;
    }
    CHECK("hosts: has a query function", NULL != comp->pmix_mca_query_component);
    if (NULL == comp->pmix_mca_query_component) {
        return failures;
    }
    rc = comp->pmix_mca_query_component(&module, &pri);
    CHECK("hosts: always answers the query", PRTE_SUCCESS == rc && NULL != module);
    CHECK("hosts: at priority 1", 1 == pri);
    if (NULL == module) {
        return failures;
    }
    mod = (prte_ras_base_module_t *) module;
    CHECK("hosts: has an allocate", NULL != mod->allocate);
    if (NULL == mod->allocate) {
        return failures;
    }

    for (n = 0; NULL != specs[n]; n++) {
        prte_job_t *jdata;
        prte_app_context_t *app;
        pmix_list_t nodes;

        jdata = PMIX_NEW(prte_job_t);
        app = PMIX_NEW(prte_app_context_t);
        app->idx = pmix_pointer_array_add(jdata->apps, app);
        jdata->num_apps = 1;
        prte_set_attribute(&app->attributes, PRTE_APP_HOSTFILE, PRTE_ATTR_GLOBAL,
                           (void *) specs[n], PMIX_STRING);
        PMIX_CONSTRUCT(&nodes, pmix_list_t);

        rc = mod->allocate(jdata, &nodes);
        CHECK("hosts: a hostfile naming no file is refused",
              PRTE_SUCCESS != rc && PRTE_ERR_TAKE_NEXT_OPTION != rc);
        CHECK("hosts: ... and contributes no nodes",
              0 == pmix_list_get_size(&nodes));

        PMIX_LIST_DESTRUCT(&nodes);
        PMIX_RELEASE(jdata);
    }

    if (0 == failures) {
        fprintf(stdout, "PASSED test_hosts_empty_hostfile\n");
    }
    return failures;
}

/*
 * ras/hosts modify(): the hostfile an allocation request names with
 * PMIX_ADD_HOSTFILE.
 *
 * It is read on the master's progress thread, so it is opened the way the
 * other hostfile readers open one - non-blocking, and only a regular file
 * is read. A bare fopen() of a FIFO with no writer never returned, which
 * left the progress thread blocked; the alarm turns a regression of that
 * into a failure rather than a hang. Each host's name, and the user before
 * an '@', must be a name a host or user can have, as on a --host list.
 */
/* An add-hostfile request: one of our own when uid is PRTE_INVALID_UID,
 * otherwise from a requester PMIx says is uid */
static pmix_status_t hosts_add_hostfile_as(prte_ras_base_module_t *mod, const char *path,
                                           uid_t uid)
{
    prte_pmix_server_req_t *req;
    pmix_status_t rc;
    uint32_t id = (uint32_t) uid;

    req = PMIX_NEW(prte_pmix_server_req_t);
    req->ninfo = (PRTE_INVALID_UID == uid) ? 1 : 2;
    req->info = PMIx_Info_create(req->ninfo);
    PMIX_INFO_LOAD(&req->info[0], PMIX_ADD_HOSTFILE, path, PMIX_STRING);
    if (PRTE_INVALID_UID == uid) {
        PMIX_LOAD_PROCID(&req->tproc, PRTE_PROC_MY_NAME->nspace, PRTE_PROC_MY_NAME->rank);
    } else {
        PMIX_LOAD_PROCID(&req->tproc, "unit-test-addhf-tool", 0);
        PMIX_INFO_LOAD(&req->info[1], PMIX_USERID, &id, PMIX_UINT32);
    }
    rc = mod->modify(req);
    PMIX_RELEASE(req);
    return rc;
}

static pmix_status_t hosts_add_hostfile(prte_ras_base_module_t *mod, const char *path)
{
    return hosts_add_hostfile_as(mod, path, PRTE_INVALID_UID);
}

static int write_hostfile(const char *path, const char *content)
{
    FILE *fp = fopen(path, "w");

    if (NULL == fp) {
        return -1;
    }
    fputs(content, fp);
    return fclose(fp);
}

static int test_hosts_add_hostfile(void)
{
    int failures = 0;
    pmix_mca_base_component_t *comp;
    pmix_mca_base_module_t *module = NULL;
    prte_ras_base_module_t *mod;
    int pri = -1;
    char dir[] = "/tmp/prte-ras-addhf-XXXXXX";
    char *path = NULL;
    size_t n;
    prte_node_t *hnp = NULL;
    int before = 0, bmax = 0;
    char line[128], clabel[160];
    struct {
        const char *entry;
        int slots;
    } counts[] = {{"slots=4", 4},       {"slots+=2", 6},  {"slots-=1", 5},
                  {"slots=+2", 7},      {"slots=-3", 4},  {"slots += 1", 5},
                  {"", 5},              {"port=22", 5},   {"cpu=3", 3},
                  {"max_slots=9", 3},   {"slots=12", 9},  {"max_slots=6", 6},
                  {"slots=2 max-slots=8", 2}, {"slots-=5", 0}};
    struct {
        const char *content;
        bool accepted;
    } cases[] = {
        {"prte-unit-test-hnp\n", true},
        {"prte-unit-test-hnp slots=1\n", true},
        {"prte-unit-test-hnp slots = 1  # one\n", true},
        /* a word that is not a count of slots is not read as one */
        {"prte-unit-test-hnp nosuch=3\n", false},
        {"prte-unit-test-hnp slots\n", false},
        {"prte-unit-test-hnp slots=x\n", false},
        {"prte-unit-test-hnp slots+=-2\n", false},
        {"prte-unit-test-hnp slots=5 max_slots=3\n", false},
        /* an account to reach the host as is refused, from anyone */
        {"someuser@prte-unit-test-hnp\n", false},
        {"# a comment\n\n  prte-unit-test-hnp\n", true},
        {"bad$name\n", false},
        {"-oops\n", false},
        {"\"quoted\"\n", false},
        {"someuser@\n", false},
        {"@prte-unit-test-hnp\n", false},
        {"bad;user@prte-unit-test-hnp\n", false},
        {"-l@prte-unit-test-hnp\n", false},
        {"prte-unit-test-hnp\nok-host\nnot`ok\n", false},
    };

    comp = find_ras_component("hosts");
    if (NULL == comp || NULL == comp->pmix_mca_query_component ||
        PRTE_SUCCESS != comp->pmix_mca_query_component(&module, &pri) || NULL == module) {
        fprintf(stdout, "SKIP test_hosts_add_hostfile: ras/hosts not found\n");
        return 0;
    }
    mod = (prte_ras_base_module_t *) module;
    CHECK("addhf: has a modify", NULL != mod->modify);
    if (NULL == mod->modify || NULL == mkdtemp(dir)) {
        return failures + 1;
    }

    /* a FIFO with no writer: refused, and at once */
    pmix_asprintf(&path, "%s/fifo", dir);
    CHECK("addhf: mkfifo", 0 == mkfifo(path, 0600));
    alarm(30);
    CHECK("addhf: a FIFO is refused",
          PMIX_OPERATION_SUCCEEDED != hosts_add_hostfile(mod, path));
    alarm(0);
    unlink(path);
    free(path);

    /* a directory */
    CHECK("addhf: a directory is refused",
          PMIX_OPERATION_SUCCEEDED != hosts_add_hostfile(mod, dir));

    /* a path that is not there */
    pmix_asprintf(&path, "%s/nosuch", dir);
    CHECK("addhf: a missing file is refused",
          PMIX_OPERATION_SUCCEEDED != hosts_add_hostfile(mod, path));
    free(path);

    /* the names in the file. Every accepted case names only the HNP's node,
     * which is already in the pool, so nothing is inserted */
    pmix_asprintf(&path, "%s/hostfile", dir);
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        char label[128];
        pmix_status_t rc;

        if (0 != write_hostfile(path, cases[n].content)) {
            CHECK("addhf: write hostfile", false);
            continue;
        }
        rc = hosts_add_hostfile(mod, path);
        snprintf(label, sizeof(label), "addhf: %s %s", cases[n].accepted ? "accepts" : "refuses",
                 cases[n].content);
        if (cases[n].accepted) {
            CHECK(label, PMIX_OPERATION_SUCCEEDED == rc);
        } else {
            CHECK(label, PMIX_OPERATION_SUCCEEDED != rc);
        }
    }
    /* the count of a host the pool already holds */
    {
        hnp = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, 0);
        CHECK("addhf: the pool holds our node", NULL != hnp);
        if (NULL != hnp) {
            before = hnp->slots;
            bmax = hnp->slots_max;
        }
        for (n = 0; NULL != hnp && n < sizeof(counts) / sizeof(counts[0]); n++) {
            snprintf(line, sizeof(line), "prte-unit-test-hnp %s\n", counts[n].entry);
            CHECK("addhf: write hostfile", 0 == write_hostfile(path, line));
            snprintf(clabel, sizeof(clabel), "addhf: \"%s\" leaves %d slots", counts[n].entry,
                     counts[n].slots);
            CHECK(clabel, PMIX_OPERATION_SUCCEEDED == hosts_add_hostfile(mod, path) &&
                             counts[n].slots == hnp->slots);
        }
        if (NULL != hnp) {
            hnp->slots = before;
            hnp->slots_max = bmax;
        }
    }
    /* A file of hosts is read as whoever named it - and an account to reach
     * a host as is refused even from our own user, who may otherwise name
     * any host */
    CHECK("addhf: write hostfile", 0 == write_hostfile(path, "someuser@prte-unit-test-hnp\n"));
    CHECK("addhf: not even our own user may name an account",
          PMIX_ERR_BAD_PARAM == hosts_add_hostfile_as(mod, path, prte_process_info.euid));
    CHECK("addhf: write hostfile", 0 == write_hostfile(path, "prte-unit-test-hnp\n"));
    CHECK("addhf: our own user may name the host",
          PMIX_OPERATION_SUCCEEDED == hosts_add_hostfile_as(mod, path, prte_process_info.euid));
    /* another user's request is read as that user, which a process not
     * running as root cannot become - so here the file cannot be opened
     * for it at all, login or not */
    if (0 != prte_process_info.euid) {
        CHECK("addhf: write hostfile", 0 == write_hostfile(path, "prte-unit-test-hnp\n"));
        CHECK("addhf: another user's file is not read as us",
              PMIX_OPERATION_SUCCEEDED
                  != hosts_add_hostfile_as(mod, path, prte_process_info.euid + 1));
    }
    unlink(path);
    free(path);
    rmdir(dir);


    if (0 == failures) {
        fprintf(stdout, "PASSED test_hosts_add_hostfile\n");
    }
    return failures;
}

/*
 * ras/slurm, exercised the way the base exercises it: query the component
 * for a module, then drive that module's allocate().
 *
 * This is the whole of what the component can do without jansson --
 * serve_extend_req, serve_release_req and serve_cancel_req each return
 * PRTE_ERR_NOT_AVAILABLE when prte_ras_slurm_have_jansson() is false -- and
 * it is the half that needs no live scheduler. Going through the vtable
 * rather than calling in directly is not a workaround: it is the only way
 * the DVM ever reaches this code, and it keeps the test working whether the
 * component was linked statically or loaded as a plugin.
 *
 * The elastic modify surface is deliberately not here. It shells out to
 * sbatch/scontrol and only means anything across multiple nodes, so it
 * belongs to contrib/dockerswarm -- which is also the only automated build
 * that configures --with-jansson and therefore compiles the JSON parser.
 *
 * The rejection cases below make the component log the refusals it is
 * supposed to log, so a passing run of this test still prints SLURM error
 * text. That output is the point, not a symptom.
 */
static int test_slurm_allocation(void)
{
    int failures = 0;
    pmix_mca_base_component_t *comp;
    pmix_mca_base_module_t *module;
    prte_ras_base_module_t *mod;
    prte_job_t *jdata;
    pmix_list_t nodes;
    prte_node_t *nd;
    char *toolong;
    /* SLURM_NODELIST is a compressed regex; "node[01-04]" must come back as
     * four zero-padded names, and "4(x4)" as four slots on each of them */
    static const char *expect[] = {"node01", "node02", "node03", "node04"};
    size_t i;
    int rc, pri;

    comp = find_ras_component("slurm");
    if (NULL == comp) {
#if PRTE_TEST_HAVE_RAS_SLURM
        fprintf(stderr,
                "SKIP [slurm]: component was built but the framework does not "
                "have it. It is a plugin, so a tree that has not been installed "
                "-- or one built with --enable-testbuild-launchers, where its "
                "JSON parser resolves to nothing -- has nothing to load.\n");
#else
        fprintf(stderr, "SKIP [slurm]: component not built on this platform\n");
#endif
        return 0;
    }
    CHECK("slurm: has a query function", NULL != comp->pmix_mca_query_component);
    if (NULL == comp->pmix_mca_query_component) {
        return failures;
    }

    /* "detect": no SLURM in the environment means the job is not ours */
    unsetenv("SLURM_JOBID");
    module = NULL;
    pri = -1;
    rc = comp->pmix_mca_query_component(&module, &pri);
    CHECK("slurm query: no module without SLURM_JOBID", NULL == module);
    CHECK("slurm query: declines without SLURM_JOBID", PRTE_SUCCESS != rc);

    setenv("SLURM_JOBID", "12345", 1);
    module = NULL;
    pri = -1;
    rc = comp->pmix_mca_query_component(&module, &pri);
    CHECK("slurm query: rc", PRTE_SUCCESS == rc);
    CHECK("slurm query: offers a module", NULL != module);
    /* the framework guide documents this ordering: slurm sits below the
     * nodefile-driven RMs and above the catch-all */
    CHECK("slurm query: priority 50", 50 == pri);
    if (NULL == module) {
        return failures;
    }

    mod = (prte_ras_base_module_t *) module;
    /* the vtable contract, on the module the component actually hands out.
     * slurm is the only component implementing shrink_complete today; if
     * another grows it, the base cycles every module for it. release_allocation
     * is unset - the session stack now retains its own reference and drains
     * itself at finalize, so the reactive hook is no longer needed. */
    CHECK("slurm contract: allocate", NULL != mod->allocate);
    CHECK("slurm contract: init", NULL != mod->init);
    CHECK("slurm contract: modify", NULL != mod->modify);
    CHECK("slurm contract: shrink_complete", NULL != mod->shrink_complete);
    CHECK("slurm contract: release_allocation unset", NULL == mod->release_allocation);
    if (NULL == mod->allocate) {
        return failures;
    }
    /* init() builds the session stack that allocate() pushes onto. The
     * framework does this at selection; nothing has selected slurm here
     * because test_select() ran with SLURM_JOBID unset. */
    if (NULL != mod->init) {
        CHECK("slurm init: rc", PRTE_SUCCESS == mod->init());
    }

    jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);

    /* "report": the compressed nodelist expands into real nodes */
    setenv("SLURM_NODELIST", "node[01-04]", 1);
    setenv("SLURM_TASKS_PER_NODE", "4(x4)", 1);
    unsetenv("SLURM_CPUS_PER_TASK");
    unsetenv("SLURM_NNODES");
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = mod->allocate(jdata, &nodes);
    CHECK("slurm allocate: rc", PRTE_SUCCESS == rc);
    CHECK("slurm allocate: node count", 4 == pmix_list_get_size(&nodes));
    i = 0;
    PMIX_LIST_FOREACH(nd, &nodes, prte_node_t) {
        if (i < sizeof(expect) / sizeof(expect[0])) {
            CHECK("slurm allocate: node name",
                  NULL != nd->name && 0 == strcmp(expect[i], nd->name));
            CHECK("slurm allocate: slots per node", 4 == nd->slots);
            CHECK("slurm allocate: node is up", PRTE_NODE_STATE_UP == nd->state);
        }
        i++;
    }
    PMIX_LIST_DESTRUCT(&nodes);

    /* SLURM_NODELIST is per-job, not per-step, so a second step re-reads the
     * same list. Returning SUCCESS here would insert the whole allocation a
     * second time; the contract is PRTE_EXISTS with nothing added. */
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = mod->allocate(jdata, &nodes);
    CHECK("slurm allocate: re-discovery reports EXISTS", PRTE_EXISTS == rc);
    CHECK("slurm allocate: re-discovery adds nothing", 0 == pmix_list_get_size(&nodes));
    PMIX_LIST_DESTRUCT(&nodes);

    /* the nodelist and the slot counts are parsed strictly: each case below
     * is a new job, so none of them can be answered by the one above */
    {
        static const struct {
            const char *jobid, *nodelist, *tasks, *what;
        } bad[] = {
            {"20001", "n[3-1]", "1", "a reversed range"},
            {"20002", "n[0-4294967295]", "1", "a range past any node count"},
            {"20003", "n[1-2]junk,m1", "1(x3)", "text after a range"},
            {"20004", "n[1-2]", "-4(x2)", "a negative slot count"},
            {"20005", "n[1-2]", "4(x-2)", "a negative repeat"},
            {"20006", "n[1-2]", "4x", "text after a slot count"},
            {"20007", "n[1-2]", "4294967300(x2)", "a slot count past an int"},
        };
        size_t b;

        for (b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
            setenv("SLURM_JOBID", bad[b].jobid, 1);
            setenv("SLURM_NODELIST", bad[b].nodelist, 1);
            setenv("SLURM_TASKS_PER_NODE", bad[b].tasks, 1);
            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            rc = mod->allocate(jdata, &nodes);
            if (PRTE_SUCCESS == rc) {
                fprintf(stderr, "  accepted %s\n", bad[b].what);
            }
            CHECK("slurm allocate: refuses a malformed nodelist or slot count",
                  PRTE_SUCCESS != rc);
            PMIX_LIST_DESTRUCT(&nodes);
        }

        /* and a well-formed mix of a range and a bare name still parses */
        setenv("SLURM_JOBID", "20010", 1);
        setenv("SLURM_NODELIST", "n[1-2],m1", 1);
        setenv("SLURM_TASKS_PER_NODE", "2(x2),3", 1);
        PMIX_CONSTRUCT(&nodes, pmix_list_t);
        rc = mod->allocate(jdata, &nodes);
        CHECK("slurm allocate: a range and a name", PRTE_SUCCESS == rc);
        CHECK("slurm allocate: ...give three nodes", 3 == pmix_list_get_size(&nodes));
        i = 0;
        PMIX_LIST_FOREACH(nd, &nodes, prte_node_t) {
            CHECK("slurm allocate: ...with their own slot counts",
                  (2 > i ? 2 : 3) == nd->slots);
            i++;
        }
        PMIX_LIST_DESTRUCT(&nodes);
        /* the job is the user salloc/prte ran as, and its session says so */
        {
            prte_session_t *ss = prte_get_session_object(20010);

            CHECK("slurm allocate: the job's session is recorded", NULL != ss);
            CHECK("slurm allocate: ...as our own user's",
                  NULL != ss && prte_process_info.euid == ss->owner_uid &&
                  prte_process_info.egid == ss->owner_gid);
        }
    }

    /* SLURM_CPUS_PER_TASK changes nothing PRRTE does with an allocation,
     * so a value of it is no reason to refuse one - "0" and "2x" each did */
    {
        static const char *cpt[] = {"0", "2x", "2"};
        static const char *ids[] = {"20021", "20022", "20023"};
        size_t c;

        for (c = 0; c < sizeof(cpt) / sizeof(cpt[0]); c++) {
            setenv("SLURM_JOBID", ids[c], 1);
            setenv("SLURM_NODELIST", "c[1-2]", 1);
            setenv("SLURM_TASKS_PER_NODE", "2(x2)", 1);
            setenv("SLURM_CPUS_PER_TASK", cpt[c], 1);
            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            rc = mod->allocate(jdata, &nodes);
            if (PRTE_SUCCESS != rc) {
                fprintf(stderr, "  refused SLURM_CPUS_PER_TASK=%s\n", cpt[c]);
            }
            CHECK("slurm allocate: SLURM_CPUS_PER_TASK does not refuse it",
                  PRTE_SUCCESS == rc && 2 == pmix_list_get_size(&nodes));
            PMIX_LIST_DESTRUCT(&nodes);
        }
        unsetenv("SLURM_CPUS_PER_TASK");
    }

    /* SLURM_NNODES bounds how many names SLURM_NODELIST may expand to; a
     * range was otherwise held only at INT_MAX, and expanded name by name */
    {
        static const struct {
            const char *jobid, *nodelist, *tasks, *nnodes;
            bool good;
            const char *what;
        } nn[] = {
            {"20031", "q[1-4]", "1(x4)", "4", true, "exactly the job's nodes"},
            {"20032", "q[1-4]", "1(x4)", "3", false, "a range past the node count"},
            {"20033", "q[1-2],r1", "1(x3)", "2", false, "a name past the node count"},
            {"20034", "q[1-2],q[5-6]", "1(x4)", "3", false, "a second range past it"},
            {"20035", "q[0-2147483647]", "1", "4", false, "a huge range"},
            {"20036", "q[1-2]", "1(x2)", "2x", false, "a malformed SLURM_NNODES"},
            {"20037", "q[1-2]", "1(x2)", "0", false, "a zero SLURM_NNODES"},
            {"20038", "q1", "4", "30", true, "fewer names than nodes"},
        };
        size_t b;

        for (b = 0; b < sizeof(nn) / sizeof(nn[0]); b++) {
            setenv("SLURM_JOBID", nn[b].jobid, 1);
            setenv("SLURM_NODELIST", nn[b].nodelist, 1);
            setenv("SLURM_TASKS_PER_NODE", nn[b].tasks, 1);
            setenv("SLURM_NNODES", nn[b].nnodes, 1);
            PMIX_CONSTRUCT(&nodes, pmix_list_t);
            rc = mod->allocate(jdata, &nodes);
            if (nn[b].good != (PRTE_SUCCESS == rc)) {
                fprintf(stderr, "  %s %s\n", (PRTE_SUCCESS == rc) ? "accepted" : "refused",
                        nn[b].what);
            }
            CHECK("slurm allocate: SLURM_NNODES bounds the nodelist",
                  nn[b].good == (PRTE_SUCCESS == rc));
            PMIX_LIST_DESTRUCT(&nodes);
        }
        unsetenv("SLURM_NNODES");
    }

    /* The jobid reaches scontrol/sbatch command lines, so it is a taint
     * boundary: tag_node_allocation and assign_new_session both run it
     * through validate_jobid, and allocate() must fail rather than carry a
     * shell metacharacter forward. */
    setenv("SLURM_JOBID", "1;rm -rf /", 1);
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = mod->allocate(jdata, &nodes);
    CHECK("slurm allocate: rejects a jobid with a shell metacharacter",
          PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);

    setenv("SLURM_JOBID", "$(id)", 1);
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = mod->allocate(jdata, &nodes);
    CHECK("slurm allocate: rejects a jobid with a substitution", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);

    setenv("SLURM_JOBID", "12a45", 1);
    PMIX_CONSTRUCT(&nodes, pmix_list_t);
    rc = mod->allocate(jdata, &nodes);
    CHECK("slurm allocate: rejects a non-numeric jobid", PRTE_SUCCESS != rc);
    PMIX_LIST_DESTRUCT(&nodes);

    /* check_taint bounds SLURM_NODELIST by ras_slurm_max_envar_length
     * (default 32000) before anything tries to parse it */
    toolong = malloc(64 * 1024);
    CHECK("slurm allocate: test allocation", NULL != toolong);
    if (NULL != toolong) {
        memset(toolong, 'a', 64 * 1024 - 1);
        toolong[64 * 1024 - 1] = '\0';
        setenv("SLURM_JOBID", "12346", 1);
        setenv("SLURM_NODELIST", toolong, 1);
        PMIX_CONSTRUCT(&nodes, pmix_list_t);
        rc = mod->allocate(jdata, &nodes);
        CHECK("slurm allocate: rejects an over-length nodelist",
              PRTE_ERR_BAD_PARAM == rc);
        PMIX_LIST_DESTRUCT(&nodes);
        free(toolong);
    }

    if (NULL != mod->finalize) {
        mod->finalize();
    }
    unsetenv("SLURM_JOBID");
    unsetenv("SLURM_NODELIST");
    unsetenv("SLURM_TASKS_PER_NODE");

    return failures;
}

/*
 * prte_ras_base_dvm_is_growing() -- the precondition that decides whether a
 * PMIX_ALLOC_RELEASE may start a shrink campaign now or has to be parked until
 * the DVM settles (#2617). It is a pure function of the daemon job and the grow
 * campaign list, so it is exactly the sort of decision this test can pin; what
 * it guards -- an unreachable daemon stalling the shrink broadcast -- needs the
 * dockerswarm harness.
 *
 * The three states of a growing DVM each get a case, and so does the one that
 * must NOT read as growing: a daemon that failed to start never reports a URI,
 * and if that counted it would park every later release for the life of the
 * DVM.
 */
static int test_dvm_growing(void)
{
    int failures = 0;
    prte_job_t *djob;
    prte_proc_t *d1;
    prte_grow_campaign_t *camp;

    djob = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);

    /* a settled DVM: one daemon besides us, and it has reported home */
    d1 = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&d1->name, PRTE_PROC_MY_NAME->nspace, 1);
    d1->rml_uri = strdup("1;tcp://127.0.0.1:1234");
    PRTE_FLAG_SET(d1, PRTE_PROC_FLAG_ALIVE);
    pmix_pointer_array_set_item(djob->procs, 1, d1);
    CHECK("dvm_is_growing: a settled DVM is not growing",
          !prte_ras_base_dvm_is_growing());

    /* state 1: the grow has been requested but setup_virtual_machine has not
     * run yet -- no campaign exists and the new daemons have no procs */
    prte_set_bool_attribute(&djob->attributes, PRTE_JOB_EXTEND_DVM, PRTE_ATTR_LOCAL, true);
    CHECK("dvm_is_growing: a requested-but-unstarted grow is growing",
          prte_ras_base_dvm_is_growing());
    prte_remove_attribute(&djob->attributes, PRTE_JOB_EXTEND_DVM);
    CHECK("dvm_is_growing: settled again once the attribute is consumed",
          !prte_ras_base_dvm_is_growing());

    /* state 2: launch in progress -- a campaign is recorded */
    camp = PMIX_NEW(prte_grow_campaign_t);
    camp->ntargets = 1;
    camp->targets = (pmix_rank_t *) malloc(sizeof(pmix_rank_t));
    camp->targets[0] = 2;
    pmix_list_append(&prte_grow_campaigns, &camp->super);
    CHECK("dvm_is_growing: a recorded grow campaign is growing",
          prte_ras_base_dvm_is_growing());
    pmix_list_remove_item(&prte_grow_campaigns, &camp->super);
    PMIX_RELEASE(camp);
    CHECK("dvm_is_growing: settled again once the campaign drains",
          !prte_ras_base_dvm_is_growing());

    /* state 3: a daemon recorded as launched that has never reported in.
     * rml_uri is the test, and only rml_uri: ALIVE and RUNNING are both set
     * when the launch is merely recorded. */
    free(d1->rml_uri);
    d1->rml_uri = NULL;
    d1->state = PRTE_PROC_STATE_RUNNING;
    CHECK("dvm_is_growing: a daemon that has not reported home is growing",
          prte_ras_base_dvm_is_growing());

    /* ...but a daemon that failed to start is not still joining, and must not
     * park releases forever */
    PRTE_FLAG_UNSET(d1, PRTE_PROC_FLAG_ALIVE);
    d1->state = PRTE_PROC_STATE_FAILED_TO_START;
    CHECK("dvm_is_growing: a daemon that failed to start is not growing",
          !prte_ras_base_dvm_is_growing());

    pmix_pointer_array_set_item(djob->procs, 1, NULL);
    PMIX_RELEASE(d1);

    return failures;
}

/*
 * --activate: resolve a --host-syntax specification against the node pool and
 * mark the nodes a grow should launch on.
 *
 * The grow itself is not exercised here -- prte_ras_base_activate_dvm_grow()
 * activates a job state, which needs a live state machine and event base --
 * so every case below either refuses (returning before any grow) or takes the
 * "--add-host is also present, so ITS grow is the one that launches" branch,
 * which marks the nodes and returns without activating anything. That branch
 * is worth pinning for its own sake: the ordering it encodes is what keeps a
 * second grow from racing ahead of add-host's asynchronous node insertion.
 *
 * What this covers is the whole decision surface: which pool entries a
 * specification names, which it is allowed to name, and the rule that a
 * specification failing anywhere marks nothing.
 */
static prte_job_t *mkactivate_job(const char *spec, bool with_addhost)
{
    prte_job_t *jdata;
    prte_app_context_t *app;

    jdata = PMIX_NEW(prte_job_t);
    app = PMIX_NEW(prte_app_context_t);
    app->idx = pmix_pointer_array_add(jdata->apps, app);
    jdata->num_apps = 1;
    if (NULL != spec) {
        prte_set_attribute(&app->attributes, PRTE_APP_ACTIVATE_HOSTS,
                           PRTE_ATTR_GLOBAL, (void *) spec, PMIX_STRING);
    }
    if (with_addhost) {
        prte_set_attribute(&app->attributes, PRTE_APP_ADD_HOST,
                           PRTE_ATTR_GLOBAL, (void *) "somewhere", PMIX_STRING);
    }
    return jdata;
}

/* run one specification and report the rc; nodes are marked in place */
static int activate(const char *spec, bool with_addhost)
{
    prte_job_t *jdata = mkactivate_job(spec, with_addhost);
    int rc = prte_ras_base_activate_hosts(jdata);

    PMIX_RELEASE(jdata);
    return rc;
}

/* write `content` to `path` and run "<prefix>file=<path>" through activate */
static int mkhostfile_and_activate2(const char *path, const char *content,
                                    const char *prefix, bool with_addhost)
{
    FILE *fp;
    char *spec;
    int rc;

    fp = fopen(path, "w");
    if (NULL == fp) {
        fprintf(stderr, "could not write test hostfile %s\n", path);
        return PRTE_ERROR;
    }
    fputs(content, fp);
    fclose(fp);

    pmix_asprintf(&spec, "%s%s", prefix, path);
    rc = activate(spec, with_addhost);
    free(spec);
    unlink(path);
    return rc;
}

static int mkhostfile_and_activate(const char *path, const char *content,
                                   bool with_addhost)
{
    return mkhostfile_and_activate2(path, content, "file=", with_addhost);
}

/*
 * Only an elastic DVM changes size.  Outside elastic mode a request that
 * would grow or shrink it is refused before anything is inserted, launched or
 * asked of a scheduler.  A non-elastic DVM used to serve them: an --add-host
 * launched its daemon, and when that daemon did not start, the job that asked
 * waited forever on a daemon count nothing would complete.
 */
static pmix_status_t resize_status;
static bool resize_answered;
/* the answered request's submit time, read before it is released */
static struct timeval resize_submitted;

static void resize_cb(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                      void *cbdata, pmix_release_cbfunc_t release_fn,
                      void *release_cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) release_cbdata;
    PRTE_HIDE_UNUSED_PARAMS(info, ninfo, cbdata, release_fn);

    resize_status = status;
    resize_answered = true;
    resize_submitted = req->submitted;
    /* release_fn thread-shifts the release onto an event base nothing runs
     * in a unit test, so drop the request here instead */
    PMIX_RELEASE(req);
}

/* a request naming a node, or else asking for one node by count - a NEW
 * has to ask for something to be a request at all */
static pmix_status_t resize_request(pmix_alloc_directive_t dir, bool with_nodes)
{
    prte_pmix_server_req_t *req = PMIX_NEW(prte_pmix_server_req_t);
    uint64_t one = 1;

    req->allocdir = dir;
    req->ninfo = 1;
    req->info = PMIx_Info_create(1);
    if (with_nodes) {
        PMIX_INFO_LOAD(&req->info[0], PMIX_ALLOC_NODE_LIST, "resize-nosuch", PMIX_STRING);
    } else {
        PMIX_INFO_LOAD(&req->info[0], PMIX_ALLOC_NUM_NODES, &one, PMIX_UINT64);
    }
    /* not added to prte_pmix_server_globals.local_reqs: nothing here
     * initializes that array, and growing an uninitialized one divides by
     * its zero block size - a SIGFPE on x86, silently zero on arm64 */
    req->infocbfunc = resize_cb;
    resize_answered = false;
    resize_status = PMIX_SUCCESS;
    prte_ras_base_modify(0, 0, req);
    return resize_answered ? resize_status : PMIX_ERR_TIMEOUT;
}

/* prte_ras_base_modify stamps a request with the time it received it,
 * before anything can refuse it. */
static int test_modify_stamps_submit_time(void)
{
    int failures = 0;
    bool saved_elastic = prte_elastic_mode;
    struct timeval before, after;

    prte_elastic_mode = false;
    fprintf(stdout, "-- the next test refuses a size change; the messages it "
                    "prints are expected --\n");
    gettimeofday(&before, NULL);
    (void) resize_request(PMIX_ALLOC_EXTEND, true);
    gettimeofday(&after, NULL);
    CHECK("submit time: a request is stamped when the master receives it",
          resize_answered && !timercmp(&before, &resize_submitted, >) &&
              !timercmp(&resize_submitted, &after, >));
    prte_elastic_mode = saved_elastic;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_modify_stamps_submit_time\n");
    }
    return failures;
}

static int test_resize_requires_elastic(void)
{
    int failures = 0;
    bool saved_elastic = prte_elastic_mode;
    bool saved_ready = prte_dvm_ready;
    bool saved_owned = prte_ras_base.scheduler_owned;
    prte_job_t *jdata;

    prte_elastic_mode = false;
    prte_ras_base.scheduler_owned = false;
    prte_dvm_ready = true;
    fprintf(stdout, "-- the next test refuses size changes outside elastic mode;"
                    " the messages it prints are expected --\n");

    /* the prun directives, refused synchronously - before the DVM is held */
    jdata = mkactivate_job(NULL, true);
    CHECK("resize: --add-host refused", PRTE_ERR_NOT_SUPPORTED == prte_ras_base_add_hosts(jdata));
    CHECK("resize: ...without holding the DVM", prte_dvm_ready);
    PMIX_RELEASE(jdata);

    /* growth is refused whatever the module would have made of it */
    CHECK("resize: EXTEND refused",
          PMIX_ERR_NOT_SUPPORTED == resize_request(PMIX_ALLOC_EXTEND, true));
    CHECK("resize: NEW naming nodes refused",
          PMIX_ERR_NOT_SUPPORTED == resize_request(PMIX_ALLOC_NEW, true));

    /* under a scheduler, a NEW and a RELEASE both mean nodes changing hands */
    prte_ras_base.scheduler_owned = true;
    CHECK("resize: NEW under a scheduler refused",
          PMIX_ERR_NOT_SUPPORTED == resize_request(PMIX_ALLOC_NEW, false));
    CHECK("resize: RELEASE under a scheduler refused",
          PMIX_ERR_NOT_SUPPORTED == resize_request(PMIX_ALLOC_RELEASE, true));
    prte_ras_base.scheduler_owned = false;

    prte_elastic_mode = saved_elastic;
    prte_ras_base.scheduler_owned = saved_owned;
    prte_dvm_ready = saved_ready;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_resize_requires_elastic\n");
    }
    return failures;
}

static int test_activate_hosts(void)
{
    int failures = 0;
    prte_node_t *idle1, *idle2, *busy, *gone, *nptr;
    prte_proc_t *dmn;
    bool saved_alloc;
    prte_node_state_t *parked;
    char *relative;
    const char *hf = "prte_test_activate_hosts.txt";
    bool saved_elastic;
    int i, npool;

    /* The "+e" forms select across the whole pool, so this test needs to own
     * it. The earlier tests have left their nodes there - up, with no daemon,
     * which is exactly what +e looks for - so park them out of the way and
     * put them back on the way out. */
    npool = prte_node_pool->size;
    parked = (prte_node_state_t *) malloc(npool * sizeof(prte_node_state_t));
    for (i = 0; i < npool; i++) {
        nptr = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i);
        if (NULL == nptr) {
            continue;
        }
        parked[i] = nptr->state;
        nptr->state = PRTE_NODE_STATE_NOT_INCLUDED;
    }

    /* Four pool entries beyond the HNP: two allocated nodes with no daemon
     * (exactly what --activate exists to reach), one already in the DVM, and
     * one the scheduler has taken back. */
    idle1 = PMIX_NEW(prte_node_t);
    idle1->name = strdup("act-idle1");
    idle1->state = PRTE_NODE_STATE_UP;
    idle1->slots = 4;
    idle1->index = pmix_pointer_array_add(prte_node_pool, idle1);

    idle2 = PMIX_NEW(prte_node_t);
    idle2->name = strdup("act-idle2");
    idle2->state = PRTE_NODE_STATE_UP;
    idle2->slots = 4;
    idle2->index = pmix_pointer_array_add(prte_node_pool, idle2);

    busy = PMIX_NEW(prte_node_t);
    busy->name = strdup("act-busy");
    busy->state = PRTE_NODE_STATE_UP;
    busy->slots = 4;
    busy->index = pmix_pointer_array_add(prte_node_pool, busy);
    dmn = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&dmn->name, PRTE_PROC_MY_NAME->nspace, 7);
    busy->daemon = dmn;

    gone = PMIX_NEW(prte_node_t);
    gone->name = strdup("act-gone");
    gone->state = PRTE_NODE_STATE_NOT_INCLUDED;
    gone->slots = 4;
    gone->index = pmix_pointer_array_add(prte_node_pool, gone);

    /* the relative "+nK" index counts from the first allocated entry, and
     * pool entry 0 is the HNP's - which the earlier tests have established
     * as allocated */
    saved_alloc = prte_hnp_is_allocated;
    prte_hnp_is_allocated = true;

    /* a job with no directive at all is not this function's business */
    CHECK("activate: no directive is a no-op",
          PRTE_SUCCESS == activate(NULL, false));

    /* --activate brings nodes into the DVM, and only an elastic DVM changes
     * size: outside elastic mode it is refused before anything is marked */
    saved_elastic = prte_elastic_mode;
    prte_elastic_mode = false;
    fprintf(stdout, "-- the next case refuses --activate outside elastic mode;"
                    " the message it prints is expected --\n");
    CHECK("activate: refused outside elastic mode",
          PRTE_ERR_NOT_SUPPORTED == activate("act-idle1", false));
    CHECK("activate: nothing marked outside elastic mode",
          PRTE_NODE_STATE_UP == idle1->state);
    prte_elastic_mode = true;

    /* a name the allocation does not contain is refused - this is the whole
     * difference from --add-host, which would have inserted it */
    CHECK("activate: unknown host refused",
          PRTE_ERR_SILENT == activate("act-nosuch", false));
    CHECK("activate: nothing marked by a refused spec",
          PRTE_NODE_STATE_UP == idle1->state);

    /* a slot count is refused rather than silently dropped: activate has no
     * authority to change what the allocation grants */
    CHECK("activate: slot modifier refused",
          PRTE_ERR_SILENT == activate("act-idle1:8", false));
    CHECK("activate: slots unchanged by the refusal", 4 == idle1->slots);
    CHECK("activate: nothing marked by the refusal",
          PRTE_NODE_STATE_UP == idle1->state);

    /* a node the scheduler took back is not available: launching a daemon on
     * it fails, and a daemon that cannot start takes the DVM down */
    CHECK("activate: excluded node refused",
          PRTE_ERR_SILENT == activate("act-gone", false));

    /* naming a node already in the DVM is satisfied, not refused - and
     * activates no grow, since there is nothing to launch */
    CHECK("activate: node already in the DVM is a no-op",
          PRTE_SUCCESS == activate("act-busy", false));

    /* a spec that fails on its LAST token must not leave the earlier ones
     * marked: those marks would be swept into some later, unrelated grow */
    CHECK("activate: partial spec refused",
          PRTE_ERR_SILENT == activate("act-idle1,act-nosuch", false));
    CHECK("activate: first token not marked by a later failure",
          PRTE_NODE_STATE_UP == idle1->state);

    /* "+e" is valid --host syntax and is deliberately NOT accepted here: it
     * selects nodes with no process on them, which is mostly nodes already
     * in the DVM, so the request would start nothing and report success */
    CHECK("activate: +e refused",
          PRTE_ERR_SILENT == activate("+e", false));
    CHECK("activate: +e:2 refused",
          PRTE_ERR_SILENT == activate("+e:2", false));
    CHECK("activate: nothing marked by the refused +e",
          PRTE_NODE_STATE_UP == idle1->state &&
          PRTE_NODE_STATE_UP == idle2->state);

    /* an out-of-range relative index is refused */
    CHECK("activate: +n99 refused",
          PRTE_ERR_SILENT == activate("+n99", false));
    /* as is a malformed relative token */
    CHECK("activate: +x refused",
          PRTE_ERR_SILENT == activate("+x", false));
    /* ...and a count that is not a number. --host's own parser takes
     * strtol's answer unchecked, so "+nabc" means "+n0" there; here it must
     * not quietly resolve to a node nobody named. */
    CHECK("activate: +nabc refused",
          PRTE_ERR_SILENT == activate("+nabc", false));

    /* file= reads a hostfile in --hostfile's own format, and resolves what
     * it finds against the pool exactly as a typed name is resolved */
    CHECK("activate: bare file= refused",
          PRTE_ERR_SILENT == activate("file=", false));
    CHECK("activate: a file that does not exist is refused",
          PRTE_ERR_SILENT == activate("file=/nonexistent/activate-hosts", false));
    CHECK("activate: a file naming an unallocated host is refused",
          PRTE_ERR_SILENT == mkhostfile_and_activate(hf, "act-nosuch\n", false));
    CHECK("activate: nothing marked by the refused file",
          PRTE_NODE_STATE_UP == idle1->state);

    /* Now the accepting path. --add-host is present, so this marks the nodes
     * and leaves the grow to add-host's request - which is exactly the
     * ordering contract, and lets the marking be observed here. */
    CHECK("activate: named node accepted",
          PRTE_SUCCESS == activate("act-idle1", true));
    CHECK("activate: named node marked ADDED",
          PRTE_NODE_STATE_ADDED == idle1->state);
    CHECK("activate: other node untouched",
          PRTE_NODE_STATE_UP == idle2->state);

    /* a hostfile naming the rest of them.  It carries a "slots=" that must
     * NOT be applied - a hostfile handed to a launcher selects nodes, it
     * does not resize them - and an entry for a node already in the DVM,
     * which is satisfied rather than refused. */
    CHECK("activate: hostfile accepted",
          PRTE_SUCCESS == mkhostfile_and_activate(hf,
                              "act-idle2 slots=99\nact-busy\n", true));
    CHECK("activate: node named in the file marked ADDED",
          PRTE_NODE_STATE_ADDED == idle2->state);
    CHECK("activate: the file's slot count was not applied", 4 == idle2->slots);
    CHECK("activate: excluded node still excluded",
          PRTE_NODE_STATE_NOT_INCLUDED == gone->state);
    CHECK("activate: node in the DVM never marked",
          PRTE_NODE_STATE_UP == busy->state);

    /* the forms mix in one list */
    idle1->state = PRTE_NODE_STATE_UP;
    idle2->state = PRTE_NODE_STATE_UP;
    CHECK("activate: a name and a file in one spec",
          PRTE_SUCCESS == mkhostfile_and_activate2(hf, "act-idle2\n",
                              "act-idle1,file=", true));
    CHECK("activate: the named node was marked",
          PRTE_NODE_STATE_ADDED == idle1->state);
    CHECK("activate: the file's node was marked too",
          PRTE_NODE_STATE_ADDED == idle2->state);

    /* "+all" takes every allocated node that is not in the DVM - and only
     * those: the one carrying a daemon and the one the scheduler took back
     * are not candidates however the request is spelled */
    idle1->state = PRTE_NODE_STATE_UP;
    idle2->state = PRTE_NODE_STATE_UP;
    CHECK("activate: +all accepted",
          PRTE_SUCCESS == activate("+all", true));
    CHECK("activate: +all marked both idle nodes",
          PRTE_NODE_STATE_ADDED == idle1->state &&
          PRTE_NODE_STATE_ADDED == idle2->state);
    CHECK("activate: +all did not touch the node in the DVM",
          PRTE_NODE_STATE_UP == busy->state);
    CHECK("activate: +all did not touch the excluded node",
          PRTE_NODE_STATE_NOT_INCLUDED == gone->state);
    CHECK("activate: +ALL is the same token",
          PRTE_SUCCESS == activate("+ALL", true));

    /* with every candidate already claimed by the pending grow, "+all" is
     * satisfied rather than refused, and starts no second grow */
    CHECK("activate: +all is satisfied when every candidate is already claimed",
          PRTE_SUCCESS == activate("+all", false));

    /* ...but "+all" is a whole token: "+allende" is not it */
    CHECK("activate: +allende refused",
          PRTE_ERR_SILENT == activate("+allende", false));

    /* the relative index names a pool entry directly. With the HNP's node in
     * the allocation the index is the pool index, as it is for --host. */
    idle1->state = PRTE_NODE_STATE_UP;
    pmix_asprintf(&relative, "+n%d", idle1->index);
    CHECK("activate: relative index accepted",
          PRTE_SUCCESS == activate(relative, true));
    CHECK("activate: relative index marked its pool entry",
          PRTE_NODE_STATE_ADDED == idle1->state);
    free(relative);

    prte_hnp_is_allocated = saved_alloc;
    prte_elastic_mode = saved_elastic;
    for (i = 0; i < npool; i++) {
        nptr = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i);
        if (NULL == nptr) {
            continue;
        }
        nptr->state = parked[i];
    }
    free(parked);
    busy->daemon = NULL;
    PMIX_RELEASE(dmn);
    pmix_pointer_array_set_item(prte_node_pool, idle1->index, NULL);
    pmix_pointer_array_set_item(prte_node_pool, idle2->index, NULL);
    pmix_pointer_array_set_item(prte_node_pool, busy->index, NULL);
    pmix_pointer_array_set_item(prte_node_pool, gone->index, NULL);
    PMIX_RELEASE(idle1);
    PMIX_RELEASE(idle2);
    PMIX_RELEASE(busy);
    PMIX_RELEASE(gone);

    return failures;
}


/*
 * prte_ras_base_activate_nodes: the entry point both requesters share.
 *
 * The command line reaches it through prte_ras_base_activate_hosts() above,
 * folding its hostfile into the host list as "file=<path>"; a
 * PMIX_ALLOC_ACTIVATE request reaches it directly, carrying the hostfile as a
 * separate attribute.  What is tested here is the part only the second caller
 * can reach - the hostfile as its own argument - plus the activation count,
 * which is what tells that caller whether anything will be launched and so
 * whether a completion event is coming.
 *
 * No grow is activated by this function at all, which is why every case can
 * be run without a state machine behind it.
 */
static int mkactfile(const char *path, const char *content)
{
    FILE *fp = fopen(path, "w");

    if (NULL == fp) {
        fprintf(stderr, "could not write test hostfile %s\n", path);
        return PRTE_ERROR;
    }
    fputs(content, fp);
    fclose(fp);
    return PRTE_SUCCESS;
}

static int test_activate_nodes(void)
{
    int failures = 0;
    prte_node_t *idle1, *idle2, *nptr;
    prte_node_state_t *parked;
    const char *hf1 = "prte_test_activate_nodes1.txt";
    const char *hf2 = "prte_test_activate_nodes2.txt";
    char *both;
    int i, npool, n = -1;
    bool saved_elastic = prte_elastic_mode;

    /* every case here grows the DVM, which only an elastic one does */
    prte_elastic_mode = true;

    /* own the pool, as the +e forms above require - the same reason applies
     * to "+all" here */
    npool = prte_node_pool->size;
    parked = (prte_node_state_t *) malloc(npool * sizeof(prte_node_state_t));
    for (i = 0; i < npool; i++) {
        nptr = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i);
        if (NULL == nptr) {
            continue;
        }
        parked[i] = nptr->state;
        nptr->state = PRTE_NODE_STATE_NOT_INCLUDED;
    }

    idle1 = PMIX_NEW(prte_node_t);
    idle1->name = strdup("actn-idle1");
    idle1->state = PRTE_NODE_STATE_UP;
    idle1->slots = 4;
    idle1->index = pmix_pointer_array_add(prte_node_pool, idle1);

    idle2 = PMIX_NEW(prte_node_t);
    idle2->name = strdup("actn-idle2");
    idle2->state = PRTE_NODE_STATE_UP;
    idle2->slots = 4;
    idle2->index = pmix_pointer_array_add(prte_node_pool, idle2);

    /* naming nothing at all is a bad request, not an empty success: a
     * requester that meant "everything" says so with "+all" */
    CHECK("activate_nodes: nothing named is refused",
          PRTE_ERR_BAD_PARAM == prte_ras_base_activate_nodes(NULL, NULL, NULL, 0, &n));
    CHECK("activate_nodes: refusal reports no activation", 0 == n);
    CHECK("activate_nodes: an empty spec is the same as none",
          PRTE_ERR_BAD_PARAM == prte_ras_base_activate_nodes("", "", NULL, 0, &n));

    /* the host specification alone */
    CHECK("activate_nodes: host spec accepted",
          PRTE_SUCCESS == prte_ras_base_activate_nodes("actn-idle1", NULL, NULL, 0, &n));
    CHECK("activate_nodes: it marked the node", PRTE_NODE_STATE_ADDED == idle1->state);
    CHECK("activate_nodes: and counted it", 1 == n);

    /* a node already marked is met, and counts for nothing: there is no
     * second daemon to launch, so no completion to wait for */
    CHECK("activate_nodes: re-naming a marked node succeeds",
          PRTE_SUCCESS == prte_ras_base_activate_nodes("actn-idle1", NULL, NULL, 0, &n));
    CHECK("activate_nodes: with nothing left to activate", 0 == n);

    /* the hostfile as its own argument - the form only the PMIx directive
     * produces, since the command line spells it "file=<path>" */
    idle1->state = PRTE_NODE_STATE_UP;
    if (PRTE_SUCCESS != mkactfile(hf1, "actn-idle1\n")) {
        prte_elastic_mode = saved_elastic;
        return failures + 1;
    }
    CHECK("activate_nodes: hostfile argument accepted",
          PRTE_SUCCESS == prte_ras_base_activate_nodes(NULL, hf1, NULL, 0, &n));
    CHECK("activate_nodes: the file's node was marked",
          PRTE_NODE_STATE_ADDED == idle1->state);
    CHECK("activate_nodes: and counted", 1 == n);

    /* both arguments together, each naming a different node */
    idle1->state = PRTE_NODE_STATE_UP;
    CHECK("activate_nodes: host spec and hostfile together",
          PRTE_SUCCESS == prte_ras_base_activate_nodes("actn-idle2", hf1, NULL, 0, &n));
    CHECK("activate_nodes: both nodes marked",
          PRTE_NODE_STATE_ADDED == idle1->state &&
          PRTE_NODE_STATE_ADDED == idle2->state);
    CHECK("activate_nodes: both counted", 2 == n);

    /* several hostfiles, comma-delimited, as every other hostfile attribute
     * accepts */
    idle1->state = PRTE_NODE_STATE_UP;
    idle2->state = PRTE_NODE_STATE_UP;
    if (PRTE_SUCCESS != mkactfile(hf2, "actn-idle2\n")) {
        prte_elastic_mode = saved_elastic;
        return failures + 1;
    }
    pmix_asprintf(&both, "%s,%s", hf1, hf2);
    CHECK("activate_nodes: a comma-delimited hostfile list",
          PRTE_SUCCESS == prte_ras_base_activate_nodes(NULL, both, NULL, 0, &n));
    CHECK("activate_nodes: every file's node marked",
          PRTE_NODE_STATE_ADDED == idle1->state &&
          PRTE_NODE_STATE_ADDED == idle2->state);
    CHECK("activate_nodes: all of them counted", 2 == n);
    free(both);

    /* a refusal anywhere marks nothing and says so */
    idle1->state = PRTE_NODE_STATE_UP;
    idle2->state = PRTE_NODE_STATE_UP;
    CHECK("activate_nodes: an unknown host is refused",
          PRTE_ERR_SILENT == prte_ras_base_activate_nodes("actn-idle1,actn-nosuch", NULL,
                                                          NULL, 0, &n));
    CHECK("activate_nodes: nothing was marked by the refused spec",
          PRTE_NODE_STATE_UP == idle1->state);
    CHECK("activate_nodes: and nothing counted", 0 == n);

    /* the refusal covers the hostfile argument too */
    if (PRTE_SUCCESS != mkactfile(hf2, "actn-nosuch\n")) {
        prte_elastic_mode = saved_elastic;
        return failures + 1;
    }
    CHECK("activate_nodes: an unknown host in the hostfile is refused",
          PRTE_ERR_SILENT == prte_ras_base_activate_nodes("actn-idle1", hf2, NULL, 0, &n));
    CHECK("activate_nodes: the host spec's node was not marked either",
          PRTE_NODE_STATE_UP == idle1->state);

    unlink(hf1);
    unlink(hf2);
    for (i = 0; i < npool; i++) {
        nptr = (prte_node_t *) pmix_pointer_array_get_item(prte_node_pool, i);
        if (NULL == nptr) {
            continue;
        }
        nptr->state = parked[i];
    }
    free(parked);
    prte_elastic_mode = saved_elastic;
    pmix_pointer_array_set_item(prte_node_pool, idle1->index, NULL);
    pmix_pointer_array_set_item(prte_node_pool, idle2->index, NULL);
    PMIX_RELEASE(idle1);
    PMIX_RELEASE(idle2);

    return failures;
}

/*
 * prte_ras_base_spawn_alloc: the allocation request a spawn can carry.
 *
 * What is testable without a live DVM is the front half - whether the
 * request is well enough formed to be posted at all - and that is exactly
 * the half that decides between "this spawn is refused outright" and "the
 * job is now held while an allocator answers". The posting itself needs the
 * event base and an allocator to answer, so the cases here all stop before
 * it: no request at all, and the two ways a request can be malformed.
 */
static prte_job_t *mkspawnalloc_job(pmix_info_t *req, size_t nreq)
{
    prte_job_t *jdata;
    pmix_data_array_t darray;

    jdata = PMIX_NEW(prte_job_t);
    if (NULL != req) {
        darray.type = PMIX_INFO;
        darray.size = nreq;
        darray.array = req;
        prte_set_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC,
                           PRTE_ATTR_GLOBAL, &darray, PMIX_DATA_ARRAY);
    }
    return jdata;
}

static int test_spawn_alloc(void)
{
    int failures = 0;
    prte_job_t *jdata;
    pmix_info_t req[2];
    pmix_alloc_directive_t directive = PMIX_ALLOC_NEW;
    bool posted = true;
    int rc;

    /* a spawn that asks for no allocation is not this function's business,
     * and must not be reported as having posted anything */
    jdata = mkspawnalloc_job(NULL, 0);
    rc = prte_ras_base_spawn_alloc(jdata, &posted);
    CHECK("spawn_alloc: no request is a no-op", PRTE_SUCCESS == rc);
    CHECK("spawn_alloc: and posts nothing", !posted);
    PMIX_RELEASE(jdata);

    /* a request that names no directive cannot be served: the allocation API
     * takes the directive as a parameter, and carried as data it has to be
     * stated rather than guessed */
    PMIX_INFO_LOAD(&req[0], PMIX_ALLOC_NODE_LIST, "node01", PMIX_STRING);
    jdata = mkspawnalloc_job(req, 1);
    posted = true;
    rc = prte_ras_base_spawn_alloc(jdata, &posted);
    CHECK("spawn_alloc: a request with no directive is refused",
          PRTE_ERR_BAD_PARAM == rc);
    CHECK("spawn_alloc: nothing was posted for it", !posted);
    CHECK("spawn_alloc: and the request is not left on the job to be retried",
          !prte_get_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC,
                              NULL, PMIX_DATA_ARRAY));
    PMIX_RELEASE(jdata);
    PMIX_INFO_DESTRUCT(&req[0]);

    /* a directive of the wrong type is refused rather than reinterpreted -
     * the value arrived from a client, and every other reading of it would
     * be an allocation nobody asked for */
    PMIX_INFO_LOAD(&req[0], PMIX_ALLOC_REQ_DIRECTIVE, "new", PMIX_STRING);
    PMIX_INFO_LOAD(&req[1], PMIX_ALLOC_NODE_LIST, "node01", PMIX_STRING);
    jdata = mkspawnalloc_job(req, 2);
    posted = true;
    rc = prte_ras_base_spawn_alloc(jdata, &posted);
    CHECK("spawn_alloc: a mistyped directive is refused",
          PRTE_ERR_BAD_PARAM == rc);
    CHECK("spawn_alloc: nothing posted for the mistyped directive", !posted);
    PMIX_RELEASE(jdata);
    PMIX_INFO_DESTRUCT(&req[0]);
    PMIX_INFO_DESTRUCT(&req[1]);

    /* the attribute is consumed by the attempt, whatever its outcome: the
     * launch is re-driven once the DVM is ready, and a second pass must not
     * ask for a second allocation. Shown here on the refusal path, which is
     * the one that returns while the job still exists to inspect. */
    PMIX_INFO_LOAD(&req[0], PMIX_ALLOC_REQ_DIRECTIVE, &directive, PMIX_ALLOC_DIRECTIVE);
    jdata = mkspawnalloc_job(req, 1);
    CHECK("spawn_alloc: the request is carried on the job",
          prte_get_attribute(&jdata->attributes, PRTE_JOB_SPAWN_ALLOC,
                             NULL, PMIX_DATA_ARRAY));
    PMIX_RELEASE(jdata);
    PMIX_INFO_DESTRUCT(&req[0]);

    return failures;
}


/*
 * ras/slurm's release path skips the HNP's node via prte_quickmatch().
 * node_insert() truncates a fully qualified domain name to the short name
 * and keeps the full one as an alias, so a strcmp on the pool entry's name
 * would miss it and the guard would silently stop protecting anything.
 */
static int test_hnp_locality_match(void)
{
    int failures = 0;
    prte_node_t *nd;
    char *save;
    char *fqdn;

    save = prte_process_info.nodename;
    prte_process_info.nodename = strdup("prte-unit-test-hnp");

    /* the short name the pool would hold */
    nd = PMIX_NEW(prte_node_t);
    nd->name = strdup("prte-unit-test-hnp");
    CHECK("hnp match: short name",
          prte_quickmatch(nd, prte_process_info.nodename));
    PMIX_RELEASE(nd);

    /* the shape normalize_node() leaves behind: the case a strcmp misses */
    nd = PMIX_NEW(prte_node_t);
    nd->name = strdup("prte-unit-test-hnp");
    fqdn = strdup("prte-unit-test-hnp.unit.test");
    nd->rawname = strdup(fqdn);
    PMIx_Argv_append_nosize(&nd->aliases, fqdn);
    free(prte_process_info.nodename);
    prte_process_info.nodename = fqdn;
    CHECK("hnp match: qualified name resolves through the alias",
          prte_quickmatch(nd, prte_process_info.nodename));
    PMIX_RELEASE(nd);

    nd = PMIX_NEW(prte_node_t);
    nd->name = strdup("prte-unit-test-other");
    CHECK("hnp match: unrelated node does not match",
          !prte_quickmatch(nd, prte_process_info.nodename));
    PMIX_RELEASE(nd);

    free(prte_process_info.nodename);
    prte_process_info.nodename = save;
    return failures;
}

/* A reservation torn down while a job is still running in it.
 *
 * Teardown deregisters the session, which puts it beyond every later sweep
 * over prte_sessions - so teardown is the only place left that can give the
 * registry's reference back, and it has to.  That is safe only because the
 * job-side pointers into a session are counted: the job that is still
 * running in the reservation holds its own reference, and the object stays
 * valid for as long as anything can read it.  Both halves are checked here,
 * because either one alone is a defect - without the release the object
 * leaks once per reservation ever torn down, and without the job's reference
 * the release hands a running job a dangling pointer. */
static int test_teardown_reservation(void)
{
    int failures = 0;
    prte_session_t *s;
    prte_job_t *jdata;
    prte_node_t *nd;
    int idx;

    s = PMIX_NEW(prte_session_t);
    s->session_id = 4242;
    s->alloc_refid = strdup("prte-unit-test.4242");
    s->flags |= PRTE_SESSION_FLAG_RESERVED;
    CHECK("teardown/register", PRTE_SUCCESS == prte_set_session_object(s));
    idx = s->index;
    CHECK("teardown/registry holds the only reference",
          1 == s->super.obj_reference_count);

    /* a reservation withholds nodes: give it one, counted, with the
     * backpointer that is what actually withholds it */
    nd = PMIX_NEW(prte_node_t);
    nd->name = strdup("prte-unit-test-reserved");
    nd->state = PRTE_NODE_STATE_UP;
    nd->slots = 1;
    nd->index = pmix_pointer_array_add(prte_node_pool, nd);
    nd->session = s;
    PMIX_RETAIN(nd);
    pmix_pointer_array_add(s->nodes, nd);

    /* a job running in the reservation */
    jdata = PMIX_NEW(prte_job_t);
    PMIX_LOAD_NSPACE(jdata->nspace, "prte-unit-test-resv-job");
    prte_set_job_session(jdata, s);
    CHECK("teardown/job takes a reference", 2 == s->super.obj_reference_count);
    CHECK("teardown/job names the session", s == jdata->session);
    pmix_pointer_array_add(s->jobs, jdata);

    /* our own handle, so the object can still be inspected afterwards */
    PMIX_RETAIN(s);

    prte_ras_base_teardown_reservation(s, false);

    CHECK("teardown/deregistered", -1 == s->index);
    CHECK("teardown/not findable", NULL == prte_get_session_object(4242));
    CHECK("teardown/slot cleared",
          NULL == pmix_pointer_array_get_item(prte_sessions, idx));
    CHECK("teardown/node back in the general pool", NULL == nd->session);
    CHECK("teardown/no longer reserved",
          0 == (s->flags & PRTE_SESSION_FLAG_RESERVED));
    /* the registry's reference is gone; the job's and ours remain */
    CHECK("teardown/registry reference given back",
          2 == s->super.obj_reference_count);
    CHECK("teardown/job can still read its session",
          4242 == jdata->session->session_id);

    /* the running job is now the only thing keeping the object alive */
    PMIX_RELEASE(jdata);
    CHECK("teardown/job gives its reference back",
          1 == s->super.obj_reference_count);

    /* and dropping ours is what frees it - nothing else is left to */
    PMIX_RELEASE(s);

    pmix_pointer_array_set_item(prte_node_pool, nd->index, NULL);
    PMIX_RELEASE(nd);
    return failures;
}

/* An allocation request as prte_ras_base_modify receives it: the info
 * array is the request's own, as one relayed from a peer is. uid/gid of
 * UINT32_MAX leave PMIX_USERID/PMIX_GRPID out. */
static prte_pmix_server_req_t *mkalloc_req(pmix_alloc_directive_t dir,
                                           uint32_t ruid, uint32_t rgid,
                                           const pmix_info_t *extra, size_t nextra)
{
    prte_pmix_server_req_t *req = PMIX_NEW(prte_pmix_server_req_t);
    size_t n = 0, k;

    req->allocdir = dir;
    PMIX_INFO_CREATE(req->info, nextra + 2);
    if (UINT32_MAX != ruid) {
        PMIX_INFO_LOAD(&req->info[n++], PMIX_USERID, &ruid, PMIX_UINT32);
    }
    if (UINT32_MAX != rgid) {
        PMIX_INFO_LOAD(&req->info[n++], PMIX_GRPID, &rgid, PMIX_UINT32);
    }
    for (k = 0; k < nextra; k++) {
        PMIX_INFO_XFER(&req->info[n++], &extra[k]);
    }
    req->ninfo = n;
    req->copy = true;
    return req;
}

/* the PMIX_ALLOC_UID/GID the request now carries, or false if either is
 * missing */
static bool req_owner(prte_pmix_server_req_t *req, uint32_t *uid, uint32_t *gid)
{
    size_t n;
    bool hu = false, hg = false;

    for (n = 0; n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_UID) &&
            PMIX_UINT32 == req->info[n].value.type) {
            *uid = req->info[n].value.data.uint32;
            hu = true;
        } else if (PMIx_Check_key(req->info[n].key, PMIX_ALLOC_GID) &&
                   PMIX_UINT32 == req->info[n].value.type) {
            *gid = req->info[n].value.data.uint32;
            hg = true;
        }
    }
    return hu && hg;
}

static int test_alloc_owner(void)
{
    int failures = 0;
    prte_pmix_server_req_t *req;
    pmix_info_t x[3];
    uint32_t me = (uint32_t) prte_process_info.euid;
    uint32_t mygrp = (uint32_t) prte_process_info.egid;
    uint32_t other = me + 1, root = 0;
    /* a group no user is in: no system assigns one this high */
    uint32_t nogrp = 3999999;
    uint32_t uid, gid;
    pmix_status_t rc;

    /* naming nothing: the request is for its requester */
    req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, NULL, 0);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: a request naming no owner is accepted", PMIX_SUCCESS == rc);
    CHECK("alloc_owner: and is for its requester",
          req_owner(req, &uid, &gid) && me == uid && mygrp == gid);
    /* the group was filled in, not asked for, so it is not shared with -
     * see PRTE_SESSION_FLAG_GROUP_ACCESS */
    CHECK("alloc_owner: a group filled in is not one named", !req->alloc_gid_named);
    PMIX_RELEASE(req);

    /* naming oneself */
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_UID, &me, PMIX_UINT32);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_GID, &mygrp, PMIX_UINT32);
    req = mkalloc_req(PMIX_ALLOC_EXTEND, me, mygrp, x, 2);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: a requester may name itself", PMIX_SUCCESS == rc);
    CHECK("alloc_owner: and is left as named",
          req_owner(req, &uid, &gid) && me == uid && mygrp == gid);
    CHECK("alloc_owner: a group asked for is one named", req->alloc_gid_named);
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&x[0]);
    PMIX_INFO_DESTRUCT(&x[1]);

    /* a group it is not in */
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_GID, &nogrp, PMIX_UINT32);
    req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, x, 1);
    rc = prte_ras_base_alloc_owner(req);
    if (0 == me) {
        CHECK("alloc_owner: root may name any group", PMIX_SUCCESS == rc);
    } else {
        CHECK("alloc_owner: a group the requester is not in is refused",
              PMIX_ERR_NO_PERMISSIONS == rc);
    }
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&x[0]);

    /* another user */
    if (0 != me) {
        PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_UID, &other, PMIX_UINT32);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_GID, &mygrp, PMIX_UINT32);
        req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, x, 2);
        rc = prte_ras_base_alloc_owner(req);
        CHECK("alloc_owner: anyone but root may not name another user, "
              "even the DVM's own", PMIX_ERR_NO_PERMISSIONS == rc);
        PMIX_RELEASE(req);
        PMIX_INFO_DESTRUCT(&x[0]);
        PMIX_INFO_DESTRUCT(&x[1]);
    }

    /* root, on behalf of another user */
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_UID, &other, PMIX_UINT32);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_GID, &nogrp, PMIX_UINT32);
    req = mkalloc_req(PMIX_ALLOC_NEW, root, root, x, 2);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: root may name any user and group", PMIX_SUCCESS == rc);
    CHECK("alloc_owner: and is left as named",
          req_owner(req, &uid, &gid) && other == uid && nogrp == gid);
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&x[1]);
    /* another user without a group would get root's */
    req = mkalloc_req(PMIX_ALLOC_NEW, root, root, x, 1);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: another user named without a group is refused",
          PMIX_ERR_BAD_PARAM == rc);
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&x[0]);

    /* a value that is not a number */
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_UID, "me", PMIX_STRING);
    req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, x, 1);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: a mistyped owner is refused", PMIX_ERR_BAD_PARAM == rc);
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&x[0]);

    /* a requester whose group is not known, naming none */
    req = mkalloc_req(PMIX_ALLOC_NEW, me, UINT32_MAX, NULL, 0);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: no group to ask for is refused", PMIX_ERR_BAD_PARAM == rc);
    PMIX_RELEASE(req);

    /* a request we made ourselves names no requester: it is ours */
    req = mkalloc_req(PMIX_ALLOC_NEW, UINT32_MAX, UINT32_MAX, NULL, 0);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: our own request is accepted", PMIX_SUCCESS == rc);
    CHECK("alloc_owner: and is for our own user",
          req_owner(req, &uid, &gid) && me == uid && mygrp == gid);
    PMIX_RELEASE(req);

    /* hosts added to the DVM are no one's allocation: nothing is filled in
     * for them - but an owner they name is judged as any other is */
    PMIX_INFO_LOAD(&x[0], PMIX_ADD_HOST, "", PMIX_STRING);
    req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, x, 1);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: an add-host naming no owner is accepted",
          PMIX_SUCCESS == rc && !req_owner(req, &uid, &gid));
    PMIX_RELEASE(req);
    {
        /* requested by an ordinary user, whoever runs this test */
        uint32_t ord = 4242, ordgrp = 4242, ordother = 4243;

        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_UID, &ordother, PMIX_UINT32);
        PMIX_INFO_LOAD(&x[2], PMIX_ALLOC_GID, &ordgrp, PMIX_UINT32);
        req = mkalloc_req(PMIX_ALLOC_NEW, ord, ordgrp, x, 3);
        rc = prte_ras_base_alloc_owner(req);
        CHECK("alloc_owner: an add-host may not name another user either",
              PMIX_ERR_NO_PERMISSIONS == rc);
        PMIX_RELEASE(req);
        PMIX_INFO_DESTRUCT(&x[1]);
        PMIX_INFO_DESTRUCT(&x[2]);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_GID, &nogrp, PMIX_UINT32);
        req = mkalloc_req(PMIX_ALLOC_NEW, ord, ordgrp, x, 2);
        rc = prte_ras_base_alloc_owner(req);
        CHECK("alloc_owner: nor a group its requester is not in",
              PMIX_ERR_NO_PERMISSIONS == rc);
        PMIX_RELEASE(req);
    }
    PMIX_INFO_DESTRUCT(&x[1]);
    PMIX_INFO_DESTRUCT(&x[0]);

    /* what allocates nothing is left alone */
    req = mkalloc_req(PMIX_ALLOC_RELEASE, me, mygrp, NULL, 0);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: a release is left alone",
          PMIX_SUCCESS == rc && !req_owner(req, &uid, &gid));
    PMIX_RELEASE(req);
    PMIX_INFO_LOAD(&x[0], PMIX_ADD_HOST, "node01", PMIX_STRING);
    req = mkalloc_req(PMIX_ALLOC_EXTEND, me, mygrp, x, 1);
    rc = prte_ras_base_alloc_owner(req);
    CHECK("alloc_owner: an --add-host request is left alone",
          PMIX_SUCCESS == rc && !req_owner(req, &uid, &gid));
    PMIX_RELEASE(req);
    PMIX_INFO_DESTRUCT(&x[0]);

    if (0 == failures) {
        fprintf(stdout, "PASSED test_alloc_owner\n");
    }
    return failures;
}

/* The time an allocation request asks for, with no scheduler to decide it.
 *
 * Nothing on the allocation path used to read PMIX_ALLOC_TIME, so an EXTEND
 * that asked only for time found no node list, grew nothing and answered
 * success - and the session's limit was what it had been. The DVM now serves
 * the time itself, and a limit set by those who decide what the DVM's
 * sessions hold (PRTE_SESSION_FLAG_LIMIT_HELD) is not the owner's to change,
 * while one the owner set is. An extend that asks for nothing is an error.
 *
 * An extension's time is added to what the limit has left: it extends the
 * limit, it does not replace it. An allocation with no limit has no end to
 * move, and keeps none. A second may pass between setting a limit and
 * extending it, so a limit is checked to within that second (near()). */
static bool near(const prte_session_t *s, long secs)
{
    return NULL != s->timer && secs - 1 <= (long) s->timeout.tv_sec &&
           (long) s->timeout.tv_sec <= secs;
}

/* A request changing an allocation's time: `dir` EXTEND or RELEASE, with
 * `time` under `key` (PMIX_ALLOC_TIME or PMIX_ALLOC_TIME_LIMIT), if any */
static pmix_status_t time_change(pmix_alloc_directive_t dir, uint32_t ruid, uint32_t rgid,
                                 uint32_t ouid, uint32_t ogid, const char *aid,
                                 const char *key, const char *time)
{
    prte_pmix_server_req_t *req;
    pmix_info_t x[4];
    size_t nx = 0, k;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&x[nx++], PMIX_ALLOC_UID, &ouid, PMIX_UINT32);
    PMIX_INFO_LOAD(&x[nx++], PMIX_ALLOC_GID, &ogid, PMIX_UINT32);
    PMIX_INFO_LOAD(&x[nx++], PMIX_ALLOC_ID, aid, PMIX_STRING);
    if (NULL != time) {
        PMIX_INFO_LOAD(&x[nx++], key, time, PMIX_STRING);
    }
    req = mkalloc_req(dir, ruid, rgid, x, nx);
    req->pstatus = PMIX_SUCCESS;
    prte_ras_base_complete_request(req);
    rc = req->pstatus;
    PMIX_RELEASE(req);
    for (k = 0; k < nx; k++) {
        PMIX_INFO_DESTRUCT(&x[k]);
    }
    return rc;
}

static pmix_status_t time_extend(uint32_t ruid, uint32_t rgid, uint32_t ouid, uint32_t ogid,
                                 const char *aid, const char *time)
{
    return time_change(PMIX_ALLOC_EXTEND, ruid, rgid, ouid, ogid, aid, PMIX_ALLOC_TIME, time);
}

/* A NEW or EXTEND that a resource manager grants in the DVM's own name -
 * under any scheduler-owned module but ras/pmix - is for whoever may change
 * the DVM, whether or not it names nodes: the nodes join the DVM and the
 * allocation is the DVM's. ras/slurm runs salloc as the DVM's user for one
 * asking only for a count of nodes. */
static pmix_status_t count_request(pmix_alloc_directive_t dir, uint32_t ruid, uint32_t rgid)
{
    prte_pmix_server_req_t *req;
    pmix_info_t x[1];
    uint64_t nnodes = 2;

    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_NODES, &nnodes, PMIX_UINT64);
    req = mkalloc_req(dir, ruid, rgid, x, 1);
    PMIX_INFO_DESTRUCT(&x[0]);
    req->infocbfunc = resize_cb;
    resize_answered = false;
    resize_status = PMIX_SUCCESS;
    prte_ras_base_modify(0, 0, req);
    return resize_answered ? resize_status : PMIX_ERR_TIMEOUT;
}

static int test_count_grow_judged(void)
{
    int failures = 0;
    bool saved_elastic = prte_elastic_mode;
    bool saved_owned = prte_ras_base.scheduler_owned;
    uint32_t me = (uint32_t) prte_process_info.euid;
    uint32_t mygrp = (uint32_t) prte_process_info.egid;
    uint32_t user = (0 == me) ? 4242 : me + 1;
    pmix_list_t saved_mods;

    /* no module selected: what is not refused falls through to "not
     * supported", which is what tells the two apart. With none selected,
     * no scheduler decides. */
    PMIX_CONSTRUCT(&saved_mods, pmix_list_t);
    pmix_list_join(&saved_mods, pmix_list_get_first(&saved_mods), &prte_ras_base.selected_modules);
    prte_elastic_mode = true;
    prte_ras_base.scheduler_owned = true;
    fprintf(stdout, "-- the next test refuses requests for nodes; the messages it "
                    "prints are expected --\n");
    CHECK("count-grow: a NEW for a count of nodes is refused to an ordinary user",
          PMIX_ERR_NO_PERMISSIONS == count_request(PMIX_ALLOC_NEW, user, 4242));
    CHECK("count-grow: ...and so is an EXTEND",
          PMIX_ERR_NO_PERMISSIONS == count_request(PMIX_ALLOC_EXTEND, user, 4242));
    CHECK("count-grow: the DVM's own user may ask",
          PMIX_ERR_NO_PERMISSIONS != count_request(PMIX_ALLOC_NEW, me, mygrp));
    /* a request names its allocation and its node list once */
    {
        prte_pmix_server_req_t *req;
        pmix_info_t x[4];
        uint64_t one = 1;

        PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NODE_LIST, "nodeA", PMIX_STRING);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_NODE_LIST, "nodeB", PMIX_STRING);
        req = mkalloc_req(PMIX_ALLOC_RELEASE, me, mygrp, x, 2);
        req->infocbfunc = resize_cb;
        resize_answered = false;
        prte_ras_base_modify(0, 0, req);
        CHECK("repeated: a release naming two node lists is refused",
              resize_answered && PMIX_ERR_BAD_PARAM == resize_status);
        PMIX_INFO_DESTRUCT(&x[0]);
        PMIX_INFO_DESTRUCT(&x[1]);
        PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_ID, "a.1", PMIX_STRING);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_ID, "a.2", PMIX_STRING);
        req = mkalloc_req(PMIX_ALLOC_EXTEND, me, mygrp, x, 2);
        req->infocbfunc = resize_cb;
        resize_answered = false;
        prte_ras_base_modify(0, 0, req);
        CHECK("repeated: an extend naming two allocations is refused",
              resize_answered && PMIX_ERR_BAD_PARAM == resize_status);
        PMIX_INFO_DESTRUCT(&x[0]);
        PMIX_INFO_DESTRUCT(&x[1]);
        PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_UID, &me, PMIX_UINT32);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_UID, &me, PMIX_UINT32);
        PMIX_INFO_LOAD(&x[2], PMIX_ALLOC_GID, &mygrp, PMIX_UINT32);
        /* each asks for a node, so is refused for what it repeats */
        PMIX_INFO_LOAD(&x[3], PMIX_ALLOC_NUM_NODES, &one, PMIX_UINT64);
        req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, x, 4);
        req->infocbfunc = resize_cb;
        resize_answered = false;
        prte_ras_base_modify(0, 0, req);
        CHECK("repeated: a request naming its user twice is refused",
              resize_answered && PMIX_ERR_BAD_PARAM == resize_status);
        PMIX_INFO_DESTRUCT(&x[0]);
        PMIX_INFO_DESTRUCT(&x[1]);
        PMIX_INFO_DESTRUCT(&x[2]);
        PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_GID, &mygrp, PMIX_UINT32);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_GID, &mygrp, PMIX_UINT32);
        PMIX_INFO_DESTRUCT(&x[2]);
        PMIX_INFO_LOAD(&x[2], PMIX_ALLOC_NUM_NODES, &one, PMIX_UINT64);
        req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, x, 3);
        req->infocbfunc = resize_cb;
        resize_answered = false;
        prte_ras_base_modify(0, 0, req);
        CHECK("repeated: ...or a group twice, even the same one",
              resize_answered && PMIX_ERR_BAD_PARAM == resize_status);
        PMIX_INFO_DESTRUCT(&x[0]);
        PMIX_INFO_DESTRUCT(&x[1]);
        PMIX_INFO_DESTRUCT(&x[2]);
        PMIX_INFO_DESTRUCT(&x[3]);
    }

    /* with no resource manager, a NEW by count reserves nodes the DVM has */
    prte_ras_base.scheduler_owned = false;
    CHECK("count-grow: without a resource manager a NEW by count is not judged",
          PMIX_ERR_NO_PERMISSIONS != count_request(PMIX_ALLOC_NEW, user, 4242));

    pmix_list_join(&prte_ras_base.selected_modules,
                   pmix_list_get_first(&prte_ras_base.selected_modules), &saved_mods);
    PMIX_DESTRUCT(&saved_mods);
    prte_elastic_mode = saved_elastic;
    prte_ras_base.scheduler_owned = saved_owned;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_count_grow_judged\n");
    }
    return failures;
}

/* The check prte_ras_base_modify makes of a request before anything acts on
 * it: each directive of the type the standard gives it and a value it can
 * take, a job only with the apps of a new allocation, a time limit only for
 * one that exists, and a new allocation asking for some resource.  Whether
 * what is asked for can be had is not its business: no module is selected
 * here, so a request it passes falls through to "not supported". */
static pmix_status_t check_one(pmix_alloc_directive_t dir, const pmix_info_t *x, size_t nx)
{
    prte_pmix_server_req_t *req;

    req = mkalloc_req(dir, (uint32_t) prte_process_info.euid,
                      (uint32_t) prte_process_info.egid, x, nx);
    req->infocbfunc = resize_cb;
    resize_answered = false;
    resize_status = PMIX_SUCCESS;
    prte_ras_base_modify(0, 0, req);
    return resize_answered ? resize_status : PMIX_ERR_TIMEOUT;
}

static int test_request_check(void)
{
    int failures = 0;
    bool saved_elastic = prte_elastic_mode;
    bool saved_owned = prte_ras_base.scheduler_owned;
    pmix_list_t saved_mods;
    pmix_info_t x[2];
    pmix_data_array_t darray;
    pmix_app_t app;
    uint64_t u64;
    uint32_t u32;
    int32_t i32;
    float fl;
    pmix_status_t ok;
    size_t k;

#define CLEAR_X()                          \
    do {                                   \
        for (k = 0; k < 2; k++) {          \
            PMIX_INFO_DESTRUCT(&x[k]);     \
            PMIX_INFO_CONSTRUCT(&x[k]);    \
        }                                  \
    } while (0)

    PMIX_CONSTRUCT(&saved_mods, pmix_list_t);
    pmix_list_join(&saved_mods, pmix_list_get_first(&saved_mods), &prte_ras_base.selected_modules);
    prte_elastic_mode = true;
    prte_ras_base.scheduler_owned = false;
    PMIX_INFO_CONSTRUCT(&x[0]);
    PMIX_INFO_CONSTRUCT(&x[1]);
    fprintf(stdout, "-- the next test refuses malformed requests; the messages it "
                    "prints are expected --\n");

    /* what a request the check passes comes to */
    u64 = 2;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_NODES, &u64, PMIX_UINT64);
    ok = check_one(PMIX_ALLOC_NEW, x, 1);
    CHECK("check: a NEW for two nodes passes", PMIX_ERR_BAD_PARAM != ok);

    /* a NEW has to ask for some resource */
    CLEAR_X();
    CHECK("check: a NEW asking for nothing is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, NULL, 0));
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_EXCLUDE, "nodeA", PMIX_STRING);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_TIME, "60", PMIX_STRING);
    CHECK("check: ...as is one naming only hosts to leave out and a time",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    CLEAR_X();
    u64 = 0;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_NODES, &u64, PMIX_UINT64);
    CHECK("check: ...or for no nodes", PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 1));
    CLEAR_X();
    fl = 1.5f;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_MEM_SIZE, &fl, PMIX_FLOAT);
    CHECK("check: memory alone is something", ok == check_one(PMIX_ALLOC_NEW, x, 1));
    CLEAR_X();
    u64 = 3;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_BLOCKS, &u64, PMIX_UINT64);
    CHECK("check: so is a number of blocks with no block named",
          ok == check_one(PMIX_ALLOC_NEW, x, 1));
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_NUM_NODES, &u64, PMIX_UINT64);
    CHECK("check: blocks and nodes together are the scheduler's to judge",
          ok == check_one(PMIX_ALLOC_NEW, x, 2));
    CLEAR_X();
    u32 = 5;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_CPUS, &u32, PMIX_UINT32);
    CHECK("check: a count of another unsigned type is a count",
          ok == check_one(PMIX_ALLOC_NEW, x, 1));

    /* each directive of its own type, with a value it can take */
    CLEAR_X();
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_NODES, "foo", PMIX_STRING);
    CHECK("check: num_nodes=foo is refused", PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 1));
    CLEAR_X();
    i32 = -1;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_NODES, &i32, PMIX_INT32);
    CHECK("check: ...and so is a negative count",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 1));
    CLEAR_X();
    u64 = (uint64_t) INT_MAX + 1;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_CPUS, &u64, PMIX_UINT64);
    CHECK("check: ...and one past INT_MAX", PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 1));
    /* with a node asked for too, so that only the size can be wrong */
    CLEAR_X();
    u64 = 1;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_NODES, &u64, PMIX_UINT64);
    fl = -1.0f;
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_MEM_SIZE, &fl, PMIX_FLOAT);
    CHECK("check: a negative memory size is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    PMIX_INFO_DESTRUCT(&x[1]);
    fl = NAN;
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_MEM_SIZE, &fl, PMIX_FLOAT);
    CHECK("check: ...and so is one that is not a number",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    CLEAR_X();
    u64 = 0;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_BLOCKS, &u64, PMIX_UINT64);
    CHECK("check: no blocks is refused", PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 1));
    CLEAR_X();
    u32 = 7;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NODE_LIST, &u32, PMIX_UINT32);
    CHECK("check: a node list that is not one is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 1));
    CLEAR_X();
    u64 = 1;
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NUM_NODES, &u64, PMIX_UINT64);
    u32 = 1;
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_SHARE, &u32, PMIX_UINT32);
    CHECK("check: a boolean that is not one is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    PMIX_INFO_DESTRUCT(&x[1]);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_REQ_ID, &u32, PMIX_UINT32);
    CHECK("check: a request id that is not a string is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    PMIX_INFO_DESTRUCT(&x[1]);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_TIME, "soon", PMIX_STRING);
    CHECK("check: a time that is not one is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
#if defined(PMIX_ALLOC_INHERITANCE)
    {
        pmix_alloc_inheritance_t inh = 9;

        PMIX_INFO_DESTRUCT(&x[1]);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_INHERITANCE, &inh, PMIX_ALLOC_INHERIT);
        CHECK("check: an inheritance rule that is not one is refused",
              PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    }
#endif

#if defined(PMIX_ALLOC_TIME_LIMIT)
    /* a time limit is set on an allocation that exists, by itself */
    PMIX_INFO_DESTRUCT(&x[1]);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_TIME_LIMIT, "60", PMIX_STRING);
    CHECK("check: a NEW with a time limit is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    CLEAR_X();
    PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_TIME, "60", PMIX_STRING);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_TIME_LIMIT, "60", PMIX_STRING);
    CHECK("check: ...and an EXTEND giving it with a time",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_EXTEND, x, 2));
#endif

    /* a job comes with the apps of a new allocation */
    CLEAR_X();
    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup("hostname");
    darray.type = PMIX_APP;
    darray.size = 1;
    darray.array = &app;
    PMIX_INFO_LOAD(&x[0], PMIX_SESSION_APP, &darray, PMIX_DATA_ARRAY);
    CHECK("check: apps with an EXTEND are refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_EXTEND, x, 1));
    u64 = 1;
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_NUM_NODES, &u64, PMIX_UINT64);
    CHECK("check: ...but not with a NEW", ok == check_one(PMIX_ALLOC_NEW, x, 2));
    CLEAR_X();
    darray.type = PMIX_INFO;
    darray.size = 0;
    darray.array = NULL;
    PMIX_INFO_LOAD(&x[0], PMIX_SESSION_JOB, &darray, PMIX_DATA_ARRAY);
    PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_NUM_NODES, &u64, PMIX_UINT64);
    CHECK("check: job info with no apps is refused",
          PMIX_ERR_BAD_PARAM == check_one(PMIX_ALLOC_NEW, x, 2));
    CHECK("check: ...where the same NEW without it passes",
          ok == check_one(PMIX_ALLOC_NEW, &x[1], 1));
    CLEAR_X();
    PMIX_APP_DESTRUCT(&app);

    PMIX_INFO_DESTRUCT(&x[0]);
    PMIX_INFO_DESTRUCT(&x[1]);
#undef CLEAR_X
    pmix_list_join(&prte_ras_base.selected_modules,
                   pmix_list_get_first(&prte_ras_base.selected_modules), &saved_mods);
    PMIX_DESTRUCT(&saved_mods);
    prte_elastic_mode = saved_elastic;
    prte_ras_base.scheduler_owned = saved_owned;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_request_check\n");
    }
    return failures;
}

static int test_alloc_time(void)
{
    int failures = 0;
    prte_session_t *s;
    uint32_t me = (uint32_t) prte_process_info.euid;
    uint32_t mygrp = (uint32_t) prte_process_info.egid;
    /* an ordinary user: not root, not us */
    uint32_t user = (0 == me) ? 4242 : me + 1;
    uint32_t ugrp = 4242;
    bool saved_owned = prte_ras_base.scheduler_owned;
    const char *aid = "prte-unit-test.4343";

    prte_ras_base.scheduler_owned = false;
    s = PMIX_NEW(prte_session_t);
    s->session_id = 4343;
    s->alloc_refid = strdup(aid);
    s->flags |= PRTE_SESSION_FLAG_RESERVED;
    s->owner_uid = (uid_t) user;
    s->owner_gid = (gid_t) ugrp;
    CHECK("alloc_time/register", PRTE_SUCCESS == prte_set_session_object(s));
    PMIX_RETAIN(s);

    CHECK("alloc_time: an allocation with no limit may be extended in time",
          PMIX_SUCCESS == time_extend(user, ugrp, user, ugrp, aid, "60"));
    CHECK("alloc_time: ...and keeps no limit", NULL == s->timer);

    /* a limit as long as a long holds - what an extend that saturates gives -
     * is one nobody will reach, not one already past */
    prte_pmix_server_session_set_limit(s, LONG_MAX, false);
    CHECK("alloc_time: the longest limit is in the future",
          NULL != s->timer && s->expires > time(NULL) + 3600);
    prte_pmix_server_session_set_limit(s, 0, false);

    /* the limit the owner asked for with the allocation */
    prte_pmix_server_session_set_limit(s, 60, false);
    CHECK("alloc_time: the owner's limit is in force", near(s, 60));
    CHECK("alloc_time: ...as the owner's own",
          !PRTE_FLAG_TEST(s, PRTE_SESSION_FLAG_LIMIT_HELD));
    CHECK("alloc_time: the owner may extend its own limit, which adds to it",
          PMIX_SUCCESS == time_extend(user, ugrp, user, ugrp, aid, "90") && near(s, 150));

    CHECK("alloc_time: an extend asking for nothing is refused",
          PMIX_ERR_BAD_PARAM == time_extend(user, ugrp, user, ugrp, aid, NULL));
    CHECK("alloc_time: a time that is not one is refused",
          PMIX_ERR_BAD_PARAM == time_extend(user, ugrp, user, ugrp, aid, "soon"));
    CHECK("alloc_time: ...and changes nothing", near(s, 150));

    /* our own user is one who may change the DVM */
    CHECK("alloc_time: the DVM's user may extend the limit",
          PMIX_SUCCESS == time_extend(me, mygrp, user, ugrp, aid, "120"));
    CHECK("alloc_time: ...which the owner then does not hold",
          PRTE_FLAG_TEST(s, PRTE_SESSION_FLAG_LIMIT_HELD) && near(s, 270));
    fprintf(stdout, "-- the next case refuses an owner's change to a held limit;"
                    " the message it prints is expected --\n");
    CHECK("alloc_time: the owner may not change a limit it does not hold",
          PMIX_ERR_NO_PERMISSIONS == time_extend(user, ugrp, user, ugrp, aid, "999"));
    CHECK("alloc_time: ...which stays as it was", near(s, 270));
    CHECK("alloc_time: the DVM's user may extend it again",
          PMIX_SUCCESS == time_extend(me, mygrp, user, ugrp, aid, "30") && near(s, 300));

    /* under a scheduler the scheduler decided the time, and says so with
     * session control - the request's own value is not ours to apply */
    prte_ras_base.scheduler_owned = true;
    (void) time_extend(user, ugrp, user, ugrp, aid, "999");
    CHECK("alloc_time: under a scheduler the request's time is not applied", near(s, 300));
    CHECK("alloc_time: ...nor a release of time",
          PMIX_SUCCESS == time_change(PMIX_ALLOC_RELEASE, me, mygrp, user, ugrp, aid,
                                      PMIX_ALLOC_TIME, "100") &&
          near(s, 300));
    prte_ras_base.scheduler_owned = false;

    /* time given back is taken off what the limit has left, and the
     * allocation goes on: a release naming only time is not a release of
     * the whole allocation */
    CHECK("alloc_time: the DVM's user may release time, which is taken off",
          PMIX_SUCCESS == time_change(PMIX_ALLOC_RELEASE, me, mygrp, user, ugrp, aid,
                                      PMIX_ALLOC_TIME, "100") &&
          near(s, 200));
    CHECK("alloc_time: ...and the allocation goes on",
          s == prte_get_session_object_from_id(aid));
    CHECK("alloc_time: the owner may not release time from a limit it does not hold",
          PMIX_ERR_NO_PERMISSIONS == time_change(PMIX_ALLOC_RELEASE, user, ugrp, user, ugrp, aid,
                                                 PMIX_ALLOC_TIME, "10") &&
          near(s, 200));
#if defined(PMIX_ALLOC_TIME_LIMIT)
    /* or the limit is set, longer or shorter, by either directive */
    CHECK("alloc_time: an extend may set the limit outright",
          PMIX_SUCCESS == time_change(PMIX_ALLOC_EXTEND, me, mygrp, user, ugrp, aid,
                                      PMIX_ALLOC_TIME_LIMIT, "500") &&
          near(s, 500));
    CHECK("alloc_time: ...and so may a release",
          PMIX_SUCCESS == time_change(PMIX_ALLOC_RELEASE, me, mygrp, user, ugrp, aid,
                                      PMIX_ALLOC_TIME_LIMIT, "50") &&
          near(s, 50));
    CHECK("alloc_time: a new allocation has no limit yet to set",
          PMIX_ERR_BAD_PARAM == time_change(PMIX_ALLOC_NEW, me, mygrp, user, ugrp, aid,
                                            PMIX_ALLOC_TIME_LIMIT, "50"));
#endif
    /* taking off more than is left leaves none: the session is ended, on a
     * fresh event, as its expiry would end it */
    CHECK("alloc_time: releasing more time than is left ends the allocation now",
          PMIX_SUCCESS == time_change(PMIX_ALLOC_RELEASE, me, mygrp, user, ugrp, aid,
                                      PMIX_ALLOC_TIME, "999") &&
          NULL != s->timer && 0 == s->timeout.tv_sec && s->expires <= time(NULL));

    prte_ras_base_teardown_reservation(s, false);
    CHECK("alloc_time: teardown disarms the limit", NULL == s->timer);
    PMIX_RELEASE(s);
    prte_ras_base.scheduler_owned = saved_owned;

    if (0 == failures) {
        fprintf(stdout, "PASSED test_alloc_time\n");
    }
    return failures;
}

/* Returning a reservation's nodes shrinks their daemons out of the DVM, for
 * the scheduler or resource manager holding the allocation to have them back.
 * With no scheduler there is nobody to give them to, and a DVM that is not
 * elastic cannot shed a daemon: in either case the nodes go back to the
 * general pool, with their daemons, whatever the teardown was asked to do.
 * A release naming a reserved node, with no scheduler, likewise takes the
 * node out of its reservation and leaves it in the DVM. */
static prte_session_t *pool_resv(uint32_t id, const char *aid, prte_node_t **nd_out)
{
    prte_session_t *s;
    prte_node_t *nd;
    prte_proc_t *d;

    s = PMIX_NEW(prte_session_t);
    s->session_id = id;
    s->alloc_refid = strdup(aid);
    s->flags |= PRTE_SESSION_FLAG_RESERVED;
    s->owner_uid = (uid_t) prte_process_info.euid;
    s->owner_gid = (gid_t) prte_process_info.egid;
    prte_set_session_object(s);

    nd = PMIX_NEW(prte_node_t);
    pmix_asprintf(&nd->name, "prte-unit-test-rtp-%u", (unsigned) id);
    nd->state = PRTE_NODE_STATE_UP;
    nd->slots = 1;
    nd->index = pmix_pointer_array_add(prte_node_pool, nd);
    /* a daemon of ours, not the master's own */
    d = PMIX_NEW(prte_proc_t);
    PMIX_LOAD_PROCID(&d->name, PRTE_PROC_MY_NAME->nspace, 7);
    nd->daemon = d;
    nd->session = s;
    PMIX_RETAIN(nd);
    pmix_pointer_array_add(s->nodes, nd);
    *nd_out = nd;
    return s;
}

static void pool_resv_done(prte_node_t *nd)
{
    pmix_pointer_array_set_item(prte_node_pool, nd->index, NULL);
    PMIX_RELEASE(nd);
}

static int test_return_to_pool(void)
{
    int failures = 0;
    bool saved_owned = prte_ras_base.scheduler_owned;
    bool saved_elastic = prte_elastic_mode;
    size_t ncamp = pmix_list_get_size(&prte_shrink_campaigns);
    int fence = prte_dvm_launch_fence;
    prte_session_t *s;
    prte_node_t *nd;

    /* no scheduler, elastic: nothing to return the nodes to */
    prte_ras_base.scheduler_owned = false;
    prte_elastic_mode = true;
    s = pool_resv(4401, "prte-unit-test.4401", &nd);
    prte_ras_base_teardown_reservation(s, true);
    CHECK("return_to_pool: with no scheduler the node is unreserved", NULL == nd->session);
    CHECK("return_to_pool: ...and keeps its daemon", NULL != nd->daemon);
    CHECK("return_to_pool: ...and nothing is shrunk",
          ncamp == pmix_list_get_size(&prte_shrink_campaigns) && fence == prte_dvm_launch_fence);
    pool_resv_done(nd);

    /* a scheduler, but a DVM that cannot change size */
    prte_ras_base.scheduler_owned = true;
    prte_elastic_mode = false;
    s = pool_resv(4402, "prte-unit-test.4402", &nd);
    prte_ras_base_teardown_reservation(s, true);
    CHECK("return_to_pool: a fixed-size DVM unreserves the node", NULL == nd->session);
    CHECK("return_to_pool: ...and keeps its daemon", NULL != nd->daemon);
    CHECK("return_to_pool: ...and nothing is shrunk",
          ncamp == pmix_list_get_size(&prte_shrink_campaigns) && fence == prte_dvm_launch_fence);
    pool_resv_done(nd);

    /* no scheduler: a release naming a reserved node unreserves it */
    prte_ras_base.scheduler_owned = false;
    prte_elastic_mode = true;
    {
        prte_pmix_server_req_t *req;
        uint32_t me = (uint32_t) prte_process_info.euid;
        uint32_t mygrp = (uint32_t) prte_process_info.egid;
        pmix_info_t x[1];

        s = pool_resv(4403, "prte-unit-test.4403", &nd);
        PMIX_RETAIN(s);
        PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_NODE_LIST, nd->name, PMIX_STRING);
        req = mkalloc_req(PMIX_ALLOC_RELEASE, me, mygrp, x, 1);
        req->pstatus = PMIX_SUCCESS;
        prte_ras_base_complete_request(req);
        CHECK("return_to_pool: releasing a reserved node succeeds", PMIX_SUCCESS == req->pstatus);
        CHECK("return_to_pool: ...takes it out of its reservation",
              NULL == nd->session && NULL == pmix_pointer_array_get_item(s->nodes, 0));
        CHECK("return_to_pool: ...and leaves it in the DVM",
              NULL != nd->daemon && ncamp == pmix_list_get_size(&prte_shrink_campaigns) &&
                  fence == prte_dvm_launch_fence);
        PMIX_RELEASE(req);
        PMIX_INFO_DESTRUCT(&x[0]);
        prte_ras_base_teardown_reservation(s, false);
        PMIX_RELEASE(s);
        pool_resv_done(nd);
    }

    prte_ras_base.scheduler_owned = saved_owned;
    prte_elastic_mode = saved_elastic;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_return_to_pool\n");
    }
    return failures;
}

/* An allocation's PMIX_ALLOC_ID is assigned by what grants it - the
 * scheduler, or ras/hosts when there is none - never by the requester, and
 * never made up by the base. */
static const char *info_string(prte_pmix_server_req_t *req, const char *key)
{
    size_t n;

    for (n = 0; NULL != req->info && n < req->ninfo; n++) {
        if (PMIx_Check_key(req->info[n].key, key) &&
            PMIX_STRING == req->info[n].value.type) {
            return req->info[n].value.data.string;
        }
    }
    return NULL;
}

static int count_sessions(void)
{
    int k, count = 0;

    for (k = 0; k < prte_sessions->size; k++) {
        if (NULL != pmix_pointer_array_get_item(prte_sessions, k)) {
            ++count;
        }
    }
    return count;
}

/* a PMIX_ALLOC_NEW of no nodes as the module's answer leaves it: the
 * owner, and the id when one is given */
static prte_pmix_server_req_t *mknew_answer(const char *aid, const char *reqid)
{
    uint32_t me = (uint32_t) prte_process_info.euid;
    uint32_t mygrp = (uint32_t) prte_process_info.egid;
    pmix_info_t x[4];
    size_t nx = 0, k;
    prte_pmix_server_req_t *req;

    PMIX_INFO_LOAD(&x[nx++], PMIX_ALLOC_UID, &me, PMIX_UINT32);
    PMIX_INFO_LOAD(&x[nx++], PMIX_ALLOC_GID, &mygrp, PMIX_UINT32);
    if (NULL != aid) {
        PMIX_INFO_LOAD(&x[nx++], PMIX_ALLOC_ID, aid, PMIX_STRING);
    }
    if (NULL != reqid) {
        PMIX_INFO_LOAD(&x[nx++], PMIX_ALLOC_REQ_ID, reqid, PMIX_STRING);
    }
    req = mkalloc_req(PMIX_ALLOC_NEW, me, mygrp, x, nx);
    for (k = 0; k < nx; k++) {
        PMIX_INFO_DESTRUCT(&x[k]);
    }
    return req;
}

static int test_alloc_id(void)
{
    int failures = 0;
    bool saved_owned = prte_ras_base.scheduler_owned;
    bool saved_elastic = prte_elastic_mode;
    prte_pmix_server_req_t *req, *req2;
    prte_session_t *s, *held;
    pmix_mca_base_component_t *comp;
    pmix_mca_base_module_t *module = NULL;
    prte_ras_base_module_t *mod;
    int before, pri = -1;
    char *first = NULL;

    prte_ras_base.scheduler_owned = false;
    prte_elastic_mode = true;
    fprintf(stdout, "-- the next test refuses allocation ids; the messages it "
                    "prints are expected --\n");

    /* a requester may not supply the id of a new allocation */
    before = count_sessions();
    req = PMIX_NEW(prte_pmix_server_req_t);
    req->allocdir = PMIX_ALLOC_NEW;
    req->ninfo = 1;
    req->info = PMIx_Info_create(1);
    req->copy = true;
    PMIX_INFO_LOAD(&req->info[0], PMIX_ALLOC_ID, "prte-unit-test-mine", PMIX_STRING);
    req->infocbfunc = resize_cb;
    resize_answered = false;
    resize_status = PMIX_SUCCESS;
    prte_ras_base_modify(0, 0, req);
    CHECK("alloc_id: a NEW carrying PMIX_ALLOC_ID is refused",
          resize_answered && PMIX_ERR_BAD_PARAM == resize_status);
    CHECK("alloc_id: ...and creates nothing",
          before == count_sessions() &&
              NULL == prte_get_session_object_from_id("prte-unit-test-mine"));

    /* an answer that gives no id creates no reservation */
    req = mknew_answer(NULL, "prte-unit-test-req");
    req->pstatus = PMIX_SUCCESS;
    prte_ras_base_complete_request(req);
    CHECK("alloc_id: a NEW answered with no id fails",
          PMIX_ERR_BAD_PARAM == req->pstatus);
    CHECK("alloc_id: ...and creates nothing", before == count_sessions());
    PMIX_RELEASE(req);

    /* the id the answer gives is the reservation's, returned with the
     * requester's own */
    req = mknew_answer("prte-unit-test-sched.1", "prte-unit-test-req");
    req->pstatus = PMIX_SUCCESS;
    prte_ras_base_complete_request(req);
    s = prte_get_session_object_from_id("prte-unit-test-sched.1");
    CHECK("alloc_id: a NEW answered with an id succeeds", PMIX_SUCCESS == req->pstatus);
    CHECK("alloc_id: ...creating the reservation under that id",
          NULL != s && NULL != s->user_refid &&
              0 == strcmp("prte-unit-test-req", s->user_refid));
    CHECK("alloc_id: ...and returning both ids",
          NULL != info_string(req, PMIX_ALLOC_ID) &&
              0 == strcmp("prte-unit-test-sched.1", info_string(req, PMIX_ALLOC_ID)) &&
              NULL != info_string(req, PMIX_ALLOC_REQ_ID) &&
              0 == strcmp("prte-unit-test-req", info_string(req, PMIX_ALLOC_REQ_ID)));
    PMIX_RELEASE(req);

    /* an id that already names a reservation is refused, and that
     * reservation is left as it was */
    before = count_sessions();
    req = mknew_answer("prte-unit-test-sched.1", "prte-unit-test-other");
    req->pstatus = PMIX_SUCCESS;
    prte_ras_base_complete_request(req);
    CHECK("alloc_id: a NEW answered with an id in use fails",
          PMIX_ERR_EXISTS == req->pstatus);
    CHECK("alloc_id: ...creating nothing", before == count_sessions());
    CHECK("alloc_id: ...and leaving the holder as it was",
          s == prte_get_session_object_from_id("prte-unit-test-sched.1") &&
              0 == strcmp("prte-unit-test-req", s->user_refid));
    PMIX_RELEASE(req);
    if (NULL != s) {
        prte_ras_base_teardown_reservation(s, false);
    }

    /* with no scheduler, ras/hosts assigns the id */
    comp = find_ras_component("hosts");
    if (NULL == comp || NULL == comp->pmix_mca_query_component ||
        PRTE_SUCCESS != comp->pmix_mca_query_component(&module, &pri) || NULL == module) {
        fprintf(stdout, "SKIP test_alloc_id ras/hosts cases: ras/hosts not found\n");
    } else {
        mod = (prte_ras_base_module_t *) module;
        req = mknew_answer(NULL, "prte-unit-test-req");
        CHECK("alloc_id: ras/hosts serves a NEW",
              PMIX_OPERATION_SUCCEEDED == mod->modify(req));
        CHECK("alloc_id: ...giving it an id", NULL != info_string(req, PMIX_ALLOC_ID));
        CHECK("alloc_id: ...and keeping the request's own",
              NULL != info_string(req, PMIX_ALLOC_REQ_ID) &&
                  0 == strcmp("prte-unit-test-req", info_string(req, PMIX_ALLOC_REQ_ID)));
        if (NULL != info_string(req, PMIX_ALLOC_ID)) {
            first = strdup(info_string(req, PMIX_ALLOC_ID));
        }
        req->pstatus = PMIX_SUCCESS;
        prte_ras_base_complete_request(req);
        held = (NULL == first) ? NULL : prte_get_session_object_from_id(first);
        CHECK("alloc_id: ...which the reservation is created under",
              PMIX_SUCCESS == req->pstatus && NULL != held);
        PMIX_RELEASE(req);

        /* the next is given another, as the first is still held */
        req2 = mknew_answer(NULL, NULL);
        CHECK("alloc_id: ras/hosts serves a second NEW",
              PMIX_OPERATION_SUCCEEDED == mod->modify(req2));
        CHECK("alloc_id: ...with a different id",
              NULL != first && NULL != info_string(req2, PMIX_ALLOC_ID) &&
                  0 != strcmp(first, info_string(req2, PMIX_ALLOC_ID)));
        PMIX_RELEASE(req2);

#if defined(PMIX_ALLOC_SHARE)
        /* nodes for the general pool make no reservation, so need no id */
        {
            bool share = true;
            pmix_info_t x[1];

            PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_SHARE, &share, PMIX_BOOL);
            req2 = mkalloc_req(PMIX_ALLOC_NEW, (uint32_t) prte_process_info.euid,
                               (uint32_t) prte_process_info.egid, x, 1);
            PMIX_INFO_DESTRUCT(&x[0]);
            CHECK("alloc_id: ras/hosts gives a shared NEW no id",
                  PMIX_OPERATION_SUCCEEDED == mod->modify(req2) &&
                      NULL == info_string(req2, PMIX_ALLOC_ID));
            PMIX_RELEASE(req2);
        }
#endif
        if (NULL != held) {
            prte_ras_base_teardown_reservation(held, false);
        }
        free(first);
    }

    prte_ras_base.scheduler_owned = saved_owned;
    prte_elastic_mode = saved_elastic;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_alloc_id\n");
    }
    return failures;
}

/* A PMIX_ALLOC_REQ_ID need not be unique, so it names an allocation only to
 * the job that requested it, and only if that job made one request under it.
 * An EXTEND naming one is given the allocation's PMIX_ALLOC_ID on the way in,
 * and everything after works by that. */
static prte_session_t *reqid_resv(uint32_t id, const char *aid, const char *nspace,
                                  const char *reqid)
{
    prte_session_t *s = PMIX_NEW(prte_session_t);
    pmix_proc_t who;

    s->session_id = id;
    s->alloc_refid = strdup(aid);
    s->user_refid = strdup(reqid);
    s->flags |= PRTE_SESSION_FLAG_RESERVED;
    s->owner_uid = (uid_t) prte_process_info.euid;
    s->owner_gid = (gid_t) prte_process_info.egid;
    PMIX_LOAD_PROCID(&who, nspace, 0);
    prte_session_set_requested_by(s, &who);
    prte_set_session_object(s);
    return s;
}

static bool reqid_answered;
static pmix_status_t reqid_status;
static char *reqid_alloc_id;

static void reqid_cb(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                     void *cbdata, pmix_release_cbfunc_t release_fn,
                     void *release_cbdata)
{
    prte_pmix_server_req_t *req = (prte_pmix_server_req_t *) release_cbdata;
    size_t n;
    PRTE_HIDE_UNUSED_PARAMS(cbdata, release_fn);

    reqid_answered = true;
    reqid_status = status;
    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_ALLOC_ID) &&
            PMIX_STRING == info[n].value.type && NULL == reqid_alloc_id) {
            reqid_alloc_id = strdup(info[n].value.data.string);
        }
    }
    /* nothing runs the event base release_fn would post to */
    PMIX_RELEASE(req);
}

/* an EXTEND from rank 0 of nspace naming reqid alone, through
 * prte_ras_base_modify: the status it is answered with, and the
 * PMIX_ALLOC_ID the request then carries in *aid (NULL if none) */
static pmix_status_t reqid_extend(const char *nspace, const char *reqid, char **aid)
{
    prte_pmix_server_req_t *req = PMIX_NEW(prte_pmix_server_req_t);

    req->allocdir = PMIX_ALLOC_EXTEND;
    PMIX_LOAD_PROCID(&req->tproc, nspace, 0);
    req->ninfo = 1;
    req->info = PMIx_Info_create(1);
    req->copy = true;
    PMIX_INFO_LOAD(&req->info[0], PMIX_ALLOC_REQ_ID, reqid, PMIX_STRING);
    req->infocbfunc = reqid_cb;
    reqid_answered = false;
    reqid_status = PMIX_SUCCESS;
    reqid_alloc_id = NULL;
    prte_ras_base_modify(0, 0, req);
    *aid = reqid_alloc_id;
    return reqid_answered ? reqid_status : PMIX_ERR_TIMEOUT;
}

static int test_req_id_scope(void)
{
    int failures = 0, rc;
    bool saved_owned = prte_ras_base.scheduler_owned;
    bool saved_elastic = prte_elastic_mode;
    prte_session_t *a1, *b1, *a2, *a2b, *found;
    char *aid = NULL;
    pmix_status_t st;

    prte_ras_base.scheduler_owned = false;
    prte_elastic_mode = true;
    a1 = reqid_resv(4501, "prte-unit-test.4501", "prte-unit-test-ns-a", "r1");
    b1 = reqid_resv(4502, "prte-unit-test.4502", "prte-unit-test-ns-b", "r1");
    a2 = reqid_resv(4503, "prte-unit-test.4503", "prte-unit-test-ns-a", "r2");
    a2b = reqid_resv(4504, "prte-unit-test.4504", "prte-unit-test-ns-a", "r2");

    rc = prte_get_session_object_from_refid("prte-unit-test-ns-a", "r1", &found);
    CHECK("req_id: a job's request id names its own allocation",
          PRTE_SUCCESS == rc && a1 == found);
    rc = prte_get_session_object_from_refid("prte-unit-test-ns-b", "r1", &found);
    CHECK("req_id: ...and another job's same id names that job's",
          PRTE_SUCCESS == rc && b1 == found);
    rc = prte_get_session_object_from_refid("prte-unit-test-ns-c", "r1", &found);
    CHECK("req_id: a job that made no request under it finds none",
          PRTE_ERR_NOT_FOUND == rc && NULL == found);
    rc = prte_get_session_object_from_refid("prte-unit-test-ns-a", "r2", &found);
    CHECK("req_id: one a job used twice names neither",
          PRTE_ERR_BAD_PARAM == rc && NULL == found);

    fprintf(stdout, "-- the next cases name allocations by request id; the messages "
                    "they print are expected --\n");
    st = reqid_extend("prte-unit-test-ns-b", "r1", &aid);
    CHECK("req_id: an EXTEND by request id is given the allocation's id",
          reqid_answered && NULL != aid && 0 == strcmp("prte-unit-test.4502", aid));
    (void) st;
    free(aid);
    st = reqid_extend("prte-unit-test-ns-c", "r1", &aid);
    CHECK("req_id: ...but not when its job made no request under it",
          reqid_answered && NULL == aid);
    free(aid);
    st = reqid_extend("prte-unit-test-ns-a", "r2", &aid);
    CHECK("req_id: an EXTEND by a request id its job used twice is refused",
          PMIX_ERR_BAD_PARAM == st && NULL == aid);
    free(aid);

    /* past the way in, a request id alone names nothing */
    {
        uint32_t me = (uint32_t) prte_process_info.euid;
        uint32_t mygrp = (uint32_t) prte_process_info.egid;
        pmix_info_t x[4];
        prte_pmix_server_req_t *req;
        size_t k;

        PMIX_INFO_LOAD(&x[0], PMIX_ALLOC_UID, &me, PMIX_UINT32);
        PMIX_INFO_LOAD(&x[1], PMIX_ALLOC_GID, &mygrp, PMIX_UINT32);
        PMIX_INFO_LOAD(&x[2], PMIX_ALLOC_REQ_ID, "r1", PMIX_STRING);
        PMIX_INFO_LOAD(&x[3], PMIX_ALLOC_TIME, "60", PMIX_STRING);
        req = mkalloc_req(PMIX_ALLOC_EXTEND, me, mygrp, x, 4);
        PMIX_LOAD_PROCID(&req->tproc, "prte-unit-test-ns-a", 0);
        req->pstatus = PMIX_SUCCESS;
        prte_ras_base_complete_request(req);
        CHECK("req_id: an EXTEND reaching the base by request id alone is not found",
              PMIX_ERR_NOT_FOUND == req->pstatus && NULL == a1->timer);
        PMIX_RELEASE(req);
        for (k = 0; k < 4; k++) {
            PMIX_INFO_DESTRUCT(&x[k]);
        }
    }

    CHECK("req_id: the requester is recorded",
          PMIX_CHECK_NSPACE(a1->requested_by.nspace, "prte-unit-test-ns-a") &&
              0 == a1->requested_by.rank);

    prte_ras_base_teardown_reservation(a1, false);
    prte_ras_base_teardown_reservation(b1, false);
    prte_ras_base_teardown_reservation(a2, false);
    prte_ras_base_teardown_reservation(a2b, false);
    prte_ras_base.scheduler_owned = saved_owned;
    prte_elastic_mode = saved_elastic;
    if (0 == failures) {
        fprintf(stdout, "PASSED test_req_id_scope\n");
    }
    return failures;
}

/* A NEW granted by a scheduler that directs us by session control: the
 * scheduler instantiated the session before answering, and the answer is
 * finished from the request (prte_ras_base_adopt_session) */
static prte_session_t *adopt_mksession(uint32_t id, const char *aid, uid_t uid, gid_t gid)
{
    prte_session_t *s;

    s = PMIX_NEW(prte_session_t);
    s->session_id = id;
    s->alloc_refid = strdup(aid);
    /* as session_instantiate() leaves it */
    s->flags |= PRTE_SESSION_FLAG_DYNAMIC | PRTE_SESSION_FLAG_RESERVED |
                PRTE_SESSION_FLAG_SCHEDULER | PRTE_SESSION_FLAG_DETACHED |
                PRTE_SESSION_FLAG_GROUP_ACCESS;
    s->owner_uid = uid;
    s->owner_gid = gid;
    if (PRTE_SUCCESS != prte_set_session_object(s)) {
        PMIX_RELEASE(s);
        return NULL;
    }
    PMIX_RETAIN(s);
    return s;
}

static prte_pmix_server_req_t *adopt_mkreq(uint32_t uid, uint32_t gid, const char *reqid)
{
    prte_pmix_server_req_t *req;
    uint8_t inherit = PMIX_ALLOC_INHERIT_NONE;

    req = PMIX_NEW(prte_pmix_server_req_t);
    req->allocdir = PMIX_ALLOC_NEW;
    PMIX_LOAD_PROCID(&req->tproc, "prte-unit-test-adopter", 0);
    PMIX_INFO_CREATE(req->info, 4);
    req->ninfo = 4;
    req->copy = true;
    PMIX_INFO_LOAD(&req->info[0], PMIX_ALLOC_UID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&req->info[1], PMIX_ALLOC_GID, &gid, PMIX_UINT32);
    PMIX_INFO_LOAD(&req->info[2], PMIX_ALLOC_REQ_ID, reqid, PMIX_STRING);
    PMIX_INFO_LOAD(&req->info[3], PMIX_ALLOC_INHERITANCE, &inherit, PMIX_ALLOC_INHERIT);
    return req;
}

static int test_adopt_session(void)
{
    int failures = 0;
    prte_session_t *s;
    prte_pmix_server_req_t *req;
    uint32_t me = (uint32_t) prte_process_info.euid;
    uint32_t mygrp = (uint32_t) prte_process_info.egid;
    bool saved_done = prte_pmix_server_globals.scheduler_lookup_done;

    /* the scheduler is told when an abandoned session is over; there is
     * none here, and none is to be looked for */
    prte_pmix_server_globals.scheduler_lookup_done = true;

    s = adopt_mksession(4545, "prte-unit-test.4545", (uid_t) me, (gid_t) mygrp);
    CHECK("adopt/register", NULL != s);
    if (NULL == s) {
        prte_pmix_server_globals.scheduler_lookup_done = saved_done;
        return failures;
    }
    req = adopt_mkreq(me, mygrp, "mine");
    CHECK("adopt: the session the answer names is adopted",
          PMIX_SUCCESS == prte_ras_base_adopt_session(req, "prte-unit-test.4545"));
    CHECK("adopt: ...owned by the requester's namespace",
          PMIX_CHECK_NSPACE(s->owner, "prte-unit-test-adopter"));
    CHECK("adopt: ...living as long as that namespace",
          !PRTE_FLAG_TEST(s, PRTE_SESSION_FLAG_DETACHED));
    CHECK("adopt: ...by the disposition the request asked for",
          PMIX_ALLOC_INHERIT_NONE == s->inheritance);
    CHECK("adopt: ...shared with no group the request did not name",
          !PRTE_FLAG_TEST(s, PRTE_SESSION_FLAG_GROUP_ACCESS));
    CHECK("adopt: ...under the request's own id",
          NULL != s->user_refid && 0 == strcmp(s->user_refid, "mine"));
    CHECK("adopt: ...still the scheduler's to be told about",
          PRTE_FLAG_TEST(s, PRTE_SESSION_FLAG_SCHEDULER));
    CHECK("adopt: ...and still registered", s == prte_get_session_object(4545));
    PMIX_RELEASE(req);
    s->flags &= ~PRTE_SESSION_FLAG_SCHEDULER;
    prte_ras_base_teardown_reservation(s, false);
    PMIX_RELEASE(s);

    fprintf(stdout, "-- the next cases refuse grants; the messages they print are expected --\n");
    req = adopt_mkreq(me, mygrp, "none");
    CHECK("adopt: an answer naming no session the scheduler made is refused",
          PMIX_ERR_NOT_FOUND == prte_ras_base_adopt_session(req, "prte-unit-test.none"));
    CHECK("adopt: an answer naming no session at all is refused",
          PMIX_ERR_BAD_PARAM == prte_ras_base_adopt_session(req, NULL));
    PMIX_RELEASE(req);

    /* a session made for another user than the one asked for is not this
     * request's: it is given back */
    s = adopt_mksession(4646, "prte-unit-test.4646", (uid_t) (me + 1), (gid_t) mygrp);
    CHECK("adopt/register other", NULL != s);
    if (NULL != s) {
        req = adopt_mkreq(me, mygrp, "theirs");
        CHECK("adopt: a session made for another user is refused",
              PMIX_ERROR == prte_ras_base_adopt_session(req, "prte-unit-test.4646"));
        CHECK("adopt: ...and given back", NULL == prte_get_session_object(4646));
        CHECK("adopt: ...reported to the scheduler, once",
              !PRTE_FLAG_TEST(s, PRTE_SESSION_FLAG_SCHEDULER));
        PMIX_RELEASE(req);
        PMIX_RELEASE(s);
    }

    prte_pmix_server_globals.scheduler_lookup_done = saved_done;
    if (0 == failures) {
        fprintf(stdout, "PASS: adopt_session\n");
    }
    return failures;
}

/*
 * The numeric keys of prte.conf are whole decimal numbers in range. They
 * were read with strtoul() and no end check, so "abc" was 0, "80x" was 80
 * and "-1" a huge number, and DVMPort went on to a 16-bit port unchecked.
 * Each case is one extra line; it holds either the value it must yield or
 * nothing, when the file must be refused.
 */
/*
 * --display alloc:parseable: each <host> closes itself - no </host> ever
 * followed it, so the document did not parse - and a node's name is
 * escaped, since a resource manager's may hold any of & < > " '. The pool
 * holds such a name from test_node_insert.
 */
static int test_display_alloc_xml(void)
{
    int failures = 0;
    char path[] = "/tmp/prte_alloc_xml_XXXXXX";
    char *line = NULL;
    size_t cap = 0;
    int fd, saved;
    bool save_persistent = prte_persistent, found = false, open_host = false;
    prte_job_t *jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    FILE *fp;

    if (NULL == jdata || 0 > (fd = mkstemp(path))) {
        fprintf(stderr, "FAIL [alloc xml]: setup\n");
        return 1;
    }
    prte_set_bool_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT,
                            PRTE_ATTR_LOCAL, true);
    prte_remove_attribute(&jdata->attributes, PRTE_JOB_ALLOC_DISPLAYED);
    /* the persistent DVM writes it to stdout itself */
    prte_persistent = true;
    fflush(stdout);
    saved = dup(STDOUT_FILENO);
    dup2(fd, STDOUT_FILENO);
    prte_ras_base_display_alloc(jdata);
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    close(fd);
    prte_persistent = save_persistent;
    prte_remove_attribute(&jdata->attributes, PRTE_JOB_DISPLAY_PARSEABLE_OUTPUT);
    prte_remove_attribute(&jdata->attributes, PRTE_JOB_ALLOC_DISPLAYED);

    fp = fopen(path, "r");
    while (NULL != fp && 0 < getline(&line, &cap, fp)) {
        if (NULL != strstr(line, "<host ")) {
            size_t n = strlen(line);

            while (0 < n && ('\n' == line[n - 1] || '\r' == line[n - 1])) {
                line[--n] = '\0';
            }
            if (2 > n || 0 != strcmp(line + n - 2, "/>")) {
                open_host = true;
                fprintf(stderr, "  not closed: %s\n", line);
            }
            if (NULL != strstr(line, "name=\"unittest-odd&amp;&lt;&gt;&quot;&apos;\"")) {
                found = true;
            }
        }
    }
    if (NULL != fp) {
        fclose(fp);
    }
    free(line);
    unlink(path);
    CHECK("alloc xml: every <host> closes itself", !open_host);
    CHECK("alloc xml: a name's & < > \" ' are escaped", found);
    return failures;
}

static int test_bootstrap_values(void)
{
    int failures = 0;
    char dir[] = "/tmp/prte_bootval_test_XXXXXX";
    char *savedir = prte_install_dirs.sysconfdir, *conf = NULL;
    prte_bootstrap_config_t cfg;
    const struct {
        const char *line;
        bool good;
    } cases[] = {
        {"DVMPort=7000", true},
        {"DVMPort=1", true},
        {"DVMPort=65535", true},
        {"DVMPort=65536", false},
        {"DVMPort=0", false},
        {"DVMPort=abc", false},
        {"DVMPort=80x", false},
        {"DVMPort=-1", false},
        {"DVMPort=+80", false},
        {"DVMPort= 80", false},
        {"DVMIPVersion=6", true},
        {"DVMIPVersion=6x", false},
        {"DVMIPVersion=5", false},
        {"DVMRadix=16", true},
        {"DVMRadix=1.5", false},
        {"DVMConnectMaxTime=0", true},
        {"DVMConnectMaxTime=2147483647", true},
        {"DVMConnectMaxTime=2147483648", false},
        {"DVMRetryMaxDelay=10", true},
        {"DVMRetryMaxDelay=10s", false},
        {"KeepFQDNHostnames=ON", true},
        {"KeepFQDNHostnames=off", true},
        {"KeepFQDNHostnames=0", true},
        {"KeepFQDNHostnames=maybe", false},
        {"KeepFQDNHostnames= ", false},
    };
    size_t n;

    if (NULL == mkdtemp(dir)) {
        fprintf(stderr, "FAIL [bootvalues]: mkdtemp\n");
        return 1;
    }
    prte_install_dirs.sysconfdir = dir;
    if (0 > pmix_asprintf(&conf, "%s/prte.conf", dir) || NULL == conf) {
        prte_install_dirs.sysconfdir = savedir;
        rmdir(dir);
        fprintf(stderr, "FAIL [bootvalues]: asprintf\n");
        return 1;
    }
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        char label[96];
        FILE *fp = fopen(conf, "w");
        int rc;

        snprintf(label, sizeof(label), "bootvalues: %s", cases[n].line);
        if (NULL == fp) {
            CHECK(label, false);
            continue;
        }
        fprintf(fp, "DVMControllerHost=ctrl\nDVMNodes=ctrl\n%s\n", cases[n].line);
        fclose(fp);
        chmod(conf, 0644);
        rc = prte_bootstrap_parse(&cfg);
        CHECK(label, cases[n].good == (PRTE_SUCCESS == rc));
        prte_bootstrap_config_free(&cfg);
    }
    /* and a value read is the value written */
    {
        FILE *fp = fopen(conf, "w");

        if (NULL != fp) {
            fprintf(fp, "DVMControllerHost=ctrl\nDVMNodes=ctrl\nDVMPort=65535\n"
                        "DVMIPVersion=6\nDVMRadix=16\nDVMConnectMaxTime=7\n"
                        "DVMRetryMaxDelay=9\n");
            fclose(fp);
            chmod(conf, 0644);
        }
        CHECK("bootvalues: values read as written",
              NULL != fp && PRTE_SUCCESS == prte_bootstrap_parse(&cfg) &&
              65535 == cfg.port && 6 == cfg.ip_version && 16 == cfg.radix &&
              7 == cfg.connect_max_time && 9 == cfg.retry_max_delay);
        prte_bootstrap_config_free(&cfg);
    }
    {
        static const struct {
            const char *word;
            bool value;
        } words[] = {{"ON", true}, {"enable", true}, {"Yes", true}, {"1", true},
                     {"OFF", false}, {"no", false}, {"0", false}, {"false", false}};

        for (n = 0; n < sizeof(words) / sizeof(words[0]); n++) {
            FILE *fp = fopen(conf, "w");
            char label[96];

            snprintf(label, sizeof(label), "bootvalues: KeepFQDNHostnames=%s is %s",
                     words[n].word, words[n].value ? "true" : "false");
            if (NULL != fp) {
                fprintf(fp, "DVMControllerHost=ctrl\nDVMNodes=ctrl\nKeepFQDNHostnames=%s\n",
                        words[n].word);
                fclose(fp);
                chmod(conf, 0644);
            }
            CHECK(label, NULL != fp && PRTE_SUCCESS == prte_bootstrap_parse(&cfg) &&
                             words[n].value == cfg.keep_fqdn);
            prte_bootstrap_config_free(&cfg);
        }
    }
    prte_install_dirs.sysconfdir = savedir;
    unlink(conf);
    free(conf);
    rmdir(dir);
    return failures;
}

int main(void)
{
    int rc, failures = 0;
    pmix_status_t prc;

    rc = prte_init_util(PRTE_PROC_MASTER);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "prte_init_util failed: %d\n", rc);
        return 1;
    }

    rc = setup_globals();
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "test globals setup failed: %d\n", rc);
        return 1;
    }

    /* An allocation request carried on a spawn is a pmix_data_array_t, and
     * copying one is a PMIx operation - PMIx_Data_copy refuses to run until
     * PMIx itself is up, which is how prte_set_attribute would fail to store
     * such an attribute here while working perfectly in a daemon.  A daemon
     * reaches that state through PMIx_server_init, so do the same. */
    prc = PMIx_server_init(NULL, NULL, 0);
    if (PMIX_SUCCESS != prc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(prc));
        prte_finalize();
        return 1;
    }

    /* the module contract asks each component for its module, so the
     * framework has to be open before it runs; test_select() opens it
     * again, which the refcount makes a no-op */
    rc = pmix_mca_base_framework_open(&prte_ras_base_framework,
                                      PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PRTE_SUCCESS != rc) {
        fprintf(stderr, "ras framework open failed: %d\n", rc);
        prte_finalize();
        return 1;
    }

    failures += test_module_contract();
    failures += test_select();
    failures += test_node_insert();
    failures += test_display_alloc_xml();
    failures += test_bootstrap_ranks();
    failures += test_bootstrap_nodelist();
    failures += test_bootstrap_values();
    failures += test_bootstrap_file_refused();
    failures += test_preassigned_index();
    failures += test_hnp_dedup();
    failures += test_insert_fqdn_at_entry();
    failures += test_flag_string();
    failures += test_dvm_growing();
    failures += test_resize_requires_elastic();
    failures += test_count_grow_judged();
    failures += test_request_check();
    failures += test_modify_stamps_submit_time();
    failures += test_activate_hosts();
    failures += test_activate_nodes();
    failures += test_spawn_alloc();
    failures += test_alloc_owner();
    failures += test_teardown_reservation();
    failures += test_adopt_session();
    failures += test_return_to_pool();
    failures += test_alloc_time();
    failures += test_alloc_id();
    failures += test_req_id_scope();
    failures += test_hnp_locality_match();
    /* after test_select(), which opens the framework and latches a
     * selection made with no SLURM allocation in the environment -- so
     * nothing has called slurm's init() before this does */
    failures += test_pmix_gate();
    failures += test_hosts_empty_hostfile();
    failures += test_hosts_add_hostfile();
    failures += test_slurm_allocation();

    /* PMIx last, and after the frameworks are closed: finalizing it unloads
     * the components PRRTE has open in a DSO build */
    PMIx_server_finalize();
    prte_finalize();

    if (0 == failures) {
        fprintf(stdout, "PASSED all ras unit tests\n");
    } else {
        fprintf(stdout, "FAILED %d ras unit test(s)\n", failures);
    }
    return (0 == failures) ? 0 : 1;
}
