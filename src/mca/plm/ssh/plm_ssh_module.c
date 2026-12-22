/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2007 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2006 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2021 Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2007-2012 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2008-2009 Sun Microsystems, Inc.  All rights reserved.
 * Copyright (c) 2011-2019 IBM Corporation.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Sandia National Laboratories  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * These symbols are in a file by themselves to provide nice linker
 * semantics.  Since linkers generally pull in symbols by object
 * files, keeping these symbols as the only symbols in this file
 * prevents utility programs such as "ompi_info" from having to import
 * entire components just to query their version and parameters.
 */

#include "prte_config.h"
#include "constants.h"

#include <stdlib.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <errno.h>
#include <string.h>
#ifdef HAVE_STRINGS_H
#    include <strings.h>
#endif
#ifdef HAVE_SYS_SELECT_H
#    include <sys/select.h>
#endif
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif
#include <time.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_SYS_WAIT_H
#    include <sys/wait.h>
#endif
#include <fcntl.h>
#include <signal.h>
#ifdef HAVE_PWD_H
#    include <pwd.h>
#endif

#include "src/class/pmix_pointer_array.h"
#include "src/event/event-internal.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/prteinstalldirs/prteinstalldirs.h"
#include "src/mca/pinstalldirs/pinstalldirs_types.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_environ.h"

#include "src/runtime/prte_globals.h"
#include "src/runtime/prte_wait.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_fd.h"
#include "src/util/name_fns.h"
#include "src/util/proc_info.h"
#include "src/util/pmix_show_help.h"
#include "src/util/prte_show_help.h"

#include "src/mca/errmgr/errmgr.h"
#include "src/mca/ess/base/base.h"
#include "src/mca/ess/ess.h"
#include "src/grpcomm/grpcomm.h"
#include "src/mca/rmaps/rmaps.h"
#include "src/rml/rml_contact.h"
#include "src/rml/rml.h"
#include "src/mca/state/state.h"

#include "src/mca/plm/base/base.h"
#include "src/mca/plm/base/plm_private.h"
#include "src/mca/plm/plm.h"
#include "src/mca/plm/ssh/plm_ssh.h"
#include "src/util/prte_dvm_key.h"
#include "src/util/prte_hmac.h"
#include "src/util/prte_child.h"

static int ssh_init(void);
static int ssh_launch(prte_job_t *jdata);
static int remote_spawn(void);
static int ssh_terminate_prteds(void);
static int ssh_finalize(void);

prte_plm_base_module_t prte_plm_ssh_module = {
    .init = ssh_init,
    .set_hnp_name = prte_plm_base_set_hnp_name,
    .spawn = ssh_launch,
    .remote_spawn = remote_spawn,
    .terminate_job = prte_plm_base_prted_terminate_job,
    .terminate_orteds = ssh_terminate_prteds,
    .terminate_procs = prte_plm_base_prted_kill_local_procs,
    .signal_job = prte_plm_base_prted_signal_local_procs,
    .finalize = ssh_finalize};

typedef struct {
    pmix_list_item_t super;
    int argc;
    char **argv;
    prte_proc_t *daemon;
} prte_plm_ssh_caddy_t;
static void caddy_const(prte_plm_ssh_caddy_t *ptr)
{
    ptr->argv = NULL;
    ptr->daemon = NULL;
}
static void caddy_dest(prte_plm_ssh_caddy_t *ptr)
{
    if (NULL != ptr->argv) {
        PMIx_Argv_free(ptr->argv);
    }
    if (NULL != ptr->daemon) {
        PMIX_RELEASE(ptr->daemon);
    }
}
PMIX_CLASS_INSTANCE(prte_plm_ssh_caddy_t, pmix_list_item_t, caddy_const, caddy_dest);

typedef enum {
    PRTE_PLM_SSH_SHELL_BASH = 0,
    PRTE_PLM_SSH_SHELL_ZSH,
    PRTE_PLM_SSH_SHELL_TCSH,
    PRTE_PLM_SSH_SHELL_CSH,
    PRTE_PLM_SSH_SHELL_KSH,
    PRTE_PLM_SSH_SHELL_SH,
    PRTE_PLM_SSH_SHELL_UNKNOWN
} prte_plm_ssh_shell_t;

/* These strings *must* follow the same order as the enum PRTE_PLM_SSH_SHELL_* */
static const char *prte_plm_ssh_shell_name[7]
    = {"bash", "zsh", "tcsh", /* tcsh has to be first otherwise strstr finds csh */
       "csh",  "ksh", "sh",   "unknown"};

/*
 * Local functions
 */
static prte_plm_ssh_shell_t find_shell(char *shell);
static int launch_agent_setup(const char *agent, char *path);
/* a launch, going on once the remote shell is known */
typedef void (*shell_known_fn_t)(prte_plm_ssh_shell_t shell, void *cbdata);
/* a launch that will not go on, because we are finalizing */
typedef void (*shell_abandon_fn_t)(void *cbdata);
static int with_remote_shell(const char *nodename, const int *port, shell_known_fn_t done,
                             shell_abandon_fn_t abandon, void *cbdata);
static bool host_arg_ok(const char *host);
static char *sh_quote(const char *str);
static int setup_shell(prte_plm_ssh_shell_t remote_shell, int *argc, char ***argv);
static void launch_daemons(int fd, short args, void *cbdata);
static void process_launch_list(int fd, short args, void *cbdata);

/* local global storage */
static int num_in_progress = 0;
static pmix_list_t launch_list;
static prte_event_t launch_event;
/* shell probes waiting for an answer */
static pmix_list_t probe_list;

/* A node's login shell being asked for, until the agent answers. The launch
 * that wanted it goes on from the answer, so that the agent - which can
 * take as long as its connect timeout to a node that does not answer -
 * does not hold up the progress thread meanwhile. */
typedef struct {
    pmix_list_item_t super;
    prte_child_t *child;
    char *nodename;
    shell_known_fn_t done;
    shell_abandon_fn_t abandon;
    void *cbdata;
} ssh_probe_t;

static void probe_con(ssh_probe_t *p)
{
    p->child = NULL;
    p->nodename = NULL;
    p->done = NULL;
    p->abandon = NULL;
    p->cbdata = NULL;
}
static void probe_des(ssh_probe_t *p)
{
    if (NULL != p->child) {
        PMIX_RELEASE(p->child);
    }
    free(p->nodename);
}
static PMIX_CLASS_INSTANCE(ssh_probe_t, pmix_list_item_t, probe_con, probe_des);
static char *ssh_agent_path = NULL;
static char **ssh_agent_argv = NULL;
/* the agent carries what it forwards unencrypted (rsh and its relatives), so
 * it cannot be given the DVM key - see setup_launch() */
static bool agent_unencrypted = false;
/* Grid Engine's account of the channel qrsh carries each daemon's key over,
 * asked for once per DVM - see ge_check_start() */
static bool ge_checked = false;
static prte_child_t *ge_child = NULL;
static char *ge_global = NULL;
static void ge_check_start(void);

/**
 * Init the module
 */
static int ssh_init(void)
{
    char *tmp;
    int rc;

    /* we were selected, so setup the launch agent */
    if (prte_mca_plm_ssh_component.using_qrsh) {
        /* perform base setup for qrsh */
        pmix_asprintf(&tmp, "%s/bin/%s", getenv("SGE_ROOT"), getenv("ARC"));
        if (PRTE_SUCCESS != (rc = launch_agent_setup("qrsh", tmp))) {
            PRTE_ERROR_LOG(rc);
            free(tmp);
            return rc;
        }
        free(tmp);
        /* automatically add -inherit and grid engine PE related flags */
        PMIx_Argv_append_nosize(&ssh_agent_argv, "-inherit");
        /* Don't use the "-noshell" flag as qrsh would have a problem
         * swallowing a long command.
         *
         * The daemon's key comes down the agent's stdin (process_launch_list),
         * so qrsh must forward it: no "-nostdin". That flag only kept qrsh
         * from reading our own stdin, which the launch replaces with the key
         * anyway. */
        PMIx_Argv_append_nosize(&ssh_agent_argv, "-V");
        if (0 < pmix_output_get_verbosity(prte_plm_base_framework.framework_output)) {
            PMIx_Argv_append_nosize(&ssh_agent_argv, "-verbose");
            tmp = PMIx_Argv_join(ssh_agent_argv, ' ');
            pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                                "%s plm:ssh: using \"%s\" for launching\n",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), tmp);
            free(tmp);
        }
    } else if (prte_mca_plm_ssh_component.using_llspawn) {
        /* perform base setup for llspawn */
        if (PRTE_SUCCESS != (rc = launch_agent_setup("llspawn", NULL))) {
            PRTE_ERROR_LOG(rc);
            return rc;
        }
        pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                            "%s plm:ssh: using \"%s\" for launching\n",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), ssh_agent_path);

    } else {
        /* not using qrsh or llspawn - use MCA-specified agent */
        if (PRTE_SUCCESS != (rc = launch_agent_setup(prte_mca_plm_ssh_component.agent, NULL))) {
            PRTE_ERROR_LOG(rc);
            return rc;
        }
    }

    /* point to our launch command */
    if (PRTE_SUCCESS
        != (rc = prte_state.add_job_state(PRTE_JOB_STATE_LAUNCH_DAEMONS, launch_daemons))) {
        PRTE_ERROR_LOG(rc);
        return rc;
    }

    /* setup the event for metering the launch */
    PMIX_CONSTRUCT(&launch_list, pmix_list_t);
    PMIX_CONSTRUCT(&probe_list, pmix_list_t);
    prte_event_set(prte_event_base, &launch_event, -1, 0, process_launch_list, NULL);

    /* start the recvs */
    if (PRTE_SUCCESS != (rc = prte_plm_base_comm_start())) {
        PRTE_ERROR_LOG(rc);
    }

    /* we assign daemon nodes at launch */
    prte_plm_globals.daemon_nodes_assigned_at_launch = true;

    /* tell the base whether or not to replicate the MCA params found in our
     * environment onto the prted command line - dropping them is the
     * documented remedy for the "cmd-line-too-long" error */
    prte_plm_globals.pass_environ_mca_params
        = prte_mca_plm_ssh_component.pass_environ_mca_params;

    return rc;
}

/**
 * The agent that launched a daemon has ended - or could not be started,
 * which is reported the same way. failed says whether it ended in error,
 * and xstat is the exit status to report for it.
 */
static void daemon_ended(prte_plm_ssh_caddy_t *caddy, bool failed, int32_t xstat)
{
    prte_job_t *jdata;
    prte_proc_t *daemon = caddy->daemon;
    pmix_status_t rc;

    if (prte_prteds_term_ordered || prte_abnormal_term_ordered) {
        /* ignore any such report - it will occur if we left the
         * session attached, e.g., while debugging
         */
        PMIX_RELEASE(caddy);
        return;
    }

    if (failed) {
        /* if we are not the HNP, send a message to the HNP alerting it
         * to the failure
         */
        if (!PRTE_PROC_IS_MASTER) {
            pmix_data_buffer_t *buf;
            PMIX_OUTPUT_VERBOSE(
                (1, prte_plm_base_framework.framework_output, "%s daemon %s failed with status %d",
                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_VPID_PRINT(daemon->name.rank),
                 (int) xstat));
            PMIX_DATA_BUFFER_CREATE(buf);
            rc = PMIx_Data_pack(NULL, buf, &(daemon->name.rank), 1, PMIX_PROC_RANK);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(buf);
                goto done;
            }
            /* send a plain exit status - the HNP records what it is given,
             * and a raw wait status on the wire would be read as one
             * (remote_spawn's failure report on this same tag sends a PRTE
             * error code, so the receiver cannot know which it was handed) */
            rc = PMIx_Data_pack(NULL, buf, &xstat, 1, PMIX_INT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(buf);
                goto done;
            }
            PRTE_RML_SEND(rc, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_REPORT_REMOTE_LAUNCH);
            if (PRTE_SUCCESS != rc) {
                PRTE_ERROR_LOG(rc);
                PMIX_DATA_BUFFER_RELEASE(buf);
                goto done;
            }
            /* note that this daemon failed */
            daemon->state = PRTE_PROC_STATE_FAILED_TO_START;
        } else {
            jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
            pmix_output(prte_clean_output,
                        "------------------------------------------------------------\n"
                        "A daemon failed to report back after being spawned. This could\n"
                        "be due to several factors, including inability to find the\n"
                        "daemon executable, or the executable was unable to find its\n"
                        "required supporting libraries. In some cases, the daemon was\n"
                        "able to execute, but was unable to complete a TCP connection\n"
                        "back to %s:\n\n"
                        "  Local host:    %s\n"
                        "  Remote host:   %s\n"
                        "  Daemon exit status: %d\n\n"
                        "This may also be caused by a firewall on the remote host. Please\n"
                        "check that any firewall (e.g., iptables) has been disabled and\n"
                        "try again.\n"
                        "------------------------------------------------------------",
                        prte_tool_basename, prte_process_info.nodename,
                        (NULL == daemon->node || NULL == daemon->node->name)
                            ? "<unknown>" : daemon->node->name,
                        (int) xstat);

            /* set the exit status */
            PRTE_UPDATE_EXIT_STATUS(xstat);
            /* note that this daemon failed */
            daemon->state = PRTE_PROC_STATE_FAILED_TO_START;
            /* increment the #daemons terminated so we will exit properly */
            jdata->num_terminated++;
            /* remove it from the routing table to ensure num_routes
             * returns the correct value
             */
            prte_rml_route_lost(daemon->name.rank);
            /* report that the daemon has failed so we can exit */
            PRTE_ACTIVATE_PROC_STATE(&daemon->name, PRTE_PROC_STATE_FAILED_TO_START);
        }
    }

done:
    /* one fewer ssh in flight - admit the next from the launch list */
    --num_in_progress;
    if (num_in_progress < prte_mca_plm_ssh_component.num_concurrent) {
        /* trigger continuation of the launch */
        prte_event_active(&launch_event, EV_WRITE, 1);
    }
    /* cleanup - the caddy was handed to us by process_launch_list and
     * nobody else owns it, so releasing it here is what frees the launch
     * argv and the retained daemon proc. Missing this leaks one copy of the
     * full remote command line for every daemon we start */
    PMIX_RELEASE(caddy);
}

/* The launch agent of a daemon has been reaped */
static void ssh_wait_daemon(prte_child_t *child, void *cbdata)
{
    prte_plm_ssh_caddy_t *caddy = (prte_plm_ssh_caddy_t *) cbdata;

    caddy->daemon->exit_code = child->status;
    daemon_ended(caddy, !prte_child_succeeded(child->status),
                 WIFEXITED(child->status) ? WEXITSTATUS(child->status)
                                          : PRTE_ERROR_DEFAULT_EXIT_CODE);
}

static int setup_launch(int *argcptr, char ***argvptr, prte_plm_ssh_shell_t remote_shell,
                        int *node_name_index1, int *proc_vpid_index, char *prefix_dir,
                        char *pmix_prefix)
{
    int argc;
    char **argv;
    char *param, *value, *value2;
    int orted_argc;
    char **orted_argv;
    char *orted_cmd, *orted_prefix, *final_cmd;
    int orted_index;
    int rc;
    int i;
    char *full_orted_cmd = NULL;
    char **final_argv = NULL;
    char *tmp, *q;
    int cmd_index;

    /* The daemon's key goes down the agent's stdin and the agent takes it
     * to the remote node, so the agent's channel is the key's channel: rsh
     * sends it as plain text, and anything that can read the traffic then
     * holds the key every daemon proves itself with.  Refuse here, once
     * there is a daemon to launch, rather than when the agent is chosen - a
     * DVM confined to this node never hands the agent anything. */
    if (agent_unencrypted) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-ssh.txt", "agent-unencrypted", true,
                       prte_process_info.nodename, ssh_agent_path);
        return PRTE_ERR_SILENT;
    }

    /* Figure out the basenames for the libdir and bindir.  This
       requires some explanation:

       - Use prte_install_dirs.libdir and prte_install_dirs.bindir.

       - After a discussion on the devel-core mailing list, the
       developers decided that we should use the local directory
       basenames as the basis for the prefix on the remote note.
       This does not handle a few notable cases (e.g., if the
       libdir/bindir is not simply a subdir under the prefix, if the
       libdir/bindir basename is not the same on the remote node as
       it is here on the local node, etc.), but we decided that
       --prefix was meant to handle "the common case".  If you need
       something more complex than this, a) edit your shell startup
       files to set PATH/LD_LIBRARY_PATH properly on the remove
       node, or b) use some new/to-be-defined options that
       explicitly allow setting the bindir/libdir on the remote
       node.  We decided to implement these options (e.g.,
       --remote-bindir and --remote-libdir) to prun when it
       actually becomes a problem for someone (vs. a hypothetical
       situation).

       Hence, for now, we simply take the basename of this install's
       libdir and bindir and use it to append this install's prefix
       and use that on the remote node.
    */

    /*
     * Build argv array
     */
    argv = PMIx_Argv_copy(ssh_agent_argv);
    argc = PMIx_Argv_count(argv);
    /* if any ssh args were provided, now is the time to add them */
    if (NULL != prte_mca_plm_ssh_component.ssh_args) {
        char **ssh_argv;
        ssh_argv = PMIx_Argv_split(prte_mca_plm_ssh_component.ssh_args, ' ');
        for (i = 0; NULL != ssh_argv[i]; i++) {
            pmix_argv_append(&argc, &argv, ssh_argv[i]);
        }
        PMIx_Argv_free(ssh_argv);
    }
    *node_name_index1 = argc;
    pmix_argv_append(&argc, &argv, "<template>");

    /* setup the correct shell info */
    if (PRTE_SUCCESS != (rc = setup_shell(remote_shell, &argc, &argv))) {
        PRTE_ERROR_LOG(rc);
        PMIx_Argv_free(argv);
        return rc;
    }

    /* now get the prted cmd - as specified by user - into our tmp array.
     * The function returns the location where the actual prted command is
     * located - usually in the final spot, but someone could
     * have added options. For example, it should be legal for them to use
     * "prted --debug-devel" so they get debug output from the prteds, but
     * not from prterun. Also, they may have a customized version of prted
     * that takes arguments in addition to the std ones we already support
     */
    orted_argc = 0;
    orted_argv = NULL;
    orted_index = prte_plm_base_setup_prted_cmd(&orted_argc, &orted_argv);

    /* look at the returned orted cmd argv to check several cases:
     *
     * - only "orted" was given. This is the default and thus most common
     *   case. In this situation, there is nothing we need to do
     *
     * - something was given that doesn't include "orted" - i.e., someone
     *   has substituted their own daemon. There isn't anything we can
     *   do here, so we want to avoid adding prefixes to the cmd
     *
     * - something was given that precedes "orted". For example, someone
     *   may have specified "valgrind [options] orted". In this case, we
     *   need to separate out that "orted_prefix" section so it can be
     *   treated separately below
     *
     * - something was given that follows "orted". An example was given above.
     *   In this case, we need to construct the effective "orted_cmd" so it
     *   can be treated properly below
     *
     * Obviously, the latter two cases can be combined - just to make it
     * even more interesting! Gotta love ssh/ssh...
     */
    if (0 == orted_index) {
        /* single word cmd - this is the default scenario, but there could
         * be options specified so we need to account for that possibility.
         * However, we don't need/want a prefix as nothing precedes the orted
         * cmd itself
         */
        orted_cmd = PMIx_Argv_join(orted_argv, ' ');
        orted_prefix = NULL;
    } else {
        /* okay, so the "orted" cmd is somewhere in this array, with
         * something preceding it and perhaps things following it.
         */
        orted_prefix = pmix_argv_join_range(orted_argv, 0, orted_index, ' ');
        orted_cmd = pmix_argv_join_range(orted_argv, orted_index, PMIx_Argv_count(orted_argv), ' ');
    }
    PMIx_Argv_free(orted_argv); /* done with this */

    /* Everything below is read by the remote shell, so every value put into
     * it is quoted as one word (sh_quote()) - a directory with a space in
     * it, or a '$' or a quote in a value, is then passed as it is rather
     * than split or expanded. Only what is shell syntax on purpose is left
     * bare: the commands themselves, and the $LD_LIBRARY_PATH a path is put
     * ahead of. */

    /* if they asked us to change directory, do so */
    if (NULL != prte_mca_plm_ssh_component.chdir) {
        q = sh_quote(prte_mca_plm_ssh_component.chdir);
        pmix_asprintf(&tmp, "cd %s", q);
        free(q);
        PMIx_Argv_append_nosize(&final_argv, tmp);
        free(tmp);
    }

    if (NULL != prefix_dir || NULL != pmix_prefix) {
        char *libs, *qlibs;

        value = pmix_basename(prte_install_dirs.libdir);
        value2 = pmix_basename(pmix_pinstall_dirs.libdir);
        /* the library directories the daemon is to look in first */
        if (NULL != prefix_dir) {
            if (NULL != pmix_prefix) {
                pmix_asprintf(&libs, "%s/%s:%s/%s", prefix_dir, value, pmix_prefix, value2);
            } else {
                pmix_asprintf(&libs, "%s/%s:%s", prefix_dir, value, pmix_pinstall_dirs.libdir);
            }
        } else {
            // pmix_prefix must not be NULL
            pmix_asprintf(&libs, "%s/%s", pmix_prefix, value2);
        }
        free(value);
        free(value2);
        qlibs = sh_quote(libs);
        free(libs);

        if (PRTE_PLM_SSH_SHELL_SH == remote_shell ||
            PRTE_PLM_SSH_SHELL_KSH == remote_shell ||
            PRTE_PLM_SSH_SHELL_ZSH == remote_shell ||
            PRTE_PLM_SSH_SHELL_BASH == remote_shell) {
            if (NULL != prefix_dir) {
                q = sh_quote(prefix_dir);
                pmix_asprintf(&tmp, "PRTE_PREFIX=%s", q);
                free(q);
                PMIx_Argv_append_nosize(&final_argv, tmp);
                PMIx_Argv_append_nosize(&final_argv, "export PRTE_PREFIX");
                free(tmp);
            }
            if (NULL != pmix_prefix) {
                q = sh_quote(pmix_prefix);
                pmix_asprintf(&tmp, "PMIX_PREFIX=%s", q);
                free(q);
                PMIx_Argv_append_nosize(&final_argv, tmp);
                PMIx_Argv_append_nosize(&final_argv, "export PMIX_PREFIX");
                free(tmp);
            }
            pmix_asprintf(&tmp, "LD_LIBRARY_PATH=%s:$LD_LIBRARY_PATH", qlibs);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            PMIx_Argv_append_nosize(&final_argv, "export LD_LIBRARY_PATH");
            free(tmp);
            pmix_asprintf(&tmp, "DYLD_LIBRARY_PATH=%s:$DYLD_LIBRARY_PATH", qlibs);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            PMIx_Argv_append_nosize(&final_argv, "export DYLD_LIBRARY_PATH");
            free(tmp);
        } else {
            /* [t]csh is a bit more challenging -- we
             have to check whether LD_LIBRARY_PATH
             is already set before we try to set it.
             Must be very careful about obeying
             [t]csh's order of evaluation and not
             using a variable before it is defined.
             See this thread for more details:
             https://www.open-mpi.org/community/lists/users/2006/01/0517.php. */
            if (NULL != prefix_dir) {
                q = sh_quote(prefix_dir);
                pmix_asprintf(&tmp, "setenv PRTE_PREFIX %s", q);
                free(q);
                PMIx_Argv_append_nosize(&final_argv, tmp);
                free(tmp);
            }
            if (NULL != pmix_prefix) {
                q = sh_quote(pmix_prefix);
                pmix_asprintf(&tmp, "setenv PMIX_PREFIX %s", q);
                free(q);
                PMIx_Argv_append_nosize(&final_argv, tmp);
                free(tmp);
            }
            PMIx_Argv_append_nosize(&final_argv, "if ( $?LD_LIBRARY_PATH == 1 ) set PRTE_have_llp");
            pmix_asprintf(&tmp, "if ( $?LD_LIBRARY_PATH == 0 ) setenv LD_LIBRARY_PATH %s", qlibs);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            free(tmp);
            pmix_asprintf(&tmp, "if ( $?PRTE_have_llp == 1 ) setenv LD_LIBRARY_PATH %s:$LD_LIBRARY_PATH",
                          qlibs);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            free(tmp);
        }
        free(qlibs);
    }

    /* if the user specified a library path to pass, set it up now */
    if (NULL != prte_mca_plm_ssh_component.pass_libpath) {
        q = sh_quote(prte_mca_plm_ssh_component.pass_libpath);
        if (PRTE_PLM_SSH_SHELL_SH == remote_shell ||
            PRTE_PLM_SSH_SHELL_KSH == remote_shell ||
            PRTE_PLM_SSH_SHELL_ZSH == remote_shell ||
            PRTE_PLM_SSH_SHELL_BASH == remote_shell) {
            pmix_asprintf(&tmp, "LD_LIBRARY_PATH=%s:$LD_LIBRARY_PATH", q);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            PMIx_Argv_append_nosize(&final_argv, "export LD_LIBRARY_PATH");
            free(tmp);
            pmix_asprintf(&tmp, "DYLD_LIBRARY_PATH=%s:$DYLD_LIBRARY_PATH", q);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            PMIx_Argv_append_nosize(&final_argv, "export DYLD_LIBRARY_PATH");
            free(tmp);
        } else {
            /* [t]csh: see the prefix case above */
            PMIx_Argv_append_nosize(&final_argv, "if ( $?LD_LIBRARY_PATH == 1 ) set PRTE_have_llp");
            pmix_asprintf(&tmp, "if ( $?LD_LIBRARY_PATH == 0 ) setenv LD_LIBRARY_PATH %s", q);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            free(tmp);
            pmix_asprintf(&tmp, "if ( $?PRTE_have_llp == 1 ) setenv LD_LIBRARY_PATH %s:$LD_LIBRARY_PATH", q);
            PMIx_Argv_append_nosize(&final_argv, tmp);
            free(tmp);
        }
        free(q);
    }

    /* we now need to assemble the actual cmd that will be executed - this depends
     * upon whether or not a prefix directory is being used
     */
    if (NULL != prefix_dir) {
        /* if we have a prefix directory, we need to prepend just the orted_cmd
         * with the prefix directory
         */
        if (NULL != orted_cmd) {
            if (0 == strcmp(orted_cmd, "prted")) {
                /* if the cmd is our standard one, then add the prefix */
                value = pmix_basename(prte_install_dirs.bindir);
                if ('\0' != prefix_dir[0] && '/' == prefix_dir[strlen(prefix_dir)-1]) {
                    pmix_asprintf(&tmp, "%s%s", prefix_dir, value);
                } else {
                    pmix_asprintf(&tmp, "%s/%s", prefix_dir, value);
                }
                free(value);
                pmix_asprintf(&value, "%s/%s", tmp, orted_cmd);
                free(tmp);
                full_orted_cmd = sh_quote(value);
                free(value);
            } else {
                /* someone specified something different, so don't prefix it */
                full_orted_cmd = strdup(orted_cmd);
            }
            free(orted_cmd);
        } else {
            /* use our standard one and add the prefix */
            value = pmix_basename(prte_install_dirs.bindir);
            if ('\0' != prefix_dir[0] && '/' == prefix_dir[strlen(prefix_dir)-1]) {
                pmix_asprintf(&tmp, "%s%s", prefix_dir, value);
            } else {
                pmix_asprintf(&tmp, "%s/%s", prefix_dir, value);
            }
            free(value);
            pmix_asprintf(&value, "%s/prted", tmp);
            free(tmp);
            full_orted_cmd = sh_quote(value);
            free(value);
        }
    } else {
        full_orted_cmd = orted_cmd;
    }
    if (NULL == full_orted_cmd) {
        /* prte_launch_agent named nothing to run - an empty
         * --prtemca prte_launch_agent "" gets here. There is no command to
         * ssh, so say so rather than strdup(NULL) */
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-ssh.txt", "no-launch-agent", true);
        free(orted_prefix);
        PMIx_Argv_free(final_argv);
        PMIx_Argv_free(argv);
        return PRTE_ERR_SILENT;
    }
    if (NULL != orted_prefix) {
        pmix_asprintf(&tmp, "%s %s", orted_prefix, full_orted_cmd);
        free(orted_prefix);
    } else {
        tmp = strdup(full_orted_cmd);
    }
    PMIx_Argv_append_nosize(&final_argv, tmp);
    free(tmp); /* the append copied it */
    free(full_orted_cmd);

    /* now add the final cmd to the argv array */
    final_cmd = PMIx_Argv_join(final_argv, ';');
    PMIx_Argv_free(final_argv);
    cmd_index = argc;
    pmix_argv_append(&argc, &argv, final_cmd);
    free(final_cmd); /* done with this */

    /* Unless we are debugging, tell the daemon to daemonize: an ssh session
     * held open for the daemon's whole life is one process per node on both
     * ends and, without tree spawn, a concurrency slot we cannot get back to
     * launch the next group.  prted forks only when it is told to (see
     * src/tools/prted/AGENTS.md), so this flag is what makes it happen -
     * which is exactly why the RM launchers, whose tracked task the daemon
     * must remain, do not pass it.  Tree spawn wants the release just as much
     * as a flat launch does; it simply had no concurrency reason to ask, and
     * used to get the fork regardless.
     */
    if (!prte_debug_daemons_flag &&
        !prte_debug_daemons_file_flag && !prte_leave_session_attached &&
        /* Daemonize when not using qrsh.  Or, if using qrsh, only
         * daemonize if told to by user with daemonize_qrsh flag. */
        ((!prte_mca_plm_ssh_component.using_qrsh) ||
         (prte_mca_plm_ssh_component.using_qrsh && prte_mca_plm_ssh_component.daemonize_qrsh)) &&
         ((!prte_mca_plm_ssh_component.using_llspawn) ||
          (prte_mca_plm_ssh_component.using_llspawn && prte_mca_plm_ssh_component.daemonize_llspawn))) {
        pmix_argv_append(&argc, &argv, "--daemonize");
    }

    /*
     * Add the basic arguments to the orted command line, including
     * all debug options
     */
    prte_plm_base_prted_append_basic_args(&argc, &argv, "env", proc_vpid_index);

    /* ensure that only the ssh plm is selected on the remote daemon */
    pmix_argv_append(&argc, &argv, "--prtemca");
    pmix_argv_append(&argc, &argv, "plm");
    pmix_argv_append(&argc, &argv, "ssh");

    /* the daemon's key comes down its stdin (see process_launch_list) - the
     * one channel to it that is private to the DVM's user */
    pmix_argv_append(&argc, &argv, "--prtemca");
    pmix_argv_append(&argc, &argv, "prte_dvm_key_stdin");
    pmix_argv_append(&argc, &argv, "1");

    /* if we are tree-spawning, tell our child daemons the
     * uri of their parent (me) */
    if (!prte_mca_plm_ssh_component.no_tree_spawn) {
        pmix_argv_append(&argc, &argv, "--tree-spawn");
        pmix_argv_append(&argc, &argv, "--prtemca");
        pmix_argv_append(&argc, &argv, "prte_parent_uri");
        pmix_argv_append(&argc, &argv, prte_process_info.my_uri);
    }

    /* The daemon's arguments are read by the remote shell too: each is
     * quoted as one word (which also takes the place of the double quotes
     * prte_plm_base_wrap_args() puts around an MCA value for the launchers
     * that have no shell in the way - inside those, '$', '`', backslash and '"'
     * are still the shell's). The vpid slot is filled in later, with digits
     * alone. */
    for (i = cmd_index + 1; NULL != argv[i]; i++) {
        if (i == *proc_vpid_index) {
            continue;
        }
        q = sh_quote(argv[i]);
        if (NULL == q) {
            PMIx_Argv_free(argv);
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        free(argv[i]);
        argv[i] = q;
    }

    value = PMIx_Argv_join(argv, ' ');
    if (sysconf(_SC_ARG_MAX) < (int) strlen(value)) {
        /* the topic prints both with %d */
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-ssh.txt", "cmd-line-too-long", true,
                       (int) strlen(value), (int) sysconf(_SC_ARG_MAX));
        free(value);
        PMIx_Argv_free(argv);
        return PRTE_ERR_SILENT;
    }
    free(value);

    if (PRTE_PLM_SSH_SHELL_SH == remote_shell || PRTE_PLM_SSH_SHELL_KSH == remote_shell) {
        pmix_argv_append(&argc, &argv, ")");
    }

    if (0 < pmix_output_get_verbosity(prte_plm_base_framework.framework_output)) {
        param = PMIx_Argv_join(argv, ' ');
        pmix_output(prte_plm_base_framework.framework_output,
                    "%s plm:ssh: final template argv:\n\t%s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                    (NULL == param) ? "NULL" : param);
        if (NULL != param)
            free(param);
    }

    /* all done */
    *argcptr = argc;
    *argvptr = argv;
    return PRTE_SUCCESS;
}

/* Tell the HNP that the daemon at rank, one of ours to launch, could not be
 * - or, given our own rank, that none of them could */
static void report_remote_failure(pmix_rank_t rank, int rc)
{
    pmix_data_buffer_t *buf;
    pmix_status_t ret;

    PMIX_DATA_BUFFER_CREATE(buf);
    ret = PMIx_Data_pack(NULL, buf, &rank, 1, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    ret = PMIx_Data_pack(NULL, buf, &rc, 1, PMIX_INT32);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(buf);
        return;
    }
    PRTE_RML_SEND(ret, PRTE_PROC_MY_HNP->rank, buf, PRTE_RML_TAG_REPORT_REMOTE_LAUNCH);
    if (PMIX_SUCCESS != ret) {
        PMIX_ERROR_LOG(ret);
        PMIX_DATA_BUFFER_RELEASE(buf);
    }
}

/* What a launch from a remote daemon needs once the shell is known */
typedef struct {
    char *prefix;
    char *pmix_prefix;
} ssh_remote_launch_t;

static void remote_launch_free(void *cbdata)
{
    ssh_remote_launch_t *rl = (ssh_remote_launch_t *) cbdata;

    free(rl->prefix);
    free(rl->pmix_prefix);
    free(rl);
}

static void remote_spawn_go(prte_plm_ssh_shell_t shell, void *cbdata)
{
    ssh_remote_launch_t *rl = (ssh_remote_launch_t *) cbdata;
    int node_name_index1;
    int proc_vpid_index;
    char **argv = NULL;
    char *hostname, *var;
    int argc;
    int rc = PRTE_SUCCESS;
    bool failed_launch = true;
    pmix_proc_t target;
    prte_plm_ssh_caddy_t *caddy;

    /* if we hit any errors, tell the HNP it was us */
    target.rank = PRTE_PROC_MY_NAME->rank;

    /* setup the launch */
    rc = setup_launch(&argc, &argv, shell, &node_name_index1, &proc_vpid_index, rl->prefix,
                      rl->pmix_prefix);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }

    PMIX_LOAD_NSPACE(target.nspace, PRTE_PROC_MY_NAME->nspace);
    for(size_t i = 0; i < prte_rml_base.children.size; i++){
        pmix_rank_t *children = (pmix_rank_t*) prte_rml_base.children.array;
        if(PMIX_RANK_INVALID == children[i]) continue;
        target.rank = children[i];

        /* get the host where this daemon resides */
        if (NULL == (hostname = prte_get_proc_hostname(&target))) {
            pmix_output(0, "%s unable to get hostname for daemon %s",
                        PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), PRTE_VPID_PRINT(children[i]));
            rc = PRTE_ERR_NOT_FOUND;
            goto cleanup;
        }
        if (!host_arg_ok(hostname)) {
            rc = PRTE_ERR_SILENT;
            goto cleanup;
        }

        free(argv[node_name_index1]);
        argv[node_name_index1] = strdup(hostname);

        /* pass the vpid */
        rc = prte_util_convert_vpid_to_string(&var, target.rank);
        if (PRTE_SUCCESS != rc) {
            pmix_output(0, "prte_plm_ssh: unable to get daemon vpid as string");
            exit(-1);
        }
        free(argv[proc_vpid_index]);
        argv[proc_vpid_index] = strdup(var);
        free(var);

        /* we are in an event, so no need to protect the list */
        caddy = PMIX_NEW(prte_plm_ssh_caddy_t);
        caddy->argc = argc;
        caddy->argv = PMIx_Argv_copy(argv);
        /* fake a proc structure for the new daemon - will be released
         * upon startup
         */
        caddy->daemon = PMIX_NEW(prte_proc_t);
        PMIX_LOAD_PROCID(&caddy->daemon->name, PRTE_PROC_MY_NAME->nspace, target.rank);
        pmix_list_append(&launch_list, &caddy->super);
    }
    /* we NEVER use tree-spawn for secondary launches - e.g.,
     * due to a dynamic launch requesting add_hosts - so be
     * sure to turn it off here */
    prte_mca_plm_ssh_component.no_tree_spawn = true;

    /* trigger the event to start processing the launch list */
    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                         "%s plm:ssh: activating launch event",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
    prte_event_active(&launch_event, EV_WRITE, 1);

    /* declare the launch a success */
    failed_launch = false;

cleanup:
    if (NULL != argv) {
        PMIx_Argv_free(argv);
    }
    remote_launch_free(rl);

    /* check for failed launch */
    if (failed_launch) {
        /* report cannot launch this daemon to HNP */
        report_remote_failure(target.rank, rc);
    }
}

/*
 * launch a set of daemons from a remote daemon
 */
static int remote_spawn(void)
{
    char *prefix, *pmix_prefix, *host;
    ssh_remote_launch_t *rl;
    pmix_proc_t target;
    pmix_rank_t *children;
    size_t i;
    int rc;

    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                         "%s plm:ssh: remote spawn called", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    /* check to see if enable-prun-prefix-by-default was given - if
     * this is being done by a singleton, then prun will not be there
     * to put the prefix in the app. So make sure we check to find it */
    if ((bool) PRTE_WANT_PRTE_PREFIX_BY_DEFAULT) {
        prefix = prte_install_dirs.prefix;
    } else {
        // the prefix will have been put in our environment
        prefix = getenv("PRTE_PREFIX");
    }
    // the PMIx prefix will have been put in our environment
    pmix_prefix = getenv("PMIX_PREFIX");

    /* if I have no children, just return */
    if (0 == prte_rml_base.n_children) {
        PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                             "%s plm:ssh: remote spawn - have no children!",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        return PRTE_SUCCESS;
    }

    /* the rest is done once the shell is known - see with_remote_shell() */
    rl = (ssh_remote_launch_t *) calloc(1, sizeof(*rl));
    if (NULL == rl) {
        rc = PRTE_ERR_OUT_OF_RESOURCE;
        PRTE_ERROR_LOG(rc);
        report_remote_failure(PRTE_PROC_MY_NAME->rank, rc);
        return rc;
    }
    rl->prefix = (NULL == prefix) ? NULL : strdup(prefix);
    rl->pmix_prefix = (NULL == pmix_prefix) ? NULL : strdup(pmix_prefix);
    /* asked of a node we launch a daemon on, as the launch reaches it */
    host = NULL;
    PMIX_LOAD_NSPACE(target.nspace, PRTE_PROC_MY_NAME->nspace);
    children = (pmix_rank_t *) prte_rml_base.children.array;
    for (i = 0; NULL == host && i < prte_rml_base.children.size; i++) {
        if (PMIX_RANK_INVALID != children[i]) {
            target.rank = children[i];
            host = prte_get_proc_hostname(&target);
        }
    }
    rc = with_remote_shell((NULL == host) ? prte_process_info.nodename : host, NULL,
                           remote_spawn_go, remote_launch_free, rl);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        remote_launch_free(rl);
        report_remote_failure(PRTE_PROC_MY_NAME->rank, rc);
    }
    return rc;
}

/*
 * Launch a daemon (bootproxy) on each node. The daemon will be responsible
 * for launching the application.
 */

static int ssh_launch(prte_job_t *jdata)
{
    if (PRTE_FLAG_TEST(jdata, PRTE_JOB_FLAG_RESTART)) {
        /* this is a restart situation - skip to the mapping stage */
        PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_MAP);
    } else {
        /* new job - set it up */
        PRTE_ACTIVATE_JOB_STATE(jdata, PRTE_JOB_STATE_INIT);
    }
    return PRTE_SUCCESS;
}

static void process_launch_list(int fd, short args, void *cbdata)
{
    pmix_list_item_t *item;
    prte_plm_ssh_caddy_t *caddy;
    prte_child_opts_t opts;
    prte_child_t *child;
    char keyhex[PRTE_DVM_KEY_HEXLEN + 2];
    char *var;
    int rc;
    PRTE_HIDE_UNUSED_PARAMS(fd, args, cbdata);

    while (num_in_progress < prte_mca_plm_ssh_component.num_concurrent) {
        item = pmix_list_remove_first(&launch_list);
        if (NULL == item) {
            /* we are done */
            break;
        }
        caddy = (prte_plm_ssh_caddy_t *) item;
        if (prte_plm_base_daemon_given_up(caddy->daemon)) {
            /* its grow was rolled back while it waited its turn */
            PMIX_RELEASE(caddy);
            continue;
        }
        PRTE_FLAG_SET(caddy->daemon, PRTE_PROC_FLAG_ALIVE);

        if (0 < pmix_output_get_verbosity(prte_plm_base_framework.framework_output)) {
            var = PMIx_Argv_join(caddy->argv, ' ');
            pmix_output(prte_plm_base_framework.framework_output,
                        "%s plm:ssh: executing: (%s) [%s]", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                        ssh_agent_path, (NULL == var) ? "NULL" : var);
            free(var);
        }

        /* The daemon's key travels down the stdin of the agent we start,
         * which the agent delivers to the daemon's stdin over its encrypted
         * channel - the one channel to it that is private to the DVM's
         * user. Ending the input then gives the daemon the end of its
         * stdin, and the agent nothing of ours to read. */
        prte_dvm_key_to_hex(prte_dvm_key, keyhex);
        keyhex[PRTE_DVM_KEY_HEXLEN] = '\n';

        memset(&opts, 0, sizeof(opts));
        opts.argv = caddy->argv;
        opts.path = ssh_agent_path;
        opts.env = prte_launch_environ;
        opts.input = keyhex;
        opts.input_len = PRTE_DVM_KEY_HEXLEN + 1;
        /* the agent's output and complaints are ours to show, as are a
         * daemon's while its session is left attached */
        opts.output = PRTE_CHILD_OUTPUT_INHERIT;
        opts.stderr_to = PRTE_CHILD_STDERR_INHERIT;
        /*
         * When the user presses CTRL-C, SIGINT is sent to the whole process
         * group which terminates the ssh/ssh command. This can cause the
         * remote daemon to crash with a SIGPIPE when it tried to print out
         * status information. This has two concequences:
         * 1) The remote node is not cleaned up as it should. The local
         *    processes will notice that the orted failed and cleanup their
         *    part of the session directory, but the job level part will
         *    remain littered.
         * 2) Any debugging information we expected to see from the orted
         *    during shutdown is lost.
         *
         * The solution here is to put the child processes in a separate
         * process group from the HNP. So when the user presses CTRL-C
         * then only the HNP receives the signal, and not the ssh/ssh
         * child processes.
         */
        opts.own_pgrp = true;
        opts.exit_fn = ssh_wait_daemon;
        opts.cbdata = caddy;
        rc = prte_child_start(&opts, &child);
        prte_secure_zero(keyhex, sizeof(keyhex));
        num_in_progress++;
        if (PRTE_SUCCESS != rc) {
            /* reported as an agent that ran and failed would be - which is
             * what this was, before the agent was found before the fork */
            pmix_output(0, "plm:ssh: unable to start %s: %s", ssh_agent_path,
                        (PRTE_ERR_NOT_FOUND == rc) ? "not found" : strerror(errno));
            daemon_ended(caddy, true, PRTE_ERROR_DEFAULT_EXIT_CODE);
            continue;
        }

        /* indicate this daemon has been launched */
        caddy->daemon->state = PRTE_PROC_STATE_RUNNING;
        /* record the pid of the agent */
        caddy->daemon->pid = child->pid;
        PMIX_RELEASE(child);

        PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                             "%s plm:ssh: recording launch of daemon %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                             PRTE_NAME_PRINT(&(caddy->daemon->name))));
    }
}

/* What launch_daemons() hands on to launch_daemons_go() */
typedef struct {
    prte_state_caddy_t *state;
    char *prefix_dir;
    char *pmix_prefix;
} ssh_launch_t;

static void launch_daemons_go(prte_plm_ssh_shell_t shell, void *cbdata);
static void launch_abandon(void *cbdata);

/* A launch that failed before a single daemon was started - the forks
 * happen later, in process_launch_list(), and a daemon that fails there is
 * reported by ssh_wait_daemon(). So this is a job that never launched, not
 * one whose daemons failed to start: errmgr/dvm answers FAILED_TO_START
 * with the "failed-daemon-launch" checklist, which here would follow - and
 * bury - the reason already given, such as a --host outside the allocation
 * that setup_virtual_machine() refused. */
static void never_launched(prte_state_caddy_t *state)
{
    PRTE_ACTIVATE_JOB_STATE(state->jdata, PRTE_JOB_STATE_NEVER_LAUNCHED);
    PMIX_RELEASE(state);
}

/* Whether a launch starts a daemon on node: one with a daemon assigned and
 * not yet launched - and, when we tree spawn, one of our own children.
 * report says why a node is passed over, as the launch does */
static bool launch_target(prte_node_t *node, bool report)
{
    pmix_rank_t *children;
    bool mine;
    size_t i;

    /* checked first: the tree-spawn filter reads node->daemon */
    if (NULL == node->daemon) {
        if (report) {
            PRTE_ERROR_LOG(PRTE_ERR_FATAL);
            PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                                 "%s plm:ssh:launch daemon failed to be defined on node %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
        }
        return false;
    }
    if (!prte_mca_plm_ssh_component.no_tree_spawn) {
        children = (pmix_rank_t *) prte_rml_base.children.array;
        mine = false;
        for (i = 0; !mine && i < prte_rml_base.children.size; i++) {
            mine = (children[i] == node->daemon->name.rank);
        }
        if (!mine) {
            if (report) {
                PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                                     "%s plm:ssh:launch daemon %s not a child of mine",
                                     PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                                     PRTE_VPID_PRINT(node->daemon->name.rank)));
            }
            return false;
        }
    }
    if (PRTE_FLAG_TEST(node, PRTE_NODE_FLAG_DAEMON_LAUNCHED)) {
        if (report) {
            PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                                 "%s plm:ssh:launch daemon already exists on node %s",
                                 PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));
        }
        return false;
    }
    return true;
}

static void launch_daemons(int fd, short args, void *cbdata)
{
    prte_job_map_t *map = NULL;
    char *prefix_dir = NULL, *pmix_prefix = NULL;
    int rc;
    prte_node_t *node, *nd;
    int32_t nnode;
    prte_job_t *daemons;
    prte_state_caddy_t *state = (prte_state_caddy_t *) cbdata;
    ssh_launch_t *launch;
    int port, *portptr;
    PRTE_HIDE_UNUSED_PARAMS(fd, args);

    PMIX_ACQUIRE_OBJECT(state);

    /* setup the virtual machine */
    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    if (NULL == daemons) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        rc = PRTE_ERR_NOT_FOUND;
        goto cleanup;
    }
    if (PRTE_SUCCESS != (rc = prte_plm_base_setup_virtual_machine(state->jdata))) {
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }

    /* if we don't want to launch, then don't attempt to
     * launch the daemons - the user really wants to just
     * look at the proposed process map
     */
    if (PRTE_ATTR_IS_TRUE(&daemons->attributes, PRTE_JOB_DO_NOT_LAUNCH)) {
        /* set the state to indicate the daemons reported - this
         * will trigger the daemons_reported event and cause the
         * job to move to the following step
         */
        state->jdata->state = PRTE_JOB_STATE_DAEMONS_LAUNCHED;
        PRTE_ACTIVATE_JOB_STATE(state->jdata, PRTE_JOB_STATE_DAEMONS_REPORTED);
        PMIX_RELEASE(state);
        return;
    }

    /* Get the map for this job */
    if (NULL == (map = daemons->map)) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        rc = PRTE_ERR_NOT_FOUND;
        goto cleanup;
    }

    if (0 == map->num_new_daemons) {
        /* set the state to indicate the daemons reported - this
         * will trigger the daemons_reported event and cause the
         * job to move to the following step
         */
        state->jdata->state = PRTE_JOB_STATE_DAEMONS_LAUNCHED;
        PRTE_ACTIVATE_JOB_STATE(state->jdata, PRTE_JOB_STATE_DAEMONS_REPORTED);
        PMIX_RELEASE(state);
        return;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output, "%s plm:ssh: launching vm",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));

    /* The sessions are held open by exactly the options that make
     * setup_launch() withhold --daemonize from the daemon - --debug-daemons,
     * --debug-daemons-file and --leave-session-attached - so those are what
     * this tests.  Testing only the last let --debug-daemons walk into the
     * deadlock described below; and plm verbosity, which this also used to
     * test, holds nothing open: a daemonized prted puts its stdio on
     * /dev/null and its ssh session closes, so a verbose launch was refused
     * for no reason. */
    if ((prte_debug_daemons_flag || prte_debug_daemons_file_flag ||
         prte_leave_session_attached) &&
        prte_mca_plm_ssh_component.num_concurrent < map->num_new_daemons) {
        /**
         * If we are in '--debug-daemons' we keep the ssh connection
         * alive for the span of the run. If we use this option
         * AND we launch on more than "num_concurrent" machines
         * then we will deadlock. No connections are terminated
         * until the job is complete, no job is started
         * since all the orteds are waiting for all the others
         * to come online, and the others ore not launched because
         * we are waiting on those that have started to terminate
         * their ssh tunnels. :(
         * As we cannot run in this situation, pretty print the error
         * and return an error code.
         */
        /* the help says everything: no error log after it */
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-ssh.txt", "deadlock-params", true,
                       prte_mca_plm_ssh_component.num_concurrent, map->num_new_daemons);
        rc = PRTE_ERR_SILENT;
        goto cleanup;
    }

    /*
     * Any prefix is being installed in the DAEMON job object, so
     * we only need to look there to find it. This covers any
     * prefix by default, PRTE_PREFIX given in the environment,
     * and '--prefix' from the cmd line
     */
    if (!prte_get_attribute(&daemons->attributes, PRTE_JOB_PREFIX, (void **) &prefix_dir, PMIX_STRING)) {
        prefix_dir = NULL;
    }
    // and the PMIx prefix, if given
    if (!prte_get_attribute(&daemons->attributes, PRTE_JOB_PMIX_PREFIX, (void **) &pmix_prefix, PMIX_STRING)) {
        pmix_prefix = NULL;
    }

    /* every host goes on the launch agent's command line, so check them all
     * before launching any. No account goes with it: the DVM reaches every
     * node as its own user, and the parsers refuse a host that names one */
    for (nnode = 0; nnode < map->nodes->size; nnode++) {
        if (NULL == (nd = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, nnode))) {
            continue;
        }
        if (!host_arg_ok(nd->name) ||
            (NULL != nd->rawname && !host_arg_ok(nd->rawname))) {
            rc = PRTE_ERR_SILENT;
            goto cleanup;
        }
    }

    /* there is a daemon to launch, and under Grid Engine qrsh takes it its
     * key: once per DVM, see whether Grid Engine says qrsh does so in the
     * clear. The launch does not wait for the answer */
    if (prte_mca_plm_ssh_component.using_qrsh && !ge_checked) {
        ge_check_start();
    }

    /* the node to ask for the shell, if it is to be asked: one this launch
     * starts a daemon on. The map holds every node the DVM has had, so the
     * first of them is a node launched long ago when the DVM grows */
    node = NULL;
    for (nnode = 0; nnode < map->nodes->size; nnode++) {
        nd = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, nnode);
        if (NULL != nd && launch_target(nd, false)) {
            node = nd;
            break;
        }
    }
    /* none - so nothing will be launched - and any node but ours will do */
    for (nnode = 0; NULL == node && nnode < map->nodes->size; nnode++) {
        if (NULL != (nd = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, nnode)) &&
            !prte_check_host_is_local(nd->name)) {
            node = nd;
        }
    }
    for (nnode = 0; NULL == node && nnode < map->nodes->size; nnode++) {
        node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, nnode);
    }
    if (NULL == node) {
        /* this should be impossible, but adding the check will
         * silence code checkers that don't know better */
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        rc = PRTE_ERR_NOT_FOUND;
        goto cleanup;
    }

    /* the rest is done once the shell is known - see with_remote_shell().
     * Ask the node as its daemon will be launched: by the name and the
     * port the launch gives the agent */
    launch = (ssh_launch_t *) calloc(1, sizeof(*launch));
    if (NULL == launch) {
        rc = PRTE_ERR_OUT_OF_RESOURCE;
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }
    launch->state = state;
    launch->prefix_dir = prefix_dir;
    launch->pmix_prefix = pmix_prefix;
    portptr = &port;
    if (!prte_get_attribute(&node->attributes, PRTE_NODE_PORT, (void **) &portptr, PMIX_INT)) {
        portptr = NULL;
    }
    rc = with_remote_shell((NULL == node->rawname) ? node->name : node->rawname, portptr,
                           launch_daemons_go, launch_abandon, launch);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        free(launch);
        goto cleanup;
    }
    return;

cleanup:
    free(prefix_dir);
    free(pmix_prefix);
    never_launched(state);
}

/* The daemons a job needs, launched once the shell is known */
static void launch_daemons_go(prte_plm_ssh_shell_t shell, void *cbdata)
{
    ssh_launch_t *launch = (ssh_launch_t *) cbdata;
    prte_state_caddy_t *state = launch->state;
    char *prefix_dir = launch->prefix_dir, *pmix_prefix = launch->pmix_prefix;
    prte_job_map_t *map;
    prte_job_t *daemons;
    prte_node_t *node;
    int32_t nnode;
    int node_name_index1;
    int proc_vpid_index;
    char **argv = NULL;
    char *var, *nname;
    int argc, rc, port, *portptr;
    prte_plm_ssh_caddy_t *caddy;

    free(launch);

    if (prte_abnormal_term_ordered || prte_prteds_term_ordered) {
        /* the DVM is coming down while the node was asked: there is no
         * launch to go on with */
        free(prefix_dir);
        free(pmix_prefix);
        PMIX_RELEASE(state);
        return;
    }

    /* the map as it is now - other launches may have come and gone while
     * the node was asked */
    daemons = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace);
    if (NULL == daemons || NULL == (map = daemons->map)) {
        PRTE_ERROR_LOG(PRTE_ERR_NOT_FOUND);
        rc = PRTE_ERR_NOT_FOUND;
        goto cleanup;
    }

    /* setup the launch */
    rc = setup_launch(&argc, &argv, shell,
                      &node_name_index1, &proc_vpid_index,
                      prefix_dir, pmix_prefix);
    if (PRTE_SUCCESS != rc) {
        PRTE_ERROR_LOG(rc);
        goto cleanup;
    }

    /*
     * Iterate through each of the nodes
     */
    for (nnode = 0; nnode < map->nodes->size; nnode++) {
        if (NULL == (node = (prte_node_t *) pmix_pointer_array_get_item(map->nodes, nnode))) {
            continue;
        }

        if (!launch_target(node, true)) {
            continue;
        }

        /* setup node name */
        free(argv[node_name_index1]);
        if (NULL == node->rawname) {
            nname = node->name;
        } else {
            nname = node->rawname;
        }
        argv[node_name_index1] = strdup(nname);

        /* pass the vpid */
        rc = prte_util_convert_vpid_to_string(&var, node->daemon->name.rank);
        if (PRTE_SUCCESS != rc) {
            pmix_output(0, "prte_plm_ssh: unable to get daemon vpid as string");
            exit(-1);
        }
        free(argv[proc_vpid_index]);
        argv[proc_vpid_index] = strdup(var);
        free(var);

        PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                             "%s plm:ssh: adding node %s to launch list",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), node->name));

        /* we are in an event, so no need to protect the list */
        caddy = PMIX_NEW(prte_plm_ssh_caddy_t);
        caddy->argc = argc;
        caddy->argv = PMIx_Argv_copy(argv);
        /* insert the alternate port if any */
        portptr = &port;
        if (prte_get_attribute(&node->attributes, PRTE_NODE_PORT, (void **) &portptr, PMIX_INT)) {
            char portname[16];
            /* for the sake of simplicity, insert "-p" <port> in the duplicated argv */
            pmix_argv_insert_element(&caddy->argv, node_name_index1 + 1, "-p");
            snprintf(portname, 15, "%d", port);
            pmix_argv_insert_element(&caddy->argv, node_name_index1 + 2, portname);
        }
        caddy->daemon = node->daemon;
        PMIX_RETAIN(caddy->daemon);
        pmix_list_append(&launch_list, &caddy->super);
    }
    /* we NEVER use tree-spawn for secondary launches - e.g.,
     * due to a dynamic launch requesting add_hosts - so be
     * sure to turn it off here */
    prte_mca_plm_ssh_component.no_tree_spawn = true;

    /* set the job state to indicate the daemons are launched */
    state->jdata->state = PRTE_JOB_STATE_DAEMONS_LAUNCHED;

    /* trigger the event to start processing the launch list */
    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                         "%s plm:ssh: activating launch event",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
    PMIX_POST_OBJECT(state);
    prte_event_active(&launch_event, EV_WRITE, 1);

    /* now that we've launched the daemons, let the daemon callback
     * function determine they are all alive and trigger the next stage
     */
    PMIX_RELEASE(state);
    PMIx_Argv_free(argv);
    free(prefix_dir);
    free(pmix_prefix);
    return;

cleanup:
    PMIx_Argv_free(argv);
    free(prefix_dir);
    free(pmix_prefix);
    never_launched(state);
}

/* The launch never got to the node, because we are finalizing */
static void launch_abandon(void *cbdata)
{
    ssh_launch_t *launch = (ssh_launch_t *) cbdata;

    free(launch->prefix_dir);
    free(launch->pmix_prefix);
    PMIX_RELEASE(launch->state);
    free(launch);
}

/**
 * Terminate the orteds for a given job
 */
static int ssh_terminate_prteds(void)
{
    int rc;

    if (PRTE_SUCCESS != (rc = prte_plm_base_prted_exit(PRTE_DAEMON_EXIT_CMD))) {
        PRTE_ERROR_LOG(rc);
    }

    return rc;
}

static int ssh_finalize(void)
{
    int rc, i;
    prte_job_t *jdata;
    prte_proc_t *proc;
    pid_t ret;
    ssh_probe_t *probe;

    /* remove launch event */
    prte_event_del(&launch_event);
    PMIX_LIST_DESTRUCT(&launch_list);

    /* a node still being asked for its shell: the launch waiting on it
     * will not go on now */
    while (NULL != (probe = (ssh_probe_t *) pmix_list_remove_first(&probe_list))) {
        prte_child_terminate(probe->child);
        probe->abandon(probe->cbdata);
        PMIX_RELEASE(probe);
    }
    PMIX_DESTRUCT(&probe_list);

    /* Grid Engine still being asked about qrsh's transport */
    if (NULL != ge_child) {
        prte_child_terminate(ge_child);
        PMIX_RELEASE(ge_child);
        ge_child = NULL;
    }
    free(ge_global);
    ge_global = NULL;

    /* cleanup any pending recvs */
    if (PRTE_SUCCESS != (rc = prte_plm_base_comm_stop())) {
        PRTE_ERROR_LOG(rc);
    }

    if ((PRTE_PROC_IS_DAEMON || PRTE_PROC_IS_MASTER) && prte_abnormal_term_ordered) {
        /* ensure that any lingering ssh's are gone */
        if (NULL == (jdata = prte_get_job_data_object(PRTE_PROC_MY_NAME->nspace))) {
            return rc;
        }
        for (i = 0; i < jdata->procs->size; i++) {
            if (NULL == (proc = pmix_pointer_array_get_item(jdata->procs, i))) {
                continue;
            }
            if (0 < proc->pid) {
                /* this is a daemon we started - see if the ssh process still exists */
                ret = waitpid(proc->pid, &proc->exit_code, WNOHANG);
                if (-1 == ret && ECHILD == errno) {
                    /* The pid no longer exists, so we'll call this "good
                       enough for government work" */
                    continue;
                }
                if (ret == proc->pid) {
                    /* already died */
                    continue;
                }
                /* ssh session must still be alive, so kill it */
                kill(proc->pid, SIGKILL);
            }
        }
    }
    free(prte_mca_plm_ssh_component.agent_path);
    free(ssh_agent_path);
    PMIx_Argv_free(prte_mca_plm_ssh_component.agent_argv);
    PMIx_Argv_free(ssh_agent_argv);

    return rc;
}

static prte_plm_ssh_shell_t find_shell(char *shell)
{
    int i = 0;
    char *sh_name = NULL;

    if ((NULL == shell) || (strlen(shell) == 1)) {
        /* Malformed shell */
        return PRTE_PLM_SSH_SHELL_UNKNOWN;
    }

    sh_name = rindex(shell, '/');
    if (NULL == sh_name) {
        /* Malformed shell */
        return PRTE_PLM_SSH_SHELL_UNKNOWN;
    }

    /* skip the '/' */
    ++sh_name;
    for (i = 0; i < (int) (sizeof(prte_plm_ssh_shell_name) / sizeof(prte_plm_ssh_shell_name[0]));
         ++i) {
        if (NULL != strstr(sh_name, prte_plm_ssh_shell_name[i])) {
            return (prte_plm_ssh_shell_t) i;
        }
    }

    /* We didn't find it */
    return PRTE_PLM_SSH_SHELL_UNKNOWN;
}

static int launch_agent_setup(const char *agent, char *path)
{
    char *bname;
    int i;

    /* if no agent was provided, then report not found */
    if (NULL == prte_mca_plm_ssh_component.agent && NULL == agent) {
        return PRTE_ERR_NOT_FOUND;
    }

    /* search for the argv */
    PMIX_OUTPUT_VERBOSE((5, prte_plm_base_framework.framework_output,
                         "%s plm:ssh_setup on agent %s path %s", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         (NULL == agent) ? prte_mca_plm_ssh_component.agent : agent,
                         (NULL == path) ? "NULL" : path));
    ssh_agent_argv = prte_plm_ssh_search(agent, path);

    if (0 == PMIx_Argv_count(ssh_agent_argv)) {
        /* nothing was found */
        return PRTE_ERR_NOT_FOUND;
    }

    /* see if we can find the agent in the path */
    ssh_agent_path = pmix_path_findv(ssh_agent_argv[0], X_OK, environ, path);

    if (NULL == ssh_agent_path) {
        /* not an error - just report not found */
        PMIx_Argv_free(ssh_agent_argv);
        return PRTE_ERR_NOT_FOUND;
    }

    bname = pmix_basename(ssh_agent_argv[0]);
    agent_unencrypted = (NULL != bname && (0 == strcmp(bname, "rsh") || 0 == strcmp(bname, "remsh")));
    if (NULL != bname && 0 == strcmp(bname, "ssh")) {
        /* "--xterm" is a directive of a job, not of the DVM, so it cannot
         * be what decides X11 forwarding for daemons that may be launched
         * long before any job asks for it.  A DVM that is to host xterms
         * on remote nodes is started with "ssh -X" as its agent (the
         * plm_ssh_agent param), which the check below leaves alone. */
        if (0 >= pmix_output_get_verbosity(prte_plm_base_framework.framework_output)) {
            /* if debug was not specified, and the user didn't explicitly
             * specify X11 forwarding/non-forwarding, add "-x" if it
             * isn't already there (check either case)
             */
            for (i = 1; NULL != ssh_agent_argv[i]; ++i) {
                if (0 == strcasecmp("-x", ssh_agent_argv[i])) {
                    break;
                }
            }
            if (NULL == ssh_agent_argv[i]) {
                PMIx_Argv_append_nosize(&ssh_agent_argv, "-x");
            }
        }
    }
    if (NULL != bname) {
        free(bname);
    }

    /* the caller can append any additional argv's they desire */
    return PRTE_SUCCESS;
}

/*
 * Quote str as one word for the remote shell, which reads the whole command
 * the agent hands it: in single quotes, with each single quote in it ended,
 * escaped and begun again. Nothing between single quotes is expanded or
 * split by sh, ksh, bash, zsh, csh or tcsh. The caller frees the result.
 */
static char *sh_quote(const char *str)
{
    size_t len = 3, i;
    char *out, *p;

    for (i = 0; '\0' != str[i]; i++) {
        len += ('\'' == str[i]) ? 4 : 1;
    }
    out = (char *) malloc(len);
    if (NULL == out) {
        return NULL;
    }
    p = out;
    *p++ = '\'';
    for (i = 0; '\0' != str[i]; i++) {
        if ('\'' == str[i]) {
            memcpy(p, "'\\''", 4);
            p += 4;
        } else {
            *p++ = str[i];
        }
    }
    *p++ = '\'';
    *p = '\0';
    return out;
}

/*
 * A host is handed to the launch agent as a command-line argument, so
 * one that begins with '-' would be read as an option rather than a
 * host. No valid host name begins with one; say so and refuse it.
 */
static bool host_arg_ok(const char *host)
{
    if (NULL != host && '-' == host[0]) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-ssh.txt", "bad-host-arg", true, host);
        return false;
    }
    return true;
}

/* The shell of the user running us, which is the one a remote node is
 * assumed to give us unless it is asked */
static prte_plm_ssh_shell_t local_shell(void)
{
    prte_plm_ssh_shell_t shell = PRTE_PLM_SSH_SHELL_UNKNOWN;
    char *param = NULL;

#if PRTE_ENABLE_GETPWUID
    {
        struct passwd *p;

        p = getpwuid(getuid());
        if (NULL != p) {
            param = p->pw_shell;
            shell = find_shell(p->pw_shell);
        }
    }
#endif

    /* If we didn't find it in getpwuid(), try looking at the $SHELL
       environment variable (see https://svn.open-mpi.org/trac/ompi/ticket/1060)
    */
    if (PRTE_PLM_SSH_SHELL_UNKNOWN == shell && NULL != (param = getenv("SHELL"))) {
        shell = find_shell(param);
    }

    if (PRTE_PLM_SSH_SHELL_UNKNOWN == shell) {
        pmix_output(0, "WARNING: local probe returned unhandled shell:%s assuming bash\n",
                    (NULL != param) ? param : "unknown");
        shell = PRTE_PLM_SSH_SHELL_BASH;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                         "%s plm:ssh: local shell: %d (%s)", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         shell, prte_plm_ssh_shell_name[shell]));
    return shell;
}

static void probe_done(prte_child_t *child, void *cbdata)
{
    ssh_probe_t *p = (ssh_probe_t *) cbdata;
    prte_plm_ssh_shell_t shell;

    /* whatever the agent printed - an agent that failed printed nothing
     * here, and its own complaint went to our stderr */
    shell = find_shell(child->output);

    PMIX_OUTPUT_VERBOSE(
        (1, prte_plm_base_framework.framework_output, "%s plm:ssh: node %s has SHELL: %s",
         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), p->nodename,
         (PRTE_PLM_SSH_SHELL_UNKNOWN == shell) ? "UNHANDLED"
                                               : (char *) prte_plm_ssh_shell_name[shell]));

    if (PRTE_PLM_SSH_SHELL_UNKNOWN == shell) {
        pmix_output(0, "WARNING: ssh probe returned unhandled shell; assuming bash\n");
        shell = PRTE_PLM_SSH_SHELL_BASH;
    }

    pmix_list_remove_item(&probe_list, &p->super);
    p->done(shell, p->cbdata);
    PMIX_RELEASE(p);
}

/**
 * Find the shell a node gives us, and go on with the launch that wants it:
 * done is called with it - from this call when we are told to assume it is
 * ours, and otherwise once the node has been asked. If the node is asked,
 * abandon is called instead should we finalize first.
 *
 * The node is asked with the agent the daemons are launched with, as they
 * are: the program found at init, its arguments and the plm_ssh_args, the
 * launch environment, a port the node names, and a stdin of /dev/null - the
 * one we have belongs to a job's stdin.
 */
static int with_remote_shell(const char *nodename, const int *port, shell_known_fn_t done,
                             shell_abandon_fn_t abandon, void *cbdata)
{
    prte_child_opts_t opts;
    ssh_probe_t *p;
    char **argv;
    char portname[16];
    int argc, rc, i;

    if (prte_mca_plm_ssh_component.assume_same_shell) {
        PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                             "%s plm:ssh: assuming same remote shell as local shell",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME)));
        done(local_shell(), cbdata);
        return PRTE_SUCCESS;
    }

    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                         "%s plm:ssh: going to check SHELL variable on node %s",
                         PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), nodename));

    argv = PMIx_Argv_copy(ssh_agent_argv);
    argc = PMIx_Argv_count(argv);
    if (NULL != prte_mca_plm_ssh_component.ssh_args) {
        char **ssh_argv = PMIx_Argv_split(prte_mca_plm_ssh_component.ssh_args, ' ');
        for (i = 0; NULL != ssh_argv && NULL != ssh_argv[i]; i++) {
            pmix_argv_append(&argc, &argv, ssh_argv[i]);
        }
        PMIx_Argv_free(ssh_argv);
    }
    pmix_argv_append(&argc, &argv, nodename);
    if (NULL != port) {
        /* where launch_daemons() puts it */
        pmix_argv_append(&argc, &argv, "-p");
        snprintf(portname, sizeof(portname), "%d", *port);
        pmix_argv_append(&argc, &argv, portname);
    }
    pmix_argv_append(&argc, &argv, "echo $SHELL");

    p = PMIX_NEW(ssh_probe_t);
    p->nodename = strdup(nodename);
    p->done = done;
    p->abandon = abandon;
    p->cbdata = cbdata;

    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.path = ssh_agent_path;
    opts.env = prte_launch_environ;
    opts.output = PRTE_CHILD_OUTPUT_COLLECT;
    opts.stderr_to = PRTE_CHILD_STDERR_INHERIT;
    opts.max_output = 4096;
    /* out of the way of a Ctrl-C, as the launch is (process_launch_list) */
    opts.own_pgrp = true;
    opts.exit_fn = probe_done;
    opts.cbdata = p;
    rc = prte_child_start(&opts, &p->child);
    PMIx_Argv_free(argv);
    if (PRTE_SUCCESS != rc) {
        PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                             "%s plm:ssh: unable to start the shell probe: %s",
                             PRTE_NAME_PRINT(PRTE_PROC_MY_NAME), strerror(errno)));
        PMIX_RELEASE(p);
        return rc;
    }
    pmix_list_append(&probe_list, &p->super);
    return PRTE_SUCCESS;
}

/*
 * The value of the entry key in a Grid Engine configuration text - what
 * "qconf -sconf" prints, or the cell's bootstrap file: a name and a value
 * to a line, "#" beginning a header or a comment - as a copy, with the
 * white space around it and a closing backslash (a continued line)
 * removed. NULL when no line names key.
 */
static char *ge_conf_value(const char *text, const char *key)
{
    const char *line, *end, *p, *q;
    size_t klen = strlen(key);
    char *value;

    for (line = text; NULL != line && '\0' != *line;
         line = ('\0' == *end) ? NULL : end + 1) {
        end = strchr(line, '\n');
        if (NULL == end) {
            end = line + strlen(line);
        }
        for (p = line; p < end && (' ' == *p || '\t' == *p); p++) {
        }
        if ((size_t) (end - p) < klen || 0 != strncmp(p, key, klen)) {
            continue;
        }
        p += klen;
        if (p < end && ' ' != *p && '\t' != *p && '\r' != *p) {
            /* a longer name that begins with key */
            continue;
        }
        for (; p < end && (' ' == *p || '\t' == *p); p++) {
        }
        for (q = end; q > p && NULL != strchr(" \t\r\\", q[-1]); q--) {
        }
        value = (char *) malloc(q - p + 1);
        if (NULL == value) {
            return NULL;
        }
        memcpy(value, p, q - p);
        value[q - p] = '\0';
        return value;
    }
    return NULL;
}

/* Whether a Grid Engine security_mode - a comma-separated list - names a
 * mode that protects commlib's stream, which the builtin transport is
 * carried on: "csp", or "tls" in the Grid Engines that call it that */
static bool ge_mode_protects(const char *mode)
{
    const char *p = mode, *end;
    size_t n;

    while ('\0' != *p) {
        p += strspn(p, " \t,");
        end = p + strcspn(p, ",");
        for (n = end - p; 0 < n && (' ' == p[n - 1] || '\t' == p[n - 1]); n--) {
        }
        if ((3 == n && 0 == strncasecmp(p, "csp", 3)) ||
            (3 == n && 0 == strncasecmp(p, "tls", 3))) {
            return true;
        }
        p = end;
    }
    return false;
}

bool prte_plm_ssh_ge_plaintext(const char *global, const char *host, const char *bootstrap,
                               char **transport, char **mode)
{
    char *cmd = NULL, *sec = NULL, *word, *bname;
    size_t n;
    bool plain;

    /* a host's own configuration overrides the cell's, and Grid Engine
     * takes an entry neither sets as "builtin" */
    if (NULL != host) {
        cmd = ge_conf_value(host, "rsh_command");
    }
    if (NULL == cmd && NULL != global) {
        cmd = ge_conf_value(global, "rsh_command");
    }
    if (NULL == cmd || '\0' == *cmd) {
        free(cmd);
        cmd = strdup("builtin");
    }
    if (NULL != bootstrap) {
        sec = ge_conf_value(bootstrap, "security_mode");
    }
    if (NULL == sec || '\0' == *sec) {
        free(sec);
        sec = strdup("none");
    }

    if (NULL == cmd || NULL == sec) {
        plain = false;
    } else if (0 == strcasecmp(cmd, "NONE")) {
        /* qrsh with a command is turned off: it starts nothing, and the
         * launch fails on that */
        plain = false;
    } else if (0 == strcasecmp(cmd, "builtin")) {
        plain = !ge_mode_protects(sec);
    } else {
        /* a command of the site's: what it is called says what it is */
        n = strcspn(cmd, " \t");
        word = strndup(cmd, n);
        bname = (NULL == word) ? NULL : pmix_basename(word);
        plain = (NULL != bname && (0 == strcmp(bname, "rsh") || 0 == strcmp(bname, "remsh")));
        free(bname);
        free(word);
    }
    *transport = cmd;
    *mode = sec;
    return plain;
}

/* The cell's bootstrap file, which names its security_mode; NULL when it
 * cannot be read. Read whole up to a bound no bootstrap file comes near */
static char *ge_read_bootstrap(void)
{
    const char *root = getenv("SGE_ROOT"), *cell = getenv("SGE_CELL");
    char *path = NULL, *buf;
    size_t len = 0, max = 65536;
    ssize_t got;
    int fd;

    if (NULL == root) {
        return NULL;
    }
    pmix_asprintf(&path, "%s/%s/common/bootstrap", root,
                  (NULL == cell || '\0' == *cell) ? "default" : cell);
    if (NULL == path) {
        return NULL;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    free(path);
    if (0 > fd) {
        return NULL;
    }
    buf = (char *) malloc(max + 1);
    if (NULL == buf) {
        close(fd);
        return NULL;
    }
    while (len < max) {
        got = read(fd, buf + len, max - len);
        if (0 > got && EINTR == errno) {
            continue;
        }
        if (0 >= got) {
            break;
        }
        len += got;
    }
    close(fd);
    buf[len] = '\0';
    return buf;
}

/* Grid Engine has answered both questions - or the second could not be
 * asked: warn if it says qrsh carries what it forwards in the clear */
static void ge_check_finish(const char *host)
{
    char *bootstrap, *transport = NULL, *mode = NULL;

    bootstrap = ge_read_bootstrap();
    if (prte_plm_ssh_ge_plaintext(ge_global, host, bootstrap, &transport, &mode)) {
        prte_show_help(PRTE_PROC_MY_NAME->nspace, "help-plm-ssh.txt", "qrsh-unencrypted", true,
                       prte_process_info.nodename, (NULL == transport) ? "" : transport,
                       (NULL == mode) ? "" : mode);
    } else {
        pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                            "%s plm:ssh: qrsh transport \"%s\", security mode \"%s\"",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                            (NULL == transport) ? "" : transport, (NULL == mode) ? "" : mode);
    }
    free(transport);
    free(mode);
    free(bootstrap);
    free(ge_global);
    ge_global = NULL;
}

/* what each qconf is asked - its exit callback's cbdata */
static char ge_ask_global, ge_ask_host;
static void ge_qconf_done(prte_child_t *child, void *cbdata);

/* Ask Grid Engine for a configuration: the cell's with host NULL, else the
 * host's own. qconf is beside the qrsh we launch with */
static int ge_qconf(const char *host)
{
    prte_child_opts_t opts;
    const char *root = getenv("SGE_ROOT"), *arc = getenv("ARC");
    char *path = NULL, **argv = NULL;
    int rc;

    if (NULL == root || NULL == arc) {
        return PRTE_ERR_NOT_FOUND;
    }
    pmix_asprintf(&path, "%s/bin/%s/qconf", root, arc);
    if (NULL == path) {
        return PRTE_ERR_OUT_OF_RESOURCE;
    }
    PMIx_Argv_append_nosize(&argv, "qconf");
    PMIx_Argv_append_nosize(&argv, "-sconf");
    if (NULL != host) {
        PMIx_Argv_append_nosize(&argv, host);
    }

    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.path = path;
    opts.output = PRTE_CHILD_OUTPUT_COLLECT;
    /* a host with no configuration of its own, or one Grid Engine will not
     * answer from, is told so on stderr: not the user's business */
    opts.stderr_to = PRTE_CHILD_STDERR_NULL;
    opts.max_output = 65536;
    opts.own_pgrp = true;
    opts.exit_fn = ge_qconf_done;
    opts.cbdata = (NULL == host) ? &ge_ask_global : &ge_ask_host;
    rc = prte_child_start(&opts, &ge_child);
    PMIx_Argv_free(argv);
    free(path);
    return rc;
}

static void ge_qconf_done(prte_child_t *child, void *cbdata)
{
    bool ok = prte_child_succeeded(child->status) && !child->truncated;
    const char *out = (NULL == child->output) ? "" : child->output;
    int rc;

    if (&ge_ask_global == cbdata) {
        if (!ok) {
            /* Grid Engine will not say: no warning */
            pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                                "%s plm:ssh: qconf -sconf failed: qrsh transport not checked",
                                PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
            PMIX_RELEASE(ge_child);
            ge_child = NULL;
            return;
        }
        ge_global = strdup(out);
        /* the helper holds its own reference until we return */
        PMIX_RELEASE(ge_child);
        ge_child = NULL;
        if (NULL == ge_global) {
            return;
        }
        rc = ge_qconf(prte_process_info.nodename);
        if (PRTE_SUCCESS != rc) {
            ge_child = NULL;
            ge_check_finish(NULL);
        }
        return;
    }

    /* a host with no configuration of its own - the usual case - is one
     * qconf fails for */
    ge_check_finish(ok ? out : NULL);
    PMIX_RELEASE(ge_child);
    ge_child = NULL;
}

/*
 * Under Grid Engine each daemon's key goes down "qrsh -inherit"'s stdin,
 * and how qrsh carries it is the cell's choice: rsh_command, for the cell
 * or for this host, and with the builtin transport the cell's
 * security_mode. Ask Grid Engine, once per DVM, and warn if it says the
 * channel is not encrypted. Nothing is refused, and if Grid Engine will
 * not say - this host may be one it does not answer qconf from - nothing
 * is said either.
 */
static void ge_check_start(void)
{
    ge_checked = true;
    if (PRTE_SUCCESS != ge_qconf(NULL)) {
        ge_child = NULL;
        pmix_output_verbose(1, prte_plm_base_framework.framework_output,
                            "%s plm:ssh: qconf could not be run: qrsh transport not checked",
                            PRTE_NAME_PRINT(PRTE_PROC_MY_NAME));
    }
}

/* Begin the remote command with what the remote shell needs first */
static int setup_shell(prte_plm_ssh_shell_t remote_shell, int *argc, char ***argv)
{
    PMIX_OUTPUT_VERBOSE((1, prte_plm_base_framework.framework_output,
                         "%s plm:ssh: remote shell: %d (%s)", PRTE_NAME_PRINT(PRTE_PROC_MY_NAME),
                         remote_shell, prte_plm_ssh_shell_name[remote_shell]));

    /* Do we need to source .profile on the remote side?
       - sh: yes (see bash(1))
       - ksh: yes (see ksh(1))
       - bash: no (see bash(1))
       - [t]csh: no (see csh(1) and tcsh(1))
       - zsh: no (see http://zsh.sourceforge.net/FAQ/zshfaq03.html#l19)
    */

    if (PRTE_PLM_SSH_SHELL_SH == remote_shell || PRTE_PLM_SSH_SHELL_KSH == remote_shell) {
        int i;
        char **tmp;
        tmp = PMIx_Argv_split("( test ! -r ./.profile || . ./.profile;", ' ');
        if (NULL == tmp) {
            return PRTE_ERR_OUT_OF_RESOURCE;
        }
        for (i = 0; NULL != tmp[i]; ++i) {
            pmix_argv_append(argc, argv, tmp[i]);
        }
        PMIx_Argv_free(tmp);
    }

    return PRTE_SUCCESS;
}
